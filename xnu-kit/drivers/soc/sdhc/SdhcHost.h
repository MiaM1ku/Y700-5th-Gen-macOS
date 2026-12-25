// SPDX-License-Identifier: BSD-2-Clause-Patent
// The SD controller (SDCC5, qcom,sdhci-msm-v5) and the identification of the card behind it, over a register interface the host
// tests model. References are Linux v7.0: drivers/mmc/host/sdhci.c and sdhci-msm.c for the controller, drivers/mmc/core/{core,sd,
// sd_ops}.c for the card, drivers/clk/qcom/gcc-kaanapali.c and clk-rcg2.c for its clocks.
//
// Io supplies: r32/r16/r8, w32/w16/w8 (controller), gcc/setGcc (clock controller), delayUs, sleepMs,
//   rails(bool on, bool low)  the card's supply, and the signalling supply at 1.8 V when low; false when RPMh refused it
//   arm()                     forgets interrupt causes seen so far
//   wait(mask, ms)            the causes seen once any of `mask` is among them; 0 at the timeout or when the card is gone
//   gone()                    the card was pulled
//   data(), bus()             the DMA buffer (kMaxBytes) and its address
//   descriptors(), descriptorBus()   the ADMA2 table and its address; synced() makes the table visible to the controller
#pragma once
#include <stdint.h>
#include "SdCard.h"

