// SPDX-License-Identifier: BSD-2-Clause-Patent
// One sensor's power session on SM8850: the votes, clocks and TITAN_TOP, its CCI bus, rails, reset and MCLK, the chip ID, its register
// tables and controls, and everything taken back in reverse. Portable: `O` is the kext's Ops or the host model's.
//
// The order is Linux's (tb323fu-linux): the multimedia NoC's vote first and last, because a vote raised while TITAN_TOP is on does
// not complete until TITAN_TOP collapses (kernel/patches/0116, seen on this tablet); then CAMCC's domains, GCC, CAMCC, TITAN_TOP.
#pragma once
#include <stdint.h>
#include "CameraHw.h"
#include "CciMaster.h"

namespace sm8750camera {

struct VrmCmd {
  uint32_t reg, value;
};

enum : int {
  kStepVotes = 200, kStepGcc = 201, kStepTitan = 202, kStepBus = 205, kStepRails = 211, kStepMclk = 214, kStepReset = 215,
  kStepId = 230, kStepDown = 240,
};

template <class O>
class Session {
 public:
  Session(O &o, Sensor which)
      : ops(o), rear(which == Sensor::rear), facts(kSensors[unsigned(which)]), board(kBoardSensors[unsigned(which)]),
        cci_(CciIo{this, cciRd, cciWr, cciDelay}, board.master) {}

  O &ops;
  const bool rear;
  const SensorFacts &facts;
  const BoardSensor &board;
  int failedStep = 0;
  const char *why = nullptr;
  uint16_t id = 0;
  unsigned refusedStores = 0, offWarnings = 0;

