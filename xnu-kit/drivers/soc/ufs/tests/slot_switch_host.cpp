// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for BaldurSlotSwitch.h (LUN 4 Force-Slot-A CRC32-verified GPT helper).
#include "../BaldurSlotSwitch.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace baldur_slot;

namespace {

struct WriteRecord {
  uint64_t lba;
  uint32_t blocks;
  bool isSync;
};

struct MockUfs {
  // lun -> (lba -> 4096-byte block)
  std::map<uint8_t, std::map<uint64_t, std::vector<uint8_t>>> blocks;
  bool bootLunOk = true;
  uint8_t bootLun = 2;
  bool writesEnabled = true;
  bool armed = false;
  Lun4WriteRanges armedRanges = {};
  unsigned armCalls = 0;
  unsigned disarmCalls = 0;
  unsigned writeCount = 0;
  unsigned syncCount = 0;
  std::vector<WriteRecord> writeLog;
  bool corruptReadbackPriHdr = false;
  bool corruptReadbackBakEnt = false;
  bool failReadLun4 = false;
  size_t liveAllocs = 0;

  void putBlock (uint8_t lun, uint64_t lba, const uint8_t *data)
  {
    blocks[lun][lba].assign (data, data + kSectorBytes);
  }

  const uint8_t *getBlock (uint8_t lun, uint64_t lba) const
  {
    auto itL = blocks.find (lun);
    if (itL == blocks.end ()) return nullptr;
    auto itB = itL->second.find (lba);
    if (itB == itL->second.end ()) return nullptr;
    return itB->second.data ();
  }

  SlotIo makeIo ()
  {
    SlotIo io = {};
    io.ctx = this;
    io.writesEnabled = writesEnabled;
    io.read4k = [] (void *c, uint8_t lun, uint64_t lba, uint32_t count, void *dst) -> bool {
      auto *m = static_cast<MockUfs *> (c);
      if (lun == 4 && m->failReadLun4) return false;
      uint8_t *out = static_cast<uint8_t *> (dst);
      for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *b = m->getBlock (lun, lba + i);
        if (!b) return false;
        memcpy (out + static_cast<size_t> (i) * kSectorBytes, b, kSectorBytes);
      }
      if (lun == 4 && m->writeCount > 0) {
        if (m->corruptReadbackPriHdr && lba == 1) out[0] ^= 0x55u;
        if (m->corruptReadbackBakEnt && lba > 100 && count > 1) out[kSectorBytes - 1] ^= 0xaau;
      }
      return true;
    };
    io.armLun4GptWrite = [] (void *c, const Lun4WriteRanges &ranges) -> bool {
      auto *m = static_cast<MockUfs *> (c);
      if (!m->writesEnabled || !lun4WriteRangesValid (ranges)) return false;
      m->armed = true;
      m->armedRanges = ranges;
      m->armCalls++;
      return true;
    };
    io.disarmLun4GptWrite = [] (void *c) {
      auto *m = static_cast<MockUfs *> (c);
      m->armed = false;
      m->armedRanges = {};
      m->disarmCalls++;
    };
    io.writeLun4Gpt4k = [] (void *c, uint64_t lba, uint32_t count, const void *src) -> bool {
      auto *m = static_cast<MockUfs *> (c);
      if (!lun4WriteAllowed (m->armed, m->armedRanges, lba, count)) return false;
      const uint8_t *in = static_cast<const uint8_t *> (src);
      for (uint32_t i = 0; i < count; ++i) {
        m->putBlock (4, lba + i, in + static_cast<size_t> (i) * kSectorBytes);
      }
      m->writeCount += count;
      m->writeLog.push_back ({ lba, count, false });
      return true;
    };
    io.syncLun4 = [] (void *c) -> bool {
      auto *m = static_cast<MockUfs *> (c);
      m->syncCount++;
      m->writeLog.push_back ({ 0, 0, true });
      return true;
    };
    io.queryBootLunEn = [] (void *c, uint8_t *outVal) -> bool {
      auto *m = static_cast<MockUfs *> (c);
      if (!m->bootLunOk) return false;
      *outVal = m->bootLun;
      return true;
    };
    io.alloc4k = [] (void *c, size_t bytes) -> void * {
      auto *m = static_cast<MockUfs *> (c);
      void *p = std::malloc (bytes);
      if (p) m->liveAllocs++;
      return p;
    };
    io.free4k = [] (void *c, void *ptr, size_t) {
      auto *m = static_cast<MockUfs *> (c);
      if (ptr) {
        assert (m->liveAllocs > 0);
        m->liveAllocs--;
        std::free (ptr);
      }
    };
    return io;
  }
};

void wr64 (uint8_t *p, uint64_t v)
{
  wr32 (p, static_cast<uint32_t> (v & 0xFFFFFFFFu));
  wr32 (p + 4, static_cast<uint32_t> (v >> 32));
}

void writeUtf16Name (uint8_t *entry, const char *name)
{
  memset (entry + 56, 0, 72);
  for (size_t i = 0; name[i] && i < 36; ++i) {
    entry[56 + i * 2] = static_cast<uint8_t> (name[i]);
    entry[56 + i * 2 + 1] = 0;
  }
}

void makeEntry (uint8_t *entry, const uint8_t typeGuid[16], uint8_t uniqSeed,
                uint64_t firstLba, uint64_t lastLba, uint8_t attr6, uint8_t attr7, const char *name)
{
  memset (entry, 0, kEntryBytes);
  memcpy (entry, typeGuid, 16);
  for (int i = 0; i < 16; ++i) entry[16 + i] = static_cast<uint8_t> (uniqSeed + i + 1);
  wr64 (entry + 32, firstLba);
  wr64 (entry + 40, lastLba);
  entry[54] = attr6;
  entry[55] = attr7;
  writeUtf16Name (entry, name);
}

