// SPDX-License-Identifier: BSD-2-Clause-Patent
// The microSD slot (SDHC2) as a removable, read-only disk. SdhcHost.h runs the controller and the card; this file supplies its
// registers, supplies, interrupts and memory, follows the card detect pin, and answers IOBlockStorageDriver.
//   Memory   every transfer goes through one buffer this driver owns. The controller's SMMU context maps that buffer and nothing
//            else, so no client memory is ever handed to the hardware.
//   Threads  one owns the slot (insertion, removal, wake), one runs the reads in order; fLock is the controller's. Media changes
//            are announced without it, as IOBlockStorageDriver then waits for reads still queued.
//   Votes    the card's two LDOs and SN3, the NoC clock of SDHC2's path to memory (Linux interconnect/qcom/kaanapali.c xm_sdc2 ->
//            qns_a2noc_snoc): no other driver votes any of them. CX is needed at NOM (kaanapali.dtsi sdhc2_opp_table), the corner
//            UFS already runs at on the boot chain's vote, which a vote from here could only lower.
#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <Sm8750Irq.h>
#include <Sm8750MmVotes.h>
#include <Sm8750PowerContract.h>
#include <Sm8750SmmuLock.h>
#include <Sm8750TlmmIrq.h>
#include <Sm8750TlmmPins.h>
#include <SmmuIdentity.h>
#include "BlockIOQueue.h"
#include "DiskIdentity.h"
#include "SdhcHost.h"
#include "BaldurSdhcBoard.h"

extern "C" {
struct sm8750_rpmh_cmd { uint32_t addr, data, wait; };
kern_return_t sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
}

using namespace sm8750sdhc;

class Sm8750Sdhc : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(Sm8750Sdhc)

public:
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;

  IOReturn doEjectMedia() override;
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Generic"); }
  char *getProductString() override { return fName[0] ? fName : const_cast<char *>("microSD"); }
  char *getRevisionString() override { return const_cast<char *>(""); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("microSD slot, read-only"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = kBlock; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportRemovability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override;
  IOReturn reportMediaState(bool *present, bool *changed) override;
  IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
  IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override { return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *,
                            IOStorageCompletion *completion) override;
  BlockIOResult transfer(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 start);

private:
  // SdhcHost.h's Io.
  struct Io {
    uintptr_t hc = 0, clocks = 0;
    IOBufferMemoryDescriptor *memory = nullptr;
    uint8_t *base = nullptr;
    uint64_t physical = 0;
    uint32_t vdd = 0, vddIo = 0;   // RPMh addresses
    sm8750tlmm::Gpio detect;
    sm8750irq::SpiLine line = {};
    sm8750irq::Waiter waiter = {};
    volatile uint32_t causes = 0;

    uint32_t r32(uint32_t o) { return sm8750irq::rd32(hc + o); }
    uint16_t r16(uint32_t o) { uint16_t v; __asm__ volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(hc + o) : "memory"); return v; }
    uint8_t r8(uint32_t o) { uint8_t v; __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(hc + o) : "memory"); return v; }
    void w32(uint32_t o, uint32_t v) { sm8750irq::wr32(hc + o, v); sm8750irq::dsb(); }
    void w16(uint32_t o, uint16_t v) { __asm__ volatile("strh %w0, [%1]\n dsb sy" ::"r"(v), "r"(hc + o) : "memory"); }
    void w8(uint32_t o, uint8_t v) { __asm__ volatile("strb %w0, [%1]\n dsb sy" ::"r"(v), "r"(hc + o) : "memory"); }
    uint32_t gcc(uint32_t o) { return sm8750irq::rd32(clocks + o); }
    void setGcc(uint32_t o, uint32_t v) { sm8750irq::wr32(clocks + o, v); sm8750irq::dsb(); }
    void delayUs(unsigned us) { IODelay(us); }
    void sleepMs(unsigned ms) { IOSleep(ms); }
    bool rails(bool on, bool low);
    void arm() { __atomic_store_n(&causes, 0, __ATOMIC_RELEASE); }
    uint32_t wait(uint32_t mask, unsigned ms);
    bool gone() { return !detect.high(); }
    uint8_t *data() { return base; }
    uint64_t bus() { return physical; }
    uint8_t *descriptors() { return base + kMaxBytes; }
    uint64_t descriptorBus() { return physical + kMaxBytes; }
    void synced() { sm8750irq::dsb(); }   // dma-coherent
  };

  static void threadEntry(void *self, wait_result_t) { static_cast<Sm8750Sdhc *>(self)->run(); }
  static void interrupt(void *context);
  bool setUp();
  bool smmuUp();
  bool cmdDb();
  void pads(bool active);
  bool pathVote(bool on);
  Result bringUp(CardInfo &card);
  void takeDown();
  void run();
  void follow();
  void setMedia(bool online);
  void note(const char *format, ...) __attribute__((format(printf, 2, 3)));

  IOLock *fLock;
  Io fIo;
  Host<Io> *fHost;
  BlockIOQueue<Sm8750Sdhc, 1, true> fQueue;
  sm8750tlmm::Pin fPin;
  uintptr_t fPads, fSmmu;
  IOBufferMemoryDescriptor *fTable;
  uint64_t fTablePhysical;
  sm8750usbhost::IdentityPlan fPlan;
  sm8750usbhost::IdentityTxn fRoute;
  uint32_t fPathAddress, fPathUnit;
  uint16_t fPathWidth;
  sm8750irq::Waiter fOwn;           // the slot thread's wake-up word without the pin's interrupt
  volatile uint32_t *fWake;         // the word in use
  // Under fLock:
  CardInfo fCard;
  char fName[6];
  bool fOnline, fRefused, fAsleep, fResume, fPowerSeenOn;
};
OSDefineMetaClassAndStructors(Sm8750Sdhc, IOBlockStorageDevice)

