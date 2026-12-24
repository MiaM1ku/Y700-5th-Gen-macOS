// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (kaanapali / baldur) DisplayPort Alt Mode driver with legacy SM8750 port-state fallback.
// Gated behind boot-arg `baldur-dp=1..4` (0/absent preserves legacy behavior and exits cleanly under
// `baldur-skip-legacy=1` so default boot and USB OTG are never impacted).
//
// Bring-up ladder:
//   baldur-dp=1 : Read-only hardware survey (GCC, TCSR, DISPCC, QMP v8, MDSS/DPU13, clock-gated DP0, FSA4480)
//   baldur-dp=2 : FSA4480 SBU (USB2 retained) + QMP v8 DP AUX + DISPCC AUX + DP AUX DPCD/EDID probe
//   baldur-dp=3 : Full QMP v8 DP PLL (qmp_v6_n4_dp_serdes_tbl, PLL_IVCO=0x07) + LINK/PIXEL0 + link training
//                 + DP mainlink MSA/TU + optional DP P0 checkerboard TPG (`baldur-dp-tpg=1`)
//   baldur-dp=4 : Full Level 3 + DPU 13.0 INTF0/CTL1/LM2/DMA0 external scanout (isolated from panel CTL0/INTF1/2)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <Sm8750AdspContract.h>
#include <Sm8750BitI2c.h>
#include <stdint.h>
#include <string.h>
#include "../display/NativeGopDisplay/BeamPacer.h"   // the scan position NativeGopDisplay asks for
#include "BaldurDpEngine.h"

namespace {

using sm8750dp::PortEvent;
using sm8750dp::PortState;
using sm8750dp::baldur::BaldurDpDisplayCallback;
using sm8750dp::baldur::BaldurDpDisplayInfo;
using sm8750dp::baldur::BaldurDpEngine;
using sm8750dp::baldur::BaldurDpModeRequest;
using sm8750dp::baldur::EngineLevel;
using sm8750dp::baldur::EngineStatus;
using sm8750dp::baldur::Fsa4480Snapshot;
using sm8750dp::baldur::PhyDumpSnapshot;
using sm8750dp::baldur::ScanoutConfig;
using sm8750dp::baldur::SurveySnapshot;
using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

// Gunyah EL2 requires ISV=1 (no pre/post-index writeback) on any trapped MMIO load/store.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
  uint32_t v = 0;
  volatile uint8_t *addr = base + off;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
  return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
  volatile uint8_t *addr = base + off;
  __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

void busyDelayUs(unsigned us)
{
  if (!us) return;
  uint64_t interval = 0;
  nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
  const uint64_t start = mach_absolute_time();
  while (mach_absolute_time() - start < interval) __asm__ volatile("yield");
}

void bitI2cDelayUs(void *, unsigned us) { busyDelayUs(us); }

struct MmRegion {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t size = 0;

  bool open(uint64_t phys, uint32_t bytes)
  {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
    if (!mem) return false;
    map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return false;
    va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    size = bytes;
    return va != nullptr;
  }

  void close()
  {
    OSSafeReleaseNULL(map);
    va = nullptr;
    size = 0;
  }

  uint32_t rd(uint32_t off) const { return (va && off + 4u <= size) ? mmioRd32(va, off) : 0u; }
  void wr(uint32_t off, uint32_t v) const
  {
    if (va && off + 4u <= size) mmioWr32(va, off, v);
  }
};

// Burst-muxed TLMM GPIO pin matching BaldurBacklight's safe GENI-shared open-drain I2C discipline:
// pins are only muxed to GPIO for the duration of a single I2C transaction and restored immediately.
struct TlmmPin {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t original = 0, output = 0, released = 0;
  bool owned = false;

  bool acquire(unsigned gpio)
  {
    IODeviceMemory *mem = IODeviceMemory::withRange(sm8750dp::baldur::kTlmm + uint64_t(gpio) * sm8750dp::baldur::kTlmmStride, 4096);
    if (!mem) return false;
    map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return false;
    va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    if (!va) {
      OSSafeReleaseNULL(map);
      return false;
    }
    original = mmioRd32(va, 0);
    output = mmioRd32(va, 4) & 2u;
    // Refuse if eGPIO is owned by another subsystem without AP enable.
    if ((original & (1u << 11)) && !(original & (1u << 12))) {
      OSSafeReleaseNULL(map);
      va = nullptr;
      return false;
    }
    released = (original & ~0x23fu) | 3u; // GPIO func 0, input, internal pull-up
    owned = true;
    return true;
  }

  void mux()
  {
    if (!owned) return;
    mmioWr32(va, 4, 0u);
    mmioWr32(va, 0, released);
  }

  void restore()
  {
    if (!owned) return;
    mmioWr32(va, 0, released);
    mmioWr32(va, 4, output);
    mmioWr32(va, 0, original);
  }

  void drive(bool release) { mmioWr32(va, 0, release ? released : (released | (1u << 9))); }
  bool sample() const { return (mmioRd32(va, 4) & 1u) != 0; }

