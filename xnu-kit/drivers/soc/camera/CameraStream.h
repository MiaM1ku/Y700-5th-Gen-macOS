// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// The live stream on SM8850: CSIPHY -> CSID-lite 0 RDI0 (RAW10, payload only) -> TFE-lite 0 write master 0 -> two frame buffers
// behind a bounded SMMU window. Polled; one address is queued at a time, re-armed at its BUF_DONE with the other buffer, so the
// hardware never writes the buffer the CPU reads.
#pragma once
#include <stdint.h>
#include <string.h>
#include "CameraPower.h"
#include "CameraSmmu.h"
#include "CameraTables.h"

namespace sm8750camera {

constexpr unsigned kFirstFrameMs = 1000, kFrameMs = 200;
constexpr unsigned kPollUs = 100;          // near a frame's end: the next address must be armed within its vertical blanking (1.2 ms)
constexpr unsigned kAeTarget = 160;        // the wanted mean above black
constexpr unsigned kAeEvery = 6;           // frames between samples: a new exposure takes a frame or two to show

struct AeStep {
  uint32_t above = 0;             // the mean of all four Bayer positions less the black level (0 at or below it)
  uint32_t satPermille = 0;       // samples at or above kRawSaturated, per mille
};
enum class AeVerdict : uint8_t { none, converged, dark, dim, bright, noResponse, steps, failed };
// The loop's rule, after a sample at exposure x gain `ev` (the sample before at `prevEv`, when there was one): a verdict that ends
// the loop, or none and the next exposure x gain in `next`. Converged within a quarter of the target with under 5 % saturated; more
// than a quarter saturated: a quarter of it; no signal (under 4 above black): 8 times it; else scaled to the target, by 8 at most
// either way; within the sensor's range. A change of 1.4 times or more that moved a mean of 8 or more by under 10 % is no response.
inline AeVerdict aeRule(const AeStep &s, const AeStep *prev, uint64_t ev, uint64_t prevEv, uint64_t evMin, uint64_t evMax,
                        unsigned target, uint64_t &next)
{
  const uint32_t m = s.above, sat = s.satPermille;
  next = ev;
  if (m >= target - target / 4 && m <= uint64_t(target) + target / 4 && sat < 50) return AeVerdict::converged;
  if (prev && prev->above >= 8 && m >= 8 && sat < 900 && prev->satPermille < 900) {
    const uint64_t low = ev < prevEv ? ev : prevEv, high = ev < prevEv ? prevEv : ev;
    const bool moved = high > low && (unsigned __int128)high * 5 >= (unsigned __int128)low * 7;
    const bool still = uint64_t(m) * 10 < uint64_t(prev->above) * 11 && uint64_t(prev->above) * 10 < uint64_t(m) * 11;
    if (moved && still) return AeVerdict::noResponse;
  }
  const uint64_t up = ev > UINT64_MAX / 8 ? UINT64_MAX : ev * 8;
  uint64_t n;
  if (sat > 250) {
    n = ev / 4;
  } else if (m < 4) {
    n = up;
  } else {
    // Split the quotient so only 64-bit division is needed in the kext.
    const uint64_t whole = ev / m, tail = ev % m * target / m;
    n = target && whole > (UINT64_MAX - tail) / target ? UINT64_MAX : whole * target + tail;
    if (n > up) n = up;
    if (n < ev / 8) n = ev / 8;
  }
  if (n < evMin) n = evMin;
  if (n > evMax) n = evMax;
  if (n == ev) {
    if (ev >= evMax) return m < 4 ? AeVerdict::dark : AeVerdict::dim;
    if (ev <= evMin) return AeVerdict::bright;
    return AeVerdict::steps;
  }
  next = n;
  return AeVerdict::none;
}
// Exposure lines per AC-mains flicker half-period (100 Hz for 50 Hz mains, 120 Hz for 60 Hz mains)
// given sensor VTS and measured frame period `frameUs` in microseconds.
inline uint32_t aeBandLines(uint32_t vts, uint32_t frameUs, unsigned mainsHz)
{
  if (!vts || !frameUs || (mainsHz != 50 && mainsHz != 60)) return 0;
  const uint64_t den = uint64_t(frameUs) * mainsHz;
  return uint32_t((uint64_t(vts) * 500000ull + den / 2) / den);
}
// Exposure x gain as the two controls: the exposure first (as long as the frame allows, at the lowest gain), then the gain.
// When `bandLines` is non-zero and exposure is near or above one flicker period, exposure snaps to an integer multiple of
// `bandLines` and analogue gain absorbs the remainder so rolling-shutter scanlines integrate equal mains cycles.
inline bool aeSplit(const SensorFacts &f, uint32_t eMax, uint64_t ev, uint32_t &e, uint32_t &g,
                    uint32_t bandLines = 0)
{
  if (!f.gMin || f.gMax < f.gMin || !f.eMin || eMax < f.eMin) return false;
  uint64_t x = ev / f.gMin;
  if (x > eMax) x = eMax;
  if (x < f.eMin) x = f.eMin;
  if (bandLines && bandLines <= eMax) {
    if (x >= bandLines) {
      const uint64_t q = (x / bandLines) * bandLines;
      if (q >= f.eMin) x = q;
    } else if (x * 6 >= uint64_t(bandLines) * 5) {
      x = bandLines;
    }
  }
  uint64_t y = ev / x + (ev % x >= (x + 1) / 2);
  if (y < f.gMin) y = f.gMin;
  if (y > f.gMax) y = f.gMax;
  e = uint32_t(x);
  g = uint32_t(y);
  return true;
}

struct Dma {
  uint64_t pa = 0, bytes = 0;
  uint8_t *cpu = nullptr;
  uint64_t tablePa = 0;
  uint64_t *tables = nullptr;     // the window's level-1 and level-2 pages
  void *cookie = nullptr;
};
// Non-owning lease of an early allocation. Only the sequence's safe dmaFree()
// point may return it: a failed stop/window release must keep it pinned/busy.
// A smaller sensor maps only its requested extent, never the spare capacity.
class DmaReserve {
 public:
  void install(const Dma &d) { backing_ = d; }
  bool ready() const { return backing_.cookie != nullptr; }
  bool busy() const { return busy_; }
  bool take(uint64_t bytes, bool tables, Dma &d)
  {
    if (!ready() || busy_ || !bytes || bytes > backing_.bytes || (tables && !backing_.tables)) return false;
    d = backing_;
    d.bytes = bytes;
    busy_ = true;
    return true;
  }
  bool giveBack(Dma &d)
  {
    if (!busy_ || d.cookie != backing_.cookie || d.cpu != backing_.cpu || d.pa != backing_.pa) return false;
    busy_ = false;
    d = Dma();
    return true;
  }

