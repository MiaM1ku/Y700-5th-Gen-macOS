// SPDX-License-Identifier: BSD-2-Clause-Patent
// One PMIC peripheral on SM8850's SPMI arbiter v8, bus 0 (live-fdt.dtb arbiter@c400000/spmi@c426000), for EE 0.
//   core    +0 version, +4 bus 0's peripheral count (bits 12:0; 2048 on baldur), +8 bus 1's; 8192 at most together
//   map     one word an APID, the PPID (SID << 8 | peripheral >> 8) in bits 12:0
//   owner   bus 0's owner table, one word an APID, the owner EE in bits 2:0
//   obsv    EE 0's read channel, 0x20 an APID;  chnls: the owner's read/write channel, 0x200 an APID
// Reads go through the observer. A write needs an APID owned by EE 0 and, before the first one, the write channel answering a read
// of TYPE/SUBTYPE exactly as the observer does: a channel the XPU does not grant faults the processor on a store, and that read is
// the harmless way to learn which peripheral the channel really reaches.
#ifndef SM8850_SPMI_H
#define SM8850_SPMI_H
#include <stdint.h>
#include "Sm8750Spmi.h"

namespace sm8850spmi {

constexpr uint64_t kCore = 0x0c400000, kMap = 0x0c403000, kBus0Owner = 0x0c42a000, kObsv = 0x0c4c0000, kChnls = 0x0c900000;
constexpr uint32_t kObsvStride = 0x20, kChnlStride = 0x200, kMaxPeripherals = 8192, kCountMask = 0x1fff, kPpidMask = 0x1fff;
constexpr uint8_t kRegType = 0x04;

// The caller's 32-bit MMIO by physical address, and a delay. A transaction runs with the interrupts off (Sm8750Spmi.h), where mapping
// a page panics, so `map` makes a channel's page reachable first; false when it cannot.
struct Io {
  void *ctx = nullptr;
  bool (*map)(void *ctx, uint64_t pa) = nullptr;
  uint32_t (*rd)(void *ctx, uint64_t pa) = nullptr;
  void (*wr)(void *ctx, uint64_t pa, uint32_t value) = nullptr;
  void (*delayUs)(void *ctx, unsigned us) = nullptr;
};

class Peripheral {
 public:
  uint32_t version = 0, count = 0, owner = 7;
  int apid = -1;
  uint8_t type = 0, subtype = 0;
  uint32_t lastStatus = 0;

  // Finds `ppid` on bus 0 (an entry EE 0 owns wins) and reads its TYPE/SUBTYPE. nullptr, or why it cannot be used.
  const char *open(const Io &io, uint16_t ppid)
  {
    *this = Peripheral();
    io_ = io;
    version = rd(kCore);
    if (version >> 28 != 8) return "not the SPMI arbiter v8";
    count = rd(kCore + 4) & kCountMask;
    const uint32_t bus1 = rd(kCore + 8) & kCountMask;
    if (!count || count + bus1 > kMaxPeripherals) return "the arbiter's peripheral counts are not valid";
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t entry = rd(kMap + 4 * i);
      if (!entry || entry == 0xffffffffu || (entry & kPpidMask) != ppid) continue;
      const uint32_t ee = rd(kBus0Owner + 4 * i) & 7u;
      if (apid < 0 || ee == 0) {
        apid = int(i);
        owner = ee;
      }
      if (ee == 0) break;
    }
    if (apid < 0) return "the peripheral is not in the arbiter's map";
    if (!io_.map(io_.ctx, obsv())) {
      apid = -1;
      return "the peripheral's read channel does not map";
    }
    uint8_t id[2] = {};
    if (!channelRead(obsv(), kRegType, id, 2, true)) return "the peripheral's TYPE did not read";
    type = id[0];
    subtype = id[1];
    return nullptr;
  }

  bool read(uint8_t reg, uint8_t *value, unsigned bytes) { return apid >= 0 && channelRead(obsv(), reg, value, bytes, false); }

  // Checks the write channel (see above) and opens it. nullptr, or why nothing may be written.
  const char *allowWrites()
  {
    writable_ = false;
    if (apid < 0) return "the peripheral was not found";
    if (owner != 0) return "the peripheral belongs to another execution environment";
    if (!io_.map(io_.ctx, chnl())) return "the peripheral's write channel does not map";
    uint8_t id[2] = {};
    if (!channelRead(chnl(), kRegType, id, 2, true)) return "the write channel did not answer the TYPE read";
    if (!type || id[0] != type || id[1] != subtype) return "the write channel answers with another peripheral's TYPE";
    writable_ = true;
    return nullptr;
  }
  bool writable() const { return writable_; }

  bool write(uint8_t reg, uint8_t value)
  {
    if (!writable_) return false;
    const uint64_t base = chnl();
    return sm8750spmi::write([&](uint32_t off) { return rd(base + off); }, [&](uint32_t off, uint32_t v) { io_.wr(io_.ctx, base + off, v); },
                             [&](unsigned us) { io_.delayUs(io_.ctx, us); }, reg, &value, 1, &lastStatus) == sm8750spmi::Result::ok;
  }

  // Read, merge, write, read back.
  bool update(uint8_t reg, uint8_t mask, uint8_t value)
  {
    uint8_t v = 0;
    if (!read(reg, &v, 1)) return false;
    const uint8_t next = uint8_t((v & ~mask) | (value & mask));
    if (next == v) return true;
    return write(reg, next) && read(reg, &v, 1) && (v & mask) == (value & mask);
  }

 private:
  uint32_t rd(uint64_t pa) const { return io_.rd(io_.ctx, pa); }
  uint64_t obsv() const { return kObsv + uint64_t(kObsvStride) * uint32_t(apid); }
  uint64_t chnl() const { return kChnls + uint64_t(kChnlStride) * uint32_t(apid); }
  bool channelRead(uint64_t base, uint8_t reg, uint8_t *value, unsigned bytes, bool stable)
  {
    auto r = [&](uint32_t off) { return rd(base + off); };
    auto w = [&](uint32_t off, uint32_t v) { io_.wr(io_.ctx, base + off, v); };
    auto d = [&](unsigned us) { io_.delayUs(io_.ctx, us); };
    return (stable ? sm8750spmi::readStable(r, w, d, reg, value, bytes, &lastStatus)
                   : sm8750spmi::read(r, w, d, reg, value, bytes, &lastStatus)) == sm8750spmi::Result::ok;
  }
  Io io_;
  bool writable_ = false;
};

}  // namespace sm8850spmi
#endif