  void close()
  {
    if (owned) {
      restore();
      owned = false;
    }
    OSSafeReleaseNULL(map);
    va = nullptr;
  }
};

struct BaldurKernelHal {
  MmRegion gcc, tcsr, dispcc, qmp, dp, mdss, vbif, smmu;
  TlmmPin sda, scl;
  BitI2c i2c;
  bool i2cReady = false;
  bool smmuReady = false;

  bool init()
  {
    namespace b = sm8750dp::baldur;
    if (!gcc.open(b::kGcc, b::kGccBytes)) return false;
    if (!tcsr.open(b::kTcsr, b::kTcsrBytes)) return false;
    if (!dispcc.open(b::kDispCc, b::kDispCcBytes)) return false;
    if (!qmp.open(b::kQmp, b::kQmpBytes)) return false;
    // Contiguous 16 KiB window covering DP AHB (+0x0000), AUX (+0x0200), LINK (+0x1000), P0 (+0x2000).
    if (!dp.open(b::kDpAhb, 0x4000u)) return false;
    if (!mdss.open(b::kMdss, b::kMdssBytes)) return false;
    if (!vbif.open(b::kVbif, b::kVbifBytes)) return false;
    smmuReady = smmu.open(b::kAppsSmmu, b::kAppsSmmuBytes);

    if (sda.acquire(b::kFsa4480SdaGpio) && scl.acquire(b::kFsa4480SclGpio)) {
      i2c.configure({this,
                     [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->sda.drive(rel); },
                     [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->scl.drive(rel); },
                     [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->sda.sample(); },
                     [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->scl.sample(); },
                     bitI2cDelayUs},
                    5u, 2000u);
      i2cReady = true;
    }
    return true;
  }

  void close()
  {
    i2cReady = false;
    smmuReady = false;
    sda.close();
    scl.close();
    smmu.close();
    vbif.close();
    mdss.close();
    dp.close();
    qmp.close();
    dispcc.close();
    tcsr.close();
    gcc.close();
  }

  uint32_t rdGcc(uint32_t off) const { return gcc.rd(off); }
  void wrGcc(uint32_t off, uint32_t v) const { gcc.wr(off, v); }
  uint32_t rdTcsr(uint32_t off) const { return tcsr.rd(off); }
  void wrTcsr(uint32_t off, uint32_t v) const { tcsr.wr(off, v); }
  uint32_t rdDispCc(uint32_t off) const { return dispcc.rd(off); }
  void wrDispCc(uint32_t off, uint32_t v) const { dispcc.wr(off, v); }
  uint32_t rdQmp(uint32_t off) const { return qmp.rd(off); }
  void wrQmp(uint32_t off, uint32_t v) const { qmp.wr(off, v); }
  uint32_t rdDpAhb(uint32_t off) const { return dp.rd(off); }
  void wrDpAhb(uint32_t off, uint32_t v) const { dp.wr(off, v); }
  uint32_t rdDpAux(uint32_t off) const { return dp.rd(0x0200u + off); }
  void wrDpAux(uint32_t off, uint32_t v) const { dp.wr(0x0200u + off, v); }
  uint32_t rdDpLink(uint32_t off) const { return dp.rd(0x1000u + off); }
  void wrDpLink(uint32_t off, uint32_t v) const { dp.wr(0x1000u + off, v); }
  uint32_t rdDpP0(uint32_t off) const { return dp.rd(0x2000u + off); }
  void wrDpP0(uint32_t off, uint32_t v) const { dp.wr(0x2000u + off, v); }
  uint32_t rdMdss(uint32_t off) const { return mdss.rd(off); }
  void wrMdss(uint32_t off, uint32_t v) const { mdss.wr(off, v); }
  uint32_t rdVbif(uint32_t off) const { return vbif.rd(off); }
  void wrVbif(uint32_t off, uint32_t v) const { vbif.wr(off, v); }
  bool hasSmmu() const { return smmuReady; }
  uint32_t rdSmmu(uint32_t off) const { return smmuReady ? smmu.rd(off) : 0u; }
  void wrSmmu(uint32_t off, uint32_t v) const
  {
    if (smmuReady) smmu.wr(off, v);
  }

  bool i2cReadReg(uint8_t addr, uint8_t reg, uint8_t &val)
  {
    if (!i2cReady) return false;
    sda.mux();
    scl.mux();
    busyDelayUs(12);
    const I2c rc = i2c.writeRead(addr, &reg, 1u, &val, 1u);
    sda.restore();
    scl.restore();
    return rc == I2c::ok;
  }

  bool i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val)
  {
    if (!i2cReady) return false;
    const uint8_t buf[2] = {reg, val};
    sda.mux();
    scl.mux();
    busyDelayUs(12);
    const I2c rc = i2c.write(addr, buf, 2u);
    sda.restore();
    scl.restore();
    return rc == I2c::ok;
  }

