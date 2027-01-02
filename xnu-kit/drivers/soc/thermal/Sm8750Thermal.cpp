// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// GPU ceiling ABI and SCMI/TSENS transport follow Sm8750Thermal, copyright 2026 Leo Zhang.
// Hardware reference: linux-sm8750 91cf63eb6f80c6dec942f7bdc95cb6b031677387 (baldur-v0.12.2),
// drivers/cpufreq/scmi-cpufreq.c, drivers/firmware/arm_scmi/{driver.c,perf.c,quirks.c},
// kernel/sched/cpufreq_schedutil.c, drivers/thermal/qcom/tsens-v2.c and arch/arm64/boot/dts/qcom/sm8750-baldur.dts.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "Scmi.h"
#include "PmicAdc.h"
#include "BaldurThermalConnectors.h"   // generated from boards/baldur/board.toml [thermal] (board-header.py)
#include "Governor.h"
#include "ThermalEnvelope.h"
#include "ThermalPollPolicy.h"
#include "PowerBudgetGovernor.h"
#include "Sm8750ThermalHid.h"
using namespace sm8750thermal;

extern "C" {
void adreno830_dcvs_park(void);
void adreno830_dcvs_park_if_above(uint32_t requiredKhz);
// The fused bin's GPU levels in kHz, lowest first, up to the effective top; returns how many.
uint32_t baldur_gpu_levels_khz(uint32_t *khz, uint32_t capacity);
// The reported thermal state (envelope::Stage), -1 while unknown: before the first poll and after stop.
volatile int32_t sm8750_thermal_state = -1;
int reboot_kernel(int howto, char *message);
}

namespace {
// Mode 2 switches on scheduler events (Governor.h); the poll reads TSENS, applies the cooling states and publishes.
constexpr unsigned kThermalPeriodMs = 100;
// The XO and connector thermistors are read every second: the XO zone's trip-crossing latency.
constexpr uint64_t kXoPollTicks = 1000 / kThermalPeriodMs, kLogPollTicks = 60000 / kThermalPeriodMs;
constexpr bool shouldPollXo(uint64_t tickNum) { return (tickNum % kXoPollTicks) == 0; }
constexpr bool shouldLog(uint64_t tickNum) { return (tickNum % kLogPollTicks) == 0; }
static_assert(shouldPollXo(0) && shouldLog(0) && shouldPollXo(kLogPollTicks) && shouldLog(kLogPollTicks),
              "periodic log ticks must coincide with XO ADC poll ticks");
int cpuMode = 2, fixed0 = 0, fixed1 = 0, cap0 = 0, cap1 = 0, allClusters = 1, thermalProfile = 0;
int gpuCapKhzCtl = 0, powerModeCtl = 0, powerBudgetMwCtl = 0, systemLoadMwCtl = 0;
uint32_t gPolledDemandReady = 0;
int config SYSCTL_HANDLER_ARGS;
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, baldur_cpu, CTLFLAG_RW, 0, "CPU frequency policy");
#define CPU_CTL(name, ptr, description) \
    SYSCTL_OID_MANUAL(_kern_baldur_cpu, OID_AUTO, name, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED, ptr, 0, config, "I", description)
CPU_CTL(mode, &cpuMode, "0 boot, 1 fixed, 2 schedutil governor");
CPU_CTL(all_clusters, &allClusters, "Allow utility/background thread groups on all CPU clusters");
CPU_CTL(fixed0_khz, &fixed0, "Domain 0 fixed kHz; 0 firmware maximum");
CPU_CTL(fixed1_khz, &fixed1, "Domain 1 fixed kHz; 0 firmware maximum");
CPU_CTL(cap0_khz, &cap0, "Domain 0 ceiling; 0 firmware maximum");
CPU_CTL(cap1_khz, &cap1, "Domain 1 ceiling; 0 firmware maximum");
CPU_CTL(gpu_cap_khz, &gpuCapKhzCtl, "GPU ceiling kHz; 0 uncapped");
CPU_CTL(power_mode, &powerModeCtl, "0 AC unlimited (20W), 1 Battery normal (<=7W), 2 Battery LPM (<=5W)");
CPU_CTL(power_budget_mw, &powerBudgetMwCtl, "Custom power budget in mW; 0 uses mode default");
CPU_CTL(system_load_mw, &systemLoadMwCtl, "Live SystemLoad telemetry in mW for closed-loop power budget");
CPU_CTL(thermal_profile, &thermalProfile, "0 balanced (90 C / board 48 C), 1 performance (95 C / 52 C), 2 quiet (80 C / Android's 43 C)");
struct sysctl_oid *controls[] = {&sysctl__kern_baldur_cpu, &sysctl__kern_baldur_cpu_mode,
    &sysctl__kern_baldur_cpu_fixed0_khz, &sysctl__kern_baldur_cpu_fixed1_khz,
    &sysctl__kern_baldur_cpu_cap0_khz, &sysctl__kern_baldur_cpu_cap1_khz,
    &sysctl__kern_baldur_cpu_gpu_cap_khz, &sysctl__kern_baldur_cpu_power_mode,
    &sysctl__kern_baldur_cpu_power_budget_mw, &sysctl__kern_baldur_cpu_system_load_mw,
    &sysctl__kern_baldur_cpu_all_clusters, &sysctl__kern_baldur_cpu_thermal_profile};
uint64_t nowUs(void *) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}
void delayUs(void *, uint32_t us) {
    if (us >= 1000) IOSleep((us + 999) / 1000);
    else IODelay(us);
}
struct Region {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + offset);
        return map != nullptr;
    }
    uint32_t read(unsigned offset) const {
#if defined(__aarch64__)
        uint32_t v = 0;
        volatile uint8_t *p = reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(base)) + offset;
        __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(p) : "memory");
        return v;
#else
        return base[offset / 4];
#endif
    }
    void write(unsigned offset, uint32_t value) {
#if defined(__aarch64__)
        volatile uint8_t *p = reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(base)) + offset;
        __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(value), "r"(p) : "memory");
#else
        base[offset / 4] = value;
        __builtin_arm_dsb(0xf);
#endif
    }
    void close() { OSSafeReleaseNULL(map); base = nullptr; }
};
struct MmioMap {
    IOMemoryMap *map = nullptr;
    volatile void *addr = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        addr = reinterpret_cast<volatile void *>(map->getVirtualAddress() + offset);
        return true;
    }
    void close() { OSSafeReleaseNULL(map); addr = nullptr; }
};
// The connector thermistors' last good readings, for the charge pump driver (sm8750_thermal_connector). The lock lives
// as long as the kernel: a reader may come at any time.
struct ConnectorReading { int32_t milliC; uint64_t atMs; bool valid; };
constexpr unsigned kConnectors = sizeof(adc::connectors) / sizeof(adc::connectors[0]);
IOSimpleLock *connectorLock;
ConnectorReading connectorReadings[kConnectors];
void storeConnector(unsigned i, const ConnectorReading &r) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOSimpleLockLock(lock);
    connectorReadings[i] = r;
    IOSimpleLockUnlock(lock);
}
void halt(thread_call_param_t, thread_call_param_t) {
    static char reason[] = "Critical TSENS temperature";
    reboot_kernel(RB_HALT, reason);
}
#include "SchedulerCallbacks.inc"
int config SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_RELAXED);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || (arg1 == &cpuMode && value > 2) ||
        (arg1 == &allClusters && value > 1) ||
        (arg1 == &powerModeCtl && value > 2) ||
        (arg1 == &thermalProfile && value >= int(baldur::sm8850::kProfileCount))) return EINVAL;
    if (arg1 == &cpuMode && value == 2 &&
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gPolledDemandReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    __atomic_store_n(static_cast<int *>(arg1), value, __ATOMIC_RELAXED);
    return 0;
}
void setArray(IOService *service, const char *name, const uint64_t *values, unsigned count) {
    auto *array = OSArray::withCapacity(count);
    for (unsigned i = 0; array && i < count; ++i) {
        auto *number = OSNumber::withNumber(values[i], 64);
        if (number) array->setObject(number);
        OSSafeReleaseNULL(number);
    }
    if (array) service->setProperty(name, array);
    OSSafeReleaseNULL(array);
}
bool gpuCeiling(unsigned khz) {
    auto *matching = IOService::serviceMatching("Sm8750Gpu");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!service) {
        matching = IOService::serviceMatching("AGXAccelerator");
        service = matching ? IOService::copyMatchingService(matching) : nullptr;
        OSSafeReleaseNULL(matching);
    }
    if (!service) return false;
    auto ret = service->callPlatformFunction("sm8750-gpu-ceiling", false,
                           reinterpret_cast<void *>(uintptr_t(khz)), nullptr, nullptr, nullptr);
    service->release();
    return ret == kIOReturnSuccess;
}
}
// The last good reading of the connector thermistor `name` (board.toml [thermal]) and its uptime in ms: 0, or -61 for
// a channel without one (not read yet, or failed for the boot), -2 for a name that is not a connector.
extern "C" int sm8750_thermal_connector(const char *name, int32_t *milliC, uint64_t *atMs) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; name && i < kConnectors; ++i) {
        if (strcmp(adc::connectors[i].name, name)) continue;
        if (!lock) return -61;
        IOSimpleLockLock(lock);
        const ConnectorReading r = connectorReadings[i];
        IOSimpleLockUnlock(lock);
        if (!r.valid) return -61;
        *milliC = r.milliC;
        *atMs = r.atMs;
        return 0;
    }
    return -2;
}
extern "C" void sm8750_cpu_input_boost(void) { boostInputNow(); }