void buildHeader (uint8_t *hdr, uint64_t myLba, uint64_t altLba, uint64_t firstUsable, uint64_t lastUsable,
                  uint64_t entriesLba, uint32_t entryCount, uint32_t entriesCrc, uint8_t diskSeed)
{
  memset (hdr, 0, kSectorBytes);
  memcpy (hdr, "EFI PART", 8);
  wr32 (hdr + 8, kGptRevision1);
  wr32 (hdr + 12, kMinHeaderBytes);
  wr32 (hdr + 16, 0);
  wr32 (hdr + 20, 0);
  wr64 (hdr + 24, myLba);
  wr64 (hdr + 32, altLba);
  wr64 (hdr + 40, firstUsable);
  wr64 (hdr + 48, lastUsable);
  for (int i = 0; i < 16; ++i) hdr[56 + i] = static_cast<uint8_t> (diskSeed + i);
  wr64 (hdr + 72, entriesLba);
  wr32 (hdr + 80, entryCount);
  wr32 (hdr + 84, kEntryBytes);
  wr32 (hdr + 88, entriesCrc);
  wr32 (hdr + 16, headerCrc32 (hdr, kMinHeaderBytes));
}

void populateSecondaryLuns (MockUfs &m, bool slotBActive)
{
  static const uint8_t kGenericGuid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
  // LUN 0: vbmeta_system_a / vbmeta_system_b
  {
    std::vector<uint8_t> ent (kSectorBytes, 0);
    makeEntry (ent.data () + 7 * kEntryBytes, kGenericGuid, 10, 100, 200, slotBActive ? 0x00u : 0x04u, 0x10u, "vbmeta_system_a");
    makeEntry (ent.data () + 8 * kEntryBytes, kGenericGuid, 11, 201, 300, slotBActive ? 0x04u : 0x00u, 0x10u, "vbmeta_system_b");
    uint8_t hdr[kSectorBytes];
    buildHeader (hdr, 1, 10000, 6, 9995, 2, 32, crc32 (ent.data (), 32 * kEntryBytes), 0x10);
    m.putBlock (0, 1, hdr);
    m.putBlock (0, 2, ent.data ());
  }
  // LUN 1: xbl_a
  {
    std::vector<uint8_t> ent (kSectorBytes, 0);
    makeEntry (ent.data () + 0 * kEntryBytes, kGenericGuid, 20, 6, 901, slotBActive ? 0x00u : 0x44u, 0x10u, "xbl_a");
    uint8_t hdr[kSectorBytes];
    buildHeader (hdr, 1, 5119, 6, 5114, 2, 32, crc32 (ent.data (), 32 * kEntryBytes), 0x20);
    m.putBlock (1, 1, hdr);
    m.putBlock (1, 2, ent.data ());
  }
  // LUN 2: xbl_b
  {
    std::vector<uint8_t> ent (kSectorBytes, 0);
    makeEntry (ent.data () + 0 * kEntryBytes, kGenericGuid, 30, 6, 901, slotBActive ? 0x44u : 0x00u, 0x10u, "xbl_b");
    uint8_t hdr[kSectorBytes];
    buildHeader (hdr, 1, 5119, 6, 5114, 2, 32, crc32 (ent.data (), 32 * kEntryBytes), 0x30);
    m.putBlock (2, 1, hdr);
    m.putBlock (2, 2, ent.data ());
  }
}

struct Lun4Fixture {
  uint32_t entryCount = 128;
  uint32_t entryBlocks = 4;
  uint64_t altLba = 1048575;
  uint64_t priEntLba = 2;
  uint64_t bakEntLba = 1048571;
  uint64_t firstUsable = 6;
  uint64_t lastUsable = 1048570;
  int idxA = 11;
  int idxB = 53;
  std::vector<uint8_t> priHdr;
  std::vector<uint8_t> bakHdr;
  std::vector<uint8_t> entries;
};