  // Powers the sensor and reads its ID. False: down() is still to be called (always, after up).
  bool up()
  {
    ops.step(kStepVotes, "the multimedia NoC (MM1), then CAMCC's domains (MXC, MMCX)");
    if (ops.mmBus(true)) return fail(kStepVotes, "MM1 was not voted");
    bus_ = true;
    if (ops.mmRails(true)) return fail(kStepVotes, "MXC/MMCX were not voted");
    rails_ = true;

    ops.step(kStepGcc, "GCC: camera AHB, XO, HF AXI");
    static constexpr uint32_t gcc[3] = {kGccCameraAhb, kGccCameraXo, kGccCameraHfAxi};
    for (unsigned i = 0; i < 3; ++i) {
      const uint64_t pa = kGcc + gcc[i];
      const uint32_t v = ops.rd(pa);
      if (branchEnabled(v)) continue;
      ops.gccLock(true);
      const bool ok = put(pa, v | kCbcrEnable, "GCC camera branch on");
      ops.gccLock(false);
      if (!ok) return fail(kStepGcc, "store refused");
      gcc_[i] = true;
      if (gcc[i] != kGccCameraHfAxi && !(v & kCbcrHwCtl) && !poll(pa, kCbcrClkOff, 0, kBranchPollUs))
        return fail(kStepGcc, "a GCC camera branch did not run");
    }

    ops.step(kStepTitan, "CAMCC: the critical branches, TITAN_TOP, the top AHB");
    for (unsigned i = 0; i < kCcCriticalCount; ++i)
      if (!branchOn(kCamCc + kCcCritical[i], critical_[i])) return fail(kStepTitan, "a CAMCC critical branch did not run");
    if (!titanOn()) return fail(kStepTitan, "TITAN_TOP did not power up");
    if (!branchOn(kCamCc + kCcCamTopAhb, topAhb_)) return fail(kStepTitan, "the camera top AHB did not run");

    ops.step(kStepBus, "the CCI: its clock from the XO, pads, controller");
    const uint64_t rcg = kCamCc + cciRcg(board.cci);
    cciCfg_ = ops.rd(rcg + kRcgCfg);
    if ((cciCfg_ & kRcgCfgMask) != kRcgCfgXo) {
      cciRcg_ = true;
      if (!rcgSet(rcg, kRcgCfgXo, "CCI RCG: XO")) return fail(kStepBus, "the CCI clock source did not update");
    }
    if (!branchOn(kCamCc + cciBranch(board.cci), cciBranch_)) return fail(kStepBus, "the CCI clock did not run");
    const unsigned pads[2] = {board.sda, board.scl};
    for (unsigned i = 0; i < 2; ++i) {
      tlmm_[i] = ops.rd(tlmmCfg(pads[i]));
      tlmmOurs_[i] = true;
      if (!put(tlmmCfg(pads[i]), (tlmm_[i] & ~kTlmmPadMask) | kTlmmCciPad, "CCI pad: function, 2 mA, 2.2 kOhm pull-up"))
        return fail(kStepBus, "store refused");
    }
    cciUp_ = true;
    cciMask_ = ops.rd(cciBase(board.cci) + kCciIrqMask);
    if (cci_.init(kCciXo400k) != CciResult::ok) return fail(kStepBus, "the CCI did not reset");

    ops.step(kStepRails, "the sensor's rails");
    // Reset held and MCLK stopped before power, whatever the pads were left at.
    if (!padTake(board.resetPpid, reset_) || !padTake(board.mclkPpid, mclkPad_)) return fail(kStepRails, "a PMIC pad is not ours to drive");
    if (!padOutput(board.resetPpid, 0)) return fail(kStepRails, "the reset pad did not take its level");
    for (unsigned i = 0; i < board.rails; ++i) {
      const BoardRail &r = board.rail[i];
      const VrmCmd cmds[3] = {{kVrmMode, kVrmModeHpm}, {kVrmVoltage, r.mv}, {kVrmEnable, 1}};
      rail_[i] = !r.shared;
      if (ops.vrm(r.cmdDb, cmds, 3)) return fail(kStepRails, "a sensor rail's vote did not complete");
    }
    for (const char *name : board.phyRail) {
      // The storage, USB and display PHYs live on these too: only an enable, never a voltage and never off.
      const VrmCmd on = {kVrmEnable, 1};
      if (ops.vrm(name, &on, 1)) return fail(kStepRails, "a CSIPHY rail's vote did not complete");
    }
    for (unsigned i = 0; i < 2; ++i) {
      if ((i == 0) == facts.resetBeforeMclk) {
        ops.step(kStepReset, "reset released");
        if (!padOutput(board.resetPpid, kPadLevel)) return fail(kStepReset, "the reset pad did not take its level");
      } else {
        ops.step(kStepMclk, "MCLK: the divided XO, 19.2 MHz, out of PMK8850");
        const VrmCmd on = {kVrmEnable, 1};
        mclk_ = true;
        if (ops.vrm(kMclkCmdDb, &on, 1)) return fail(kStepMclk, "the divided XO's vote did not complete");
        if (!padOutput(board.mclkPpid, kPadFunc2)) return fail(kStepMclk, "the MCLK pad did not take its function");
      }
      ops.udelay(facts.settleUs[i]);
    }

    ops.step(kStepId, "the chip ID");
    uint8_t b[2] = {};
    const CciResult r = cci_.readReg(board.address, facts.idReg, 2, b, 2);
    id = uint16_t(b[0] << 8 | b[1]);
    ops.note("%s %s: chip ID %#06x (expected %#06x), CCI%u master %u: %s", facts.name, facts.part, id, facts.id, board.cci, board.master,
             cciName(r));
    if (r != CciResult::ok) return fail(kStepId, "the sensor did not answer");
    if (id != facts.id && id != facts.idSwapped) return fail(kStepId, "another sensor's ID");
    sensorOk_ = true;
    return true;
  }