namespace sm8750sdhc {

// ---- controller registers (sdhci.h) ----
constexpr uint32_t kBlockSize = 0x04, kBlockCount = 0x06, kArgument = 0x08, kTransferMode = 0x0c, kCommand = 0x0e, kResponse = 0x10,
                   kPresent = 0x24, kHostControl = 0x28, kPowerControl = 0x29, kClockControl = 0x2c, kTimeoutControl = 0x2e,
                   kSoftwareReset = 0x2f, kIntStatus = 0x30, kIntEnable = 0x34, kSignalEnable = 0x38, kHostControl2 = 0x3e,
                   kCaps = 0x40, kCaps1 = 0x44, kAdmaAddress = 0x58, kAdmaAddressHigh = 0x5c, kHostVersion = 0xfe;
constexpr uint32_t kPresentCmdInhibit = 1u << 0, kPresentDataInhibit = 1u << 1, kPresentDat0 = 1u << 20;
constexpr uint8_t kCtl4Bit = 0x02, kCtlHighSpeed = 0x04, kCtlDmaMask = 0x18, kCtlAdma64 = 0x18;
constexpr uint8_t kPowerOn300 = 0x0c | 0x01, kResetAll = 1, kResetCmd = 2, kResetData = 4;
constexpr uint16_t kClockIntEnable = 1, kClockStable = 2, kClockCardEnable = 4;
constexpr uint16_t kCtl2UhsMask = 7, kCtl2Signal18 = 8;
constexpr uint32_t kIntResponse = 1u << 0, kIntDataEnd = 1u << 1, kIntCmdTimeout = 1u << 16, kIntCmdCrc = 7u << 17,
                   kIntDataTimeout = 1u << 20, kIntDataCrc = 3u << 21, kIntAutoCmd = 1u << 24, kIntAdma = 1u << 25;
constexpr uint32_t kIntErrors = kIntCmdTimeout | kIntCmdCrc | kIntDataTimeout | kIntDataCrc | kIntAutoCmd | kIntAdma;
constexpr uint32_t kIntUsed = kIntResponse | kIntDataEnd | kIntErrors;
constexpr uint32_t kCapAdma2 = 1u << 19, kCap300 = 1u << 25, kCap8Bit = 1u << 18, kCap64Bit = 1u << 28, kCap1Sdr50Tuning = 1u << 13;
constexpr uint16_t kModeDma = 0x01, kModeCount = 0x02, kModeAuto12 = 0x04, kModeRead = 0x10, kModeMulti = 0x20;

// ---- vendor registers (sdhci-msm.c sdhci_msm_v5_offset) ----
constexpr uint32_t kDllConfig = 0x200, kVendorSpec = 0x20c, kVendorCaps0 = 0x21c, kPwrStatus = 0x240, kPwrMask = 0x244,
                   kPwrClear = 0x248, kPwrCtl = 0x24c, kVendorSpec3 = 0x250;
constexpr uint32_t kVendorSpecReset = 0xa9c, kMclkSelMask = 3u << 8, kMclkSelDefault = 2u << 8, kPadSwitchEnable = 1u << 15,
                   kPadSwitch18 = 1u << 16, kHcSelectInEnable = 1u << 18, kHcSelectInMask = 7u << 19, kPwrsaveDll = 1u << 3,
                   kDllReset = 1u << 30, kDllPowerDown = 1u << 29;
constexpr uint32_t kPwrBusOff = 1, kPwrBusOn = 2, kPwrIoLow = 4, kPwrIoHigh = 8, kPwrAll = 0xf, kPwrBusOk = 1, kPwrBusFail = 2,
                   kPwrIoOk = 4, kPwrIoFail = 8;

// ---- clocks (gcc-kaanapali.c gcc_sdcc2_*; clk-rcg2.c) ----
constexpr uint32_t kGccGpll0Mode = 0x0, kPllLocked = 1u << 31, kGccReset = 0x14000, kGccApps = 0x14004, kGccAhb = 0x14014,
                   kGccRcg = 0x1401c, kBranchOff = 1u << 31, kRcgUpdate = 1, kRcgRootEnable = 2, kRcgRootOff = 1u << 31;
struct ClockRate {
  uint32_t hz, source, halfDiv, m, n;   // source: gcc_parent_map_8; halfDiv: 2 * divider - 1
};
constexpr ClockRate kRates[] = {
    {400000, 0, 23, 1, 4}, {25000000, 6, 23, 0, 0}, {50000000, 6, 11, 0, 0}, {100000000, 6, 5, 0, 0}};   // XO; GPLL0's even output

// ---- ADMA2 with 64-bit addresses, 12-byte descriptors (sdhci.h struct sdhci_adma2_64_desc outside version 4 mode) ----
constexpr uint32_t kBlock = 512, kMaxBytes = 524288 /* sdhci.c max_req_size */, kAdmaStep = 65536, kDescriptorBytes = 12,
                   kMaxDescriptors = kMaxBytes / kAdmaStep + 1;
inline void putDescriptor(uint8_t *d, uint16_t command, uint32_t bytes, uint64_t address)
{
  const uint16_t length = uint16_t(bytes);   // 65536 is written as 0
  for (unsigned i = 0; i < 2; ++i) d[i] = uint8_t(command >> (8 * i)), d[2 + i] = uint8_t(length >> (8 * i));
  for (unsigned i = 0; i < 8; ++i) d[4 + i] = uint8_t(address >> (8 * i));
}
// The descriptors for one contiguous run, closed with a no-operation end descriptor. Returns how many.
inline unsigned buildAdma(uint8_t *table, uint64_t address, uint32_t bytes)
{
  unsigned n = 0;
  while (bytes) {
    const uint32_t step = bytes < kAdmaStep ? bytes : kAdmaStep;
    putDescriptor(table + kDescriptorBytes * n++, 0x21, step, address);
    address += step;
    bytes -= step;
  }
  putDescriptor(table + kDescriptorBytes * n++, 0x03, 0, 0);
  return n;
}

enum class Result : uint8_t { ok, noResponse, crc, dataTimeout, dataCrc, dma, stuck, gone, card, clock, power, unsupported, locked };
inline const char *resultName(Result r)
{
  static const char *const names[] = {"ok", "no response", "command CRC", "data timeout", "data CRC", "DMA error", "controller stuck",
                                      "card removed", "card error", "clock", "power", "unsupported", "locked"};
  return names[unsigned(r)];
}

enum class Reply : uint8_t { none, r1, r1b, r2, r3, r6 };   // r6 also stands for R7
struct Command {
  uint8_t opcode;
  uint32_t argument;
  Reply reply;
  uint16_t blockBytes = 0, blocks = 0;   // a read of blocks * blockBytes into the DMA buffer
  uint32_t r[4] = {};
};
inline uint8_t replyFlags(Reply r)
{
  switch (r) {
    case Reply::none: return 0x00;
    case Reply::r2: return 0x01 | 0x08;
    case Reply::r3: return 0x02;
    case Reply::r1b: return 0x03 | 0x08 | 0x10;
    default: return 0x02 | 0x08 | 0x10;
  }
}

// block.c CMD_ERRORS: out of range, address, block length, write protection, controller and general error.
constexpr uint32_t kR1Errors = 1u << 31 | 1u << 30 | 1u << 29 | 1u << 26 | 1u << 20 | 1u << 19;
constexpr uint32_t kR1Locked = 1u << 25;
constexpr unsigned kStateTransfer = 4;
constexpr uint32_t kOcrWindow = 3u << 17;   // 2.9 V to 3.1 V: the supply runs at 2.96 V
constexpr uint32_t kOcrHighCapacity = 1u << 30, kOcrSignal18 = 1u << 24, kOcrReady = 1u << 31;

struct CardInfo {
  uint32_t cid[4] = {};
  Csd csd;
  uint32_t rca = 0;
  uint32_t hz = 0;
  Speed speed = Speed::sdr12;
  bool uhs = false, wide = false;
};

template <class Io>
class Host {
  Io &io;
  uint32_t hz = 0;