  void delayUs(unsigned us) { busyDelayUs(us); }
};

struct RawEventSlot {
  uint32_t length = 0;
  uint8_t data[sm8750dp::kNotifyBytes] = {};
};

constexpr unsigned kEventQueueSlots = 8;

}  // namespace

// Lightweight POD exported through callPlatformFunction("BaldurDpGetState") for display consumers.
struct BaldurDpPublicState {
  uint32_t level;
  uint32_t status;
  uint32_t hpd;
  uint32_t altMode;
  uint32_t lanes;
  uint32_t rateKhz;
  uint32_t modeWidth;
  uint32_t modeHeight;
  uint32_t modePixelHz;
  uint32_t modeCount;
  uint32_t edidBytes;
};

class Sm8750Dp : public IOService {
  OSDeclareDefaultStructors(Sm8750Dp)

  PortState ports[sm8750dp::kPorts]{};
  bool baldurMode = false;
  uint32_t baldurLevel = 0;
  bool baldurTpg = false;

  BaldurKernelHal hal{};
  BaldurDpEngine<BaldurKernelHal> engine{};
  bool engineAttached = false;

  IOLock *queueLock = nullptr;
  IOLock *workLock = nullptr;
  thread_call_t workCall = nullptr;
  RawEventSlot queue[kEventQueueSlots]{};
  unsigned qHead = 0, qCount = 0;
  uint32_t totalEvents = 0, droppedEvents = 0;
  bool initialSurveyPending = false;

  // External display consumer callback (protected by queueLock, ALWAYS invoked outside workLock & queueLock).
  BaldurDpDisplayCallback displayCb = nullptr;
  void *displayCtx = nullptr;
  bool displayCatchupPending = false;
  uint32_t lastNotifiedGen = 0;
  bool lastNotifiedConnected = false;

  // Non-blocking callback invoked by BaldurPower (Sm8750AdspContract.h rule 2: never sleep/MMIO here).
  static void event(void *ctx, const Sm8750PortEvent *raw)
  {
    auto *self = static_cast<Sm8750Dp *>(ctx);
    if (!self || !raw) return;

    if (!self->baldurMode) {
      const PortEvent e = sm8750dp::decodePortEvent(raw->data, raw->length);
      if (!e.valid) return;
      auto &state = self->ports[e.port];
      sm8750dp::portStep(state, e);
      const auto plan = sm8750dp::plugPlan(state);
      self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
      self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
      self->setProperty("LaneCount", plan.lanes, 32);
      self->setProperty("Orientation", state.orientation, 32);
      const auto mux = sm8750dp::wcdPlan(state.dp, plan.usb3, state.orientation);
      self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
      return;
    }

    if (raw->length > sm8750dp::kNotifyBytes) return;
    IOLockLock(self->queueLock);
    ++self->totalEvents;
    if (self->qCount == kEventQueueSlots) {
      self->qHead = (self->qHead + 1u) % kEventQueueSlots;
      --self->qCount;
      ++self->droppedEvents;
    }
    const unsigned tail = (self->qHead + self->qCount) % kEventQueueSlots;
    self->queue[tail].length = raw->length;
    if (raw->length) memcpy(self->queue[tail].data, raw->data, raw->length);
    ++self->qCount;
    IOLockUnlock(self->queueLock);

    if (self->workCall) thread_call_enter(self->workCall);
  }

  static void workerEntry(thread_call_param_t p0, thread_call_param_t)
  {
    auto *self = static_cast<Sm8750Dp *>(p0);
    if (self) self->processPendingWork();
  }

  void notifyDisplayIfChanged(bool forceCatchup)
  {
    BaldurDpDisplayCallback cb = nullptr;
    void *ctx = nullptr;
    uint32_t gen = 0;
    bool conn = false;
    bool shouldFire = false;

    IOLockLock(workLock);
    gen = engine.generation();
    conn = engine.isStreaming();
    IOLockLock(queueLock);
    cb = displayCb;
    ctx = displayCtx;
    if (cb) {
      if (forceCatchup) {
        lastNotifiedGen = gen;
        lastNotifiedConnected = conn;
        shouldFire = conn; // consumers start unplugged; push immediate connect if already streaming
      } else if (gen != lastNotifiedGen || conn != lastNotifiedConnected) {
        lastNotifiedGen = gen;
        lastNotifiedConnected = conn;
        shouldFire = true;
      }
    }
    IOLockUnlock(queueLock);
    IOLockUnlock(workLock);

    if (shouldFire && cb) {
      cb(ctx, gen, conn ? 1u : 0u);
    }
  }

