// SPDX-License-Identifier: BSD-2-Clause-Patent
// The controller engine against a model of SDCC5 and of an SD card: the power handshake, identification, the bus mode chosen, reads
// and what happens when a card misbehaves or is pulled.
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "SdhcHost.h"
using namespace sm8750sdhc;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void setBits(uint32_t r[4], unsigned start, unsigned size, uint32_t v)
{
  for (unsigned i = 0; i < size; ++i) {
    uint32_t &w = r[3 - (start + i) / 32];
    const uint32_t bit = 1u << ((start + i) % 32);
    w = (v >> i & 1) ? w | bit : w & ~bit;
  }
}

struct CardModel {
  bool v2 = true, highCapacity = true, accepts18 = true, releases18 = true, locked = false;
  uint8_t modes = 0x0f;   // CMD6 support: SDR12, SDR25, SDR50, SDR104
  uint32_t cSize = 0xffff;
  // state
  bool app = false, low = false, holdsDat0 = false;
  unsigned state = 0, ready = 2;
  int failReads = 0;
  uint32_t stuckIn = 0;
};

struct Model {
  std::map<uint32_t, uint32_t> reg, clk;
  std::vector<uint8_t> dma = std::vector<uint8_t>(kMaxBytes), table = std::vector<uint8_t>(kMaxDescriptors * kDescriptorBytes);
  CardModel card;
  std::vector<std::string> log;
  std::vector<uint8_t> commands;
  uint32_t causes = 0, clockHz = 0;
  bool railOn = false, railLow = false, pulled = false, railsFail = false, silentPower = false;
  int pullAtRead = -1;
  uint64_t lastBlock = 0;

  Model()
  {
    clk[kGccGpll0Mode] = kPllLocked;
    clk[kGccAhb] = clk[kGccApps] = clk[kGccRcg] = 1u << 31;
    reg[kCaps] = kCapAdma2 | kCap64Bit;
    reg[kPresent] = kPresentDat0;
  }
  // controller registers, byte addressed in 32-bit words
  uint32_t r32(uint32_t o) { CHECK(!(clk[kGccAhb] & kBranchOff)); return o == kIntStatus ? causes : reg[o & ~3u]; }
  uint16_t r16(uint32_t o) { return o == kHostVersion ? 2 : uint16_t(r32(o & ~3u) >> (8 * (o & 2))); }
  uint8_t r8(uint32_t o) { return uint8_t(r32(o & ~3u) >> (8 * (o & 3))); }
  void put(uint32_t o, uint32_t v, unsigned bytes)
  {
    CHECK(!(clk[kGccAhb] & kBranchOff));
    const uint32_t mask = (bytes == 4 ? ~0u : (1u << (8 * bytes)) - 1) << (8 * (o & 3));
    uint32_t &w = reg[o & ~3u];
    w = (w & ~mask) | ((v << (8 * (o & 3))) & mask);
  }
  void ask(uint32_t what) { if (!silentPower) reg[kPwrStatus] |= what; }
  void w32(uint32_t o, uint32_t v)
  {
    if (o == kPwrClear) { reg[kPwrStatus] &= ~v; return; }
    if (o == kPwrCtl) {
      if (v & kPwrBusOk) log.push_back(railOn ? "bus-on-ack" : "bus-off-ack");
      else if (v & kPwrIoOk) log.push_back(railLow ? "io-low-ack" : "io-ack");
    }
    put(o, v, 4);
  }
  void w8(uint32_t o, uint8_t v)
  {
    if (o == kSoftwareReset) { if (v & kResetAll) { reg[kHostControl & ~3u] = 0; reg[kHostControl2 & ~3u] = 0; } return; }
    if (o == kPowerControl && (v & 1) != (r8(o) & 1)) ask(v & 1 ? kPwrBusOn : kPwrBusOff);
    put(o, v, 1);
  }
  void w16(uint32_t o, uint16_t v)
  {
    if (o == kClockControl) {
      if (v & kClockIntEnable) v |= kClockStable;
      put(o, v, 2);
      // The card lets DAT0 go once it sees the clock at 1.8 V.
      if ((v & kClockCardEnable) && card.holdsDat0 && railLow && card.releases18) { card.holdsDat0 = false; reg[kPresent] |= kPresentDat0; }
      return;
    }
    if (o == kHostControl2 && ((v ^ r16(o)) & kCtl2Signal18)) ask(v & kCtl2Signal18 ? kPwrIoLow : kPwrIoHigh);
    put(o, v, 2);
    if (o == kCommand) execute(uint8_t(v >> 8), v);
  }
  uint32_t gcc(uint32_t o) { return clk[o]; }
  void setGcc(uint32_t o, uint32_t v)
  {
    if (o == kGccAhb || o == kGccApps) v = (v & 1) ? 1 : 1u << 31;
    if (o == kGccRcg) {
      if (v & kRcgUpdate) {
        const uint32_t cfg = clk[kGccRcg + 4], source = cfg >> 8 & 7, half = cfg & 0x1f;
        const double in = source == 0 ? 19.2e6 : source == 6 ? 300e6 : 0;
        double hz = in * 2 / (half + 1);
        if (cfg >> 12 & 3) hz = hz * clk[kGccRcg + 8] / (((~clk[kGccRcg + 0xc]) & 0xff) + clk[kGccRcg + 8]);
        clockHz = uint32_t(hz + 0.5);
        v &= ~kRcgUpdate;
      }
      v = v & kRcgRootEnable ? v & ~kRcgRootOff : v;
    }
    clk[o] = v;
  }
  void delayUs(unsigned) {}
  void sleepMs(unsigned) {}
  bool rails(bool on, bool low)
  {
    if (railsFail) return false;
    railOn = on;
    railLow = on && low;
    log.push_back(!on ? "rail-off" : low ? "rail-1.8" : "rail-3.0");
    if (!on) { const CardModel keep = card; card = CardModel(); card.v2 = keep.v2; card.highCapacity = keep.highCapacity;
      card.accepts18 = keep.accepts18; card.releases18 = keep.releases18; card.locked = keep.locked; card.modes = keep.modes;
      card.cSize = keep.cSize; reg[kPresent] |= kPresentDat0; }
    return true;
  }
  void arm() { causes = 0; }
  uint32_t wait(uint32_t mask, unsigned) { return !pulled && (causes & mask) ? causes : 0; }
  bool gone() { return pulled; }
  uint8_t *data() { return dma.data(); }
  uint8_t *descriptors() { return table.data(); }
  uint64_t bus() { return 0x9c0000000ull; }
  uint64_t descriptorBus() { return 0x9c0080000ull; }
  void synced() {}

