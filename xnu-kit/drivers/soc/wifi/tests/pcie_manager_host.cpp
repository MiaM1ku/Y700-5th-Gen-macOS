// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the PCIe state manager's override (WifiBringup.h pcieManagerOverride): PWR_CTRL, then PWR_CTRL_MASK, nothing else of
// the block, and no access at all while one of its two clocks is not voted (on the chip such an access does not return).
#include "WifiBringup.h"
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace sm8750wifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Model {
  uint32_t votes = 0, power = 0, mask = 0;
  bool deaf = false;   // the block does not take the writes
  std::vector<uint32_t> written;
  unsigned unclocked = 0, others = 0;

  bool countsAsAwake() const { return !(power == 1 && mask == 1); }
  uint32_t *reach(unsigned win, uint32_t off)
  {
    if (win != kWinManager) return ++others, nullptr;
    if ((votes & 0x00300000u) != 0x00300000u) ++unclocked;
    if (off == 0x40) return &power;
    if (off == 0x48) return &mask;
    return ++others, nullptr;
  }
  Hw hw()
  {
    Hw h{};
    h.ctx = this;
    h.read = [](void *c, unsigned win, uint32_t off) {
      Model &m = *static_cast<Model *>(c);
      if (win == kWinGcc && off == 0x52010u) return m.votes;
      const uint32_t *at = m.reach(win, off);
      return at ? *at : 0u;
    };
    h.write = [](void *c, unsigned win, uint32_t off, uint32_t value, const char *) {
      Model &m = *static_cast<Model *>(c);
      uint32_t *at = m.reach(win, off);
      m.written.push_back(off);
      if (at && !m.deaf) *at = value;
    };
    return h;
  }
};

int main()
{
  CHECK(kPcieManager + kManagerPower == 0x01d08040u && kPcieManager + kManagerPowerMask == 0x01d08048u);
  CHECK(!(kVote10Bits & kVote10Rscc));   // pciePowerDown withdraws kVote10Bits in every sleep
  {
    Model m;
    m.votes = 0x00f1008fu;
    const PcieManagerState s = pcieManagerOverride(m.hw());
    CHECK(s.ok() && !m.countsAsAwake() && m.unclocked == 0 && m.others == 0);
    CHECK((m.written == std::vector<uint32_t>{0x40, 0x48}));
  }
  for (const uint32_t votes : {0x00c1008fu, 0x00d1008fu, 0x00e1008fu}) {
    Model m;
    m.votes = votes;
    const PcieManagerState s = pcieManagerOverride(m.hw());
    CHECK(!s.ok() && !s.clocked && m.written.empty() && m.unclocked == 0 && m.others == 0);
  }
  {
    Model m;
    m.votes = 0x00f1008fu;
    m.deaf = true;
    const PcieManagerState s = pcieManagerOverride(m.hw());
    CHECK(s.clocked && !s.ok() && m.countsAsAwake());
  }
  std::printf("pcie_manager_host: %s (%d failures)\n", failures ? "FAILED" : "ok", failures);
  return failures ? 1 : 0;
}