  void set32(uint32_t reg, uint32_t clear, uint32_t set) { io.w32(reg, (io.r32(reg) & ~clear) | set); }
  void setGcc(uint32_t reg, uint32_t clear, uint32_t set) { io.setGcc(reg, (io.gcc(reg) & ~clear) | set); }

  bool gccWait(uint32_t reg, uint32_t mask, unsigned us)
  {
    for (; io.gcc(reg) & mask; --us) {
      if (!us) return false;
      io.delayUs(1);
    }
    return true;
  }
  // clk-branch.c clk_branch_wait: 200 us.
  bool branchOn(uint32_t reg)
  {
    setGcc(reg, 0, 1);
    return gccWait(reg, kBranchOff, 200);
  }
  // clk_rcg2_shared_floor_ops: root forced on around the update, 500 us each.
  bool setRate(const ClockRate &rate)
  {
    setGcc(kGccRcg, 0, kRcgRootEnable);
    bool ok = gccWait(kGccRcg, kRcgRootOff, 500);
    if (rate.n) {
      io.setGcc(kGccRcg + 0x8, rate.m);
      io.setGcc(kGccRcg + 0xc, ~(rate.n - rate.m) & 0xff);
      io.setGcc(kGccRcg + 0x10, ~rate.n & 0xff);
    }
    setGcc(kGccRcg + 0x4, 0x1fu | 7u << 8 | 3u << 12 | 1u << 20, rate.halfDiv | rate.source << 8 | (rate.n ? 2u << 12 : 0u));
    setGcc(kGccRcg, 0, kRcgUpdate);
    ok = gccWait(kGccRcg, kRcgUpdate, 500) && ok;
    setGcc(kGccRcg, kRcgRootEnable, 0);
    return ok;
  }

  // sdhci_reset: 100 ms.
  bool reset(uint8_t what)
  {
    io.w8(kSoftwareReset, what);
    for (unsigned us = 0; io.r8(kSoftwareReset) & what; us += 10) {
      if (us >= 100000) return false;
      io.delayUs(10);
    }
    return true;
  }