  void processPendingWork()
  {
    if (!engineAttached || !workLock || !queueLock) return;

    for (;;) {
      bool doSurvey = false;
      bool doCatchup = false;
      RawEventSlot slot{};
      bool hasItem = false;

      IOLockLock(queueLock);
      if (initialSurveyPending) {
        doSurvey = true;
        initialSurveyPending = false;
      } else if (qCount > 0) {
        slot = queue[qHead];
        qHead = (qHead + 1u) % kEventQueueSlots;
        --qCount;
        hasItem = true;
      } else if (displayCatchupPending) {
        doCatchup = true;
        displayCatchupPending = false;
      }
      IOLockUnlock(queueLock);

      if (!doSurvey && !hasItem && !doCatchup) break;

      if (doSurvey) {
        IOLockLock(workLock);
        const SurveySnapshot s = engine.survey();
        IOLog("Sm8750Dp(baldur): L%u survey mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x pll0=L:0x%x/u:0x%x/%ukHz) "
              "aux=%u link=%u pxl0=%u qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x ctl0_intf=0x%x pp0=0x%x i1=cfg2:0x%x/mux:0x%x "
              "dp_ver=0x%x vig0_op=0x%x vig1_xy=0x%x lm1_op=0x%x vbif=0x%x/0x%x/m:0x%x/q:0x%x "
              "smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/fsr:0x%x/far:0x%llx) fsa=%u(id=0x%02x en=0x%02x sel=0x%02x)\n",
              baldurLevel,
              s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
              s.mdpRcgCfg, s.pll0LVal, s.pll0UserCtl, s.mdpClkKhz,
              s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
              s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
              s.mdssHwRev, s.ctl0IntfActive, s.pp0PpbFifo, s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
              s.vig0OpMode, s.vig1OutXy, s.lm1OpMode,
              s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
              s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
              s.smmu.cbar, s.smmu.sctlr, s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far),
              s.fsa.ok, s.fsa.deviceId, s.fsa.enable, s.fsa.select);
        publishState();
        IOLockUnlock(workLock);
        continue;
      }

      if (hasItem) {
        const PortEvent ev = sm8750dp::decodePortEvent(slot.data, slot.length);
        if (!ev.valid) continue;
        IOLockLock(workLock);
        const EngineStatus st = engine.handlePortEvent(ev);
        const auto &caps = engine.receiverCaps();
        const auto &la = engine.lastActiveStream();
        const auto &td = engine.trainDiag();
        IOLog("Sm8750Dp(baldur): port=%u svid=0x%04x mux=%u orient=%u pin=%u hpd=%u irq=%u -> %s "
              "(gen=%u link=%ukHz x%u modes=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u dual_lm=%u wide=%u)\n",
              ev.port, ev.svid, ev.mux, ev.orientation, ev.pin, ev.hpd, ev.irq,
              sm8750dp::baldur::engineStatusName(st),
              engine.generation(), engine.activeLink().rateKhz, engine.activeLink().lanes,
              unsigned(engine.modes().count),
              unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
              unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
              caps.revision, caps.maxRateKhz, caps.maxLanes,
              engine.dualLmActive(), engine.wideBusActive());
        if (st == EngineStatus::TrainFailed || (td.retries > 0 && (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg))) {
          IOLog("Sm8750Dp(baldur): train d0=%u/%u(0x%02x->0x%02x) att=%u ret=%u fb=%u pat=%u tps1=%u cr=%u eq=%u "
                "sw=%u pe=%u r=%u->%ukHz/x%u aux_err=%u(%u) f=%02x%02x%02x%02x%02x%02x l=%02x%02x%02x%02x%02x%02x\n",
                td.d0Attempted, td.d0Ok, td.d0Before, td.d0After,
                td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
                td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
                td.firstRateKhz, td.lastRateKhz, td.lastLanes,
                td.auxErrors, td.lastAuxStatus,
                td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
                td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
                td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
                td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
        }
        const auto &pd = engine.phyDump();
        if (pd.valid && (st == EngineStatus::TrainFailed || st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg)) {
          char phyBuf[768];
          formatPhyDump(pd, phyBuf, sizeof(phyBuf));
          IOLog("Sm8750Dp(baldur): phy %s\n", phyBuf);
        }
        if (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg) {
          IOLog("Sm8750Dp(baldur): stream %ux%u@%uHz fb=0x%x(%ux%u/%u) link=%ukHz/x%u dual_lm=%u wide=%u tpg=%u ml_rdy=%u "
                "ml=0x%x p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x pxl0=0x%x/%x/%x ldiv=0x%x dp_sel=0x%x "
                "pp=0x%x/0x%x i0=0x%x/mux:0x%x/st:0x%x/fc:%u(+%u/50ms)/lc:%u ur=%u(y=%u) vs=%u "
                "ctl1=fl:0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
                la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
                la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady,
                la.dpMainlinkCtrl, la.dpP0TimingEn, la.tuReg, la.vbReg, la.vb2Reg,
                la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
                la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
                la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
                la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
                la.dma0CurAddr, la.dma1CurAddr,
                la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
                la.smmuRecovered);
        }
        publishState();
        IOLockUnlock(workLock);
        notifyDisplayIfChanged(false);
        continue;
      }

      if (doCatchup) {
        notifyDisplayIfChanged(true);
      }
    }
  }