class Sm8750Thermal : public IOService {
    OSDeclareDefaultStructors(Sm8750Thermal)
    Region tm[baldur::sm8850::kTsensCount], shm, mbox, spmi[5];
    MmioMap fcSetChanMap[2], fcSetDbMap[2], fcGetMap[2];
    uint64_t fcSetChanPa[2]{}, fcSetDbPa[2]{}, fcGetChanPa[2]{};
    bool sm8850Mode = false;
    uint32_t baldurThermalArg = 0, baldurCpufreqArg = 0, baldurAdcArg = 1;
    uint32_t scmiRingSeq = 0;
    adc::Adc adc;
    bool adcReady = false;
    scmi::Channel channel;
    scmi::Domain domains[2]{};
    scmi::FastChannel fcGet[2]{};
    int saved[2] = {-1, -1}, applied[2] = {-1, -1};
    uint32_t minMhzSeen[2] = {UINT32_MAX, UINT32_MAX}, maxMhzSeen[2]{};
    int32_t peakCpuDeciC[2] = {envelope::kTsensInvalidDeciC, envelope::kTsensInvalidDeciC};
    uint64_t boostSamples[2]{};
    uint64_t residency[2][scmi::kMaxLevels]{}, residencyStamp[2]{};
    int residencyLevel[2] = {-1, -1};
    bool taskDemand = false, fastSwitchReady = false, polledDemandReady = false;
    char fastSwitchReason[128]{};
    int appliedClassPolicy = -1;
    void applyClassPolicy();
    envelope::Zones zones{};
    envelope::JunctionCeiling junctionCeil[2]{};
    envelope::SkinGearTracker skinGears{};
    unsigned maxSkinGear = 0;
    int32_t maxQuietMilliC = INT32_MIN;
    uint64_t lastLimitMs = 0, skinLimitedMs = 0, junctionLimitedMs = 0;
    envelope::CriticalTracker critTracker{};
    uint64_t lastValidCpuTsensMs = 0;
    unsigned lastValidTsens = 0, lastValidCpuTsens = 0;
    int32_t lastSocPeakDeciC = envelope::kTsensInvalidDeciC;
    int32_t lastDdrDeciC = envelope::kTsensInvalidDeciC;
    int32_t lastQuietMilliC = INT32_MIN;
    unsigned lastHotCtrl = 0, lastHotSensor = 0;
    int hottestDeciC[3] = {-2049, -2049, -2049};   // the passive zones of CPU cluster 0, CPU cluster 1 and the GPU
    envelope::GpuVote gpuVote{};
    poll_policy::Tracker pollPolicy{};
    bool havePrevSm8850Diag = false;
    int prevDiagMode = -1;
    unsigned prevDiagProf = ~0u, prevDiagGear = ~0u, prevDiagCeil[2] = {~0u, ~0u};
    bool prevDiagTsensHealthy = false;
    envelope::Stage prevDiagStage = envelope::Stage::Nominal;
    uint32_t prevDiagGpuCap = ~0u;
    uint64_t prevLevelChanges = 0;
    int publishedThermalState = -1;
    uint32_t publishedWarningLevel = UINT32_MAX;
    uint32_t publishedSpeedLimitPct = 0;
    unsigned onlineCpuCount = 8;
    const OSSymbol *symThermalWarning = nullptr;
    const OSSymbol *symCpuPowerLimits = nullptr;
    adc::Err connectorErr[sizeof(adc::connectors) / sizeof(adc::connectors[0])]{};
    bool halting = false, attached = false;
    uint64_t polls = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    thread_call_t shutdownCall = nullptr;
    bool prepareHardware();
    void startPolling();
    void initScmi();
    void initAdc();
    void readConnectors();
    void publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC);
    void scaleCpu(unsigned domain, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                  bool tsensHealthy);
    void pollSm8850(uint64_t tickNum, bool doXo, bool doLog, uint64_t nowMs);
    void poll();
    void cleanup();
    static void tick(OSObject *owner, IOTimerEventSource *) { static_cast<Sm8750Thermal *>(owner)->poll(); }
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(Sm8750Thermal, IOService)

