// SPDX-License-Identifier: BSD-2-Clause-Patent
// The camera's session and live stream against a model of the SM8850 blocks they drive. The model refuses what the hardware would
// hang on or drop: a CAMCC access without its votes and AHB, TITAN_TOP raised without the multimedia NoC's vote, a CAMSS access
// without its power and clock, a sensor without rails, reset or MCLK, and a write master address outside the SMMU window.
#include "CameraBin.h"
#include "CameraLease.h"
#include "CameraStream.h"
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <map>
#include <set>
#include <string>
#include <vector>
using namespace sm8750camera;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

struct Model {
  // what a test bends
  bool noSensor = false, noFrames = false, noSof = false, strayWrite = false, pllDead = false, padForeign = false, hang = false;
  uint16_t wrongId = 0;
  unsigned cancelAfter = 6;
  uint32_t light = 40;            // the scene: raw above black per 1000 exposure x gain (in 1x) units

  struct SmmuGuard { bool held = true; explicit SmmuGuard(Model &) {} };
  std::map<uint64_t, uint32_t> reg;
  std::map<uint16_t, std::map<uint8_t, uint8_t>> pads;
  std::map<std::string, uint32_t> railOn, railMv;
  std::vector<std::string> votes;
  bool mm1 = false, domains = false;
  uint64_t us = 0;
  unsigned refused = 0, delivered = 0, maxFrames = 0;
  std::vector<uint64_t> sequences;
  std::vector<uint8_t> arena;
  alignas(4096) uint64_t tables[1024];
  bool dmaBusy = false;
  // the CCI and the sensor behind it
  std::vector<uint32_t> queue[2][2];
  std::vector<uint8_t> readBack;
  uint16_t sensorReg = 0;
  std::map<uint16_t, uint8_t> sensor;
  // the frame engine
  uint64_t frameStart = 0; bool inFrame = false, armed = false; uint32_t latched = 0;
  const BoardSensor *board = &kBoardSensors[0];
  const SensorFacts *facts = &kSensors[0];

  Model()
  {
    reg[kSmmu + iova::kIdr0] = iova::kIdr0S1ts | 16; reg[kSmmu + iova::kIdr1] = 6u << 28 | 90; reg[kSmmu + iova::kIdr2] = iova::kIdr2Ptfs4k | 5u << 4;
    reg[kGcc + kGccCameraHfAxi] = kCbcrHwCtl | kCbcrClkOff; reg[kGcc + kGccCameraAhb] = reg[kGcc + kGccCameraXo] = kCbcrClkOff;
    reg[kCamCc + kGdscTitanTop] = kGdscCollapse; reg[kCamCc + kGdscTitanTop + 4] = kGdscCfgDownDone;
    for (const BoardSensor &b : kBoardSensors) { pads[b.resetPpid][0x46] = 0; pads[b.mclkPpid][0x44] = 0x01; }
  }
  void select(Sensor w) { board = &kBoardSensors[unsigned(w)]; facts = &kSensors[unsigned(w)]; }

  static void vsay(const char *f, va_list a) { if (std::getenv("CAMERA_TRACE")) { std::vprintf(f, a); std::puts(""); } }
  void note(const char *f, ...) __attribute__((format(printf, 2, 3))) { va_list a; va_start(a, f); vsay(f, a); va_end(a); if (!strncmp(f, "REFUSED", 7)) ++refused; }
  void step(int, const char *w) { note("%s", w); }
  void udelay(unsigned n) { us += n; tick(); }
  void msleep(unsigned n) { us += n * 1000ull; tick(); }
  uint64_t nowUs() { return us; }
  uint64_t hostTicks() { return us * 24; }
  bool gccLock(bool) { return true; }
  bool liveCancelled() { return delivered >= cancelAfter; }
  void cacheClean(const void *, uint64_t) {}
  void cacheInvalidate(const void *, uint64_t) {}