 private:
  Dma backing_;
  bool busy_ = false;
};


// Two frames, each followed by a guard, in one 2 MiB aligned arena: A at 0, B at `second`.
struct PairLayout {
  uint32_t stride = 0, payload = 0, second = 0, arena = 0;
};
constexpr uint32_t kLiveArenaCap = 32u << 20, kGuardBytes = 256u << 10;
inline bool pairLayout(uint32_t width, uint32_t height, PairLayout &p)
{
  p = {};
  if (!width || (width & 7u) || !height || (height & 3u)) return false;
  const uint32_t stride = raw10Stride(width);
  if (stride > kLiveArenaCap / height) return false;
  const uint32_t payload = stride * height, second = (payload + kGuardBytes + 4095u) & ~4095u;
  const uint64_t arena = (uint64_t(second) + payload + kGuardBytes + kIovaBlockBytes - 1) & ~uint64_t(kIovaBlockBytes - 1);
  if (arena > kLiveArenaCap || (payload & 0xffu)) return false;
  p = {stride, payload, second, uint32_t(arena)};
  return true;
}

struct StreamResult {
  bool ok = false, cleanOff = false, guardFault = false, quarantined = false;
  int failedStep = 0;
  const char *why = nullptr;
  uint32_t csidVersion = 0, tfeVersion = 0, phyVersion = 0;
  unsigned frames = 0, sof = 0, aeCount = 0, offWarnings = 0, refusedStores = 0;
  uint32_t rxSeen = 0, rdiSeen = 0;
  uint32_t exposure = 0, gain = 0;
  uint64_t firstFrameUs = 0, intervalUs = 0;
  iova::Fault fault;
};

enum : int {
  kStepPll = 303, kStepClocks = 304, kStepSmmu = 306, kStepMemory = 307, kStepCsidReset = 308, kStepPhy = 311, kStepSensor = 312,
  kStepStream = 320, kStepStop = 330, kStepRelease = 340,
};

template <class O>
class Stream {
 public:
  Stream(O &o, Session<O> &session, uint32_t antiBandingHz) : ops(o), s(session), mainsHz_(antiBandingHz) {}
  O &ops;
  Session<O> &s;