void Sm8750Thermal::initScmi() {
    fastSwitchReady = false;
    polledDemandReady = false;
    __atomic_store_n(&gPolledDemandReady, 0u, __ATOMIC_RELEASE);
    fastSwitchReason[0] = 0;
    for (auto &lock : schedState.fcLock)
        if (!lock) lock = IOSimpleLockAlloc();
    const uint64_t shmemPa = sm8850Mode ? scmi::sm8850::kShmemTx : scmi::kShmemTx;
    const uint32_t shmemBytes = sm8850Mode ? scmi::sm8850::kShmemBytes : scmi::kShmemBytes;
    const uint64_t mboxPa = sm8850Mode ? scmi::sm8850::kMboxTx : scmi::kMboxTx;
    setProperty("scmi-transport", sm8850Mode ? "pdp0-0x19980000/shmem-0x81f08100" : "cpucp-0x17830000/shmem-0x17b4e000");
    if (!schedState.fcLock[0] || !schedState.fcLock[1] || !shm.open(shmemPa, shmemBytes) || !mbox.open(mboxPa, 4096)) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi transport setup failed");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        return;
    }
    channel.shmemBytes = shmemBytes;
    channel.io = {this,
        [](void *p, uint32_t o) { return static_cast<Sm8750Thermal *>(p)->shm.read(o); },
        [](void *p, uint32_t o, uint32_t v) { static_cast<Sm8750Thermal *>(p)->shm.write(o, v); },
        [](void *p) {
            auto *self = static_cast<Sm8750Thermal *>(p);
            const uint32_t off = self->sm8850Mode ? scmi::sm8850::kDoorbell : scmi::kDoorbell;
            const uint32_t val = self->sm8850Mode ? (((++self->scmiRingSeq & 0x3ffu) << 1) | 1u) : 1u;
            self->mbox.write(off, val);
        }, nowUs, delayUs};
    scmi::Protocol protocol{};
    int r = scmi::queryProtocol(channel, protocol);
    if (r) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi protocol unavailable (%d)", r);
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: SCMI protocol unavailable (%d)\n", r);
        return;
    }
    setProperty("scmi-version", protocol.version, 32);
    setProperty("scmi-domains", protocol.domains, 32);
    int32_t fcSetStatus[2] = {-1, -1};
    bool anyDomain = false, anyCanSet = false, allFast = true;
    for (unsigned d = 0; d < 2 && d < protocol.domains; ++d) {
        r = scmi::describeDomain(channel, protocol.version, d, domains[d]);
        if (r) domains[d].count = 0;
        if (domains[d].count) {
            anyDomain = true;
            if (domains[d].canSet) anyCanSet = true;
            scmi::DomainFastChannels fcDesc{};
            scmi::describeDomainFastChannels(channel, domains[d], d, fcDesc);
            // SM8850 PDP firmware may omit PROTOCOL_MESSAGE_ATTRIBUTES fastchannel bits; probe directly if needed.
            if (sm8850Mode && domains[d].canSet && !fcDesc.set.valid) {
                fcDesc.setStatus = scmi::describeFastChannel(channel, d, scmi::kLevelSet, 4, true, true, fcDesc.set);
            }
            if (sm8850Mode && !fcDesc.get.valid) {
                fcDesc.getStatus = scmi::describeFastChannel(channel, d, scmi::kLevelGet, 4, false, true, fcDesc.get);
            }
            fcSetStatus[d] = fcDesc.setStatus;
            if (fcDesc.get.valid && fcGetMap[d].open(fcDesc.get.chanAddr, fcDesc.get.chanSize)) {
                fcGet[d].chan = reinterpret_cast<volatile uint32_t *>(fcGetMap[d].addr);
                fcGet[d].rateLimitUs = fcDesc.get.rateLimitUs;
                fcGetChanPa[d] = fcDesc.get.chanAddr;
            }
            const bool setAddrSafe = fcDesc.set.valid &&
                !scmi::isForbiddenFastChannelWriteAddr(fcDesc.set.chanAddr, fcDesc.set.chanSize) &&
                (!fcDesc.set.hasDoorbell ||
                 !scmi::isForbiddenFastChannelWriteAddr(fcDesc.set.dbAddr, fcDesc.set.dbWidth));
            if (setAddrSafe && fcSetChanMap[d].open(fcDesc.set.chanAddr, fcDesc.set.chanSize)) {
                if (!fcDesc.set.hasDoorbell || fcSetDbMap[d].open(fcDesc.set.dbAddr, fcDesc.set.dbWidth)) {
                    schedState.fcSet[d].chan = reinterpret_cast<volatile uint32_t *>(fcSetChanMap[d].addr);
                    schedState.fcSet[d].db = fcSetDbMap[d].addr;
                    schedState.fcSet[d].dbWidth = fcDesc.set.dbWidth;
                    schedState.fcSet[d].dbSet = fcDesc.set.dbSet;
                    schedState.fcSet[d].dbPreserve = fcDesc.set.dbPreserve;
                    schedState.fcSet[d].rateLimitUs = fcDesc.set.rateLimitUs;
                    fcSetChanPa[d] = fcDesc.set.chanAddr;
                    fcSetDbPa[d] = fcDesc.set.hasDoorbell ? fcDesc.set.dbAddr : 0ULL;
                } else {
                    fcSetChanMap[d].close();
                }
            } else if (fcDesc.set.valid && !setAddrSafe) {
                IOLog("Sm8750Thermal: domain %u rejected unsafe FC write addr chan=0x%llx db=0x%llx\n",
                      d, (unsigned long long)fcDesc.set.chanAddr, (unsigned long long)fcDesc.set.dbAddr);
            }
            if (!domains[d].canSet || !schedState.fcSet[d].ready()) {
                allFast = false;
                if (!fastSwitchReason[0]) {
                    if (!domains[d].canSet)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u cannot set level", d);
                    else if (fcDesc.set.valid && !setAddrSafe)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u FC addr in forbidden RX range", d);
                    else if (!sm8850Mode && !(domains[d].attributes & scmi::kDomFastChannel))
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u has no fastchannel attribute", d);
                    else if (fcSetStatus[d])
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel status %d (%s)",
                                 d, fcSetStatus[d], scmi::statusName(fcSetStatus[d]));
                    else
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel map failed", d);
                }
            }
            if (!fcGet[d].ready() || !scmi::fastLevelGet(fcGet[d], domains[d], saved[d]))
                scmi::levelGet(channel, domains[d], d, saved[d]);
            applied[d] = saved[d];
            char name[48];
            if (domains[d].name[0]) {
                snprintf(name, sizeof(name), "cpu%u-name", d);
                setProperty(name, domains[d].name);
            }
            snprintf(name, sizeof(name), "cpu%u-level-count", d);
            setProperty(name, domains[d].count, 32);
            snprintf(name, sizeof(name), "cpu%u-boot-khz", d);
            if (saved[d] >= 0) {
                setProperty(name, domains[d].levels[saved[d]].khz, 32);
                snprintf(name, sizeof(name), "cpu%u-boot-mhz", d);
                setProperty(name, (domains[d].levels[saved[d]].khz + 500u) / 1000u, 32);
            }
            snprintf(name, sizeof(name), "cpu%u-levels-khz", d);
            uint32_t levels[scmi::kMaxLevels];
            for (unsigned i = 0; i < domains[d].count; ++i) levels[i] = domains[d].levels[i].khz;
            setProperty(name, levels, domains[d].count * sizeof(uint32_t));
            snprintf(name, sizeof(name), "cpu%u-min-khz", d);
            setProperty(name, domains[d].levels[0].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-max-khz", d);
            setProperty(name, domains[d].levels[domains[d].count - 1].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-sustained-khz", d);
            setProperty(name, domains[d].sustainedKhz, 32);
            snprintf(name, sizeof(name), "cpu%u-can-set", d);
            setProperty(name, domains[d].canSet);
            snprintf(name, sizeof(name), "cpu%u-fc-set", d);
            setProperty(name, schedState.fcSet[d].ready());
            snprintf(name, sizeof(name), "cpu%u-fc-set-pa", d);
            setProperty(name, fcSetChanPa[d], 64);
            snprintf(name, sizeof(name), "cpu%u-fc-db-pa", d);
            setProperty(name, fcSetDbPa[d], 64);
            snprintf(name, sizeof(name), "cpu%u-fc-get", d);
            setProperty(name, fcGet[d].ready());
        }
        IOLog("Sm8750Thermal: SCMI domain %u (%s) levels=%u boot=%d(%u MHz) max=%u MHz status=%d fcSet=%d(0x%llx/0x%llx,%s) fcGet=%d\n",
              d, domains[d].name[0] ? domains[d].name : "-", domains[d].count, saved[d],
              (saved[d] >= 0 && domains[d].count) ? (domains[d].levels[saved[d]].khz + 500u) / 1000u : 0u,
              domains[d].count ? (domains[d].levels[domains[d].count - 1].khz + 500u) / 1000u : 0u,
              r, schedState.fcSet[d].ready() ? 1 : 0,
              (unsigned long long)fcSetChanPa[d], (unsigned long long)fcSetDbPa[d], scmi::statusName(fcSetStatus[d]),
              fcGet[d].ready() ? 1 : 0);
    }
    fastSwitchReady = anyDomain && allFast;
    polledDemandReady = sm8850Mode && anyDomain && anyCanSet && !fastSwitchReady;
    if (fastSwitchReady) {
        __atomic_store_n(&schedState.fastSwitchReady, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&cpuMode, 2, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", true);
    } else {
        if (!fastSwitchReason[0]) snprintf(fastSwitchReason, sizeof(fastSwitchReason), "no perf domains");
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        if (polledDemandReady) {
            __atomic_store_n(&gPolledDemandReady, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&cpuMode, 2, __ATOMIC_RELEASE);
            IOLog("Sm8750Thermal: fastchannel unavailable (%s); polled mailbox schedutil fallback ready\n", fastSwitchReason);
        } else {
            __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
            IOLog("Sm8750Thermal: mode 2 unavailable (%s); running in mode 0\n", fastSwitchReason);
        }
    }
    if (sm8850Mode && baldurCpufreqArg == 0) {
        // Staged bring-up: baldur-thermal=1 alone stays in read-only monitoring mode (mode 0)
        // until baldur-cpufreq=1|2 or runtime sysctl kern.baldur_cpu.mode=2 enables scaling.
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
    }
}

void Sm8750Thermal::initAdc() {
    using namespace adc;
    if (sm8850Mode) {
        if (!baldurAdcArg) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "disabled-by-boot-arg");
            return;
        }
        if (!spmi[0].open(sm8850::kSpmiCore, sm8850::kSpmiCoreBytes) ||
            !spmi[1].open(sm8850::kSpmiBus0Owner, sm8850::kSpmiBus0OwnerBytes) ||
            !spmi[4].open(sm8850::kSpmiChnlMap, sm8850::kSpmiChnlMapBytes)) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "spmi-v8-map-failed");
            return;
        }
        Io io = {spmi,
            [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
            [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); },
            delayUs, nowUs};
        const Err findErr = adc.find(io);
        setProperty("adc-arbiter-version", adc.arbiter.version, 32);
        setProperty("adc-apid", uint64_t(uint32_t(adc.where.apid)), 32);
        if (findErr != Err::none) {
            setProperty("adc-ready", false);
            setProperty("adc-status", errName(findErr));
            return;
        }
        const uint64_t obsvPa = sm8850::kSpmiObsv + uint64_t(sm8850::kSpmiObsvStride) * uint64_t(adc.where.apid);
        const uint64_t chnlPa = sm8850::kSpmiChnls + uint64_t(sm8850::kSpmiChnlStride) * uint64_t(adc.where.apid);
        if (!spmi[2].open(obsvPa, sm8850::kSpmiObsvStride) || !spmi[3].open(chnlPa, sm8850::kSpmiChnlStride)) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "spmi-v8-channel-map-failed");
            return;
        }
        Survey survey;
        const Err survErr = adc.survey(survey);
        if (survErr != Err::none) {
            setProperty("adc-ready", false);
            setProperty("adc-status", errName(survErr));
            return;
        }
        adc.enableWrites();
        adcReady = true;
        setProperty("adc-ready", true);
        setProperty("adc-status", "ok-spmi-v8");
        return;
    }
    if (!spmi[0].open(kSpmiCore, kCoreBytes) || !spmi[1].open(kSpmiCnfg, kCnfgBytes) ||
        !spmi[2].open(kSpmiObsv, kObsvBytes)) return;
    Io io = {spmi, [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
          [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); }, delayUs, nowUs};
    if (adc.find(io) != Err::none ||
        !spmi[3].open(kSpmiChnls + uint64_t(kChnlStride) * adc.where.apid, kChnlBytes)) return;
    Survey survey;
    if (adc.survey(survey) != Err::none) return;
    adc.enableWrites();
    adcReady = true;
}