  // ---- power
  int mmBus(bool on)
  {
    CHECK(!titan());              // 0116: a vote moved under a powered TITAN_TOP never completes
    mm1 = on; return 0;
  }
  int mmRails(bool on) { if (!on) CHECK(!titan()); domains = on; return 0; }
  int vrm(const char *n, const VrmCmd *c, unsigned k)
  {
    for (unsigned i = 0; i < k; ++i) { if (c[i].reg == kVrmEnable) railOn[n] = c[i].value; if (c[i].reg == kVrmVoltage) railMv[n] = c[i].value; }
    votes.push_back(std::string(n) + (c[k - 1].value ? "+" : "-"));
    return 0;
  }
  bool padOpen(uint16_t p) { return !padForeign && pads.count(p); }
  bool padRead(uint16_t p, uint8_t r, uint8_t &v) { v = pads[p][r]; return true; }
  bool padUpdate(uint16_t p, uint8_t r, uint8_t m, uint8_t v)
  {
    uint8_t &x = pads[p][r]; x = uint8_t((x & ~m) | (v & m));
    return true;
  }
  bool padHigh(uint16_t p) { auto &x = pads[p]; return (x[0x46] & 0x80) && (x[0x40] & 3) == 1 && (x[0x44] & 0x80); }
  bool sensorPowered()
  {
    for (unsigned i = 0; i < board->rails; ++i) if (!railOn[board->rail[i].cmdDb] || railMv[board->rail[i].cmdDb] != board->rail[i].mv) return false;
    auto &m = pads[board->mclkPpid];
    return padHigh(board->resetPpid) && railOn[kMclkCmdDb] && (m[0x46] & 0x80) && (m[0x44] & 0x8f) == kPadFunc2 && (m[0x40] & 3) == 1;
  }
  bool on(uint64_t pa) { return (reg[pa] & kCbcrEnable) != 0; }
  bool titan() { return (reg[kCamCc + kGdscTitanTop] & kGdscPwrOn) != 0; }
  bool camcc(uint64_t pa) { return pa >= kCamCc && pa < kCamCc + 0x27000; }
  bool pll() { return (reg[kCamCc] & (kPllLockDet | kPllOutctrl)) == (kPllLockDet | kPllOutctrl) && (reg[kCamCc + kPllUserCtl] & 7) == 7; }
  bool camssClocked() { return titan() && on(kCamCc + kCcCamTopAhb) && on(kCamCc + 0x2119c) && on(kCamCc + 0x2115c) && on(kCamCc + 0x21188); }
  void reach(uint64_t pa)
  {
    if (camcc(pa)) CHECK(mm1 && domains && on(kGcc + kGccCameraAhb) && on(kGcc + kGccCameraXo));
    for (unsigned n = 0; n < 3; ++n)
      if (pa >= cciBase(n) && pa < cciBase(n) + 0x1000) CHECK(titan() && on(kCamCc + kCcCamTopAhb) && on(kCamCc + cciBranch(n)));
    if ((pa >= kCsidLite0 && pa < kCsidLite0 + 0x4000) || (pa >= kTfeLite0 && pa < kTfeLite0 + 0x1300)) CHECK(camssClocked());
    if (pa >= csiphyBase(0) && pa < csiphyBase(6)) CHECK(titan() && on(kCamCc + csiphyBranch(board->phy)) && on(kCamCc + csiTimerBranch(board->phy)));
  }