  uint32_t described()   // the bytes the table covers, checking its addresses
  {
    CHECK((r8(kHostControl) & kCtlDmaMask) == kCtlAdma64);
    CHECK(reg[kAdmaAddress] == 0xc0080000u && reg[kAdmaAddressHigh] == 9);
    uint32_t total = 0;
    for (const uint8_t *d = table.data();; d += kDescriptorBytes) {
      if ((d[0] & 0x30) == 0) { CHECK(d[0] == 3); return total; }
      uint64_t at = 0;
      for (unsigned i = 0; i < 8; ++i) at |= uint64_t(d[4 + i]) << (8 * i);
      CHECK(d[0] == 0x21 && at == bus() + total);
      const uint32_t n = d[2] | d[3] << 8;
      total += n ? n : 65536;
      if (total > kMaxBytes) { CHECK(!"table without an end"); return total; }
    }
  }
  void execute(uint8_t op, uint16_t word)
  {
    const uint32_t arg = reg[kArgument];
    const bool app = card.app;
    card.app = false;
    commands.push_back(op);
    if (op < 4 || op == 41) CHECK(clockHz == kIdentifyHz);
    if (!railOn || !(r16(kClockControl) & kClockCardEnable)) { causes |= kIntCmdTimeout; return; }
    uint32_t r1 = card.state << 9 | 1u << 8, r[4] = {};
    auto reply = [&](uint32_t v) { reg[kResponse] = v; causes |= kIntResponse; };
    auto long136 = [&] { for (unsigned i = 0; i < 4; ++i) reg[kResponse + 4 * (3 - i)] = (i ? r[i - 1] << 24 : 0) | r[i] >> 8; causes |= kIntResponse; };
    auto payload = [&](const uint8_t *p, size_t n) { CHECK(word & 0x20); CHECK(described() == n); std::memcpy(dma.data(), p, n); reply(r1); causes |= kIntDataEnd; };
    if (app && op == 41) {
      if (!card.v2) CHECK(!(arg & (kOcrHighCapacity | kOcrSignal18)));
      if (card.ready) { --card.ready; return reply(0x00ff8000); }
      card.state = 1;
      return reply(kOcrReady | 0x00ff8000 | (card.highCapacity && card.v2 ? kOcrHighCapacity : 0) |
                   (card.accepts18 && card.v2 ? arg & kOcrSignal18 : 0));
    }
    if (app && op == 6) { CHECK(arg == 2); return reply(r1); }
    if (app && op == 51) { const uint8_t scr[8] = {0x02, 0x05}; return payload(scr, 8); }
    switch (op) {
      case 0: card.state = 0; causes |= kIntResponse; return;
      case 8: if (card.v2) return reply(arg); causes |= kIntCmdTimeout; return;
      case 55: card.app = true; return reply(r1 | 1u << 5);
      case 11: card.holdsDat0 = true; reg[kPresent] &= ~kPresentDat0; return reply(r1);
      case 2: setBits(r, 120, 8, 3); for (int i = 0; i < 5; ++i) setBits(r, 96 - 8 * i, 8, uint32_t("SD64 "[i])); card.state = 2; return long136();
      case 3: card.state = 3; return reply(0xb3680500);
      case 9:
        CHECK(arg == 0xb3680000u);
        setBits(r, 84, 12, 0x5b5);
        if (card.highCapacity) { setBits(r, 126, 2, 1); setBits(r, 48, 22, card.cSize); setBits(r, 80, 4, 9); }
        else { setBits(r, 62, 12, 0xeff); setBits(r, 47, 3, 7); setBits(r, 80, 4, 10); }
        return long136();
      case 7: card.state = 4; causes |= kIntDataEnd; return reply(r1 | (card.locked ? kR1Locked : 0));
      case 16: CHECK(!card.highCapacity && arg == 512); return reply(r1);
      case 6: {
        uint8_t status[64] = {};
        status[13] = card.low || railLow ? card.modes : card.modes & 3;
        const unsigned f = arg & 0xf;
        status[16] = f == 0xf ? 0 : (status[13] >> f & 1) ? uint8_t(f) : 0xf;
        return payload(status, 64);
      }
      case 13: return reply(r1);
      case 12: card.state = 4; causes |= kIntDataEnd; return reply(r1);
      case 17: case 18: {
        CHECK(card.state == 4);
        CHECK(op == 17 ? r16(kBlockCount) == 1 : r16(kBlockCount) > 1);
        CHECK(!!(r16(kTransferMode) & kModeAuto12) == (op == 18) && (r16(kTransferMode) & (kModeDma | kModeRead)) == (kModeDma | kModeRead));
        CHECK((r16(kBlockSize) & 0xfff) == 512 && described() == 512u * r16(kBlockCount));
        lastBlock = card.highCapacity ? arg : arg / 512;
        if (!card.highCapacity) CHECK(arg % 512 == 0);
        if (pullAtRead-- == 0) { pulled = true; return; }
        reply(r1);
        if (card.failReads) { --card.failReads; card.state = 5; causes |= 1u << 21; return; }
        std::memset(dma.data(), int(lastBlock & 0xff), described());
        causes |= kIntDataEnd;
        return;
      }
      default: CHECK(!"unexpected command"); causes |= kIntCmdTimeout;
    }
  }
};