namespace {
constexpr uint32_t kTag = 0x53444832u;   // "SDH2"
constexpr uint32_t kMemoryBytes = kMaxBytes + 4096;
static_assert(kMaxDescriptors * kDescriptorBytes <= 4096, "the descriptors fit their page");
constexpr uint32_t kSmmuBytes = 0x100000;
constexpr uint64_t kCmdDb = 0x81c60000;        // aop_cmd_db_region
constexpr uint32_t kCmdDbBytes = 0x20000;
constexpr uint32_t kDebounceMs = 200;          // slot-gpio.c cd_debounce_delay_ms
constexpr uint32_t kPollMs = 1000;             // MMC_CAP_NEEDS_POLL (core.c mmc_rescan), without the pin's interrupt
constexpr uint32_t kIdleMs = 60000;            // Sm8750Irq.h wakeLogMs: the bound of an idle wait

// SDC2's pads: CLK pull 15:14 drive 8:6, CMD pull 12:11 drive 5:3, DATA pull 10:9 drive 2:0 (pinctrl-kaanapali.c 218..220); drive
// strength in steps of 2 mA from 2 mA, pull 0 none and 3 up.
constexpr uint32_t padWord(unsigned milliamps)
{
  const uint32_t drive = milliamps / 2 - 1;
  return drive << 6 | 3u << 11 | drive << 3 | 3u << 9 | drive;
}
constexpr uint32_t kPadMask = 3u << 14 | 7u << 6 | 3u << 11 | 7u << 3 | 3u << 9 | 7u;
}  // namespace

void Sm8750Sdhc::note(const char *format, ...)
{
  char text[200];
  va_list ap;
  va_start(ap, format);
  vsnprintf(text, sizeof text, format, ap);
  va_end(ap);
  IOLog("Sm8750Sdhc: %s\n", text);
  setProperty("Status", text);
}

// ---- Io ----
void Sm8750Sdhc::interrupt(void *context)
{
  Io &io = *static_cast<Io *>(context);
  const uint32_t causes = io.r32(kIntStatus) & kIntUsed;
  if (!causes) {
    io.line.stray();
    return;
  }
  io.w32(kIntStatus, causes);
  __atomic_fetch_or(&io.causes, causes, __ATOMIC_ACQ_REL);
  io.waiter.kick();
}

uint32_t Sm8750Sdhc::Io::wait(uint32_t mask, unsigned ms)
{
  const uint64_t end = sm8750irq::nowMs() + ms;
  for (;;) {
    const uint32_t seen = waiter.now(), now = __atomic_load_n(&causes, __ATOMIC_ACQUIRE);
    if (now & mask) return now;
    const uint64_t at = sm8750irq::nowMs();
    if (gone() || at >= end || !line.live()) return 0;
    waiter.wait(seen, uint32_t(end - at));
  }
}