Lun4Fixture buildLun4Fixture (MockUfs &m, uint32_t entryCount, bool guidOnSlotB, uint8_t a6, uint8_t b6,
                              bool useQcomGuids = true, uint8_t padFill = 0x00)
{
  static const uint8_t kUefiGuid[16] = { 0xcd, 0xfd, 0x0f, 0x40, 0xe0, 0x22, 0xe7, 0x47, 0x9a, 0x23, 0xf1, 0x6e, 0xd9, 0x38, 0x23, 0x88 };
  static const uint8_t kOtherGuidA[16] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
  static const uint8_t kOtherGuidB[16] = { 0x11, 0x22, 0x33, 0x44, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };

  Lun4Fixture f;
  f.entryCount = entryCount;
  f.entryBlocks = (entryCount * kEntryBytes + kSectorBytes - 1u) / kSectorBytes;
  f.priEntLba = 2;
  f.firstUsable = 2 + f.entryBlocks;
  f.altLba = 1048575;
  f.bakEntLba = f.altLba - f.entryBlocks;
  f.lastUsable = f.bakEntLba - 1;
  f.idxA = 11;
  f.idxB = 53;

  const size_t entryBytes = static_cast<size_t> (entryCount) * kEntryBytes;
  const size_t entryPad = static_cast<size_t> (f.entryBlocks) * kSectorBytes;
  f.entries.assign (entryPad, 0);
  if (entryPad > entryBytes && padFill) {
    memset (f.entries.data () + entryBytes, padFill, entryPad - entryBytes);
  }

  makeEntry (f.entries.data () + 0 * kEntryBytes, kUefiGuid, 1, f.firstUsable, f.firstUsable + 1279,
             guidOnSlotB ? 0x00u : 0x44u, 0x10u, "uefi_a");
  makeEntry (f.entries.data () + 42 * kEntryBytes, kUefiGuid, 42, 369934, 371213,
             guidOnSlotB ? 0x44u : 0x00u, 0x10u, "uefi_b");

  const uint8_t *guidA = useQcomGuids ? (guidOnSlotB ? kPtnSwapGuid : kPtnBootGuid) : kOtherGuidA;
  const uint8_t *guidB = useQcomGuids ? (guidOnSlotB ? kPtnBootGuid : kPtnSwapGuid) : kOtherGuidB;
  makeEntry (f.entries.data () + static_cast<size_t> (f.idxA) * kEntryBytes, guidA, 11, 119078, 143653, a6, 0x10u, "boot_a");
  makeEntry (f.entries.data () + static_cast<size_t> (f.idxB) * kEntryBytes, guidB, 53, 489006, 513581, b6, 0x10u, "boot_b");

  const uint32_t ecrc = crc32 (f.entries.data (), entryBytes);
  f.priHdr.assign (kSectorBytes, 0);
  f.bakHdr.assign (kSectorBytes, 0);
  buildHeader (f.priHdr.data (), 1, f.altLba, f.firstUsable, f.lastUsable, f.priEntLba, entryCount, ecrc, 0x44);
  buildHeader (f.bakHdr.data (), f.altLba, 1, f.firstUsable, f.lastUsable, f.bakEntLba, entryCount, ecrc, 0x44);

  // Also seed PMBR (LBA 0) and payload block inside boot_a to assert neither is ever touched.
  uint8_t pmbr[kSectorBytes];
  memset (pmbr, 0x5a, sizeof (pmbr));
  m.putBlock (4, 0, pmbr);
  m.putBlock (4, 119078, pmbr);

  m.putBlock (4, 1, f.priHdr.data ());
  m.putBlock (4, f.altLba, f.bakHdr.data ());
  for (uint32_t i = 0; i < f.entryBlocks; ++i) {
    m.putBlock (4, f.priEntLba + i, f.entries.data () + static_cast<size_t> (i) * kSectorBytes);
    m.putBlock (4, f.bakEntLba + i, f.entries.data () + static_cast<size_t> (i) * kSectorBytes);
  }
  return f;
}

void assertSingleDiffBytes (const std::vector<uint8_t> &before, const std::vector<uint8_t> &after,
                            size_t allow0, size_t allow1)
{
  assert (before.size () == after.size ());
  for (size_t i = 0; i < before.size (); ++i) {
    if (i == allow0 || i == allow1) continue;
    assert (before[i] == after[i]);
  }
}

void assertHeaderDiffOnlyCrcs (const uint8_t *before, const uint8_t *after)
{
  for (size_t i = 0; i < kSectorBytes; ++i) {
    if ((i >= 16 && i < 20) || (i >= 88 && i < 92)) continue;
    assert (before[i] == after[i]);
  }
}

void testSlotBWithoutTries1 ()
{
  MockUfs m;
  m.bootLun = 2;
  populateSecondaryLuns (m, true);
  const auto f = buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x72u, /*b6=*/0x3fu);
  auto io = m.makeIo ();

  // 1. Dry run must write ZERO blocks and never arm the write gate.
  Result dr = executeForceSlotA (io, true);
  assert (dr.status == Status::DryRunOk);
  assert (dr.plan == SwitchPlan::AblFallback);
  assert (dr.guidOwner == 'B');
  assert (dr.bootLunOk && dr.bootLun == 2);
  assert (!dr.bootLunGuidMismatch);
  assert (dr.origA6 == 0x72u && dr.newA6 == 0x7au);
  assert (dr.origB6 == 0x3fu && dr.newB6 == 0x07u);
  assert (dr.lun0Slot == 'B' && dr.lun1Active == '0' && dr.lun2Active == '1' && dr.lun4UefiSlot == 'B');
  assert (m.writeCount == 0 && m.syncCount == 0 && m.armCalls == 0 && !m.armed && m.liveAllocs == 0);

  // 2. Execute: crash-safe order (Backup entries -> Backup hdr -> Sync -> Primary entries -> Primary hdr -> Sync).
  Result ex = executeForceSlotA (io, false);
  assert (ex.status == Status::Ok);
  assert (ex.plan == SwitchPlan::AblFallback);
  assert (ex.newA6 == 0x7au && ex.newB6 == 0x07u);
  assert (!m.armed && m.armCalls == 1 && m.disarmCalls == 1 && m.syncCount == 2 && m.liveAllocs == 0);
  assert (m.writeLog.size () == 6);
  assert (!m.writeLog[0].isSync && m.writeLog[0].lba == f.bakEntLba && m.writeLog[0].blocks == 4);
  assert (!m.writeLog[1].isSync && m.writeLog[1].lba == f.altLba && m.writeLog[1].blocks == 1);
  assert (m.writeLog[2].isSync);
  assert (!m.writeLog[3].isSync && m.writeLog[3].lba == f.priEntLba && m.writeLog[3].blocks == 4);
  assert (!m.writeLog[4].isSync && m.writeLog[4].lba == 1 && m.writeLog[4].blocks == 1);
  assert (m.writeLog[5].isSync);

  // Verify ONLY attr[6] of boot_a & boot_b changed in Primary AND Backup entries!
  std::vector<uint8_t> newPriEnt (4 * kSectorBytes), newBakEnt (4 * kSectorBytes);
  for (uint32_t i = 0; i < 4; ++i) {
    memcpy (newPriEnt.data () + i * kSectorBytes, m.getBlock (4, f.priEntLba + i), kSectorBytes);
    memcpy (newBakEnt.data () + i * kSectorBytes, m.getBlock (4, f.bakEntLba + i), kSectorBytes);
  }
  assert (newPriEnt == newBakEnt);
  assertSingleDiffBytes (f.entries, newPriEnt, static_cast<size_t> (f.idxA) * 128 + 54, static_cast<size_t> (f.idxB) * 128 + 54);
  assert (newPriEnt[static_cast<size_t> (f.idxA) * 128 + 54] == 0x7au);
  assert (newPriEnt[static_cast<size_t> (f.idxB) * 128 + 54] == 0x07u);
  assertHeaderDiffOnlyCrcs (f.priHdr.data (), m.getBlock (4, 1));
  assertHeaderDiffOnlyCrcs (f.bakHdr.data (), m.getBlock (4, f.altLba));

  // Verify CRCs of both headers & entries match!
  GptHeader hp = {}, hb = {};
  const char *why = "";
  assert (parseAndVerifyHeader (m.getBlock (4, 1), 1, &hp, &why));
  assert (parseAndVerifyHeader (m.getBlock (4, f.altLba), f.altLba, &hb, &why));
  assert (validateHeaderPair (hp, hb, &why));
  assert (hp.entriesCrc == crc32 (newPriEnt.data (), 128 * kEntryBytes));
  assert (hp.headerCrc == ex.priHdrCrc && hb.headerCrc == ex.bakHdrCrc && hp.entriesCrc == ex.entriesCrc);

  // PMBR & boot_a payload untouched.
  for (size_t i = 0; i < kSectorBytes; ++i) {
    assert (m.getBlock (4, 0)[i] == 0x5au);
    assert (m.getBlock (4, 119078)[i] == 0x5au);
  }

  char buf[256];
  ex.formatStatus (buf, sizeof (buf));
  assert (std::string (buf).find ("ok plan=abl-fallback bootLun=2(B) guid=B") == 0);

  // 3. Idempotency: re-running Execute writes ZERO blocks!
  const unsigned writesBefore = m.writeCount;
  Result again = executeForceSlotA (io, false);
  assert (again.status == Status::AlreadyArmed);
  assert (m.writeCount == writesBefore && !m.armed && m.liveAllocs == 0);
}