  const StreamResult &run()
  {
    r_.exposure = s.facts.eDefault;
    r_.gain = s.facts.gMin;
    const bool sensorUp = s.up();
    if (!sensorUp) {
      r_.failedStep = s.failedStep;
      r_.why = s.why;
    } else if (up()) {
      live();
    }
    stop();
    if (!r_.quarantined) down();
    r_.offWarnings += s.offWarnings;
    r_.refusedStores += s.refusedStores;
    r_.cleanOff = !r_.quarantined && !r_.offWarnings && !dma_ && !route_;
    r_.ok = !r_.failedStep && r_.cleanOff;
    ops.note("%s: %u frame(s), SOF %u, first after %llu us, interval %llu us; csid %08x tfe %08x phy %08x; rx %08x rdi %08x; %s%s",
             s.facts.name, r_.frames, r_.sof, (unsigned long long)r_.firstFrameUs, (unsigned long long)r_.intervalUs, r_.csidVersion,
             r_.tfeVersion, r_.phyVersion, r_.rxSeen, r_.rdiSeen, r_.ok ? "ok" : r_.why ? r_.why : "not clean",
             r_.quarantined ? " (DMA quarantined until reboot)" : "");
    return r_;
  }

  bool writable(uint64_t pa) const
  {
    if (pa & 3) return false;
    const uint64_t phy = csiphyBase(s.board.phy);
    if (pa >= phy && pa < phy + kCsiphyBytes) return true;
    if (pa >= kCsidLite0 && pa < kCsidLite0 + kCsidLiteBytes) return true;
    if (pa == kTfeLite0 + kTfeCgcOverride || pa == kTfeLite0 + kTfeTestBus) return true;
    if (pa >= kTfeLite0 + kWm0 && pa < kTfeLite0 + kWm0 + 0x100) return true;
    return pa >= kSmmu && pa < kSmmu + kSmmuBytes && smmuWritable(plan_, uint32_t(pa - kSmmu));
  }

 private:
  static constexpr unsigned kNone = 2;

  bool put(uint64_t pa, uint32_t v)
  {
    if (!writable(pa)) {
      ++r_.refusedStores;
      ops.note("REFUSED store %08x to %#llx: not on the stream's allowlist", v, (unsigned long long)pa);
      return false;
    }
    ops.wr(pa, v);
    return true;
  }
  void csid(uint32_t off, uint32_t v) { put(kCsidLite0 + off, v); }
  void wm(uint32_t off, uint32_t v) { put(kTfeLite0 + kWm0 + off, v); }
  uint64_t phyCtrl(unsigned n) const { return csiphyBase(s.board.phy) + kCsiphyCommon + 4u * n; }
  bool fail(int step, const char *why)
  {
    if (!r_.failedStep) {
      r_.failedStep = step;
      r_.why = why;
      ops.note("%s: stream FAILED at step %d: %s", s.facts.name, step, why);
    }
    return false;
  }
  static uint32_t smmuRd(O &o, uint32_t off) { return o.rd(kSmmu + off); }