  static void formatPhyDump(const PhyDumpSnapshot &pd, char *buf, size_t cap)
  {
    if (!pd.valid) {
      snprintf(buf, cap,
               "boot=%u(m:%x/r:%x/pd:%x/tc:%x/ov:%x|c:%x/pd:%x/m:%x/st:%x|cmn:%x/cr:%x)",
               pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
               pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady);
      return;
    }
    snprintf(buf, cap,
             "boot=%u(%x/%x/%x/%x/%x|%x/%x/%x/%x|%x/%x) pre=%u(%x/%x/%x/%x/%x/%x) "
             "p#%u o=%u pin=%u %u/x%u tps1=%u pk=%u/%u "
             "com=%x/%x/%x/%x/%x/%x phy=%x/%x/%x/%x/%x/%x/%x sd=%x/%x/%x/%x "
             "txA=%x/%x/%x/%x/%x txB=%x/%x/%x/%x/%x "
             "cc=lr:%x/%x ld:%x lc:%x/%x pr:%x/%x ref:%x "
             "dp=ml:%x st:%x cfg:%x lm:%x rdy:%x phy:%x clk:%x/%x",
             pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
             pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady,
             pd.preValid, pd.preComMode, pd.preComPd, pd.preComOvrd, pd.prePhyPd, pd.preTxABias, pd.preTxBBias,
             pd.plugCount, pd.orientation, pd.pin, pd.rateKhz, pd.lanes, pd.tps1Ready,
             pd.linkRcgParkOk, pd.pixel0RcgParkOk,
             pd.comMode, pd.comSwReset, pd.comPd, pd.comSwi, pd.comTypec, pd.comOvrd,
             pd.phyCfg, pd.phyCfg1, pd.phyPd, pd.phyMode, pd.phyVcoDiv, pd.phySt, pd.phySpare0,
             pd.sdCmn, pd.sdCReady, pd.sdResetSm, pd.sdBiasEn,
             pd.txADrv, pd.txAEmp, pd.txABias, pd.txAHz, pd.txAPol,
             pd.txBDrv, pd.txBEmp, pd.txBBias, pd.txBHz, pd.txBPol,
             pd.ccLinkRcgCmd, pd.ccLinkRcgCfg, pd.ccLinkDiv, pd.ccLinkCbcr, pd.ccLinkIntfCbcr,
             pd.ccPxlRcgCmd, pd.ccPxlRcgCfg, pd.tcsrUsb3Ref,
             pd.dpMlCtrl, pd.dpStateCtrl, pd.dpCfgCtrl, pd.dpLaneMap, pd.dpMlReady,
             pd.dpAhbPhyCtrl, pd.dpAhbClkCtrl, pd.dpAhbClkActive);
  }

  void setStrProperty(const char *key, const char *val)
  {
    OSString *s = OSString::withCString(val);
    if (s) {
      setProperty(key, s);
      s->release();
    }
  }