void testNormalBaldurSetTries1AlreadyArmed ()
{
  MockUfs m;
  m.bootLun = 2;
  populateSecondaryLuns (m, true);
  // Exact on-disk state after baldur-set-tries1 + 1 ABL boot: boot_a=0x72, boot_b=0x07
  buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x72u, /*b6=*/0x07u);
  auto io = m.makeIo ();
  Result res = executeForceSlotA (io, false);
  assert (res.status == Status::AlreadyArmed);
  assert (res.plan == SwitchPlan::AblFallback);
  assert (res.origA6 == 0x72u && res.newA6 == 0x72u);
  assert (res.origB6 == 0x07u && res.newB6 == 0x07u);
  assert (m.writeCount == 0 && m.syncCount == 0 && m.armCalls == 0 && m.liveAllocs == 0);
}

void testUnhealthyBootAAndSelfHealMismatch ()
{
  // Case A: boot_a marked unbootable (0x82) and boot_b marked successful (0x7f) on Slot B.
  {
    MockUfs m;
    m.bootLun = 2;
    buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x82u, /*b6=*/0x7fu);
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::Ok);
    assert (res.plan == SwitchPlan::AblFallback);
    assert (res.newA6 == 0x7au && res.newB6 == 0x07u);
    assert (m.liveAllocs == 0);
  }
  // Case B: stale bad tool forced boot_a=0x7f(act=1) & boot_b=0x82 while GUIDs & bootLun were STILL on Slot B!
  {
    MockUfs m;
    m.bootLun = 2;
    buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x7fu, /*b6=*/0x82u);
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::Ok);
    assert (res.plan == SwitchPlan::AblFallback);
    assert (res.newA6 == 0x7au && res.newB6 == 0x07u);
    assert (m.liveAllocs == 0);
  }
}

void testDirectSlotAWhenAlreadyOnSlotAGuids ()
{
  MockUfs m;
  m.bootLun = 1;
  populateSecondaryLuns (m, false);
  // Real TB-323FU Slot-A dump state: boot_a=0x77, boot_b=0x3a, boot_a has PTN_BOOT_GUID
  const auto f = buildLun4Fixture (m, 128, /*guidOnSlotB=*/false, /*a6=*/0x77u, /*b6=*/0x3au);
  auto io = m.makeIo ();
  Result res = executeForceSlotA (io, false);
  assert (res.status == Status::Ok);
  assert (res.plan == SwitchPlan::DirectSlotA);
  assert (res.guidOwner == 'A');
  assert (!res.bootLunGuidMismatch);
  assert (res.newA6 == 0x7fu && res.newB6 == 0x82u);
  assert (res.lun0Slot == 'A' && res.lun1Active == '1' && res.lun2Active == '0' && res.lun4UefiSlot == 'A');
  assert (m.getBlock (4, f.priEntLba)[static_cast<size_t> (f.idxA) * 128 + 54] == 0x7fu);
  assert (m.getBlock (4, f.priEntLba + 1)[(static_cast<size_t> (f.idxB) - 32) * 128 + 54] == 0x82u);

  const unsigned w = m.writeCount;
  Result again = executeForceSlotA (io, false);
  assert (again.status == Status::AlreadyArmed && m.writeCount == w && m.liveAllocs == 0);

  // Also test bootLun=2 mismatch reporting while GUIDs are already on Slot A (must NOT switch to AblFallback!).
  m.bootLun = 2;
  Result dr = executeForceSlotA (io, true);
  assert (dr.status == Status::DryRunOk);
  assert (dr.plan == SwitchPlan::DirectSlotA);
  assert (dr.bootLunGuidMismatch);
  char buf[256];
  dr.formatStatus (buf, sizeof (buf));
  assert (std::string (buf).find ("2(B-MISMATCH)") != std::string::npos);
}