// The connector thermistors (board.toml [thermal]), published for the charge pump's guard. A channel that fails stays
// off for the boot with its reason published, as the ADC driver's per-channel errors mean.
void Sm8750Thermal::readConnectors() {
    static constexpr adc::ChannelDesc kSm8850Connectors[2] = {adc::sm8850::kUsbConn, adc::sm8850::kBattConn};
    const unsigned count = sm8850Mode ? 2u : unsigned(sizeof(adc::connectors) / sizeof(adc::connectors[0]));
    for (unsigned i = 0; i < count && i < kConnectors && adcReady; ++i) {
        const auto &c = sm8850Mode ? kSm8850Connectors[i] : adc::connectors[i];
        if (connectorErr[i] != adc::Err::none) continue;
        adc::Reading reading;
        connectorErr[i] = adc.convert(c, reading);
        char key[48];
        snprintf(key, sizeof(key), "%s-code", c.name);
        setProperty(key, reading.code, 32);
        snprintf(key, sizeof(key), "%s-status", c.name);
        setProperty(key, adc::errName(connectorErr[i]));
        snprintf(key, sizeof(key), "%s-mC", c.name);
        storeConnector(i, {reading.milliC, nowUs(nullptr) / 1000, connectorErr[i] == adc::Err::none});
        if (connectorErr[i] == adc::Err::none) setProperty(key, uint64_t(uint32_t(reading.milliC)), 32);
        else {
            removeProperty(key);
            IOLog("Sm8750Thermal: %s unavailable (%s)\n", c.name, adc::errName(connectorErr[i]));
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
    }
}

void Sm8750Thermal::applyClassPolicy() {
    const int value = __atomic_load_n(&allClusters, __ATOMIC_RELAXED);
    if (value == appliedClassPolicy) return;
    // The native platform supplies no Apple performance controller. AMP's
    // static default otherwise confines utility/background work to E cores,
    // even with a runnable queue and idle P cores (processor.c).
    // Follow the thread group's recommendation; QoS priorities stay in force.
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, value != 0);
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, value != 0);
    appliedClassPolicy = value;
    setProperty("all-clusters", value != 0);
}

void Sm8750Thermal::publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC) {
    const int32_t stateVal = static_cast<int32_t>(stage);
    const uint32_t warnLevel = envelope::iopmThermalWarningLevel(stage);
    __atomic_store_n(&sm8750_thermal_state, stateVal, __ATOMIC_RELEASE);
    setProperty("thermal-state", uint64_t(uint32_t(stateVal)), 32);
    setProperty("thermal-warning-level", warnLevel, 32);
    setProperty("cpu-speed-limit", speedLimitPct, 32);
    if (peakCpuDeciC > -2049)
        setProperty("hottest-cpu-deci-c", uint64_t(uint32_t(peakCpuDeciC)), 32);

    IOPMrootDomain *root = getPMRootDomain();
    if (root && symThermalWarning && warnLevel != publishedWarningLevel) {
        if (root->systemPowerEventOccurred(symThermalWarning, warnLevel) == kIOReturnSuccess)
            publishedWarningLevel = warnLevel;
    }
    if (root && symCpuPowerLimits && (speedLimitPct != publishedSpeedLimitPct || stateVal != publishedThermalState)) {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(speedLimitPct, 32);
        OSNumber *cpusNum = OSNumber::withNumber(onlineCpuCount, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum) {
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
            if (root->systemPowerEventOccurred(symCpuPowerLimits, limits) == kIOReturnSuccess)
                publishedSpeedLimitPct = speedLimitPct;
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }
    if (stateVal != publishedThermalState) {
        IOLog("Sm8750Thermal: thermal state %d -> %d (IOPM warning %u, CPU speed limit %u%%, peak CPU %d deci-C)\n",
              publishedThermalState, stateVal, warnLevel, speedLimitPct, peakCpuDeciC);
        publishedThermalState = stateVal;
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
    }
}

void Sm8750Thermal::scaleCpu(unsigned d, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                             bool tsensHealthy) {
    auto &dom = domains[d];
    if (!dom.count) return;
    const int rawMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    const int effectiveMode = (rawMode == 2 && !fastSwitchReady && !polledDemandReady) ? 0 : rawMode;
    const unsigned cap = __atomic_load_n(d ? &cap1 : &cap0, __ATOMIC_RELAXED);
    const unsigned fixed = __atomic_load_n(d ? &fixed1 : &fixed0, __ATOMIC_RELAXED);

    unsigned ceiling = dom.count - 1;
    if (critical) {
        ceiling = 0;
    } else {
        if (effectiveMode == 0 && saved[d] >= 0) ceiling = unsigned(saved[d]);
        else if (effectiveMode == 1 && fixed) ceiling = scmi::fastestAtMost(dom, fixed);
        if (cap) {
            const unsigned capLevel = scmi::fastestAtMost(dom, cap);
            if (ceiling > capLevel) ceiling = capLevel;
        }
        if (ceiling > thermalCeilingLevel) ceiling = thermalCeilingLevel;
        if (sm8850Mode && !tsensHealthy) {
            const unsigned safeBoot = (saved[d] >= 0 && unsigned(saved[d]) < dom.count) ? unsigned(saved[d]) : 0u;
            if (ceiling > safeBoot) ceiling = safeBoot;
        }
    }

    auto &ds = schedState.sched[d];
    const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
    const uint32_t thermalCapKhz = dom.levels[ceiling].khz;
    const uint32_t reqKhz = (taskDemand && !critical)
        ? tracker.domainDemandKhz(schedState.domainMask[d], now, curKhz, schedState.maxKhz[d], thermalCapKhz, d)
        : 0;

    int status = 0;
    const bool readOnlyHold = sm8850Mode && effectiveMode == 0 && !critical && !cap &&
                              (saved[d] < 0 || thermalCeilingLevel >= unsigned(saved[d]));
    if (schedState.fcSet[d].ready()) {
        FcGuard guard(schedState.fcLock[d]);
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet && !readOnlyHold) {
            const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            unsigned desired = (critical || effectiveMode != 2) ? ceiling : scmi::slowestAtLeast(dom, reqKhz);
            if (desired > ceiling) desired = ceiling;
            auto request = governor::FastRequest::Demand;
            if (critical || (current > ceiling && (current > thermalCeilingLevel ||
                                                   (cap && dom.levels[current].khz > cap) ||
                                                   (sm8850Mode && !tsensHealthy)))) {
                request = governor::FastRequest::Clamp;
            } else if (effectiveMode != 2 && applied[d] < 0) {
                request = governor::FastRequest::SetUnknown;
            }
            const int committed = ds.commitFast(schedState.fcSet[d], dom, desired, mach_absolute_time, request);
            if (committed >= 0) {
                __atomic_store_n(&schedState.curKhz[d], dom.levels[committed].khz, __ATOMIC_RELEASE);
                if (!critical || applied[d] != committed)
                    __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                applied[d] = committed;
            } else if (effectiveMode == 2) {
                applied[d] = int(current);
            }
        }
    } else {
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        unsigned desired = (critical || effectiveMode != 2) ? ceiling : scmi::slowestAtLeast(dom, reqKhz);
        if (desired > ceiling) desired = ceiling;
        if (dom.canSet && !readOnlyHold && (critical || applied[d] < 0 || int(desired) != applied[d])) {
            status = scmi::levelSet(channel, dom, d, desired);
            if (!status) {
                applied[d] = int(desired);
                __atomic_store_n(&ds.nextLevel, desired, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.curKhz[d], dom.levels[desired].khz, __ATOMIC_RELEASE);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            }
        }
    }

    if (critical) return;

    // Time at each level: the level read at the previous poll held until this one.
    if (residencyLevel[d] >= 0 && now > residencyStamp[d]) residency[d][residencyLevel[d]] += now - residencyStamp[d];
    residencyStamp[d] = now;

    int current = -1;
    int readStatus = 0;
    if (fcGet[d].ready()) {
        if (!scmi::fastLevelGet(fcGet[d], dom, current)) readStatus = -2;
    } else {
        readStatus = scmi::levelGet(channel, dom, d, current);
        if (!readStatus && current < 0) readStatus = -2;
    }
    if (!status) status = readStatus;
    residencyLevel[d] = (!status && current >= 0) ? current : -1;

    unsigned publishedTarget = ((schedState.fcSet[d].ready() || polledDemandReady) && dom.canSet)
        ? __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)
        : ceiling;
    if (publishedTarget >= dom.count) publishedTarget = ceiling;
    if (!status && current == int(dom.count - 1) && publishedTarget == dom.count - 1) ++boostSamples[d];

    char name[48];
    snprintf(name, sizeof(name), "cpu%u-target-khz", d); setProperty(name, dom.levels[publishedTarget].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-khz", d); setProperty(name, dom.levels[ceiling].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-mhz", d); setProperty(name, (dom.levels[ceiling].khz + 500u) / 1000u, 32);
    snprintf(name, sizeof(name), "cpu%u-cooling-state", d); setProperty(name, coolingState, 32);
    if (hottestDeciC[d] > -2049) {
        snprintf(name, sizeof(name), "cpu%u-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(hottestDeciC[d])), 32);
    }
    if (peakCpuDeciC[d] > envelope::kTsensInvalidDeciC) {
        snprintf(name, sizeof(name), "cpu%u-peak-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(peakCpuDeciC[d])), 32);
    }
    snprintf(name, sizeof(name), "cpu%u-boost-samples", d); setProperty(name, boostSamples[d], 64);
    snprintf(name, sizeof(name), "cpu%u-level-changes", d);
    setProperty(name, __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED), 64);
    snprintf(name, sizeof(name), "cpu%u-csw-updates", d);
    setProperty(name, __atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED), 64);
    uint64_t ms[scmi::kMaxLevels];
    for (unsigned i = 0; i < dom.count; ++i) { absolutetime_to_nanoseconds(residency[d][i], &ms[i]); ms[i] /= 1000000; }
    snprintf(name, sizeof(name), "cpu%u-residency-ms", d); setArray(this, name, ms, dom.count);
    snprintf(name, sizeof(name), "cpu%u-current-khz", d);
    if (!status && current >= 0) {
        const uint32_t curLiveKhz = dom.levels[current].khz;
        const uint32_t curLiveMhz = (curLiveKhz + 500u) / 1000u;
        if (curLiveMhz < minMhzSeen[d]) minMhzSeen[d] = curLiveMhz;
        if (curLiveMhz > maxMhzSeen[d]) maxMhzSeen[d] = curLiveMhz;
        setProperty(name, curLiveKhz, 32);
        snprintf(name, sizeof(name), "cpu%u-current-mhz", d);
        setProperty(name, curLiveMhz, 32);
        snprintf(name, sizeof(name), "cpu%u-opp-index", d);
        setProperty(name, uint32_t(current), 32);
        snprintf(name, sizeof(name), "cpu%u-min-mhz-seen", d);
        setProperty(name, minMhzSeen[d], 32);
        snprintf(name, sizeof(name), "cpu%u-max-mhz-seen", d);
        setProperty(name, maxMhzSeen[d], 32);
    } else {
        removeProperty(name);
    }
    snprintf(name, sizeof(name), "cpu%u-scmi-status", d); setProperty(name, uint32_t(status), 32);
    snprintf(name, sizeof(name), "cpu%u-demand-khz", d); setProperty(name, reqKhz, 32);
}