// A VRM resource: millivolts at +0, enable at +4, mode at +8 (7: high power, as qcom,init-mode and Linux's set_load ask).
bool Sm8750Sdhc::Io::rails(bool on, bool low)
{
  if (!on) {
    const sm8750_rpmh_cmd off[] = {{vdd + 4, 0, 1}, {vddIo + 4, 0, 1}};
    return sm8750_rpmh_write_batch(0, off, 2) == KERN_SUCCESS;
  }
  const sm8750_rpmh_cmd card[] = {{vdd + 8, 7, 1}, {vdd, BALDUR_SDHC_VDD_MV, 1}, {vdd + 4, 1, 1}};
  const sm8750_rpmh_cmd lines[] = {
      {vddIo + 8, 7, 1}, {vddIo, uint32_t(low ? BALDUR_SDHC_VDD_IO_LOW_MV : BALDUR_SDHC_VDD_IO_HIGH_MV), 1}, {vddIo + 4, 1, 1}};
  return sm8750_rpmh_write_batch(0, card, 3) == KERN_SUCCESS && sm8750_rpmh_write_batch(0, lines, 3) == KERN_SUCCESS;
}

// ---- setting up ----
void Sm8750Sdhc::pads(bool active)
{
  const uint32_t word = padWord(active ? BALDUR_SDHC_PAD_MA : 2);
  sm8750irq::wr32(fPads, (sm8750irq::rd32(fPads) & ~kPadMask) | word);
  sm8750irq::dsb();
}

bool Sm8750Sdhc::cmdDb()
{
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(m);
  bool ok = false;
  if (map) {
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = sm8750irq::rd32(uintptr_t(map->getVirtualAddress()) + i);
      memcpy(copy + i, &w, 4);
    }
    constexpr unsigned kVrm = 4;   // cmd-db.h CMD_DB_HW_VRM
    uint32_t aux = 0, bytes = 0;
    ok = !sm8750_mm_cmd_db(copy, kCmdDbBytes, BALDUR_SDHC_VDD, kVrm, &fIo.vdd, nullptr, nullptr) &&
         !sm8750_mm_cmd_db(copy, kCmdDbBytes, BALDUR_SDHC_VDD_IO, kVrm, &fIo.vddIo, nullptr, nullptr) &&
         !sm8750_mm_cmd_db(copy, kCmdDbBytes, "SN3", SM8750_MM_SLAVE_BCM, &fPathAddress, &aux, &bytes) && bytes >= 6;
    if (ok) {
      fPathUnit = sm8750_mm_le16(copy + aux) | sm8750_mm_le16(copy + aux + 2) << 16;
      fPathWidth = uint16_t(sm8750_mm_le16(copy + aux + 4));
      ok = fPathUnit && fPathWidth;
    }
    map->release();
  }
  if (copy) IOFreeData(copy, kCmdDbBytes);
  return ok;
}

// bcm-voter.c bcm_aggregate, for the 16-byte wide SN3: 50 MB/s average and 160 MB/s peak (the 100 MHz entry of sdhc2-opp-table).
bool Sm8750Sdhc::pathVote(bool on)
{
  const auto units = [this](uint64_t kbps) {
    const uint64_t v = kbps * fPathWidth / 16 * 1000 / fPathUnit;
    return uint32_t(v < 1 ? 1 : v > 0x3fff ? 0x3fff : v);
  };
  const uint32_t word = SM8750_MM_BCM_COMMIT | (on ? SM8750_MM_BCM_VALID | units(50000) << 14 | units(160000) : 0u);
  const sm8750_rpmh_cmd vote = {fPathAddress, word, 1};
  return sm8750_rpmh_write_batch(0, &vote, 1) == KERN_SUCCESS;
}