  uint32_t rd(uint64_t pa)
  {
    reach(pa); tick();
    const unsigned c = board->cci, m = board->master; const uint64_t b = cciBase(c);
    if (pa == b + cciCurCount(m, 0)) return uint32_t(queue[m][0].size());
    if (pa == b + cciCurCount(m, 1)) return uint32_t(queue[m][1].size());
    if (pa == b + cciReadLevel(m)) return uint32_t(readBack.size() / 4);
    if (pa == b + cciReadData(m)) {
      CHECK(readBack.size() >= 4); uint32_t v = 0;
      for (unsigned i = 0; i < 4; ++i) v |= uint32_t(readBack[i]) << (8 * i);
      readBack.erase(readBack.begin(), readBack.begin() + 4); return v;
    }
    return reg[pa];
  }
  void wr(uint64_t pa, uint32_t v)
  {
    reach(pa);
    if (camcc(pa) || (pa >= kGcc && pa < kGcc + 0x30000)) return clock(pa, v);
    const unsigned m = board->master; const uint64_t b = cciBase(board->cci);
    if (pa == b + kCciResetCmd) { reg[b + kCciIrqStatus] |= kCciRstDone; return; }
    if (pa == b + kCciHaltReq) { reg[b + kCciIrqStatus] |= cciHaltAck(m); queue[m][0].clear(); queue[m][1].clear(); return; }
    if (pa == b + kCciIrqClear) { reg[b + kCciIrqStatus] &= ~v; return; }
    for (unsigned q = 0; q < 2; ++q) if (pa == b + cciLoad(m, q)) { queue[m][q].push_back(v); return; }
    if (pa == b + kCciQueueStart) return cciRun(v);
    if (pa == kCsidLite0 + kCsidRstCmd) { if (!hang) reg[kCsidLite0 + kCsidTopStatus] |= kCsidRstDone; armed = false; return; }
    struct Clear { uint32_t clear, status; };
    for (Clear x : {Clear{kCsidTopClear, kCsidTopStatus}, {kCsidBufClear, kCsidBufStatus}, {kCsidRxClear, kCsidRxStatus}, {kCsidRdiClear, kCsidRdiStatus}})
      if (pa == kCsidLite0 + x.clear) { reg[kCsidLite0 + x.status] &= ~v; return; }
    if (pa == kCsidLite0 + kCsidAupCmd) CHECK(v == kCsidRdi0);
    if (pa == kCsidLite0 + kCsidRupAupSet && reg[kCsidLite0 + kCsidAupCmd]) {
      reg[kCsidLite0 + kCsidAupCmd] = 0; latched = reg[kTfeLite0 + kWm0 + kWmImageAddr]; armed = true;
    }
    if (pa >= kSmmu + 0x800 && pa < kSmmu + 0x900) CHECK(!(v >> 31) || (v & 0xffff) == kCamStream);
    reg[pa] = v;
  }
  void clock(uint64_t pa, uint32_t v)
  {
    const uint32_t off = uint32_t(pa - kCamCc);
    if (pa == kCamCc + kGdscTitanTop) {
      if (!(v & kGdscCollapse)) { CHECK(mm1); v |= kGdscPwrOn; reg[pa + 4] = kGdscCfgUpDone; }
      else { v &= ~kGdscPwrOn; reg[pa + 4] = kGdscCfgDownDone; }
    } else if (camcc(pa) && off < 0x1000) {
      if (off == kPllOpmode && (v & 1) && (reg[kCamCc] & kPllResetN) && !pllDead) { reg[kCamCc] |= kPllLockDet; }
      if (off == kPllOpmode && !(v & 1)) reg[kCamCc] &= ~kPllLockDet;
      if (off == 0) v = (v & ~kPllLockDet) | (reg[pa] & kPllLockDet);
    } else {
      bool rcg = false;
      for (const Rcg &r : kRcgs) rcg = rcg || off == (r.off ? r.off : csiTimerRcg(board->phy));
      rcg = rcg || off == cciRcg(board->cci);
      bool cfg = false;
      for (const Rcg &r : kRcgs) cfg = cfg || off == (r.off ? r.off : csiTimerRcg(board->phy)) + 4;
      cfg = cfg || off == cciRcg(board->cci) + 4;
      if (camcc(pa) && rcg) v &= ~(kRcgUpdate | kRcgRootOff);
      else if (camcc(pa) && cfg) CHECK(!((v >> 8) & 7) || pll());   // no source is chosen before it runs
      else v = (v & kCbcrEnable) ? v & ~kCbcrClkOff : v | kCbcrClkOff;
    }
    reg[pa] = v;
  }