void Sm8750Thermal::pollSm8850(uint64_t tickNum, bool doXo, bool doLog, uint64_t nowMs) {
    (void)tickNum;
    int32_t cdevMax[3] = {envelope::kTsensInvalidDeciC, envelope::kTsensInvalidDeciC, envelope::kTsensInvalidDeciC};
    int32_t socPeak = envelope::kTsensInvalidDeciC;
    int32_t ddrTemp = envelope::kTsensInvalidDeciC;
    unsigned hotCtrl = 0, hotSensor = 0;
    unsigned totalValid = 0, cpuValid = 0;

    for (unsigned c = 0; c < baldur::sm8850::kTsensCount; ++c) {
        if (!tm[c].base) continue;
        const auto &spec = baldur::sm8850::tsens[c];
        for (unsigned s = 0; s < spec.count && s < baldur::sm8850::kTsensMaxSensors; ++s) {
            const unsigned off = 0xa0u + 4u * s;
            const uint32_t r0 = tm[c].read(off);
            const uint32_t r1 = (r0 & envelope::kTsensTrdyBit) ? r0 : tm[c].read(off);
            const uint32_t r2 = ((r0 & envelope::kTsensTrdyBit) || (r1 & envelope::kTsensTrdyBit) ||
                                 ((r0 & 0xfffu) == (r1 & 0xfffu) && r0 != 0u))
                                    ? r1
                                    : tm[c].read(off);
            int32_t temp = envelope::kTsensInvalidDeciC;
            if (!envelope::resolveTsensReads(r0, r1, r2, temp)) continue;
            ++totalValid;
            if (temp > socPeak) {
                socPeak = temp;
                hotCtrl = c;
                hotSensor = s;
            }
            if (spec.cdev >= 0 && spec.cdev < 3 && s >= spec.passiveFirst && s <= spec.passiveLast) {
                if (spec.cdev < 2) ++cpuValid;
                if (temp > cdevMax[spec.cdev]) cdevMax[spec.cdev] = temp;
            }
            if (c == baldur::sm8850::kDdrCtrl && s == baldur::sm8850::kDdrSensor) ddrTemp = temp;
        }
    }

    lastValidTsens = totalValid;
    lastValidCpuTsens = cpuValid;
    lastSocPeakDeciC = socPeak;
    lastDdrDeciC = ddrTemp;
    lastHotCtrl = hotCtrl;
    lastHotSensor = hotSensor;
    for (unsigned i = 0; i < 3; ++i) {
        if (cdevMax[i] > envelope::kTsensInvalidDeciC) {
            hottestDeciC[i] = cdevMax[i];
            if (i < 2 && cdevMax[i] > peakCpuDeciC[i]) peakCpuDeciC[i] = cdevMax[i];
        }
    }
    if (cpuValid > 0) lastValidCpuTsensMs = nowMs;
    const bool tsensHealthy = lastValidCpuTsensMs != 0 && nowMs >= lastValidCpuTsensMs &&
                              (nowMs - lastValidCpuTsensMs) <= baldur::sm8850::kTsensStaleMs;

    const bool critical = critTracker.step(socPeak);
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, domains[d].count ? domains[d].count - 1u : 0u, critNow, true, tsensHealthy);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
        setProperty("cpu-thermal-guard", "critical");
        setProperty("thermal-throttle-state", "critical");
        publishThermalPressure(envelope::Stage::Critical, speedPct, socPeak);
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: SM8850 critical trip (%d deci-C on tsens%u[%u]), requesting halt\n",
                  socPeak, hotCtrl, hotSensor);
            thread_call_enter(shutdownCall);
        }
        timer->setTimeoutMS(1000);
        return;
    }

    const unsigned prof = envelope::knownProfile(unsigned(__atomic_load_n(&thermalProfile, __ATOMIC_RELAXED)));
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::sm8850::kQuiet, reading);
        if (err == adc::Err::none) {
            lastQuietMilliC = reading.milliC;
            skinGears.update(reading.milliC, prof);
            if (skinGears.gear > maxSkinGear) maxSkinGear = skinGears.gear;
            if (reading.milliC > maxQuietMilliC) maxQuietMilliC = reading.milliC;
            setProperty("skin-gear-max", maxSkinGear, 32);
            if (maxQuietMilliC > 0) setProperty("quiet-max-mC", uint64_t(uint32_t(maxQuietMilliC)), 32);
            setProperty("quiet-mC", uint64_t(uint32_t(reading.milliC)), 32);
            setProperty("skin-gear", skinGears.gear, 32);
        } else {
            removeProperty("quiet-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        if (adcReady) {
            err = adc.convert(adc::sm8850::kXo, reading);
            if (err == adc::Err::none) setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("xo-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        if (adcReady) {
            err = adc.convert(adc::sm8850::kSkin, reading);
            if (err == adc::Err::none) setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("skin-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }

    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    bool anyJunctionLimited = false, anySkinLimited = false, anyFloorLimited = false;
    unsigned appliedCeiling[2] = {0, 0};

    static powerbudget::Governor gPowerBudgetGov;
    const int rawPwrMode = __atomic_load_n(&powerModeCtl, __ATOMIC_RELAXED);
    const powerbudget::Mode pwrMode = rawPwrMode == 1 ? powerbudget::Mode::BatNormal7W
                                    : (rawPwrMode == 2 ? powerbudget::Mode::BatLpm5W
                                                       : powerbudget::Mode::AcUnlimited20W);
    const int rawBudgetMw = __atomic_load_n(&powerBudgetMwCtl, __ATOMIC_RELAXED);
    const int rawLoadMw = __atomic_load_n(&systemLoadMwCtl, __ATOMIC_RELAXED);
    const int rawGpuCap = __atomic_load_n(&gpuCapKhzCtl, __ATOMIC_RELAXED);
    const powerbudget::Decision pbDec = gPowerBudgetGov.update({
        pwrMode,
        rawBudgetMw > 0 ? uint32_t(rawBudgetMw) : 0u,
        rawLoadMw > 0 ? uint32_t(rawLoadMw) : 0u,
        rawGpuCap > 0 ? uint32_t(rawGpuCap) : 0u,
    });

    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        const unsigned top = domains[d].count - 1u;
        const unsigned jLevel = junctionCeil[d].update(domains[d], hottestDeciC[d], prof, nowMs);
        if (jLevel < top) anyJunctionLimited = true;
        bool skinLim = false;
        const uint32_t pbCpuCap = (d == 0) ? pbDec.cpu0CapKhz : pbDec.cpu1CapKhz;
        const uint32_t combinedCap = powerbudget::minNonZero(skinGears.cpuCapKhz(d), pbCpuCap);
        const unsigned effLevel = envelope::sm8850EffectiveCeiling(
            domains[d], saved[d], tsensHealthy, jLevel, combinedCap, skinLim);
        if (skinLim) anySkinLimited = true;
        if (effLevel == 0u && tsensHealthy) anyFloorLimited = true;
        appliedCeiling[d] = effLevel;
        const unsigned coolState = top >= effLevel ? (top - effLevel) : 0u;
        scaleCpu(d, effLevel, coolState, now, false, tsensHealthy);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[effLevel].khz,
                                                            domains[d].levels[top].khz);
        if (pct < speedPct) speedPct = pct;
    }

    // GPU ceiling: combine skin thermal ceiling with power-budget / user GPU cap.
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = baldur_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    uint32_t gpuCap = powerbudget::minNonZero(skinGears.gpuCapKhz(), pbDec.gpuCapKhz);
    const bool gpuSevere = (hottestDeciC[2] >= baldur::gpuPassive.milliC / 100) || (skinGears.gear >= 4u);
    if (gpuLevelCount > 0 && hottestDeciC[2] >= baldur::gpuPassive.milliC / 100) {
        const uint32_t passiveCap = gpuLevels[gpuLevelCount > 2 ? gpuLevelCount - 2 : 0];
        if (!gpuCap || passiveCap < gpuCap) gpuCap = passiveCap;
    }
    if (gpuLevelCount > 0) gpuVote.update(gpuCap, gpuSevere ? gpuCap : 0u, gpuCeiling, adreno830_dcvs_park_if_above);

    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    envelope::Stage stage = envelope::Stage::Nominal;
    const char *throttleLabel = "nominal";
    const int curMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    if (!tsensHealthy) {
        throttleLabel = "guard-no-tsens";
        stage = curMode ? envelope::Stage::Fair : envelope::Stage::Nominal;
    } else if (socPeak >= baldur::sm8850::kHotDeciC || peakCpu >= baldur::sm8850::kFloorDeciC ||
               anyFloorLimited || skinGears.gear >= 4u) {
        stage = envelope::Stage::Serious;
        throttleLabel = skinGears.gear >= 4u ? "skin-serious" : "junction-serious";
    } else if (anyJunctionLimited || anySkinLimited) {
        stage = envelope::Stage::Fair;
        throttleLabel = anySkinLimited ? "skin-gear" : "junction-throttle";
    }

    // How long each limit held the CPU ceiling below the top OPP: what separates a throttled benchmark from a governor that never
    // asked for speed.
    if (lastLimitMs && nowMs > lastLimitMs) {
        if (anySkinLimited) skinLimitedMs += nowMs - lastLimitMs;
        else if (anyJunctionLimited) junctionLimitedMs += nowMs - lastLimitMs;
    }
    lastLimitMs = nowMs;

    const uint64_t curLevelChanges =
        __atomic_load_n(&schedState.levelChanges[0], __ATOMIC_RELAXED) +
        __atomic_load_n(&schedState.levelChanges[1], __ATOMIC_RELAXED);
    const bool stateChanged =
        !havePrevSm8850Diag ||
        curMode != prevDiagMode ||
        prof != prevDiagProf ||
        tsensHealthy != prevDiagTsensHealthy ||
        stage != prevDiagStage ||
        skinGears.gear != prevDiagGear ||
        gpuCap != prevDiagGpuCap ||
        appliedCeiling[0] != prevDiagCeil[0] ||
        appliedCeiling[1] != prevDiagCeil[1];
    const bool freqChanged = !havePrevSm8850Diag || (curLevelChanges != prevLevelChanges);
    havePrevSm8850Diag = true;
    prevDiagMode = curMode;
    prevDiagProf = prof;
    prevDiagTsensHealthy = tsensHealthy;
    prevDiagStage = stage;
    prevDiagGear = skinGears.gear;
    prevDiagGpuCap = gpuCap;
    prevDiagCeil[0] = appliedCeiling[0];
    prevDiagCeil[1] = appliedCeiling[1];
    prevLevelChanges = curLevelChanges;

    const poll_policy::Input pIn = {
        fastSwitchReady || curMode == 0,
        tsensHealthy,
        socPeak,
        stage == envelope::Stage::Nominal,
        skinGears.gear,
        anyJunctionLimited || anySkinLimited || anyFloorLimited,
        stateChanged,
        freqChanged,
        doLog,
        nowMs,
    };
    const poll_policy::Decision pDec = pollPolicy.step(pIn);

    if (pDec.publishDiag) {
        setProperty("gpu-ceiling-khz", gpuCap, 32);
        setProperty("skin-limited-ms", skinLimitedMs, 64);
        setProperty("junction-limited-ms", junctionLimitedMs, 64);

        setProperty("tsens-valid-sensors", totalValid, 32);
        setProperty("tsens-valid-cpu-sensors", cpuValid, 32);
        if (socPeak > envelope::kTsensInvalidDeciC) setProperty("hottest-soc-deci-c", uint64_t(uint32_t(socPeak)), 32);
        char hotName[24];
        snprintf(hotName, sizeof(hotName), "tsens%u[%u]", hotCtrl, hotSensor);
        setProperty("hottest-soc-sensor", hotName);
        if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
        if (ddrTemp > envelope::kTsensInvalidDeciC) setProperty("ddr-temp-deci-c", uint64_t(uint32_t(ddrTemp)), 32);
        setProperty("cpu-mode", uint32_t(curMode), 32);
        setProperty("cpu-thermal-profile", curMode == 0 ? "read-only" : (prof == 1u ? "performance" : prof == 2u ? "quiet" : "balanced"));
        setProperty("cpu-thermal-guard", !tsensHealthy ? "no-valid-tsens" : (curMode == 0 ? "read-only" : "ok"));
        setProperty("thermal-throttle-state", throttleLabel);
        setProperty("cpu-input-boosts", __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED), 64);

        char diag[320];
        const auto safeDeci = [](int32_t d) -> int32_t { return d > envelope::kTsensInvalidDeciC ? d : 0; };
        const int32_t dSoc = safeDeci(socPeak), dC0 = safeDeci(hottestDeciC[0]), dC1 = safeDeci(hottestDeciC[1]);
        const int32_t dGpu = safeDeci(hottestDeciC[2]), dDdr = safeDeci(ddrTemp);
        const uint32_t d0CurMhz = domains[0].count && residencyLevel[0] >= 0 ? (domains[0].levels[residencyLevel[0]].khz + 500u) / 1000u : 0u;
        const uint32_t d1CurMhz = domains[1].count && residencyLevel[1] >= 0 ? (domains[1].levels[residencyLevel[1]].khz + 500u) / 1000u : 0u;
        const uint32_t d0CapMhz = domains[0].count ? (domains[0].levels[appliedCeiling[0]].khz + 500u) / 1000u : 0u;
        const uint32_t d1CapMhz = domains[1].count ? (domains[1].levels[appliedCeiling[1]].khz + 500u) / 1000u : 0u;
        snprintf(diag, sizeof(diag),
                 "sm8850 mode=%d(%s) prof=%s guard=%s tsens=%u/%u(cpu=%u) die=%d.%dC(%s,c0=%d.%d,c1=%d.%d,gpu=%d.%d,ddr=%d.%d) "
                 "quiet=%d.%dC(g%u) d0=%uMHz[%u..%u,cap=%u,idx=%d/%u] d1=%uMHz[%u..%u,cap=%u,idx=%d/%u] chg=%llu/%llu",
                 curMode, fastSwitchReady ? "fc" : (polledDemandReady ? "poll" : "ro"),
                 prof == 1u ? "perf" : prof == 2u ? "quiet" : "bal", tsensHealthy ? "ok" : "no-tsens",
                 totalValid, baldur::sm8850::kTsensTotalSensors, cpuValid,
                 dSoc / 10, (dSoc < 0 ? -dSoc : dSoc) % 10, hotName,
                 dC0 / 10, (dC0 < 0 ? -dC0 : dC0) % 10,
                 dC1 / 10, (dC1 < 0 ? -dC1 : dC1) % 10,
                 dGpu / 10, (dGpu < 0 ? -dGpu : dGpu) % 10,
                 dDdr / 10, (dDdr < 0 ? -dDdr : dDdr) % 10,
                 lastQuietMilliC > INT32_MIN ? lastQuietMilliC / 1000 : 0,
                 lastQuietMilliC > INT32_MIN ? ((lastQuietMilliC < 0 ? -lastQuietMilliC : lastQuietMilliC) % 1000) / 100 : 0,
                 skinGears.gear,
                 d0CurMhz, minMhzSeen[0] == UINT32_MAX ? 0u : minMhzSeen[0], maxMhzSeen[0], d0CapMhz,
                 residencyLevel[0], domains[0].count ? domains[0].count - 1u : 0u,
                 d1CurMhz, minMhzSeen[1] == UINT32_MAX ? 0u : minMhzSeen[1], maxMhzSeen[1], d1CapMhz,
                 residencyLevel[1], domains[1].count ? domains[1].count - 1u : 0u,
                 (unsigned long long)__atomic_load_n(&schedState.levelChanges[0], __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&schedState.levelChanges[1], __ATOMIC_RELAXED));
        setProperty("baldur-thermal-diag", diag);
        if (doLog) IOLog("Sm8750Thermal: %s\n", diag);
    }

    publishThermalPressure(stage, speedPct, peakCpu);
    timer->setTimeoutMS(pDec.nextPeriodMs);
}