// The stream's stage-1 context, made at the first card and made again when a sleep took it. The controller is in reset or idle.
bool Sm8750Sdhc::smmuUp()
{
  using namespace sm8750usbhost;
  const uintptr_t va = fSmmu;
  const auto rd = [va](uint32_t o) { return sm8750irq::rd32(va + o); };
  const auto wr = [va](uint32_t o, uint32_t v) { sm8750irq::wr32(va + o, v); sm8750irq::dsb(); };
  const auto quiet = [](uint32_t, uint32_t, uint32_t, uint32_t) {};
  Sm8750AppsSmmuGuard guard(kTag);
  if (!guard.held) {
    note("the apps SMMU's lock stayed held");
    return false;
  }
  if (fRoute.ready && verifySmmuIdentity(fPlan, fTablePhysical, rd, quiet) &&
      rd(0x800 + 4 * fPlan.slot) == (0x80000000u | BALDUR_SDHC_STREAM) && (rd(0xc00 + 4 * fPlan.slot) & kS2crFields) == fPlan.bank)
    return true;
  const uint64_t end = sm8750irq::nowMs() + 100;
  const auto expired = [end] { return sm8750irq::nowMs() >= end; };
  fRoute = IdentityTxn();
  fPlan = planSmmuIdentity(BALDUR_SDHC_STREAM, kSmmuBytes, rd);
  const char *why = applySmmuIdentity(fPlan, BALDUR_SDHC_STREAM, fTablePhysical, rd, wr, expired, fRoute, quiet);
  if (!why) return true;
  if (!fPlan.error) unwindSmmuIdentity(fPlan, rd, wr, expired, fRoute);
  note("SMMU stream %#x: %s", BALDUR_SDHC_STREAM, why);
  return false;
}

bool Sm8750Sdhc::setUp()
{
  constexpr uint64_t kReach = 0x0000000ffffff000ull;   // DramStage1.h: 36-bit input
  constexpr IOOptionBits kOptions = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous);
  fIo.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kOptions, kMemoryBytes, kReach);
  if (!fIo.memory || fIo.memory->prepare() != kIOReturnSuccess) {
    note("no memory for the transfer buffer");
    return false;
  }
  IOByteCount run = 0;
  fIo.physical = fIo.memory->getPhysicalSegment(0, &run, kIOMemoryMapperNone);
  fIo.base = static_cast<uint8_t *>(fIo.memory->getBytesNoCopy());
  smmudram::Map *window = IONewZero(smmudram::Map, 1);
  if (run < kMemoryBytes || (fIo.physical & 4095) || !window) {
    note("the transfer buffer is not contiguous");
    if (window) IODelete(window, smmudram::Map, 1);
    return false;
  }
  window->add(fIo.physical, fIo.physical + kMemoryBytes);
  const unsigned pages = smmudram::buildTables(*window, nullptr, 0, ~0u);
  fTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kOptions, pages * 4096, kReach);
  bool ok = pages && fTable && fTable->prepare() == kIOReturnSuccess;
  if (ok) {
    fTablePhysical = fTable->getPhysicalSegment(0, &run, kIOMemoryMapperNone);
    ok = run >= pages * 4096 && !(fTablePhysical & 4095) &&
         smmudram::buildTables(*window, static_cast<uint64_t *>(fTable->getBytesNoCopy()), fTablePhysical, pages) == pages;
    sm8750irq::dsb();   // the walks are coherent (TCR: write-back, inner shareable)
  }
  IODelete(window, smmudram::Map, 1);
  if (!ok) {
    note("no page tables for the transfer buffer");
    return false;
  }

  fIo.hc = sm8750irq::mapDevice(BALDUR_SDHC_BASE, 0x1000);
  fIo.clocks = sm8750irq::mapDevice(BALDUR_SDHC_GCC, 0x15000);
  fSmmu = sm8750irq::mapDevice(BALDUR_SDHC_SMMU, kSmmuBytes);
  fPads = sm8750irq::mapDevice(sm8750irq::tlmm::kBase + BALDUR_SDHC_PADS, 4);
  if (!fIo.hc || !fIo.clocks || !fSmmu || !fPads || !fIo.detect.open(sm8750irq::tlmm::kBase, BALDUR_SDHC_DETECT_GPIO)) {
    note("the registers do not map");
    return false;
  }
  if (!cmdDb()) {
    note("cmd-db lacks %s, %s or SN3", BALDUR_SDHC_VDD, BALDUR_SDHC_VDD_IO);
    return false;
  }
  // Card detect: an input without a pull, 2 mA (baldur-storage.dtsi).
  fIo.detect.snapshot();
  fIo.detect.write(0, (fIo.detect.ctl & ~sm8750tlmm::kCtlConfig) |
                          ((fIo.detect.ctl & sm8750tlmm::kCtlEgpioPresent) ? sm8750tlmm::kCtlEgpioEnable : 0u));

  char why[120] = {};
  if (fPin.open("Sm8750Sdhc", BALDUR_SDHC_DETECT_GPIO, uintptr_t(fIo.detect.regs), sm8750irq::tlmm::Trigger::both, why, sizeof why))
    __atomic_store_n(&fWake, &fPin.s->gen[fPin.slot], __ATOMIC_RELEASE);
  else
    note("card detect is polled: %s", why);
  return true;
}