  // ---------------------------------------------------------------------------------------------------------------- up
  bool up()
  {
    ops.step(kStepPll, "CAMCC PLL0, 1200 MHz");
    if (!pllOn()) return false;
    ops.step(kStepClocks, "the receive path's clocks");
    for (unsigned i = 0; i < kRcgCount; ++i) {
      const uint32_t cfg = ops.rd(s.rcgPa(i) + kRcgCfg);
      if ((cfg & kRcgCfgMask) == kRcgs[i].cfg) continue;
      rcg_[i] = true;
      rcgFound_[i] = cfg;
      if (!s.rcgSet(s.rcgPa(i), kRcgs[i].cfg, kRcgs[i].name)) return fail(kStepClocks, kRcgs[i].name);
    }
    for (unsigned i = 0; i < kBranchCount; ++i)
      if (!s.branchOn(s.branchPa(i), branch_[i], kBranches[i].halt)) return fail(kStepClocks, kBranches[i].name);
    r_.csidVersion = ops.rd(kCsidLite0);
    r_.tfeVersion = ops.rd(kTfeLite0);

    if (!mapFrames()) return false;

    ops.step(kStepCsidReset, "CSID-lite 0: reset, then the write master and RDI0");
    if (!csidReset()) return fail(kStepCsidReset, "CSID-lite 0 did not reset");
    receive_ = true;
    put(kTfeLite0 + kTfeCgcOverride, kWmCgcAll);
    put(kTfeLite0 + kTfeTestBus, 0);
    wm(kWmFrameIncr, pair_.payload >> 8);
    wm(kWmImageCfg0, 0xffff);
    wm(kWmImageCfg2, 0xffff);
    wm(kWmPacker, 0);
    wm(kWmSubPeriod, 0);
    wm(kWmSubPattern, 1);
    wm(kWmPrefetch, 1);
    wm(kWmPrefetchMax, 0xffffffffu);
    wm(kWmCfg, kWmEnable | kWmFrameMode);
    csid(kCsidRxCfg0, csidRxCfg0(s.board.phy));
    csid(kCsidRxCfg1, 1);   // ECC correction
    csid(kCsidRdiCfg0, kRdiCfg0);
    csid(kCsidRdiCfg1, kRdiCfg1Mipi);
    csid(kCsidRdiCtrl, 0);
    csid(kCsidRdiCfg0, kRdiCfg0 | kRdiCfg0Enable);
    csid(kCsidRxMask, 0xffffffffu);
    csid(kCsidRdiMask, kRdiRupDone | kRdiInputSof);
    arm(0);
    csid(kCsidRupCmd, kCsidRdi0);
    csid(kCsidRupAupSet, 1);
    csid(kCsidRdiCtrl, 1);

    ops.step(kStepPhy, "the CSIPHY");
    phy_ = true;
    phyReset();
    put(phyCtrl(6), kCsiphyShowRevId);
    for (unsigned i = 0; i < 4; ++i) r_.phyVersion |= (ops.rd(phyCtrl(12 + i) + kCsiphyStatus) & 0xffu) << (8 * i);
    put(phyCtrl(5), kCsiphyLanes);
    put(phyCtrl(6), kCsiphyPwrdnB);
    put(phyCtrl(7), kCsiphyCtrl7);
    put(phyCtrl(0), 0);
    const uint8_t settle = csiphySettle(s.board.linkHz, kTimerHz);
    for (const CsiphyLaneReg &e : kCsiphyLaneRegs) {
      put(csiphyBase(s.board.phy) + e.offset, e.settle ? settle : e.value);
      if (e.delayUs) ops.udelay(e.delayUs);
    }
    for (unsigned n = 11; n < 22; ++n) put(phyCtrl(n), 0);   // its interrupts masked

    ops.step(kStepSensor, "the sensor's tables, exposure, stream on");
    if (!s.configure() || !s.controls(r_.exposure, r_.gain)) return fail(kStepSensor, "a sensor table write failed");
    sensor_ = true;
    if (!s.start()) return fail(kStepSensor, "stream-on failed");
    return true;
  }