void Sm8750Thermal::poll() {
    const uint64_t tickNum = polls++;
    const uint64_t nowMs = nowUs(nullptr) / 1000;
    applyClassPolicy();
    if (sm8850Mode) {
        const bool doXo = adcReady && pollPolicy.shouldRunXo(nowMs);
        const bool doLog = pollPolicy.shouldRunLog(nowMs);
        pollSm8850(tickNum, doXo, doLog, nowMs);
        return;
    }
    const bool doXo = adcReady && shouldPollXo(tickNum);
    const bool doLog = shouldLog(tickNum);
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = baldur_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    zones.setMaxState(envelope::kGpu, gpuLevelCount ? gpuLevelCount - 1 : 0);
    bool critical = false;
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].base) continue;
        int peak = -2049, passivePeak = -2049;
        unsigned hottest = 0, valid = 0;
        for (unsigned s = 0; s < baldur::tsens[c].count && s < envelope::Zones::kTsensSensors; ++s) {
            // Linux tsens_read_temp (drivers/thermal/qcom/tsens.c, MAX_READ_RETRY): up to three reads for a sample with the
            // VALID bit; without one, the second read when it equals the first, else the third when it equals the second.
            uint32_t reads[3] = {}, raw = 0;
            bool got = false;
            for (unsigned r = 0; r < 3 && !got; ++r) {
                reads[r] = tm[c].read(0xa0 + 4 * s);
                if (reads[r] & (1u << 21)) { raw = reads[r]; got = true; }
            }
            if (!got) {
                if ((reads[0] & 0xfff) == (reads[1] & 0xfff)) raw = reads[1];
                else if ((reads[1] & 0xfff) == (reads[2] & 0xfff)) raw = reads[2];
                else continue;
            }
            int temp = int(raw & 0xfff);
            if (temp & 0x800) temp -= 4096;
            if (temp > peak) { peak = temp; hottest = s; }
            ++valid;
            if (temp * 100 >= baldur::criticalMilliC) critical = true;
            zones.sample(zones.tsens[c][s], temp * 100, nowMs);
            if (c < 3 && s >= 1 && s <= baldur::tsens[c].passiveLast && temp > passivePeak) passivePeak = temp;
        }
        if (c < 3 && passivePeak > -2049) hottestDeciC[c] = passivePeak;
        if (doLog || critical) {
            if (valid) IOLog("Sm8750Thermal: TSENS%u peak s%u = %d deci-C (%u valid)\n", c, hottest, peak, valid);
            else IOLog("Sm8750Thermal: TSENS%u no valid sensors\n", c);
        }
    }
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, 0u, critNow, true, true);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
        publishThermalPressure(envelope::Stage::Critical, speedPct, baldur::criticalMilliC / 100);
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: critical trip, requesting halt\n");
            thread_call_enter(shutdownCall);
        }
        timer->setTimeoutMS(1000);
        return;
    }
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::xo, reading);
        if (err == adc::Err::none) {
            zones.sample(zones.xo, reading.milliC, nowMs);
            setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
            if (doLog || zones.xo.hotState.reached) IOLog("Sm8750Thermal: XO %d mC\n", reading.milliC);
        } else {
            removeProperty("xo-mC");
            if (doLog || adc.stopped != adc::Err::none) {
                IOLog("Sm8750Thermal: XO unavailable (%s)\n", adc::errName(err));
                if (adc.stopped != adc::Err::none) adcReady = false;
            }
        }
        if (adcReady) {
            err = adc.convert(adc::skin, reading);
            if (err == adc::Err::none) setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("skin-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }
    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        const unsigned state = zones.cdev[d].state;
        const unsigned level = envelope::cpuCeilingLevel(domains[d], state);
        scaleCpu(d, level, state, now, false, true);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[level].khz,
                                                            domains[d].levels[domains[d].count - 1].khz);
        if (pct < speedPct) speedPct = pct;
    }
    const unsigned gpuState = zones.cdev[envelope::kGpu].state;
    const uint32_t gpuCap = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount, gpuState);
    gpuVote.update(gpuCap, gpuCap, gpuCeiling, adreno830_dcvs_park_if_above);
    setProperty("gpu-cooling-state", gpuState, 32);
    setProperty("gpu-ceiling-khz", gpuCap, 32);
    if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    setProperty("cpu-input-boosts", __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED), 64);
    publishThermalPressure(zones.stage(), speedPct, peakCpu);
    if (doLog)
        IOLog("Sm8750Thermal: thermal state %d (CPU %d/%d deci-C, states %u/%u; GPU %d deci-C, state %u, %u kHz)\n",
              sm8750_thermal_state, hottestDeciC[0], hottestDeciC[1], zones.cdev[0].state, zones.cdev[1].state,
              hottestDeciC[2], gpuState, gpuCap);
    timer->setTimeoutMS(kThermalPeriodMs);
}