  // ---- the CCI's queues, and the sensor
  void cciRun(uint32_t start)
  {
    const unsigned m = board->master, q = start == 1u << (2 * m) ? 0 : 1;
    CHECK(start == 1u << (2 * m + q));
    const uint64_t b = cciBase(board->cci);
    std::vector<uint32_t> w; w.swap(queue[m][q]);
    CHECK(!w.empty() && w.size() <= (q ? 16u : 64u) && (w[0] & 15) == kCciSetParam);
    CHECK((reg[tlmmCfg(board->sda)] & kTlmmPadMask) == kTlmmCciPad && (reg[tlmmCfg(board->scl)] & kTlmmPadMask) == kTlmmCciPad);
    const unsigned address = (w[0] >> 4) & 0x7f;
    if (noSensor || address != board->address || !sensorPowered()) { reg[b + kCciIrqStatus] |= cciNack(m, q); return; }
    if (q == 0) {
      const unsigned n = (w[1] >> 4) & 0xf; std::vector<uint8_t> bytes;
      for (unsigned i = 1; i <= n; ++i) bytes.push_back(uint8_t(w[1 + i / 4] >> (8 * (i % 4))));
      CHECK(n >= 2); sensorReg = uint16_t(bytes[0] << 8 | bytes[1]);
      for (unsigned i = 2; i < n; ++i) sensor[uint16_t(sensorReg + i - 2)] = bytes[i];
      reg[b + kCciIrqStatus] |= cciQReport(m, 0);
    } else {
      const unsigned n = (w[1] >> 4) & 0xfff;
      readBack.assign(1, uint8_t(address << 1 | 1));
      for (unsigned i = 0; i < n; ++i) readBack.push_back(sensorByte(uint16_t(sensorReg + i)));
      while (readBack.size() % 4) readBack.push_back(0);
      reg[b + kCciIrqStatus] |= cciRdDone(m);
    }
  }
  uint8_t sensorByte(uint16_t r)
  {
    const uint16_t id = wrongId ? wrongId : facts->idSwapped;
    if (r == facts->idReg) return uint8_t(id >> 8);
    if (r == facts->idReg + 1) return uint8_t(id);
    if (r == 0x0005) return streaming() ? 7 : 0xff;
    return sensor[r];
  }
  bool streaming() { return sensor[kRegStream] == 1; }

  // ---- one frame each 33.3 ms: SOF, then the write through the SMMU window and BUF_DONE 32 ms later
  void tick()
  {
    const bool run = streaming() && !noFrames && sensorPowered() && reg[kCsidLite0 + kCsidRdiCtrl] == 1 &&
                     (reg[kCsidLite0 + kCsidRdiCfg0] & kRdiCfg0Enable) && (reg[kTfeLite0 + kWm0 + kWmCfg] & kWmEnable) &&
                     reg[csiphyBase(board->phy) + kCsiphyCommon + 4 * 5] == kCsiphyLanes && pll();
    if (!run) { inFrame = false; frameStart = us; return; }
    if (!inFrame && us >= frameStart) {
      inFrame = armed; armed = false;
      if (!noSof) reg[kCsidLite0 + kCsidRdiStatus] |= kRdiInputSof;
      if (!inFrame) { frameStart += 33333; return; }
    }
    if (inFrame && us >= frameStart + 32000) {
      writeFrame(); reg[kCsidLite0 + kCsidBufStatus] |= kCsidBufRdi0; reg[kCsidLite0 + kCsidTopStatus] |= kCsidTopBufDone;
      inFrame = false; frameStart += 33333; ++maxFrames;
    }
  }
  uint8_t *translate(uint64_t bus)
  {
    unsigned group = ~0u;
    for (unsigned i = 0; i < 16; ++i) if (reg[kSmmu + iova::smrOffset(i)] == (0x80000000u | kCamStream)) group = i;
    CHECK(group != ~0u);
    const unsigned bank = reg[kSmmu + iova::s2crOffset(group)];
    CHECK(bank < 90 && !iova::bankReserved(bank));
    const uint64_t cb = kSmmu + (128 + bank) * 4096ull;
    CHECK(reg[cb + iova::kCbSctlr] & iova::kSctlrM);
    const uint64_t l1 = tables[bus >> 30], l2 = tables[512 + ((bus >> 21) & 511)];
    if ((l1 & 3) != 3 || (l2 & 3) != 1) { reg[cb + iova::kCbFsr] |= 2; return nullptr; }
    return arena.data() + ((l2 & iova::kOutMask) - kArenaPa) + (bus & (kIovaBlockBytes - 1));
  }
  void writeFrame()
  {
    PairLayout p; CHECK(pairLayout(facts->width, facts->height, p));
    CHECK(reg[kTfeLite0 + kWm0 + kWmFrameIncr] == p.payload >> 8);
    const uint32_t exposure = uint32_t(sensor[0x202]) << 8 | sensor[0x203], gain = uint32_t(sensor[0x204]) << 8 | sensor[0x205];
    uint64_t v = 64 + uint64_t(light) * exposure * gain / facts->gUnit / 1000; if (v > 1023) v = 1023;
    const uint8_t hi = uint8_t(v >> 2), lo = uint8_t((v & 3) * 0x55);
    uint8_t *dst = translate(uint64_t(latched) << 8);
    if (!dst) return;
    for (uint32_t y = 0; y < p.payload / p.stride; ++y)
      for (uint32_t x = 0; x < facts->width / 4; ++x) { uint8_t *g = dst + uint64_t(y) * p.stride + x * 5; g[0] = g[1] = g[2] = g[3] = hi; g[4] = lo; }
    if (strayWrite) dst[p.payload + 100] = 0;
  }