// ---- the card, under fLock ----
Result Sm8750Sdhc::bringUp(CardInfo &card)
{
  if (!pathVote(true)) return Result::power;
  pads(true);
  Result e = fHost->start();
  // The handler reads the controller, so the line is attached only once its clocks run; it is never detached.
  if (e == Result::ok && !fIo.line.up &&
      fIo.line.attach(sm8750irq::intid(BALDUR_SDHC_SPI), false, interrupt, &fIo) != kIOReturnSuccess) {
    note("interrupt %u: %#x", sm8750irq::intid(BALDUR_SDHC_SPI), fIo.line.result);
    e = Result::unsupported;
  }
  if (e == Result::ok) e = smmuUp() ? fHost->open(card) : Result::dma;
  if (e != Result::ok) takeDown();
  return e;
}

void Sm8750Sdhc::takeDown()
{
  fHost->stop();
  pads(false);
  pathVote(false);
}

// ---- the slot's thread ----
// Tells IOBlockStorageDriver, which then publishes the card's media or takes it down.
void Sm8750Sdhc::setMedia(bool online)
{
  messageClients(kIOMessageMediaStateHasChanged, reinterpret_cast<void *>(uintptr_t(online ? kIOMediaStateOnline : kIOMediaStateOffline)));
}

void Sm8750Sdhc::follow()
{
  IOLockLock(fLock);
  if (fAsleep) {
    IOLockUnlock(fLock);
    return;
  }
  bool removed = false;
  if (fResume) {
    CardInfo again;
    const Result e = fIo.gone() ? Result::gone : bringUp(again);
    const bool same = !memcmp(again.cid, fCard.cid, sizeof again.cid);
    if (e == Result::ok && !same) {
      note("another card after the sleep");
      takeDown();
      removed = true;
    } else if (e != Result::ok) {
      note("the card did not come back after the sleep: %s", resultName(e));
      removed = true;
    }
    if (removed) fOnline = false;
    else fCard = again;   // it chose a new address
    fResume = false;
    IOLockWakeup(fLock, &fResume, false);
  } else if (fIo.gone()) {
    if (fOnline) {
      takeDown();
      fOnline = false;
      removed = true;
      note("card removed");
    }
    fRefused = false;
  }
  IOLockUnlock(fLock);
  if (removed) setMedia(false);

  if (fIo.gone()) return;
  IOLockLock(fLock);
  bool added = false;
  if (!fAsleep && !fResume && !fOnline && !fRefused) {
    IOLockUnlock(fLock);
    IOSleep(kDebounceMs);
    IOLockLock(fLock);
    if (!fAsleep && !fIo.gone()) {
      const Result e = bringUp(fCard);
      if (e == Result::ok) {
        cidName(fCard.cid, fName);
        fOnline = added = true;
        static const char *const names[] = {"SDR12", "SDR25", "SDR50", "SDR104"};
        note("%s: %llu MiB, %s at %u MHz, %u-bit", fName, fCard.csd.blocks >> 11,
             fCard.uhs ? names[unsigned(fCard.speed)] : fCard.speed == Speed::sdr25 ? "High Speed" : "Default Speed", fCard.hz / 1000000,
             fCard.wide ? 4 : 1);
      } else if (e != Result::gone) {
        fRefused = true;   // until it is pulled
        note("card not usable: %s", resultName(e));
      }
    }
  }
  IOLockUnlock(fLock);
  if (added) setMedia(true);
}

void Sm8750Sdhc::run()
{
  if (!setUp()) return;
  if (!fQueue.start(1, "Sm8750Sdhc I/O")) {
    note("no I/O thread");
    return;
  }
  markInternalStorage(this, "Secure Digital");
  registerService(kIOServiceSynchronous);   // the driver has asked for the media's state before a change is announced
  if (sm8750power::join(this) != kIOReturnSuccess) note("not in the power tree");
  for (;;) {
    const uint32_t seen = sm8750irq::generation(fWake);
    if (fPin.ok) {
      fPin.clear();
      fPin.arm();
    }
    fIo.waiter.kick();   // a transfer in flight looks at the pin again
    follow();
    sm8750irq::waitFor(fWake, seen, fPin.live() ? kIdleMs : kPollMs);
  }
}