  // sdhci_msm_handle_pwr_irq: takes what the controller asks of the supplies and answers it. `ok`: the supplies are as asked.
  uint32_t answerPower(bool ok)
  {
    const uint32_t asked = io.r32(kPwrStatus) & kPwrAll;
    if (!asked) return 0;
    io.w32(kPwrClear, asked);
    for (unsigned retry = 10; (io.r32(kPwrStatus) & asked) && retry; --retry) {
      io.delayUs(10);
      io.w32(kPwrClear, asked);
    }
    uint32_t answer = kPwrIoOk;
    if (asked & (kPwrBusOn | kPwrBusOff)) answer |= ok ? kPwrBusOk : kPwrBusFail;
    else if (!ok) answer |= kPwrIoFail;
    io.w32(kPwrCtl, answer);
    const bool high = (asked & (kPwrBusOn | kPwrIoHigh)) && !(asked & kPwrIoLow);
    set32(kVendorSpec, kPadSwitch18, high ? 0 : kPadSwitch18);
    return asked;
  }
  // After a write that makes the controller ask for `request` (MSM_PWR_IRQ_TIMEOUT_MS: 5 s): the supplies are set, then it is
  // answered.
  bool supply(uint32_t request, bool on, bool low)
  {
    for (unsigned ms = 0; !(io.r32(kPwrStatus) & request); ++ms) {
      if (ms >= 5000) return false;
      io.sleepMs(1);
    }
    const bool ok = io.rails(on, low);
    answerPower(ok);
    return ok;
  }

  Result errorOf(uint32_t causes) const
  {
    if (causes & kIntCmdTimeout) return Result::noResponse;
    if (causes & kIntCmdCrc) return Result::crc;
    if (causes & kIntDataTimeout) return Result::dataTimeout;
    if (causes & kIntAdma) return Result::dma;
    if (causes & (kIntDataCrc | kIntAutoCmd)) return Result::dataCrc;
    return Result::ok;
  }

  Result issue(Command &c)
  {
    const bool data = c.blocks != 0, usesDat0 = data || c.reply == Reply::r1b;
    if (io.gone()) return Result::gone;
    // sdhci_send_command_retry: 10 ms for the lines to come free. The stop command goes out over a busy data line.
    const uint32_t inhibit = kPresentCmdInhibit | (usesDat0 && c.opcode != 12 ? kPresentDataInhibit : 0);
    for (unsigned us = 0; io.r32(kPresent) & inhibit; us += 10) {
      if (us >= 10000) return Result::stuck;
      io.delayUs(10);
    }
    io.arm();
    uint16_t mode = 0;
    if (data) {
      buildAdma(io.descriptors(), io.bus(), uint32_t(c.blockBytes) * c.blocks);
      io.synced();
      io.w8(kHostControl, uint8_t((io.r8(kHostControl) & ~kCtlDmaMask) | kCtlAdma64));
      io.w32(kAdmaAddress, uint32_t(io.descriptorBus()));
      io.w32(kAdmaAddressHigh, uint32_t(io.descriptorBus() >> 32));
      io.w16(kBlockSize, uint16_t(7u << 12 | c.blockBytes));
      io.w16(kBlockCount, c.blocks);
      mode = kModeDma | kModeCount | kModeRead;
      // SDHCI_QUIRK_MULTIBLOCK_READ_ACMD12: the controller stops a multiple block read itself.
      if (c.blocks > 1) mode |= kModeMulti | kModeAuto12;
    }
    io.w8(kTimeoutControl, 0xf);
    io.w32(kArgument, c.argument);
    io.w16(kTransferMode, mode);
    io.w16(kCommand, uint16_t(c.opcode << 8 | (data ? 0x20 : 0) | replyFlags(c.reply)));

    constexpr uint32_t kSoftwareTimeoutMs = 10000;   // sdhci.c: 10 * HZ, above the controller's own data timeout
    uint32_t causes = io.wait(kIntResponse | kIntErrors, kSoftwareTimeoutMs);
    Result e = errorOf(causes);
    if (e == Result::ok && !(causes & kIntResponse)) e = io.gone() ? Result::gone : Result::stuck;
    if (e == Result::ok) {
      if (c.reply == Reply::r2) {   // the controller drops the CRC byte (sdhci_read_rsp_136)
        for (unsigned i = 0; i < 4; ++i) c.r[i] = io.r32(kResponse + 4 * (3 - i));
        for (unsigned i = 0; i < 4; ++i) c.r[i] = c.r[i] << 8 | (i < 3 ? c.r[i + 1] >> 24 : 0);
      } else if (c.reply != Reply::none) {
        c.r[0] = io.r32(kResponse);
      }
      if (usesDat0) {
        causes = io.wait(kIntDataEnd | kIntErrors, kSoftwareTimeoutMs);
        e = errorOf(causes);
        if (e == Result::ok && !(causes & kIntDataEnd)) e = io.gone() ? Result::gone : Result::stuck;
      }
    }
    if (e != Result::ok) reset(kResetCmd | kResetData);
    return e;
  }