static unsigned count(const Model &m, uint8_t op)
{
  unsigned n = 0;
  for (uint8_t c : m.commands) n += c == op;
  return n;
}
static size_t at(const Model &m, const char *what)
{
  for (size_t i = 0; i < m.log.size(); ++i) if (m.log[i] == what) return i;
  return ~size_t(0);
}

int main()
{
  {   // An SDXC card with SDR104: 1.8 V, four lines, 100 MHz and never faster; the supply moves before the controller is answered.
    Model m; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
    char name[6]; cidName(c.cid, name);
    CHECK(!std::strcmp(name, "SD64") && c.rca == 0xb368);
    CHECK(c.uhs && c.wide && c.speed == Speed::sdr104 && c.hz == 100000000 && m.clockHz == 100000000);
    CHECK(c.csd.blocks == 65536ull * 1024 && c.csd.blockAddressed);
    CHECK((m.r16(kHostControl2) & kCtl2UhsMask) == 0 && (m.r16(kHostControl2) & kCtl2Signal18));
    CHECK((m.r8(kHostControl) & (kCtl4Bit | kCtlHighSpeed)) == (kCtl4Bit | kCtlHighSpeed));
    CHECK((m.reg[kDllConfig] & (kDllReset | kDllPowerDown)) == (kDllReset | kDllPowerDown));
    CHECK(m.reg[kVendorSpec] & kPadSwitch18);
    CHECK(at(m, "rail-3.0") < at(m, "bus-on-ack") && at(m, "rail-1.8") < at(m, "io-low-ack") && at(m, "io-low-ack") != ~size_t(0));
    CHECK(!count(m, 24) && !count(m, 25));   // nothing here ever writes to a card
    CHECK(h.read(c, 0x01234567, 1024) == Result::ok && m.lastBlock == 0x01234567 && m.dma[kMaxBytes - 1] == 0x67);
    CHECK(h.read(c, 9, 1) == Result::ok && m.commands.back() == 17);
    h.stop();
    CHECK(!m.railOn && (m.clk[kGccAhb] & kBranchOff) && (m.clk[kGccApps] & kBranchOff));
    h.stop();   // again with the clocks off: no register is touched (the model checks)
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
  }
  {   // SDR50 where the host needs no tuning for it, else SDR25.
    Model m; m.card.modes = 7; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok && c.speed == Speed::sdr50 && m.clockHz == 100000000);
    CHECK((m.r16(kHostControl2) & kCtl2UhsMask) == 2);
    Model t; t.card.modes = 7; t.reg[kCaps1] = kCap1Sdr50Tuning; Host<Model> g(t);
    CHECK(g.start() == Result::ok && g.open(c) == Result::ok && c.speed == Speed::sdr25 && t.clockHz == 50000000);
  }
  {   // A card that never lets DAT0 go at 1.8 V is powered off and used at 3 V.
    Model m; m.card.releases18 = false; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
    CHECK(!c.uhs && c.speed == Speed::sdr25 && m.clockHz == 50000000 && !m.railLow && at(m, "rail-off") != ~size_t(0) && count(m, 11) == 1);
    CHECK(!(m.reg[kVendorSpec] & kPadSwitch18));
  }
  {   // SDSC before version 2.00: no CMD8 answer, byte addresses, a 1024-byte read block length.
    Model m; m.card.v2 = m.card.highCapacity = false; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
    CHECK(!c.csd.blockAddressed && c.csd.blocks == 3840ull * 512 * 2 && count(m, 16) == 1);
    CHECK(h.read(c, 100, 8) == Result::ok && m.lastBlock == 100);
  }
  {   // Data CRC errors: the card is stopped and the read tried again; it gives up after six attempts.
    Model m; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
    m.card.failReads = 2;
    CHECK(h.read(c, 5, 16) == Result::ok && count(m, 18) == 3 && count(m, 12) == 2);
    m.card.failReads = 100;
    CHECK(h.read(c, 5, 16) == Result::dataCrc && count(m, 18) == 9);
  }
  {   // Pulled during a read: one attempt, reported as such, and the slot can be shut down.
    Model m; Host<Model> h(m); CardInfo c;
    CHECK(h.start() == Result::ok && h.open(c) == Result::ok);
    m.pullAtRead = 0;
    CHECK(h.read(c, 5, 16) == Result::gone && count(m, 18) == 1);
    CHECK(h.read(c, 5, 16) == Result::gone && count(m, 18) == 1);
    h.stop();
    CHECK(!m.railOn);
  }
  {   // What cannot work is refused, not half brought up.
    CardInfo c;
    Model locked; locked.card.locked = true; Host<Model> a(locked);
    CHECK(a.start() == Result::ok && a.open(c) == Result::locked);
    Model narrow; narrow.reg[kCaps] = kCapAdma2; Host<Model> b(narrow);
    CHECK(b.start() == Result::unsupported);
    Model pll; pll.clk[kGccGpll0Mode] = 0; Host<Model> d(pll);
    CHECK(d.start() == Result::clock && (pll.clk[kGccAhb] & kBranchOff));
    Model dead; dead.railsFail = true; Host<Model> e(dead);
    CHECK(e.start() == Result::ok && e.open(c) == Result::power && !count(dead, 0));
    Model mute; mute.silentPower = true; Host<Model> f(mute);
    CHECK(f.start() == Result::ok && f.open(c) == Result::power && !mute.railOn);
    Model slow; slow.card.ready = 100000; Host<Model> g(slow);
    CHECK(g.start() == Result::ok && g.open(c) == Result::noResponse);
  }
  {   // CSD: the largest version 2 card, a small version 1 card, protection bits, and SDUC.
    uint32_t r[4] = {}; Csd csd;
    setBits(r, 126, 2, 1); setBits(r, 48, 22, 0x3fffff);
    CHECK(decodeCsd(r, csd) && csd.blocks == 1ull << 32 && !csd.writeProtected);
    setBits(r, 13, 1, 1);
    CHECK(decodeCsd(r, csd) && csd.writeProtected);
    uint32_t v1[4] = {}; setBits(v1, 62, 12, 0xf1f); setBits(v1, 47, 3, 4); setBits(v1, 80, 4, 9);
    CHECK(decodeCsd(v1, csd) && csd.blocks == 0xf20ull * 64 && !csd.blockAddressed);
    setBits(r, 126, 2, 2);
    CHECK(!decodeCsd(r, csd));
  }
  std::printf("sdhc_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