void testNonStandardEntryCountsAndPadding ()
{
  for (uint32_t nent : { 100u, 160u, 192u, 256u }) {
    MockUfs m;
    m.bootLun = 2;
    const auto f = buildLun4Fixture (m, nent, /*guidOnSlotB=*/true, 0x72u, 0x3fu, true, /*padFill=*/0xa5u);
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::Ok);
    assert (res.newA6 == 0x7au && res.newB6 == 0x07u);
    assert (m.liveAllocs == 0);
    // Verify non-zero trailing padding in last entry block is untouched byte-for-byte.
    std::vector<uint8_t> got (static_cast<size_t> (f.entryBlocks) * kSectorBytes);
    for (uint32_t i = 0; i < f.entryBlocks; ++i) {
      memcpy (got.data () + i * kSectorBytes, m.getBlock (4, f.priEntLba + i), kSectorBytes);
    }
    assertSingleDiffBytes (f.entries, got, static_cast<size_t> (f.idxA) * 128 + 54, static_cast<size_t> (f.idxB) * 128 + 54);
  }
}

void testRefusalsWriteZeroBytes ()
{
  auto expectRefuse = [] (MockUfs &m, const char *expectedDetail, Status expectedStatus = Status::InvalidGpt) {
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == expectedStatus);
    if (expectedDetail) assert (std::string (res.detail) == expectedDetail);
    assert (m.writeCount == 0 && m.syncCount == 0 && m.armCalls == 0 && !m.armed && m.liveAllocs == 0);
  };

  // 1. Corrupt Primary header CRC
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.blocks[4][1][16] ^= 1u;
    expectRefuse (m, "bad-hcrc");
  }
  // 2. Corrupt Primary header signature
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.blocks[4][1][0] = 'X';
    expectRefuse (m, "bad-sig");
  }
  // 3. Corrupt Primary entries CRC
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.blocks[4][2][100] ^= 0x80u;
    expectRefuse (m, "pri-ecrc-mismatch");
  }
  // 4. Corrupt Primary header + Backup header (Primary corrupt -> MUST REFUSE!)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.blocks[4][1][17] ^= 1u;
    m.blocks[4][f.altLba][17] ^= 1u;
    expectRefuse (m, "bad-hcrc");
  }
  // 5. Primary vs Backup geometry mismatch with CRC-valid Backup header (lastUsable differs -> MUST REFUSE!)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    auto &bh = m.blocks[4][f.altLba];
    wr64 (bh.data () + 48, f.lastUsable - 1);
    wr32 (bh.data () + 16, headerCrc32 (bh.data (), kMinHeaderBytes));
    expectRefuse (m, "mismatch-lastu");
  }
  // 6. Primary vs Backup entry divergence (trailing padding differs while CRC still matches!)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 100, true, 0x72u, 0x3fu, true, 0x00u);
    m.blocks[4][f.bakEntLba + f.entryBlocks - 1][kSectorBytes - 1] ^= 0xffu;
    expectRefuse (m, "pri-bak-entries-diverge");
  }
  // 7. Primary vs Backup header geometry mismatch (diskGuid differs, valid backup CRC)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    auto &bh = m.blocks[4][f.altLba];
    bh[56] ^= 0xffu;
    wr32 (bh.data () + 16, headerCrc32 (bh.data (), kMinHeaderBytes));
    expectRefuse (m, "mismatch-guid");
  }
  // 7b. Primary vs Backup non-attr6 entry divergence (valid CRCs on both, but boot_a LBA differs in Backup -> MUST REFUSE!)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> bakEnt = f.entries;
    bakEnt[static_cast<size_t> (f.idxA) * 128 + 32] ^= 1u; // firstLba byte differs!
    const uint32_t becrc = crc32 (bakEnt.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) m.putBlock (4, f.bakEntLba + i, bakEnt.data () + i * kSectorBytes);
    wr32 (m.blocks[4][f.altLba].data () + 88, becrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::InvalidGpt && std::string (res.detail) == "pri-bak-entries-diverge");
    assert (res.divEntry == f.idxA && res.divOffset == 32u);
    assert (m.writeCount == 0 && m.armCalls == 0 && m.liveAllocs == 0);
    char buf[256];
    res.formatStatus (buf, sizeof (buf));
    assert (std::string (buf).find ("pri-bak-entries-diverge(e=11,o=32,") != std::string::npos);
  }
  // 7c. Primary vs Backup other-partition attr[6] divergence (valid CRCs on both, uefi_a attr[6] differs -> MUST REFUSE!)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> bakEnt = f.entries;
    bakEnt[0 * 128 + 54] ^= 0x04u; // uefi_a attr[6] differs, NOT boot_a/boot_b!
    const uint32_t becrc = crc32 (bakEnt.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) m.putBlock (4, f.bakEntLba + i, bakEnt.data () + i * kSectorBytes);
    wr32 (m.blocks[4][f.altLba].data () + 88, becrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "pri-bak-entries-diverge");
  }
  // 8. Missing boot_a
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> ent = f.entries;
    writeUtf16Name (ent.data () + static_cast<size_t> (f.idxA) * 128, "other_a");
    const uint32_t ecrc = crc32 (ent.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) {
      m.putBlock (4, f.priEntLba + i, ent.data () + i * kSectorBytes);
      m.putBlock (4, f.bakEntLba + i, ent.data () + i * kSectorBytes);
    }
    wr32 (m.blocks[4][1].data () + 88, ecrc);
    wr32 (m.blocks[4][1].data () + 16, headerCrc32 (m.blocks[4][1].data (), kMinHeaderBytes));
    wr32 (m.blocks[4][f.altLba].data () + 88, ecrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "missing-boot-a");
  }
  // 9. Missing boot_b
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> ent = f.entries;
    writeUtf16Name (ent.data () + static_cast<size_t> (f.idxB) * 128, "other_b");
    const uint32_t ecrc = crc32 (ent.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) {
      m.putBlock (4, f.priEntLba + i, ent.data () + i * kSectorBytes);
      m.putBlock (4, f.bakEntLba + i, ent.data () + i * kSectorBytes);
    }
    wr32 (m.blocks[4][1].data () + 88, ecrc);
    wr32 (m.blocks[4][1].data () + 16, headerCrc32 (m.blocks[4][1].data (), kMinHeaderBytes));
    wr32 (m.blocks[4][f.altLba].data () + 88, ecrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "missing-boot-b");
  }
  // 10. Duplicate boot_a
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> ent = f.entries;
    memcpy (ent.data () + 90 * kEntryBytes, ent.data () + static_cast<size_t> (f.idxA) * 128, kEntryBytes);
    const uint32_t ecrc = crc32 (ent.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) {
      m.putBlock (4, f.priEntLba + i, ent.data () + i * kSectorBytes);
      m.putBlock (4, f.bakEntLba + i, ent.data () + i * kSectorBytes);
    }
    wr32 (m.blocks[4][1].data () + 88, ecrc);
    wr32 (m.blocks[4][1].data () + 16, headerCrc32 (m.blocks[4][1].data (), kMinHeaderBytes));
    wr32 (m.blocks[4][f.altLba].data () + 88, ecrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "duplicate-boot-entry");
  }
  // 11. Corrupted GUID pair (both boot_a and boot_b hold PTN_SWAP_GUID)
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> ent = f.entries;
    memcpy (ent.data () + static_cast<size_t> (f.idxB) * 128, kPtnSwapGuid, 16);
    const uint32_t ecrc = crc32 (ent.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) {
      m.putBlock (4, f.priEntLba + i, ent.data () + i * kSectorBytes);
      m.putBlock (4, f.bakEntLba + i, ent.data () + i * kSectorBytes);
    }
    wr32 (m.blocks[4][1].data () + 88, ecrc);
    wr32 (m.blocks[4][1].data () + 16, headerCrc32 (m.blocks[4][1].data (), kMinHeaderBytes));
    wr32 (m.blocks[4][f.altLba].data () + 88, ecrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "both-swap-guid");
  }
  // 12. Out-of-bounds boot_a LBA range
  {
    MockUfs m;
    const auto f = buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    std::vector<uint8_t> ent = f.entries;
    wr64 (ent.data () + static_cast<size_t> (f.idxA) * 128 + 32, 2); // below firstUsable (6)!
    const uint32_t ecrc = crc32 (ent.data (), 128 * kEntryBytes);
    for (uint32_t i = 0; i < 4; ++i) {
      m.putBlock (4, f.priEntLba + i, ent.data () + i * kSectorBytes);
      m.putBlock (4, f.bakEntLba + i, ent.data () + i * kSectorBytes);
    }
    wr32 (m.blocks[4][1].data () + 88, ecrc);
    wr32 (m.blocks[4][1].data () + 16, headerCrc32 (m.blocks[4][1].data (), kMinHeaderBytes));
    wr32 (m.blocks[4][f.altLba].data () + 88, ecrc);
    wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));
    expectRefuse (m, "bad-boot-bounds");
  }
  // 13. entrySize != 128
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    auto &ph = m.blocks[4][1];
    wr32 (ph.data () + 84, 256);
    wr32 (ph.data () + 16, headerCrc32 (ph.data (), kMinHeaderBytes));
    expectRefuse (m, "bad-entsz");
  }
  // 14. Read error on LUN 4
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.failReadLun4 = true;
    expectRefuse (m, "read-pri-hdr", Status::IoError);
  }
  // 15. Non-persistent build (writesEnabled == false): dry-run succeeds, execute refuses!
  {
    MockUfs m;
    m.writesEnabled = false;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    auto io = m.makeIo ();
    Result dr = executeForceSlotA (io, true);
    assert (dr.status == Status::DryRunOk && m.writeCount == 0);
    expectRefuse (m, "writes-disabled", Status::NotWritable);
  }
}