void Sm8750Thermal::cleanup() {
    __atomic_store_n(&schedState.fastSwitchReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPolledDemandReady, 0u, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; ++d) {
        if (schedState.fcLock[d]) {
            FcGuard guard(schedState.fcLock[d]);
            schedState.fcSet[d] = {};
        }
        fcGet[d] = {};
    }
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    if (shutdownCall) {
        thread_call_cancel_wait(shutdownCall);
        thread_call_free(shutdownCall);
        shutdownCall = nullptr;
    }
    OSSafeReleaseNULL(timer);
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(symThermalWarning);
    OSSafeReleaseNULL(symCpuPowerLimits);
    for (unsigned d = 0; d < 2; ++d) {
        fcSetChanMap[d].close();
        fcSetDbMap[d].close();
        fcGetMap[d].close();
    }
    for (auto &r : tm) r.close();
    for (auto &r : spmi) r.close();
    shm.close(); mbox.close();
}

bool Sm8750Thermal::prepareHardware() {
    if (!connectorLock) __atomic_store_n(&connectorLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    baldurThermalArg = 0;
    baldurCpufreqArg = 0;
    baldurAdcArg = 1;
    (void)PE_parse_boot_argn("baldur-thermal", &baldurThermalArg, sizeof(baldurThermalArg));
    (void)PE_parse_boot_argn("baldur-cpufreq", &baldurCpufreqArg, sizeof(baldurCpufreqArg));
    (void)PE_parse_boot_argn("baldur-thermal-adc", &baldurAdcArg, sizeof(baldurAdcArg));
    sm8850Mode = (baldurThermalArg != 0u || baldurCpufreqArg != 0u);
    if (sm8850Mode && baldurThermalArg == 0u) baldurThermalArg = 1u;
    if (sm8850Mode && baldurCpufreqArg >= 2u) {
        __atomic_store_n(&thermalProfile, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&thermalProfile, 0, __ATOMIC_RELEASE);
    }
    setProperty("baldur-soc", sm8850Mode ? "sm8850" : "sm8750");
    setProperty("baldur-thermal-arg", baldurThermalArg, 32);
    setProperty("baldur-cpufreq-arg", baldurCpufreqArg, 32);

    unsigned mappedTsens = 0;
    if (sm8850Mode) {
        for (unsigned c = 0; c < baldur::sm8850::kTsensCount; ++c) {
            if (tm[c].open(baldur::sm8850::tsens[c].tm, 4096)) ++mappedTsens;
            else IOLog("Sm8750Thermal: cannot map SM8850 TSENS%u @ 0x%x\n", c, baldur::sm8850::tsens[c].tm);
        }
        setProperty("tsens-controllers", mappedTsens, 32);
    } else {
        for (unsigned c = 0; c < 4; ++c) {
            if (tm[c].open(baldur::tsens[c].tm, 4096)) ++mappedTsens;
            else IOLog("Sm8750Thermal: cannot map TSENS%u\n", c);
        }
    }
    loop = IOWorkLoop::workLoop();
    timer = IOTimerEventSource::timerEventSource(this, tick);
    shutdownCall = thread_call_allocate(halt, nullptr);
    symThermalWarning = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
    symCpuPowerLimits = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    if (const auto *topo = ml_get_topology_info(); topo && topo->num_cpus)
        onlineCpuCount = topo->num_cpus;
    setProperty("cpu-online-count", onlineCpuCount, 32);
    const bool ready = loop && timer && shutdownCall &&
                     loop->addEventSource(timer) == kIOReturnSuccess;
    __atomic_store_n(&attached, ready, __ATOMIC_RELEASE);
    if (!ready) {
        cleanup();
        return false;
    }
    initScmi();
    for (auto *oid : controls) sysctl_register_oid(oid);
    for (unsigned d = 0; d < 2; ++d) {
        schedState.domains[d] = domains[d];
        junctionCeil[d].reset(domains[d]);
        if (!domains[d].count) continue;
        schedState.maxKhz[d] = domains[d].levels[domains[d].count - 1].khz;
        zones.setMaxState(d, domains[d].count - 1);
        const uint32_t initKhz = saved[d] >= 0 ? domains[d].levels[saved[d]].khz : schedState.maxKhz[d];
        __atomic_store_n(&schedState.curKhz[d], initKhz, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].nextLevel, saved[d] >= 0 ? uint32_t(saved[d]) : 0u, __ATOMIC_RELEASE);
        // On SM8850, start maxLevel clamped to boot OPP (or 0 if boot OPP unknown) until the first poll verifies live TSENS!
        const uint32_t initCap = sm8850Mode
            ? ((saved[d] >= 0 && unsigned(saved[d]) < domains[d].count) ? uint32_t(saved[d]) : 0u)
            : uint32_t(domains[d].count - 1);
        __atomic_store_n(&schedState.sched[d].maxLevel, initCap, __ATOMIC_RELEASE);
        const uint32_t hwRlUs = governor::rateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t upRlUs = governor::upRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t downRlUs = governor::downRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        nanoseconds_to_absolutetime(uint64_t(upRlUs) * 1000ULL, &schedState.sched[d].upRateLimitAbs);
        nanoseconds_to_absolutetime(uint64_t(downRlUs) * 1000ULL, &schedState.sched[d].downRateLimitAbs);
        char name[48];
        snprintf(name, sizeof(name), "cpu%u-rate-limit-us", d);
        setProperty(name, hwRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-up-rate-limit-us", d);
        setProperty(name, upRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-down-rate-limit-us", d);
        setProperty(name, downRlUs, 32);
    }
    if (fastSwitchReady || polledDemandReady) {
        for (auto &cd : schedState.coreDomain) cd = -1;
        schedState.domainMask[0] = schedState.domainMask[1] = 0;
        const auto *topology = ml_get_topology_info();
        for (unsigned i = 0; topology && i < topology->num_cpus && i < governor::Tracker::kCores; ++i) {
            const unsigned d = (topology->cpus[i].phys_id >> 16) & 255;
            const unsigned cid = topology->cpus[i].cpu_id;
            if (d < 2 && cid < governor::Tracker::kCores) {
                schedState.coreDomain[cid] = int8_t(d);
                schedState.domainMask[d] |= uint64_t(1) << cid;
            }
        }
        setProperty("cpu0-core-mask", schedState.domainMask[0], 64);
        setProperty("cpu1-core-mask", schedState.domainMask[1], 64);
        tracker = {};  // Packed per-core stamps are relative to this registration.
        nanoseconds_to_absolutetime(32 * NSEC_PER_MSEC, &tracker.halfLife);   // PELT's half-life
        tracker.base = mach_absolute_time();
        nanoseconds_to_absolutetime(uint64_t(governor::kInputBoostDurationMs) * NSEC_PER_MSEC,
                                    &schedState.inputBoostDurationAbs);
    }
    return true;
}

void Sm8750Thermal::startPolling() {
    setProperty("task-demand", taskDemand);
    applyClassPolicy();
    initAdc();
    IOLog("Sm8750Thermal: XO conversion %s\n", adcReady ? "available" : "unavailable");
    timer->setTimeoutMS(1);
    registerService();
    sm8750_hid::publish<Sm8750ThermalHidService>(this, kThermalHidSensors);
}
#include "ThermalServiceStart.inc"

void Sm8750Thermal::stop(IOService *provider) {
    if (taskDemand) unregisterPerfcontrol();
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    taskDemand = false;
    for (unsigned i = sizeof(controls) / sizeof(controls[0]); i > 0; --i) sysctl_unregister_oid(controls[i - 1]);
    for (unsigned d = 0; d < 2; ++d) {
        if (saved[d] < 0 || !domains[d].canSet) continue;
        if (schedState.fcSet[d].ready()) {
            // No scheduler or timer writer remains. Honor the last write's
            // firmware interval before restoring the boot OPP, with IRQs enabled.
            auto &ds = schedState.sched[d];
            if (ds.lastUpdate) clock_delay_until(ds.lastUpdate + ds.upRateLimitAbs);
            if (scmi::fastLevelSet(schedState.fcSet[d], domains[d], unsigned(saved[d])))
                __atomic_store_n(&ds.lastUpdate, mach_absolute_time(), __ATOMIC_RELEASE);
        } else {
            scmi::levelSet(channel, domains[d], d, saved[d]);
        }
    }
    if (gpuVote.acceptedKhz) gpuCeiling(0);
    __atomic_store_n(&sm8750_thermal_state, -1, __ATOMIC_RELEASE);
    cleanup();
    IOService::stop(provider);
}