  bool mapFrames()
  {
    ops.step(kStepMemory, "the frame buffers");
    if (!pairLayout(s.facts.width, s.facts.height, pair_) || !ops.dmaAlloc(pair_.arena, d_)) return fail(kStepMemory, "no frame buffer");
    dma_ = true;
    ops.step(kStepSmmu, "the SMMU window of stream 0x1c00");
    typename O::SmmuGuard guard(ops);
    if (!guard.held) return fail(kStepSmmu, "the SMMU lock is busy");
    auto rd = [this](uint32_t off) { return smmuRd(ops, off); };
    plan_ = planRoute(kSmmuBytes, rd);
    ops.note("smmu: %s (%s): group %u bank %u", routeName(plan_.route), plan_.why ? plan_.why : "-", plan_.slot, plan_.bank);
    if (plan_.route != Route::window) return fail(kStepSmmu, "RAW DMA needs a translating window of our own");
    const uint64_t limit = 1ull << iova::kPaBits[plan_.window.pasize];
    if (!iova::fitsPhysical(d_.pa, d_.bytes, limit) || !iova::fitsPhysical(d_.tablePa, iova::kTableBytes, limit))
      return fail(kStepSmmu, "the frame buffer is outside the SMMU's output size");
    for (unsigned t = 0; t < 2; ++t) {
      memset(frame(t), 0, pair_.payload);
      memset(frame(t) + pair_.payload, 0xa5, kGuardBytes);
    }
    ops.cacheClean(d_.cpu, d_.bytes);
    iova::Window w;
    if (!iova::buildWindow(w, d_.tables, d_.tables + 512, d_.tablePa, d_.pa, pair_.arena, kIovaWindowBase))
      return fail(kStepSmmu, "the window's table");
    ops.cacheClean(d_.tables, iova::kTableBytes);
    route_ = true;
    unsigned spins = 0;
    const char *e = iova::apply(plan_.window, kCamStream, d_.tablePa, rd, [this](uint32_t off, uint32_t v) { put(kSmmu + off, v); },
                                [this, &spins]() {
                                  ops.udelay(1);
                                  return ++spins > 10000;
                                });
    return e ? fail(kStepSmmu, e) : true;
  }

  bool pllOn()
  {
    const uint64_t p = kCamCc;
    const uint32_t mode = ops.rd(p);
    bool configured = (mode & kPllResetN) != 0;
    for (const PllWord &w : kPll0Config) {
      const uint32_t v = ops.rd(p + w.off);
      configured = configured && (w.off == kPllUserCtl ? v & ~kPllOutputs : v) == w.value;
    }
    if ((ops.rd(p + kPllOpmode) & 1u) && (mode & kPllOutctrl))
      return configured ? true : fail(kStepPll, "PLL0 runs at another rate");
    if (!configured) {
      s.put(p, mode & ~(kPllResetN | kPllOutctrl), "PLL0: reset");
      for (const PllWord &w : kPll0Config) s.put(p + w.off, w.value, "PLL0: configuration");
      s.put(p + kPllOpmode, 0, "PLL0: standby");
    }
    pll_ = true;
    s.put(p, ops.rd(p) | kPllResetN, "PLL0: out of reset");
    s.put(p + kPllOpmode, 1, "PLL0: run");
    if (!s.poll(p, kPllLockDet, kPllLockDet, kPllLockUs)) return fail(kStepPll, "PLL0 did not lock");
    s.put(p + kPllUserCtl, ops.rd(p + kPllUserCtl) | kPllOutputs, "PLL0: outputs");
    s.put(p, ops.rd(p) | kPllOutctrl, "PLL0: OUTCTRL");
    return true;
  }