  void down()
  {
    ops.step(kStepDown, "power down, in reverse");
    sensorOk_ = false;
    if (mclkPad_.ours) padGiveBack(board.mclkPpid, mclkPad_);
    if (mclk_) {
      const VrmCmd off = {kVrmEnable, 0};
      offWarnings += ops.vrm(kMclkCmdDb, &off, 1) != 0;
      mclk_ = false;
    }
    if (reset_.ours && !padOutput(board.resetPpid, 0)) ++offWarnings;   // the reset stays asserted, as the vendor's suspend state
    reset_.ours = false;
    for (unsigned i = board.rails; i-- > 0;) {
      if (!rail_[i]) continue;
      const VrmCmd off = {kVrmEnable, 0};
      offWarnings += ops.vrm(board.rail[i].cmdDb, &off, 1) != 0;
      rail_[i] = false;
    }
    if (cciUp_) cci_.quiesce(cciMask_);
    cciUp_ = false;
    const unsigned pads[2] = {board.sda, board.scl};
    for (unsigned i = 0; i < 2; ++i) {
      if (tlmmOurs_[i]) put(tlmmCfg(pads[i]), tlmm_[i], "CCI pad: as found");
      tlmmOurs_[i] = false;
    }
    branchOff(kCamCc + cciBranch(board.cci), cciBranch_);
    if (cciRcg_ && !rcgSet(kCamCc + cciRcg(board.cci), cciCfg_ & kRcgCfgMask, "CCI RCG: as found")) ++offWarnings;
    cciRcg_ = false;
    branchOff(kCamCc + kCcCamTopAhb, topAhb_);
    bool titanOffOk = true;
    if (titan_) {
      const uint64_t g = kCamCc + kGdscTitanTop;
      put(g, ops.rd(g) | kGdscCollapse, "TITAN_TOP: collapse");
      titanOffOk = poll(g + kGdscCfg, kGdscCfgDownDone, kGdscCfgDownDone, kGdscPollUs);
      if (!titanOffOk) ++offWarnings;
      titan_ = false;
    }
    for (unsigned i = kCcCriticalCount; i-- > 0;) branchOff(kCamCc + kCcCritical[i], critical_[i]);
    static constexpr uint32_t gcc[3] = {kGccCameraAhb, kGccCameraXo, kGccCameraHfAxi};
    for (unsigned i = 3; i-- > 0;) {
      if (!gcc_[i]) continue;
      ops.gccLock(true);
      put(kGcc + gcc[i], ops.rd(kGcc + gcc[i]) & ~kCbcrEnable, "GCC camera branch off (as found)");
      ops.gccLock(false);
      gcc_[i] = false;
    }
    if (!titanOffOk) {
      ops.note("the votes stay: TITAN_TOP did not report its power-down");
      return;
    }
    if (rails_ && ops.mmRails(false)) ++offWarnings;
    if (bus_ && ops.mmBus(false)) ++offWarnings;
    rails_ = bus_ = false;
  }

  // ------------------------------------------------------------------------------------------------------ the sensor
  bool configure()
  {
    if (rear) {
      if (!table(kS5kjnsReset)) return false;
      ops.udelay(15000);
      if (!table(kS5kjnsInit)) return false;
      ops.udelay(5000);
      return table(kS5kjnsMode);
    }
    return table(kGc08a8Common) && table(kGc08a8Mode);
  }
  bool controls(uint32_t exposure, uint32_t gain) { return write(kRegExposure, 2, exposure) && write(kRegGain, 2, gain); }
  bool start() { return rear ? write(0x6028, 2, 0x4000) && write(kRegStream, 2, 0x0100) : write(kRegStream, 1, 1); }
  // Off, then standby: the rear's frame counter reads 0xff there (its driver polls it for 100 ms); the front has 40 ms, one frame.
  bool stop()
  {
    if (!sensorOk_) return true;
    if (!write(kRegStream, facts.valueBytes, 0)) return false;
    if (!rear) {
      ops.msleep(40);
      return true;
    }
    for (unsigned i = 0; i < 20; ++i) {
      uint8_t frames = 0;
      ops.msleep(5);
      if (cci_.readReg(board.address, 0x0005, 2, &frames, 1) == CciResult::ok && frames == 0xff) return true;
    }
    ops.note("rear: no standby within 100 ms of stream-off");
    return true;
  }