bool Sm8750Sdhc::start(IOService *provider)
{
  uint32_t enabled = 0;
  if (!PE_parse_boot_argn("baldur-sdhc", &enabled, sizeof enabled) || !enabled) return false;
  if (!IOBlockStorageDevice::start(provider)) return false;
  fLock = IOLockAlloc();
  fHost = new Host<Io>(fIo);
  fWake = &fOwn.gen;
  thread_t thread = nullptr;
  if (!fLock || !fHost || kernel_thread_start(threadEntry, this, &thread) != KERN_SUCCESS) return false;
  thread_set_thread_name(thread, "Sm8750Sdhc");
  thread_deallocate(thread);
  return true;
}

IOReturn Sm8750Sdhc::setPowerState(unsigned long state, IOService *)
{
  IOLockLock(fLock);
  if (state == sm8750power::kOff && fPowerSeenOn && !fAsleep) {
    fAsleep = true;
    if (fOnline && !fResume) takeDown();
  } else if (state != sm8750power::kOff) {
    fPowerSeenOn = true;   // the first change is IOKit's own, to on
    if (fAsleep) {
      fAsleep = false;
      fResume = fOnline;
      sm8750irq::kick(fWake);
    }
  }
  IOLockUnlock(fLock);
  return kIOPMAckImplied;
}

// ---- IOBlockStorageDevice ----
IOReturn Sm8750Sdhc::doEjectMedia()
{
  IOLockLock(fLock);
  if (fOnline) {
    if (!fAsleep && !fResume) takeDown();
    fOnline = false;
    fRefused = true;   // powered again once it has been pulled and put back
    note("card ejected");
  }
  IOLockUnlock(fLock);
  return kIOReturnSuccess;
}

IOReturn Sm8750Sdhc::reportMediaState(bool *present, bool *changed)
{
  IOLockLock(fLock);
  *present = fOnline;
  IOLockUnlock(fLock);
  if (changed) *changed = false;
  return kIOReturnSuccess;
}

IOReturn Sm8750Sdhc::reportMaxValidBlock(UInt64 *value)
{
  IOLockLock(fLock);
  const uint64_t blocks = fOnline ? fCard.csd.blocks : 0;
  IOLockUnlock(fLock);
  if (!blocks) return kIOReturnNoMedia;
  *value = blocks - 1;
  return kIOReturnSuccess;
}

IOReturn Sm8750Sdhc::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *,
                                      IOStorageCompletion *completion)
{
  UInt64 last = 0;
  if (!buffer || !completion || !completion->action || !count) return kIOReturnBadArgument;
  if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
  if (const IOReturn r = reportMaxValidBlock(&last); r != kIOReturnSuccess) return r;
  if (block > last || count > last - block + 1 || buffer->getLength() / kBlock < count) return kIOReturnBadArgument;
  return fQueue.submit(this, buffer, block, count, *completion, 0);
}

BlockIOResult Sm8750Sdhc::transfer(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64)
{
  UInt64 done = 0;
  IOReturn result = kIOReturnSuccess;
  while (done < count && result == kIOReturnSuccess) {
    const uint16_t step = uint16_t(count - done < kMaxBytes / kBlock ? count - done : kMaxBytes / kBlock);
    IOLockLock(fLock);
    while (fAsleep || fResume) IOLockSleep(fLock, &fResume, THREAD_UNINT);
    if (!fOnline) {
      result = kIOReturnNoMedia;
    } else if (block + done + step > fCard.csd.blocks) {   // the card changed since the request was accepted
      result = kIOReturnBadArgument;
    } else {
      const Result e = fHost->read(fCard, block + done, step);
      if (e == Result::ok && buffer->writeBytes(done * kBlock, fIo.base, step * kBlock) == step * kBlock) done += step;
      else if (e == Result::gone) result = kIOReturnNoMedia;
      else {
        result = kIOReturnIOError;
        IOLog("Sm8750Sdhc: read of %u blocks at %llu: %s (SMMU fault status %#x)\n", step, block + done, resultName(e),
              sm8750irq::rd32(fSmmu + fPlan.cb() + sm8750usbhost::kCbFsr));
      }
    }
    IOLockUnlock(fLock);
  }
  return {result, done * kBlock};
}