  Result command(uint8_t opcode, uint32_t argument, Reply reply, uint32_t *r = nullptr)
  {
    Command c{opcode, argument, reply};
    const Result e = issue(c);
    if (r) *r = c.r[0];
    if (e == Result::ok && (reply == Reply::r1 || reply == Reply::r1b) && (c.r[0] & kR1Errors)) return Result::card;
    return e;
  }
  Result readRegister(uint8_t opcode, uint32_t argument, uint16_t bytes)
  {
    Command c{opcode, argument, Reply::r1, bytes, 1};
    const Result e = issue(c);
    return e == Result::ok && (c.r[0] & kR1Errors) ? Result::card : e;
  }
  Result application(uint32_t rca, uint8_t opcode, uint32_t argument, Reply reply, uint32_t *r = nullptr)
  {
    const Result e = command(55, rca << 16, Reply::r1);
    return e == Result::ok ? command(opcode, argument, reply, r) : e;
  }

  // sdhci_set_ios and sdhci_msm_set_uhs_signaling: the clock stopped around the change. At 100 MHz and below SDR104 selects no UHS
  // mode in the controller, which then samples on its feedback clock without the DLL.
  bool setTiming(Speed speed, uint32_t rate, bool wide)
  {
    io.w16(kClockControl, uint16_t(io.r16(kClockControl) & ~kClockCardEnable));
    uint8_t control = uint8_t(io.r8(kHostControl) & ~(kCtl4Bit | kCtlHighSpeed));
    if (wide) control |= kCtl4Bit;
    if (speed != Speed::sdr12) control |= kCtlHighSpeed;
    io.w8(kHostControl, control);
    const uint16_t uhs = (io.r16(kHostControl2) & kCtl2Signal18) && speed != Speed::sdr104 ? uint16_t(speed) : 0;
    io.w16(kHostControl2, uint16_t((io.r16(kHostControl2) & ~kCtl2UhsMask) | uhs));
    return setClock(rate);
  }

  // mmc_set_uhs_voltage and mmc_host_set_uhs_voltage after CMD11 was accepted: the card holds the lines low, the clock stops, both
  // sides go to 1.8 V, and the card lets go once the clock runs again.
  Result switchTo18()
  {
    io.sleepMs(1);
    if (io.r32(kPresent) & kPresentDat0) return Result::power;
    io.w16(kClockControl, 0);
    const uint16_t control2 = uint16_t(io.r16(kHostControl2) | kCtl2Signal18);
    io.w16(kHostControl2, control2);
    if (!supply(kPwrIoLow, true, true)) return Result::power;
    io.sleepMs(5);
    if (!(io.r16(kHostControl2) & kCtl2Signal18)) return Result::power;
    io.sleepMs(10);
    if (!setClock(hz)) return Result::clock;
    io.sleepMs(1);
    return io.r32(kPresent) & kPresentDat0 ? Result::ok : Result::power;
  }

  bool cardOn()
  {
    answerPower(true);
    io.w8(kPowerControl, kPowerOn300);
    if (!supply(kPwrBusOn, true, false)) return false;
    io.sleepMs(kPowerDelayMs);
    if (!setTiming(Speed::sdr12, kIdentifyHz, false)) return false;
    io.sleepMs(kPowerDelayMs);
    return true;
  }