void testWriteGateBoundaries ()
{
  Lun4WriteRanges r = {};
  r.priHdrLba = 1;
  r.priEntLba = 2;
  r.bakEntLba = 1048571;
  r.bakHdrLba = 1048575;
  r.entryBlocks = 4;
  assert (lun4WriteRangesValid (r));

  // Disarmed: EVERYTHING refused.
  assert (!lun4WriteAllowed (false, r, 1, 1));
  assert (!lun4WriteAllowed (false, r, 2, 4));
  assert (!lun4WriteAllowed (false, r, 1048571, 4));
  assert (!lun4WriteAllowed (false, r, 1048575, 1));

  // Armed: exact 4 GPT ranges allowed.
  assert (lun4WriteAllowed (true, r, 1, 1));
  assert (lun4WriteAllowed (true, r, 2, 4));
  assert (lun4WriteAllowed (true, r, 2, 1));
  assert (lun4WriteAllowed (true, r, 5, 1));
  assert (lun4WriteAllowed (true, r, 1048571, 4));
  assert (lun4WriteAllowed (true, r, 1048575, 1));

  // Armed: PMBR, spanning blocks, partition payloads, and out-of-range LBAs strictly REFUSED!
  assert (!lun4WriteAllowed (true, r, 0, 1));          // PMBR!
  assert (!lun4WriteAllowed (true, r, 0, 2));          // PMBR + hdr
  assert (!lun4WriteAllowed (true, r, 1, 2));          // spans hdr + entries
  assert (!lun4WriteAllowed (true, r, 2, 5));          // spills into firstUsable (LBA 6)
  assert (!lun4WriteAllowed (true, r, 6, 1));          // uefi_a!
  assert (!lun4WriteAllowed (true, r, 119078, 1));     // boot_a payload!
  assert (!lun4WriteAllowed (true, r, 489006, 1));     // boot_b payload!
  assert (!lun4WriteAllowed (true, r, 1048570, 1));    // lastUsable!
  assert (!lun4WriteAllowed (true, r, 1048570, 2));    // spills across lastUsable -> bakEnt
  assert (!lun4WriteAllowed (true, r, 1048571, 5));    // spans bakEnt + bakHdr
  assert (!lun4WriteAllowed (true, r, 1048576, 1));    // beyond disk end
  assert (!lun4WriteAllowed (true, r, 1, 0));          // zero blocks
  assert (!lun4WriteAllowed (true, r, 0x100000000ULL, 1)); // exceeds READ/WRITE(10) 32-bit LBA

  // Invalid ranges rejected by validator.
  Lun4WriteRanges bad = r;
  bad.priHdrLba = 0;
  assert (!lun4WriteRangesValid (bad));
  assert (!lun4WriteAllowed (true, bad, 0, 1));
}