  static constexpr uint64_t kArenaPa = 0x900000000ull, kTablePa = 0x8f0000000ull;
  bool dmaAlloc(uint64_t bytes, Dma &d)
  {
    CHECK(!dmaBusy && bytes <= kLiveArenaCap); dmaBusy = true; arena.assign(bytes, 0x5a);
    d.pa = kArenaPa; d.bytes = bytes; d.cpu = arena.data(); d.tablePa = kTablePa; d.tables = tables; return true;
  }
  void dmaFree(Dma &d) { CHECK(dmaBusy); dmaBusy = false; d = Dma(); }
  void liveFrame(const uint8_t *raw, const SensorFacts &f, uint32_t stride, uint32_t, uint32_t, uint64_t sequence, uint64_t, uint64_t)
  {
    CHECK(raw >= arena.data() && raw + uint64_t(stride) * f.height <= arena.data() + arena.size());
    us += 12000;                  // the binning copy: longer than the vertical blanking
    ++delivered; sequences.push_back(sequence);
  }
  void checkOff()
  {
    CHECK(!titan() && !mm1 && !domains && !dmaBusy && !refused);
    for (auto &v : railOn) {
      const bool shared = v.first == "L11B_E0" || v.first == "L3I_E0" || v.first == "L3D_E0" || v.first == "L1D_E0";
      CHECK(v.second == (shared ? 1u : 0u));
      if (v.first == "L3I_E0" || v.first == "L3D_E0" || v.first == "L1D_E0") CHECK(!railMv.count(v.first));   // never given a voltage
    }
    CHECK(!padHigh(board->resetPpid) && (pads[board->mclkPpid][0x46] & 0x80) == 0 && pads[board->mclkPpid][0x44] == 0x01);
    CHECK(!on(kGcc + kGccCameraAhb) && !on(kGcc + kGccCameraHfAxi) && !(reg[kCamCc + kPllOpmode] & 1));
    for (unsigned i = 0; i < 16; ++i) CHECK(!(reg[kSmmu + iova::smrOffset(i)] >> 31));
  }
};

static StreamResult capture(Model &m, Sensor w)
{
  m.select(w);
  Session<Model> s(m, w);
  Stream<Model> t(m, s, 50);
  return t.run();
}

static void streams()
{
  for (Sensor w : {Sensor::rear, Sensor::front}) {
    Model m; m.cancelAfter = 60;
    StreamResult r = capture(m, w);
    CHECK(r.ok && r.cleanOff && !r.refusedStores && m.delivered == 60 && r.sof >= 60);
    for (unsigned i = 1; i < 60; ++i) CHECK(m.sequences[i] == m.sequences[i - 1] + 1);      // re-armed in every blanking: no frame lost
    CHECK(r.exposure * uint64_t(r.gain) > kSensors[unsigned(w)].eDefault * uint64_t(kSensors[unsigned(w)].gMin));   // the dim scene was exposed up
    m.checkOff();
    m.delivered = 0; m.cancelAfter = 3;                                                       // and again from where that left the hardware
    CHECK(capture(m, w).ok); m.checkOff();
  }
  Model silent; silent.noSof = true;
  CHECK(capture(silent, Sensor::front).ok && silent.sequences.back() == silent.delivered);    // counted without the SOF bit
}