  Result openCard(CardInfo &card, bool try18)
  {
    if (!cardOn()) return Result::power;
    command(0, 0, Reply::none);
    io.sleepMs(1);
    uint32_t r = 0;
    // CMD8: 2.7 to 3.6 V and a check pattern; a card older than version 2.00 does not answer.
    const bool v2 = command(8, 0x1aa, Reply::r6, &r) == Result::ok && (r & 0xfff) == 0x1aa;
    const uint32_t ask = kOcrWindow | (v2 ? kOcrHighCapacity | (try18 ? kOcrSignal18 : 0) : 0);
    Result e = Result::ok;
    for (unsigned ms = 0;; ms += 10) {   // sd_ops.c: every 10 ms for 2 s
      if ((e = application(0, 41, ask, Reply::r3, &r)) != Result::ok) return e;
      if (r & kOcrReady) break;
      if (ms >= 2000) return Result::noResponse;
      io.sleepMs(10);
    }
    if ((r & kOcrSignal18) && (ask & kOcrSignal18)) {
      if (command(11, 0, Reply::r1) != Result::ok) return Result::power;
      if ((e = switchTo18()) != Result::ok) return e;
      card.uhs = true;
    }
    Command cid{2, 0, Reply::r2};
    if ((e = issue(cid)) != Result::ok) return e;
    for (unsigned i = 0; i < 4; ++i) card.cid[i] = cid.r[i];
    if ((e = command(3, 0, Reply::r6, &r)) != Result::ok) return e;
    card.rca = r >> 16;
    Command csd{9, card.rca << 16, Reply::r2};
    if ((e = issue(csd)) != Result::ok) return e;
    if (!decodeCsd(csd.r, card.csd)) return Result::unsupported;
    if ((e = command(7, card.rca << 16, Reply::r1b, &r)) != Result::ok) return e;
    if (r & kR1Locked) return Result::locked;
    return configureCard(card);
  }

  Result configureCard(CardInfo &card)
  {
    if (!card.csd.blockAddressed)
      if (const Result e = command(16, kBlock, Reply::r1); e != Result::ok) return e;
    Result e = command(55, card.rca << 16, Reply::r1);
    if (e != Result::ok || (e = readRegister(51, 0, 8)) != Result::ok) return e;
    const uint8_t *data = io.data();
    const bool switches = card.csd.switchClass && (data[0] & 0xf) >= 1;   // SCR: SD_SPEC 1.10 and later
    card.wide = data[1] & 4;                                             // SCR: SD_BUS_WIDTHS
    if (card.uhs && !card.wide) return Result::unsupported;
    uint8_t support = 0;
    if (switches) {
      if ((e = readRegister(6, 0x00ffffff, 64)) != Result::ok) return e;
      support = io.data()[13];
    }
    if (card.wide && (e = application(card.rca, 6, 2, Reply::r1)) != Result::ok) return e;
    card.speed = card.uhs ? pickUhs(support, io.r32(kCaps1) & kCap1Sdr50Tuning) : (support & 2) ? Speed::sdr25 : Speed::sdr12;
    if (!setTiming(Speed::sdr12, kIdentifyHz, card.wide)) return Result::clock;
    if (card.speed != Speed::sdr12) {
      if ((e = readRegister(6, 0x80fffff0u | unsigned(card.speed), 64)) != Result::ok) return e;
      if ((io.data()[16] & 0xf) != unsigned(card.speed)) card.speed = Speed::sdr12;   // refused: the card stays in its default
    }
    card.hz = uhsHz(card.speed);
    return setTiming(card.speed, card.hz, card.wide) ? Result::ok : Result::clock;
  }

public:
  static constexpr unsigned kPowerDelayMs = 100;   // baldur-storage.dtsi post-power-on-delay-ms
  explicit Host(Io &i) : io(i) {}

  bool setClock(uint32_t rate)
  {
    io.w16(kClockControl, 0);
    hz = rate;
    bool ok = false;
    for (const ClockRate &r : kRates)
      if (r.hz == rate) ok = setRate(r);
    if (!ok) return false;
    io.w16(kClockControl, kClockIntEnable);
    for (unsigned us = 0; !(io.r16(kClockControl) & kClockStable); us += 10) {   // sdhci_enable_clk: 150 ms
      if (us >= 150000) return false;
      io.delayUs(10);
    }
    io.w16(kClockControl, kClockIntEnable | kClockCardEnable);
    return true;
  }