void testReadbackVerificationFailures ()
{
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.corruptReadbackPriHdr = true;
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::VerifyFailed);
    assert (std::string (res.detail) == "verify-pri-hdr");
    assert (!m.armed && m.liveAllocs == 0);
  }
  {
    MockUfs m;
    buildLun4Fixture (m, 128, true, 0x72u, 0x3fu);
    m.corruptReadbackBakEnt = true;
    auto io = m.makeIo ();
    Result res = executeForceSlotA (io, false);
    assert (res.status == Status::VerifyFailed);
    assert (std::string (res.detail) == "verify-bak-entries");
    assert (!m.armed && m.liveAllocs == 0);
  }
}

void testPrivilegeAndRequestPolicy ()
{
  assert (judgeSlotRequest (false, false, false, 0) == RequestAction::Ignore);
  assert (judgeSlotRequest (false, true, true, 1) == RequestAction::Ignore);
  assert (judgeSlotRequest (true, false, true, 1) == RequestAction::NotPrivileged);
  assert (judgeSlotRequest (true, false, true, 2) == RequestAction::NotPrivileged);
  assert (judgeSlotRequest (true, false, false, 0) == RequestAction::NotPrivileged);
  assert (judgeSlotRequest (true, true, false, 1) == RequestAction::BadArgument);
  assert (judgeSlotRequest (true, true, true, 0) == RequestAction::BadArgument);
  assert (judgeSlotRequest (true, true, true, 3) == RequestAction::BadArgument);
  assert (judgeSlotRequest (true, true, true, 1) == RequestAction::Execute);
  assert (judgeSlotRequest (true, true, true, 2) == RequestAction::DryRun);
}

} // namespace

void testAblPrimaryOnlyBootBTriesDivergence ()
{
  // Real Boot #4 TB-323FU scenario: baldur-set-tries1 wrote boot_a=0x72, boot_b=0x0f to BOTH Primary & Backup,
  // then Qualcomm ABL decremented boot_b tries 1->0 (0x0f->0x07) in Primary GPT ONLY, leaving Primary & Backup
  // with valid but different entriesCrc (differing ONLY on boot_b byte 54)!
  MockUfs m;
  m.bootLun = 2;
  populateSecondaryLuns (m, true);
  const auto f = buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x72u, /*b6=*/0x07u);
  // Modify ONLY Backup GPT's boot_b attr[6] back to 0x0f (pre-ABL-decrement) and update Backup CRCs.
  std::vector<uint8_t> bakEnt = f.entries;
  bakEnt[static_cast<size_t> (f.idxB) * 128 + 54] = 0x0fu;
  const uint32_t bakEcrc = crc32 (bakEnt.data (), 128 * kEntryBytes);
  for (uint32_t i = 0; i < 4; ++i) m.putBlock (4, f.bakEntLba + i, bakEnt.data () + i * kSectorBytes);
  wr32 (m.blocks[4][f.altLba].data () + 88, bakEcrc);
  wr32 (m.blocks[4][f.altLba].data () + 16, headerCrc32 (m.blocks[4][f.altLba].data (), kMinHeaderBytes));

  auto io = m.makeIo ();
  // 1. Dry-run succeeds, writes 0 bytes, reports bakdiff=72/0f and plan=abl-fallback!
  Result dr = executeForceSlotA (io, true);
  assert (dr.status == Status::DryRunOk);
  assert (dr.plan == SwitchPlan::AblFallback);
  assert (dr.guidOwner == 'B');
  assert (dr.priBakAttr6Diff && dr.bakA6 == 0x72u && dr.bakB6 == 0x0fu);
  assert (dr.origA6 == 0x72u && dr.newA6 == 0x72u);
  assert (dr.origB6 == 0x07u && dr.newB6 == 0x07u);
  assert (m.writeCount == 0 && m.armCalls == 0 && m.liveAllocs == 0);
  char buf[256];
  dr.formatStatus (buf, sizeof (buf));
  assert (std::string (buf).find ("bakdiff=72/0f") != std::string::npos);

  // 2. Execute heals Backup GPT so Primary & Backup are 100% unified (both a=0x72, b=0x07, identical entriesCrc)!
  Result ex = executeForceSlotA (io, false);
  assert (ex.status == Status::Ok);
  assert (ex.newA6 == 0x72u && ex.newB6 == 0x07u);
  assert (m.writeCount == 10 && m.syncCount == 2 && !m.armed && m.liveAllocs == 0);
  // Confirm Primary & Backup headers now pass strict validateHeaderPair (identical entriesCrc!).
  GptHeader hp = {}, hb = {};
  const char *why = "";
  assert (parseAndVerifyHeader (m.getBlock (4, 1), 1, &hp, &why));
  assert (parseAndVerifyHeader (m.getBlock (4, f.altLba), f.altLba, &hb, &why));
  assert (validateHeaderPair (hp, hb, &why));

  // 3. Re-running Execute is now AlreadyArmed with 0 writes!
  const unsigned w = m.writeCount;
  Result again = executeForceSlotA (io, false);
  assert (again.status == Status::AlreadyArmed && !again.priBakAttr6Diff && m.writeCount == w && m.liveAllocs == 0);
}