  // ------------------------------------------------------------------------------------------------ shared with the stream
  bool rcgSet(uint64_t base, uint32_t cfg, const char *what)
  {
    if (!put(base, ops.rd(base) | kRcgRootEn, "RCG: root forced on for the switch")) return false;
    bool ok = poll(base, kRcgRootOff, 0, kRcgUpdatePolls);
    ok = ok && put(base + kRcgCfg, (ops.rd(base + kRcgCfg) & ~kRcgCfgMask) | cfg, what);
    ok = ok && put(base, ops.rd(base) | kRcgUpdate, "RCG: update") && poll(base, kRcgUpdate, 0, kRcgUpdatePolls);
    put(base, ops.rd(base) & ~kRcgRootEn, "RCG: root released");
    return ok;
  }
  // `ours` is set when this turned the branch on.
  bool branchOn(uint64_t pa, bool &ours, bool halt = true)
  {
    const uint32_t v = ops.rd(pa);
    if (branchEnabled(v) && (branchRunning(v) || !halt)) return true;
    ours = !branchEnabled(v);
    return put(pa, v | kCbcrEnable, "CAMCC branch on") && (!halt || poll(pa, kCbcrClkOff, 0, kBranchPollUs));
  }
  void branchOff(uint64_t pa, bool &ours, bool halt = true)
  {
    if (!ours) return;
    put(pa, ops.rd(pa) & ~kCbcrEnable, "CAMCC branch off");
    if (halt && !poll(pa, kCbcrClkOff, kCbcrClkOff, kBranchPollUs)) ++offWarnings;
    ours = false;
  }
  bool poll(uint64_t pa, uint32_t mask, uint32_t want, unsigned us)
  {
    for (unsigned waited = 0;; ++waited) {
      if ((ops.rd(pa) & mask) == want) return true;
      if (waited >= us) return false;
      ops.udelay(1);
    }
  }
  bool put(uint64_t pa, uint32_t v, const char *what)
  {
    if (!writable(pa)) {
      ++refusedStores;
      ops.note("REFUSED store %08x to %#llx (%s): not on the power allowlist", v, (unsigned long long)pa, what);
      return false;
    }
    ops.wr(pa, v);
    return true;
  }
  // Everything the session or the stream's clocks may store to.
  bool writable(uint64_t pa) const
  {
    if (pa == kGcc + kGccCameraAhb || pa == kGcc + kGccCameraXo || pa == kGcc + kGccCameraHfAxi) return true;
    for (uint32_t c : kCcCritical)
      if (pa == kCamCc + c) return true;
    if (pa == kCamCc + kGdscTitanTop || pa == kCamCc + kCcCamTopAhb) return true;
    if (pa == kCamCc + cciRcg(board.cci) || pa == kCamCc + cciRcg(board.cci) + kRcgCfg || pa == kCamCc + cciBranch(board.cci)) return true;
    for (unsigned i = 0; i < kRcgCount; ++i)
      if (pa == rcgPa(i) || pa == rcgPa(i) + kRcgCfg) return true;
    for (unsigned i = 0; i < kBranchCount; ++i)
      if (pa == branchPa(i)) return true;
    if (pa >= kCamCc && pa <= kCamCc + kPllConfigCtlU1 && !(pa & 3)) return true;   // PLL0
    if (pa == tlmmCfg(board.sda) || pa == tlmmCfg(board.scl)) return true;
    return pa >= cciBase(board.cci) && pa < cciBase(board.cci) + 0xc10 && !(pa & 3);
  }
  uint64_t rcgPa(unsigned i) const { return kCamCc + (kRcgs[i].off ? kRcgs[i].off : csiTimerRcg(board.phy)); }
  uint64_t branchPa(unsigned i) const
  {
    return kCamCc + (i == kBranchPhy ? csiphyBranch(board.phy) : i == kBranchTimer ? csiTimerBranch(board.phy) : kBranches[i].off);
  }

 private:
  struct Pad {
    bool ours = false;
    uint8_t found[kPadRegCount] = {};
  };

  bool fail(int step, const char *reason)
  {
    if (!failedStep) {
      failedStep = step;
      why = reason;
      ops.note("%s: FAILED at step %d: %s", facts.name, step, reason);
    }
    return false;
  }