  // The controller from any state to ready for a card: sdhci_msm_probe.
  Result start()
  {
    if (!(io.gcc(kGccGpll0Mode) & kPllLocked)) return Result::clock;
    setGcc(kGccReset, 0, 1);
    io.delayUs(200);
    setGcc(kGccReset, 1, 0);
    io.delayUs(200);
    if (!branchOn(kGccAhb) || !setRate(kRates[0]) || !branchOn(kGccApps)) return Result::clock;
    io.w32(kSignalEnable, 0);
    io.w32(kVendorSpec, kVendorSpecReset);
    const uint32_t caps = io.r32(kCaps);
    if ((io.r16(kHostVersion) & 0xff) < 2 || !(caps & kCapAdma2) || !(caps & kCap64Bit)) return Result::unsupported;
    io.w32(kVendorCaps0, caps | kCap300 | kCap8Bit);
    answerPower(true);
    io.w32(kPwrMask, kPwrAll);
    if (!reset(kResetAll)) return Result::stuck;
    // Both I/O levels are available, so the pads follow the supply (sdhci_msm_set_regulator_caps, msm_hc_select_default).
    set32(kVendorSpec3, kPwrsaveDll, 0);
    set32(kVendorSpec, kMclkSelMask | kHcSelectInEnable | kHcSelectInMask, kMclkSelDefault | kPadSwitchEnable);
    set32(kDllConfig, 0, kDllReset);
    set32(kDllConfig, 0, kDllPowerDown);
    io.w32(kIntStatus, 0xffffffff);
    io.w32(kIntEnable, kIntUsed);
    io.w32(kSignalEnable, kIntUsed);
    return Result::ok;
  }

  // The card's supplies off, then the controller's clocks. Safe after a start() or open() that failed part way, not before start().
  void stop()
  {
    if (io.gcc(kGccAhb) & kBranchOff) {
      io.rails(false, false);
      return;
    }
    reset(kResetCmd | kResetData);
    io.w32(kSignalEnable, 0);
    io.w16(kClockControl, 0);
    const bool powered = io.r8(kPowerControl) & 1;
    io.w8(kPowerControl, 0);
    if (!powered || !supply(kPwrBusOff, false, false)) io.rails(false, false);
    reset(kResetAll);
    setRate(kRates[0]);
    setGcc(kGccApps, 1, 0);
    setGcc(kGccAhb, 1, 0);
  }

  // Identifies the card; leaves it selected at its final clock. When the switch to 1.8 V fails the card is powered off and opened
  // again at 3 V (mmc_sd_get_cid).
  Result open(CardInfo &card)
  {
    card = CardInfo();
    Result e = openCard(card, true);
    if (e != Result::power || io.gone()) return e;
    stop();
    if ((e = start()) != Result::ok) return e;
    card = CardInfo();
    return openCard(card, false);
  }

  // `blocks` (at most kMaxBytes / kBlock) into the DMA buffer. A failed read is tried again after the card is back in its transfer
  // state, MMC_MAX_RETRIES (5) times.
  Result read(const CardInfo &card, uint64_t block, uint16_t blocks)
  {
    Result e = Result::ok;
    for (unsigned attempt = 0; attempt <= 5; ++attempt) {
      Command c{uint8_t(blocks > 1 ? 18 : 17), uint32_t(card.csd.blockAddressed ? block : block * kBlock), Reply::r1, kBlock, blocks};
      e = issue(c);
      if (e == Result::ok && (c.r[0] & kR1Errors)) e = Result::card;
      if (e == Result::ok || e == Result::gone) return e;
      uint32_t status = 0;
      if (command(13, card.rca << 16, Reply::r1, &status) != Result::ok || ((status >> 9) & 0xf) != kStateTransfer)
        command(12, 0, Reply::r1b);
    }
    return io.gone() ? Result::gone : e;
  }
};

}  // namespace sm8750sdhc