  void publishState()
  {
    if (!engineAttached) return;
    const auto &st = engine.portState();
    const auto &s = engine.lastSurvey();
    const auto &f = engine.lastFsa();
    const auto link = engine.activeLink();
    const auto &mode = engine.activeMode();
    const auto plan = sm8750dp::baldur::fsa4480Plan(st.dp, st.pin, st.orientation);
    const auto pin = sm8750dp::pinInfo(st.pin);

    setProperty("BaldurDpLevel", baldurLevel, 32);
    setProperty("BaldurDpTpg", baldurTpg ? kOSBooleanTrue : kOSBooleanFalse);
    setStrProperty("BaldurDpState", sm8750dp::baldur::engineStatusName(engine.status()));
    setProperty("HPD", st.hpd ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("AltMode", st.dp ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("LaneCount", st.dp && pin.supported ? pin.lanes : 0u, 32);
    setProperty("Orientation", st.orientation, 32);
    setProperty("PinAssignment", st.pin, 32);
    setProperty("PortEvents", totalEvents, 32);
    setProperty("PortEventsDropped", droppedEvents, 32);
    setProperty("SBUPlanValid", plan.valid ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpModeCount", uint32_t(engine.modes().count), 32);
    setProperty("BaldurDpEdidBytes", engine.edidLength(), 32);
    setProperty("BaldurDpHwVersion", engine.dpHwVersion(), 32);
    setProperty("BaldurDpDpuActive", engine.dpuActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpDualLm", engine.dualLmActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpWideBus", engine.wideBusActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpTpgActive", engine.tpgActive() ? kOSBooleanTrue : kOSBooleanFalse);

    char buf[768];
    const auto &caps = engine.receiverCaps();
    const auto &td = engine.trainDiag();
    if (td.valid || td.d0Attempted || td.auxErrors) {
      snprintf(buf, sizeof(buf),
               "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u "
               "d0=%u(0x%02x->0x%02x) tr=att:%u/ret:%u/fb:%u/pat:%u/tps1:%u/cr:%u/eq:%u/sw:%u/pe:%u/r:%u->%u/x%u/aux:%u(%u) "
               "f:%02x%02x%02x%02x%02x%02x l:%02x%02x%02x%02x%02x%02x",
               engine.generation(), engine.activeModeIndex(),
               unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
               unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
               caps.revision, caps.maxRateKhz, caps.maxLanes,
               caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
               engine.dualLmActive(), engine.wideBusActive(),
               td.d0Ok, td.d0Before, td.d0After,
               td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
               td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
               td.firstRateKhz, td.lastRateKhz, td.lastLanes,
               td.auxErrors, td.lastAuxStatus,
               td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
               td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
               td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
               td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
    } else {
      snprintf(buf, sizeof(buf),
               "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u",
               engine.generation(), engine.activeModeIndex(),
               unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
               unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
               caps.revision, caps.maxRateKhz, caps.maxLanes,
               caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
               engine.dualLmActive(), engine.wideBusActive());
    }
    setStrProperty("BaldurDpDetail", buf);

    const auto &pd = engine.phyDump();
    if (pd.bootValid || pd.valid) {
      formatPhyDump(pd, buf, sizeof(buf));
      setStrProperty("BaldurDpPhyDump", buf);
    }

    snprintf(buf, sizeof(buf),
             "mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x/L:0x%x/a:0x%x/u:0x%x/%ukHz) aux=%u link=%u pxl0=%u "
             "qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x dp_sel=0x%x ctl0_intf=0x%x ctl1_intf=0x%x pp0=0x%x "
             "i1=0x%x/mux:0x%x dp_ver=0x%x vig0=0x%x/%u/0x%x/0x%x/op:0x%x vig1_xy=0x%x lm1_op=0x%x "
             "vbif=0x%x/0x%x/0x%x/0x%x smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/tcr:0x%x/tt:0x%llx/fsr:0x%x/far:0x%llx)",
             s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
             s.mdpRcgCfg, s.pll0LVal, s.pll0AlphaVal, s.pll0UserCtl, s.mdpClkKhz,
             s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
             s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
             s.mdssHwRev, s.mdpDpPhyIntfSel, s.ctl0IntfActive, s.ctl1IntfActive, s.pp0PpbFifo,
             s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
             s.vig0Addr, s.vig0Stride, s.vig0Format, s.vig0Unpack, s.vig0OpMode,
             s.vig1OutXy, s.lm1OpMode, s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
             s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
             s.smmu.cbar, s.smmu.sctlr, s.smmu.tcr, static_cast<unsigned long long>(s.smmu.ttbr0),
             s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far));
    setStrProperty("BaldurDpSurvey", buf);

    const auto &la = engine.lastActiveStream();
    if (la.valid) {
      snprintf(buf, sizeof(buf),
               "%ux%u@%uHz fb=0x%x(%ux%u/%u) %ukHz/x%u dual=%u wide=%u tpg=%u ml=%u(0x%x) p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x "
               "pxl0=0x%x/%x/%x ldiv=0x%x sel=0x%x pp=0x%x/0x%x i0=0x%x/mux:0x%x/0x%x/%u(+%u)/%u ur=%u(y=%u) vs=%u "
               "ctl1=0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u",
               la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
               la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady, la.dpMainlinkCtrl, la.dpP0TimingEn,
               la.tuReg, la.vbReg, la.vb2Reg, la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
               la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
               la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
               la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
               la.dma0CurAddr, la.dma1CurAddr,
               la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
               la.smmuRecovered);
      setStrProperty("BaldurDpLastActive", buf);
    }

    snprintf(buf, sizeof(buf), "ok=%u id=0x%02x en=0x%02x sel=0x%02x st=0x%02x",
             f.ok, f.deviceId, f.enable, f.select, f.status1);
    setStrProperty("BaldurDpFsa4480", buf);

    if (link.lanes) {
      snprintf(buf, sizeof(buf), "%ukHz x%u", link.rateKhz, link.lanes);
    } else {
      snprintf(buf, sizeof(buf), "none");
    }
    setStrProperty("BaldurDpLink", buf);

    if (mode.pixelHz) {
      snprintf(buf, sizeof(buf), "%ux%u@%u.%02uHz (%uHz)",
               mode.horizontal.active, mode.vertical.active,
               mode.refresh16_16 >> 16, ((mode.refresh16_16 & 0xffffu) * 100u) >> 16,
               mode.pixelHz);
    } else {
      snprintf(buf, sizeof(buf), "none");
    }
    setStrProperty("BaldurDpMode", buf);

    if (engine.edidLength() > 0) {
      OSData *edidData = OSData::withBytes(engine.edidRaw(), engine.edidLength());
      if (edidData) {
        setProperty("BaldurDpEdid", edidData);
        edidData->release();
      }
    } else {
      removeProperty("BaldurDpEdid");
    }
  }

 public:
  bool start(IOService *provider) override
  {
    uint32_t dpArg = 0;
    PE_parse_boot_argn("baldur-dp", &dpArg, sizeof(dpArg));
    if (dpArg == 0) {
      uint32_t baldurSkip = 0;
      if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) return false;
      if (!IOService::start(provider)) return false;
      static const Sm8750PortClient legacyClient = {event};
      if (sm8750_port_events(&legacyClient, this) < 0) return false;
      retain(); // PortEvents has no unregister API; callback owner is resident.
      registerService();
      return true;
    }

    if (!IOService::start(provider)) return false;

    baldurMode = true;
    baldurLevel = dpArg > 4u ? 4u : dpArg;
    uint32_t tpgArg = 0, maxWArg = 0;
    PE_parse_boot_argn("baldur-dp-tpg", &tpgArg, sizeof(tpgArg));
    PE_parse_boot_argn("baldur-dp-max-w", &maxWArg, sizeof(maxWArg));
    baldurTpg = (tpgArg != 0);

    ScanoutConfig scanCfg{};
    uint32_t fbIova = 0, fbW = 0, fbH = 0, fbStride = 0;
    if (PE_parse_boot_argn("baldur-dp-fb", &fbIova, sizeof(fbIova)) && fbIova) scanCfg.fbIova = fbIova;
    if (PE_parse_boot_argn("baldur-dp-fb-w", &fbW, sizeof(fbW))) scanCfg.fbWidth = fbW;
    if (PE_parse_boot_argn("baldur-dp-fb-h", &fbH, sizeof(fbH))) scanCfg.fbHeight = fbH;
    if (PE_parse_boot_argn("baldur-dp-fb-stride", &fbStride, sizeof(fbStride))) scanCfg.fbStride = fbStride;

    if (!hal.init()) {
      IOLog("Sm8750Dp(baldur): failed to map SM8850 MMIO windows\n");
      hal.close();
      return false;
    }

    queueLock = IOLockAlloc();
    workLock = IOLockAlloc();
    workCall = thread_call_allocate(workerEntry, this);
    if (!queueLock || !workLock || !workCall) {
      IOLog("Sm8750Dp(baldur): failed to allocate worker resources\n");
      cleanupResources();
      return false;
    }

    engine.attach(hal);
    engineAttached = true;
    engine.setLevel(static_cast<EngineLevel>(baldurLevel));
    engine.setTpg(baldurTpg);
    engine.setMaxWidth(maxWArg);
    engine.setScanoutConfig(scanCfg);
    initialSurveyPending = true;

    static const Sm8750PortClient baldurClient = {event};
    const int regRc = sm8750_port_events(&baldurClient, this);
    if (regRc < 0) {
      IOLog("Sm8750Dp(baldur): sm8750_port_events registration returned %d (continuing with survey only)\n", regRc);
    } else {
      retain(); // PortEvents has no unregister API; callback owner is resident.
    }

    publishState();
    registerService();
    thread_call_enter(workCall);
    return true;
  }

  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                void *param1, void *param2, void *param3, void *param4) override
  {
    // The beam's position on INTF param2, for NativeGopDisplay's copies: once per frame, so no workLock (a link training holds it
    // for long). MDSS is only read while its GDSC and AHB clock are up; the one write turns INTF_FRAME_COUNT / INTF_LINE_COUNT on.
    if (baldurMode && functionName && engineAttached && param1 && functionName->isEqualTo(gopbeam::kFnScanLine)) {
      using namespace sm8750dp::baldur;
      auto *out = static_cast<gopbeam::ScanLine *>(param1);
      *out = {};
      const uintptr_t which = reinterpret_cast<uintptr_t>(param2);
      if (which != gopbeam::kIntfDp && which != gopbeam::kIntfPanel) return kIOReturnBadArgument;
      ClockGates g{};
      g.dispMdssGdsc = hal.rdDispCc(kCcMdssGdsc);
      g.dispAhb = hal.rdDispCc(kCcAhb);
      if (!g.canAccessMdss()) return kIOReturnNotReady;
      const uint32_t intf = which == gopbeam::kIntfPanel ? kIntf1 : kIntf0;
      if (!(hal.rdMdss(intf + kIntfTimingEn) & 1u)) return kIOReturnNotReady;
      if (which == gopbeam::kIntfPanel && (hal.rdMdss(intf + kIntfCountEn) & 3u) != 3u) hal.wrMdss(intf + kIntfCountEn, 0x3u);
      const uint32_t hTotal = hal.rdMdss(intf + kIntfHsyncCtl) >> 16;
      if (!hTotal) return kIOReturnNotReady;
      const uint32_t end = hal.rdMdss(intf + kIntfDispVEndF0) + 1u;
      out->vTotal = hal.rdMdss(intf + kIntfVsyncPeriodF0) / hTotal;
      out->vStart = hal.rdMdss(intf + kIntfDispVStartF0) / hTotal;
      out->vActive = end / hTotal > out->vStart ? end / hTotal - out->vStart : 0u;
      for (unsigned i = 0; i < 4; ++i) {   // the pair from one frame
        out->frame = hal.rdMdss(intf + kIntfFrameCount);
        out->line = hal.rdMdss(intf + kIntfLineCount) & 0xffffu;
        if (hal.rdMdss(intf + kIntfFrameCount) == out->frame) {
          out->valid = 1;
          break;
        }
      }
      return out->valid ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (baldurMode && functionName && engineAttached && workLock) {
      if (functionName->isEqualTo("BaldurDpGetState") && param1) {
        IOLockLock(workLock);
        auto *out = static_cast<BaldurDpPublicState *>(param1);
        out->level = baldurLevel;
        out->status = static_cast<uint32_t>(engine.status());
        out->hpd = engine.portState().hpd ? 1u : 0u;
        out->altMode = engine.portState().dp ? 1u : 0u;
        out->lanes = engine.activeLink().lanes;
        out->rateKhz = engine.activeLink().rateKhz;
        out->modeWidth = engine.activeMode().horizontal.active;
        out->modeHeight = engine.activeMode().vertical.active;
        out->modePixelHz = engine.activeMode().pixelHz;
        out->modeCount = uint32_t(engine.modes().count);
        out->edidBytes = engine.edidLength();
        IOLockUnlock(workLock);
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo(sm8750dp::baldur::kBaldurDpFnRegisterDisplay)) {
        auto cb = reinterpret_cast<BaldurDpDisplayCallback>(param1);
        IOLockLock(queueLock);
        displayCb = cb;
        displayCtx = param2;
        displayCatchupPending = (cb != nullptr);
        IOLockUnlock(queueLock);
        if (cb && workCall) thread_call_enter(workCall);
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo(sm8750dp::baldur::kBaldurDpFnGetDisplayInfo) && param1) {
        IOLockLock(workLock);
        const bool ok = engine.populateDisplayInfo(*static_cast<BaldurDpDisplayInfo *>(param1));
        IOLockUnlock(workLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
      }
      if (functionName->isEqualTo(sm8750dp::baldur::kBaldurDpFnSetMode) && param1) {
        const auto *req = static_cast<const BaldurDpModeRequest *>(param1);
        IOLockLock(workLock);
        bool notReady = false;
        const bool ok = engine.applyModeRequest(*req, notReady);
        if (ok) {
          const auto &la = engine.lastActiveStream();
          IOLog("Sm8750Dp(baldur): setMode idx=%u->%u fb=0x%x(%ux%u/%u) active=%ux%u@%uHz dual=%u wide=%u "
                "fc+%u ur=%u(y=%u) mux=0x%x pp=0x%x/0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
                req->modeIndex, engine.activeModeIndex(),
                engine.scanoutConfig().fbIova, engine.scanoutConfig().fbWidth,
                engine.scanoutConfig().fbHeight, engine.scanoutConfig().fbStride,
                engine.activeMode().horizontal.active, engine.activeMode().vertical.active,
                engine.activeMode().pixelHz, engine.dualLmActive(), engine.wideBusActive(),
                la.intf0FrameDelta, la.intf0Underrun, la.intf0UrLine, la.intf0Mux,
                la.pp2PpbFifo, la.pp3PpbFifo, la.dma0CurAddr, la.dma1CurAddr,
                la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
                la.smmuRecovered);
          publishState();
        }
        IOLockUnlock(workLock);
        if (ok) return kIOReturnSuccess;
        return notReady ? kIOReturnNotReady : kIOReturnBadArgument;
      }
      if (functionName->isEqualTo("BaldurDpSetScanout") && param1) {
        IOLockLock(workLock);
        const bool ok = engine.applyScanoutConfig(*static_cast<const ScanoutConfig *>(param1));
        if (ok) publishState();
        IOLockUnlock(workLock);
        return ok ? kIOReturnSuccess : kIOReturnError;
      }
      if (functionName->isEqualTo("BaldurDpResurvey")) {
        IOLockLock(queueLock);
        initialSurveyPending = true;
        IOLockUnlock(queueLock);
        if (workCall) thread_call_enter(workCall);
        return kIOReturnSuccess;
      }
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
  }

  void stop(IOService *provider) override
  {
    if (baldurMode && engineAttached && workLock) {
      IOLockLock(workLock);
      engine.teardownHardware(true);
      IOLockUnlock(workLock);
    }
    IOService::stop(provider);
  }

 private:
  void cleanupResources()
  {
    if (workCall) {
      thread_call_cancel(workCall);
      thread_call_free(workCall);
      workCall = nullptr;
    }
    engineAttached = false;
    if (workLock) {
      IOLockFree(workLock);
      workLock = nullptr;
    }
    if (queueLock) {
      IOLockFree(queueLock);
      queueLock = nullptr;
    }
    hal.close();
  }
};

OSDefineMetaClassAndStructors(Sm8750Dp, IOService)