  bool titanOn()
  {
    const uint64_t g = kCamCc + kGdscTitanTop;
    const uint32_t v = ops.rd(g);
    if ((v & kGdscPwrOn) && !(v & kGdscCollapse)) return true;
    titan_ = true;
    const uint32_t init = (v & ~(kGdscHwControl | kGdscSwOverride | kGdscWaitMask)) | kGdscWaitValues;
    if (!put(g, init, "TITAN_TOP: wait values") || !put(g, init & ~kGdscCollapse, "TITAN_TOP: power up")) return false;
    if (!poll(g + kGdscCfg, kGdscCfgUpDone, kGdscCfgUpDone, kGdscPollUs) || !(ops.rd(g) & kGdscPwrOn)) return false;
    ops.udelay(1);
    return put(g, ops.rd(g) | kGdscRetainFf, "TITAN_TOP: RETAIN_FF");
  }

  // A PMIC pad: its words as found, then a digital output from `source` (the level bit or a function) on VIN 0.
  bool padTake(uint16_t ppid, Pad &pad)
  {
    if (!ops.padOpen(ppid)) return false;
    for (unsigned i = 0; i < kPadRegCount; ++i)
      if (!ops.padRead(ppid, kPadRegs[i], pad.found[i])) return false;
    return pad.ours = true;
  }
  bool padOutput(uint16_t ppid, uint8_t source)
  {
    return ops.padUpdate(ppid, kPadSource, kPadSourceMask, source) && ops.padUpdate(ppid, kPadVin, 0x07, 0) &&
           ops.padUpdate(ppid, kPadMode, 0x03, kPadOutput) && ops.padUpdate(ppid, kPadEnable, kPadOn, kPadOn);
  }
  void padGiveBack(uint16_t ppid, Pad &pad)
  {
    // The pad off first; its function and direction then change unseen.
    bool ok = ops.padUpdate(ppid, kPadEnable, kPadOn, 0);
    for (unsigned i = 0; i < kPadRegCount; ++i) ok = ops.padUpdate(ppid, kPadRegs[i], 0xff, pad.found[i]) && ok;
    if (!ok) ++offWarnings;
    pad.ours = false;
  }

  bool write(uint16_t reg, unsigned bytes, uint32_t value)
  {
    if (!sensorOk_) return false;
    uint8_t b[4] = {uint8_t(reg >> 8), uint8_t(reg), uint8_t(bytes == 2 ? value >> 8 : value), uint8_t(value)};
    const CciResult r = cci_.write(board.address, b, 2 + bytes);
    if (r != CciResult::ok) ops.note("%s: write %#06x = %#x: %s", facts.name, reg, value, cciName(r));
    return r == CciResult::ok;
  }
  template <unsigned N>
  bool table(const SensorReg (&regs)[N])
  {
    for (const SensorReg &r : regs)
      if (!write(r.reg, facts.valueBytes, r.value)) return false;
    return true;
  }

  static uint32_t cciRd(void *c, uint32_t off)
  {
    Session &s = *static_cast<Session *>(c);
    return s.ops.rd(cciBase(s.board.cci) + off);
  }
  static void cciWr(void *c, uint32_t off, uint32_t v, const char *what)
  {
    Session &s = *static_cast<Session *>(c);
    s.put(cciBase(s.board.cci) + off, v, what);
  }
  static void cciDelay(void *c, unsigned us) { static_cast<Session *>(c)->ops.udelay(us); }

  CciMaster cci_;
  bool bus_ = false, rails_ = false, gcc_[3] = {}, critical_[kCcCriticalCount] = {}, titan_ = false, topAhb_ = false;
  bool cciRcg_ = false, cciBranch_ = false, cciUp_ = false, tlmmOurs_[2] = {}, rail_[kMaxRails] = {}, mclk_ = false, sensorOk_ = false;
  uint32_t cciCfg_ = 0, cciMask_ = 0, tlmm_[2] = {};
  Pad reset_, mclkPad_;
};

}  // namespace sm8750camera