  bool csidReset()
  {
    csid(kCsidTopClear, kCsidRstDone | kCsidTopBufDone);
    csid(kCsidTopMask, kCsidRstDone | kCsidTopBufDone);
    csid(kCsidBufClear, kCsidBufRdi0);
    csid(kCsidBufMask, kCsidBufRdi0);
    csid(kCsidIrqCmd, 1);
    csid(kCsidRstCfg, kCsidRstValue);
    csid(kCsidRstCmd, kCsidRstCmdValue);
    for (unsigned ms = 0; ms <= kCsidResetMs; ++ms) {
      if (ops.rd(kCsidLite0 + kCsidTopStatus) & kCsidRstDone) {
        csid(kCsidTopClear, kCsidRstDone);
        csid(kCsidIrqCmd, 1);
        return true;
      }
      ops.msleep(1);
    }
    return false;
  }
  void phyReset()
  {
    put(phyCtrl(0), 1);
    ops.udelay(kCsiphyResetUs);
    put(phyCtrl(0), 0);
  }

  // ------------------------------------------------------------------------------------------------------------ frames
  uint8_t *frame(unsigned t) const { return d_.cpu + (t ? pair_.second : 0); }
  // The next frame's address: latched at the frame boundary by the AUP, in place of any sentinel.
  void arm(unsigned t)
  {
    wm(kWmImageAddr, (kIovaWindowBase + (t ? pair_.second : 0)) >> 8);
    csid(kCsidAupCmd, kCsidRdi0);
    csid(kCsidRupAupSet, 1);
    armed_ = t;
  }
  bool dmaFault()
  {
    if (!(ops.rd(kSmmu + plan_.window.cb + iova::kCbFsr) & iova::kFsrFaults)) return false;
    quarantine();
    fail(kStepStream, "the write master left its window (SMMU fault)");
    return true;
  }
  bool guardIntact(unsigned t)
  {
    const uint8_t *g = frame(t) + pair_.payload;
    ops.cacheInvalidate(g, kGuardBytes);
    for (uint32_t i = 0; i < kGuardBytes; ++i)
      if (g[i] != 0xa5) return false;
    return true;
  }

  // Waits for the armed frame's BUF_DONE. False: cancelled with nothing in flight, or failed.
  bool waitFrame(bool rearm)
  {
    const uint64_t deadline = last_ + uint64_t(r_.frames ? kFrameMs : kFirstFrameMs) * 1000;
    // Nothing can complete in the first three quarters of a frame at the measured rate: sleep, do not spin.
    const uint64_t spinFrom = last_ + r_.intervalUs * 3 / 4;
    for (;;) {
      if (dmaFault()) return false;
      const uint32_t top = ops.rd(kCsidLite0 + kCsidTopStatus), buf = ops.rd(kCsidLite0 + kCsidBufStatus),
                     rx = ops.rd(kCsidLite0 + kCsidRxStatus), rdi = ops.rd(kCsidLite0 + kCsidRdiStatus);
      const uint64_t now = ops.nowUs();
      r_.rxSeen |= rx;
      r_.rdiSeen |= rdi;
      if (top | buf | rx | rdi) {
        csid(kCsidTopClear, top);
        csid(kCsidBufClear, buf);
        csid(kCsidRxClear, rx);
        csid(kCsidRdiClear, rdi);
        csid(kCsidIrqCmd, 1);
      }
      const bool done = buf & kCsidBufRdi0;
      if (done) {
        done_ = armed_;
        armed_ = kNone;
        if (rearm && !ops.liveCancelled()) arm(done_ ^ 1);
        frameTicks_ = sofTicks_ ? sofTicks_ : ops.hostTicks();
        sofTicks_ = 0;
        if (!r_.sof) ++sequence_;   // no SOF bit on this CSID: the frames count themselves
        frameSequence_ = sequence_;
      }
      if (rdi & kRdiInputSof) {     // with a BUF_DONE in the same poll, the next frame's
        ++r_.sof;
        ++sequence_;
        sofTicks_ = ops.hostTicks();
      }
      if (done) {
        if (!r_.frames++) r_.firstFrameUs = now - t0_;
        else if (now - last_ < 100000) r_.intervalUs = now - last_;
        last_ = now;
        return true;
      }
      // The window bounds whatever is still in flight, and stop() confirms the write master and the CSID reset before it goes.
      if (now >= deadline) return fail(kStepStream, r_.frames ? "the frames stopped" : "no frame arrived");
      if (now < spinFrom) ops.msleep(1);
      else ops.udelay(kPollUs);
    }
  }