void testStaleBackupGptRepairFromValidPrimary ()
{
  // Case 1: Exact Boot #5c live hardware state — Primary GPT (header + entries + boot_a/boot_b) is 100% CRC32-valid,
  // Backup header has valid CRC & matching geometry, but Backup entries fail bak.entriesCrc (stale Backup)!
  {
    MockUfs m;
    m.bootLun = 2;
    populateSecondaryLuns (m, true);
    const auto f = buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x72u, /*b6=*/0x07u);
    // Corrupt/stale Backup entries without updating bak.entriesCrc (triggers bak-ecrc-mismatch!)
    m.blocks[4][f.bakEntLba][static_cast<size_t> (f.idxB) * 128 - 32 * 128] ^= 0x00u; // no-op
    m.blocks[4][f.bakEntLba + 1][(static_cast<size_t> (f.idxB) - 32) * 128 + 54] = 0x0fu; // stale tries=1 in Backup!
    auto io = m.makeIo ();

    // Dry-run succeeds, writes 0 bytes, reports bak=stale(bak-ecrc,diff=1,72/0f) & full Primary state!
    Result dr = executeForceSlotA (io, true);
    assert (dr.status == Status::DryRunOk);
    assert (dr.bakStale && std::string (dr.bakStaleReason) == "bak-ecrc" && dr.bakDiffBytes == 1u);
    assert (dr.guidOwner == 'B' && dr.origA6 == 0x72u && dr.origB6 == 0x07u && dr.bakB6 == 0x0fu);
    assert (dr.lun0Slot == 'B' && dr.lun1Active == '0' && dr.lun2Active == '1' && dr.lun4UefiSlot == 'B');
    assert (m.writeCount == 0 && m.armCalls == 0 && m.liveAllocs == 0);
    char buf[256];
    dr.formatStatus (buf, sizeof (buf));
    assert (std::string (buf).find ("bak=stale(bak-ecrc,diff=1,72/0f)") != std::string::npos);

    // Execute MUST repair Backup (must NOT skip as AlreadyArmed!), write Backup+Sync -> Primary+Sync, verify byte-for-byte!
    Result ex = executeForceSlotA (io, false);
    assert (ex.status == Status::Ok);
    assert (ex.newA6 == 0x72u && ex.newB6 == 0x07u);
    assert (m.writeCount == 10 && m.syncCount == 2 && !m.armed && m.liveAllocs == 0);
    GptHeader hp = {}, hb = {};
    const char *why = "";
    assert (parseAndVerifyHeader (m.getBlock (4, 1), 1, &hp, &why));
    assert (parseAndVerifyHeader (m.getBlock (4, f.altLba), f.altLba, &hb, &why));
    assert (validateHeaderPair (hp, hb, &why));

    // Re-running Execute is now AlreadyArmed with 0 writes!
    const unsigned w = m.writeCount;
    Result again = executeForceSlotA (io, false);
    assert (again.status == Status::AlreadyArmed && !again.bakStale && m.writeCount == w && m.liveAllocs == 0);
  }
  // Case 2: Backup GPT header itself is corrupt/erased while Primary GPT is 100% CRC32-valid -> rebuilt from Primary!
  {
    MockUfs m;
    m.bootLun = 2;
    const auto f = buildLun4Fixture (m, 128, /*guidOnSlotB=*/true, /*a6=*/0x72u, /*b6=*/0x3fu);
    m.blocks[4][f.altLba][17] ^= 0xffu; // corrupt Backup header CRC
    m.blocks[4][f.bakEntLba][20] ^= 0xffu; // corrupt Backup entries too
    auto io = m.makeIo ();

    Result dr = executeForceSlotA (io, true);
    assert (dr.status == Status::DryRunOk && dr.bakStale && std::string (dr.bakStaleReason) == "bad-hcrc");
    assert (m.writeCount == 0 && m.armCalls == 0 && m.liveAllocs == 0);

    Result ex = executeForceSlotA (io, false);
    assert (ex.status == Status::Ok && ex.newA6 == 0x7au && ex.newB6 == 0x07u);
    assert (m.writeCount == 10 && m.syncCount == 2 && !m.armed && m.liveAllocs == 0);
    GptHeader hp = {}, hb = {};
    const char *why = "";
    assert (parseAndVerifyHeader (m.getBlock (4, 1), 1, &hp, &why));
    assert (parseAndVerifyHeader (m.getBlock (4, f.altLba), f.altLba, &hb, &why));
    assert (validateHeaderPair (hp, hb, &why));
  }
}

int main ()
{
  testSlotBWithoutTries1 ();
  testNormalBaldurSetTries1AlreadyArmed ();
  testUnhealthyBootAAndSelfHealMismatch ();
  testDirectSlotAWhenAlreadyOnSlotAGuids ();
  testNonStandardEntryCountsAndPadding ();
  testAblPrimaryOnlyBootBTriesDivergence ();
  testStaleBackupGptRepairFromValidPrimary ();
  testRefusalsWriteZeroBytes ();
  testWriteGateBoundaries ();
  testReadbackVerificationFailures ();
  testPrivilegeAndRequestPolicy ();
  std::printf ("slot_switch_host: ALL 11 TEST GROUPS PASSED\n");
  return 0;
}