static void failures()
{
  { Model m; m.noSensor = true; const auto r = capture(m, Sensor::rear); CHECK(r.failedStep == kStepId && r.cleanOff); m.checkOff(); }
  { Model m; m.wrongId = 0x1234; const auto r = capture(m, Sensor::front); CHECK(r.failedStep == kStepId && r.cleanOff); m.checkOff(); }
  { Model m; m.padForeign = true; const auto r = capture(m, Sensor::rear);
    CHECK(r.failedStep == kStepRails && r.cleanOff && m.votes.empty()); }                      // no rail before its reset is held
  { Model m; m.pllDead = true; const auto r = capture(m, Sensor::rear); CHECK(r.failedStep == kStepPll && r.cleanOff); m.checkOff(); }
  { Model m; m.noFrames = true; const auto r = capture(m, Sensor::rear); CHECK(r.failedStep == kStepStream && r.cleanOff && !r.quarantined);
    m.checkOff(); m.noFrames = false; CHECK(capture(m, Sensor::rear).ok); }                    // a silent stream can be tried again
  { Model m; m.strayWrite = true; const auto r = capture(m, Sensor::rear); CHECK(r.guardFault && r.quarantined && !r.cleanOff && m.dmaBusy && m.titan()); }
  { Model m; m.hang = true; const auto r = capture(m, Sensor::front); CHECK(r.failedStep == kStepCsidReset && r.cleanOff); m.checkOff(); }
  { Model m;                                                                                    // the platform's banks, and one in use
    for (unsigned b = 0; b < 90; ++b) if (b != 7 && b != 8 && b != 20) m.reg[kSmmu + (128 + b) * 4096ull] = 1;
    m.select(Sensor::front); const auto p = planRoute(kSmmuBytes, [&](uint32_t o) { return m.reg[kSmmu + o]; });
    CHECK(p.route == Route::window && p.bank == 20); }
}

static void bin()
{
  uint8_t src[4 * 16] = {}, dst[2 * 16] = {};
  uint16_t px[4][8];
  for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 8; ++x) px[y][x] = uint16_t((y * 251 + x * 97 + 13) & 1023);
  for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 8; ++x) { uint8_t *g = src + y * 16 + x / 4 * 5; g[x % 4] = uint8_t(px[y][x] >> 2); g[4] |= uint8_t((px[y][x] & 3) << (2 * (x % 4))); }
  binRaw10(src, 8, 4, 16, dst, 16);
  for (unsigned y = 0; y < 2; ++y) for (unsigned x = 0; x < 4; ++x) {
    const unsigned c = x / 2 * 4 + x % 2, r = y;
    const unsigned want = (px[r][c] + px[r][c + 2] + px[r + 2][c] + px[r + 2][c + 2] + 2) / 4;
    CHECK((unsigned(dst[y * 16 + x]) << 2 | ((dst[y * 16 + 4] >> (2 * x)) & 3)) == want);
  }
}

int main()
{
  streams(); failures(); bin();
  PairLayout p; CHECK(pairLayout(4080, 3072, p) && p.stride == 5104 && p.arena == kLiveArenaCap);
  for (const SensorFacts &f : kSensors) CHECK(raw10Stride(f.width / 2) * (f.height / 2) <= kSm8750CameraSlotBytes);
  LiveSlotState st[3] = {slotReady, slotReady, slotFree}; Sm8750CameraLiveFrame fr[3] = {}; fr[0].sequence = 9; fr[1].sequence = 8;
  CHECK(leaseOldest(st, fr) == 1 && !releaseLease(st, fr, {2, 1, 9}) && releaseLease(st, fr, {2, 1, 8}));
  std::puts("camera: PASS");
}