  void live()
  {
    ops.step(kStepStream, "streaming");
    t0_ = last_ = ops.nowUs();
    AeStep previous;
    uint64_t previousEv = 0;
    unsigned nextAe = 2;
    uint64_t delivered = 0;
    while (!ops.liveCancelled() && waitFrame(true)) {
      if (!guardIntact(done_)) {
        quarantine();
        r_.guardFault = true;
        fail(kStepStream, "the write master wrote past a frame");
        return;
      }
      ops.cacheInvalidate(frame(done_), pair_.payload);
      const uint64_t missing = delivered && frameSequence_ > delivered ? frameSequence_ - delivered - 1 : 0;
      ops.liveFrame(frame(done_), s.facts, pair_.stride, r_.exposure, r_.gain, frameSequence_, frameTicks_, missing);
      delivered = frameSequence_;
      if (r_.frames >= nextAe) {
        if (!expose(previous, previousEv)) return;
        nextAe = r_.frames + kAeEvery;
      }
      if (armed_ == kNone && !ops.liveCancelled()) arm(done_ ^ 1);
    }
    // An address in flight is waited for before the write master stops.
    if (armed_ != kNone && !r_.failedStep) (void)waitFrame(false);
  }

  // ---------------------------------------------------------------------------------------------------------- exposure
  AeStep sample() const
  {
    // Row pairs (all four Bayer positions) at 64 places down the frame.
    uint64_t sum = 0;
    uint32_t saturated = 0;
    const uint32_t width = s.facts.width, height = s.facts.height;
    for (unsigned k = 0; k < 64; ++k)
      for (unsigned dy = 0; dy < 2; ++dy) {
        const uint8_t *line = frame(done_) + uint64_t((k * (height / 2) / 64) * 2 + dy) * pair_.stride;
        for (uint32_t x = 0; x < width; x += 4, line += 5)
          for (unsigned j = 0; j < 4; ++j) {
            const uint32_t v = uint32_t(line[j]) << 2 | ((line[4] >> (2 * j)) & 3u);
            sum += v;
            saturated += v >= kRawSaturated;
          }
      }
    const uint64_t n = uint64_t(width) * 128;
    AeStep a;
    const uint32_t mean = uint32_t(sum / n);
    a.above = mean > kRawBlack ? mean - kRawBlack : 0;
    a.satPermille = uint32_t(uint64_t(saturated) * 1000 / n);
    return a;
  }
  bool expose(AeStep &previous, uint64_t &previousEv)
  {
    const SensorFacts &f = s.facts;
    uint32_t eMax = f.vts - f.eMargin;
    const uint32_t band = r_.intervalUs ? aeBandLines(f.vts, uint32_t(r_.intervalUs), mainsHz_) : 0;
    if (band && eMax >= band) eMax = eMax / band * band;
    const AeStep now = sample();
    const uint64_t ev = uint64_t(r_.exposure) * r_.gain;
    uint64_t next = ev;
    const AeVerdict v = aeRule(now, r_.aeCount ? &previous : nullptr, ev, previousEv, uint64_t(f.eMin) * f.gMin, uint64_t(eMax) * f.gMax,
                               kAeTarget, next);
    ++r_.aeCount;
    previous = now;
    previousEv = ev;
    const bool snap = band && r_.exposure >= band && r_.exposure % band;
    if (v != AeVerdict::none && !snap) return true;
    uint32_t e = 0, g = 0;
    if (!aeSplit(f, eMax, next, e, g, band)) return true;
    if (e == r_.exposure && g == r_.gain) return true;
    if (!s.controls(e, g)) return fail(kStepStream, "an exposure write failed");
    r_.exposure = e;
    r_.gain = g;
    return true;
  }

  // -------------------------------------------------------------------------------------------------------------- down
  // The write master's memory is no longer trusted to be ours alone: the stream faults at the SMMU, and the buffer, tables, clocks
  // and rails stay as they are until a reboot.
  void quarantine()
  {
    if (r_.quarantined) return;
    r_.quarantined = true;
    wm(kWmCfg, 0);
    if (!route_) return;
    r_.fault = iova::fault(plan_.window, [this](uint32_t off) { return smmuRd(ops, off); });
    typename O::SmmuGuard guard(ops);
    if (guard.held) put(kSmmu + iova::s2crOffset(plan_.slot), kS2crFault);
    ops.note("dma: quarantined: fsr %08x far %08x%08x gfsr %08x", r_.fault.fsr, r_.fault.farHi, r_.fault.farLo, r_.fault.gfsr);
  }

  void stop()
  {
    ops.step(kStepStop, "stop: write master, RDI0, sensor, CSIPHY, CSID");
    if (receive_) {
      wm(kWmCfg, 0);
      csid(kCsidRdiCtrl, 0);
      csid(kCsidRdiCfg0, kRdiCfg0);
      if (!r_.quarantined && (ops.rd(kTfeLite0 + kWm0 + kWmCfg) & kWmEnable)) {
        quarantine();
        fail(kStepStop, "the write master did not stop");
      }
    }
    if (sensor_ && !s.stop()) {
      ++r_.offWarnings;
      ops.note("%s: stream-off failed; its reset follows", s.facts.name);
    }
    sensor_ = false;
    if (phy_) {
      put(phyCtrl(5), 0);
      put(phyCtrl(6), 0);
      phyReset();
      phy_ = false;
    }
    if (receive_ && !csidReset()) {
      quarantine();
      fail(kStepStop, "CSID-lite 0 did not reset at the end");
    }
    receive_ = false;
  }

  void down()
  {
    ops.step(kStepRelease, "the window, the clocks, PLL0, then the sensor's power");
    if (route_) {
      typename O::SmmuGuard guard(ops);
      unsigned spins = 0;
      const char *e = !guard.held ? "the SMMU lock is busy"
                                  : releaseRoute(plan_, [this](uint32_t off) { return smmuRd(ops, off); },
                                                 [this](uint32_t off, uint32_t v) { put(kSmmu + off, v); },
                                                 [this, &spins]() {
                                                   ops.udelay(1);
                                                   return ++spins > 10000;
                                                 })
                                        .error;
      if (e) {
        ops.note("smmu: release: %s; the frame buffer is kept", e);
        ++r_.offWarnings;
      } else {
        route_ = false;
      }
    }
    for (unsigned i = kBranchCount; i-- > 0;) s.branchOff(s.branchPa(i), branch_[i], kBranches[i].halt);
    for (unsigned i = kRcgCount; i-- > 0;) {
      if (rcg_[i] && !s.rcgSet(s.rcgPa(i), rcgFound_[i] & kRcgCfgMask, "RCG: as found")) ++r_.offWarnings;
      rcg_[i] = false;
    }
    if (pll_) {
      s.put(kCamCc, ops.rd(kCamCc) & ~kPllOutctrl, "PLL0: OUTCTRL off");
      s.put(kCamCc + kPllUserCtl, ops.rd(kCamCc + kPllUserCtl) & ~kPllOutputs, "PLL0: outputs off");
      s.put(kCamCc + kPllOpmode, 0, "PLL0: standby");
      pll_ = false;
    }
    s.down();
    if (dma_ && !route_) {
      ops.dmaFree(d_);
      dma_ = false;
    }
  }

  const uint32_t mainsHz_;
  StreamResult r_;
  Dma d_;
  RoutePlan plan_;
  PairLayout pair_;
  bool pll_ = false, rcg_[kRcgCount] = {}, branch_[kBranchCount] = {}, dma_ = false, route_ = false;
  bool receive_ = false, phy_ = false, sensor_ = false;
  uint32_t rcgFound_[kRcgCount] = {};
  unsigned armed_ = kNone, done_ = 0;
  uint64_t t0_ = 0, last_ = 0, sofTicks_ = 0, frameTicks_ = 0, sequence_ = 0, frameSequence_ = 0;
};

}  // namespace sm8750camera
