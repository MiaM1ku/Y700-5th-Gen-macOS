// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurSlotSwitch.h — CRC32-verified LUN 4 (sde) Force-Slot-A helper for Lenovo Legion Tab Y700 5th Gen (TB-323FU / SM8850).
//
// Safety contract:
//   - Reads and validates BOTH LUN 4 Primary GPT (LBA 1 + entry array) and Backup GPT (alternateLba + entry array).
//   - Refuses (writes ZERO bytes) on any header/entry CRC mismatch, geometry mismatch, Primary/Backup divergence,
//     missing/duplicate boot_a or boot_b, invalid partition bounds, or corrupted Qualcomm swap GUID pair.
//   - Modifies ONLY byte 54 (attr[6]) of boot_a and boot_b entries and updates ONLY the Primary & Backup GPT CRC32 fields.
//   - NEVER modifies any Type GUID, Unique GUID, LBA range, partition name, PMBR (LBA 0), or any non-GPT LBA.
//   - On Qualcomm SM8850 A/B (where active/inactive Type GUIDs and UFS bBootLunEn are swapped across LUN 0/1/2/4):
//       * When LUN 4 Type GUIDs are currently on Slot B (boot_b holds PTN_BOOT_GUID and boot_a holds PTN_SWAP_GUID),
//         arms ABL's native HandleActiveSlotUnbootable() fallback (boot_b=0x07 [prio=3 act=1 tries=0 succ=0 unboot=0],
//         boot_a=0x7a [prio=2 act=0 tries=7 succ=1 unboot=0]) so Qualcomm ABL atomically swaps all LUN 0/1/2/4 Type GUIDs
//         and UFS bBootLunEn back to Slot A on reboot without causing a cross-LUN slot mismatch.
//       * When LUN 4 Type GUIDs are already on Slot A (boot_a holds PTN_BOOT_GUID and boot_b holds PTN_SWAP_GUID),
//         locks Slot A directly (boot_a=0x7f [prio=3 act=1 tries=7 succ=1], boot_b=0x82 [prio=2 act=0 tries=0 succ=0 unboot=1]).
//   - Crash-safe write order: Backup entries -> Backup header -> SYNCHRONIZE CACHE(10) -> Primary entries -> Primary header
//     -> SYNCHRONIZE CACHE(10) -> Disarm LUN 4 GPT write gate -> Full byte-for-byte readback verification.
#pragma once

#ifdef KERNEL
#include <libkern/libkern.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#else
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#endif

namespace baldur_slot {

static constexpr uint32_t kSectorBytes = 4096u;
static constexpr uint32_t kEntryBytes = 128u;
static constexpr uint32_t kMaxEntries = 512u;
static constexpr uint32_t kMaxEntryBlocks = (kMaxEntries * kEntryBytes + kSectorBytes - 1u) / kSectorBytes; // 16
static constexpr uint32_t kMinHeaderBytes = 92u;
static constexpr uint32_t kGptRevision1 = 0x00010000u;
static constexpr uint32_t kAttr6Offset = 54u; // byte 6 of 8-byte GPT Attributes [48..55]
static constexpr uint8_t kUfsAttrBootLunEn = 0x00u;

// Target attr[6] values (bits [1:0]=prio, [2]=active, [5:3]=tries, [6]=successful, [7]=unbootable).
static constexpr uint8_t kFallbackBootBAttr6 = 0x07u; // prio=3, act=1, tries=0, succ=0, unboot=0 -> ABL HandleActiveSlotUnbootable()
static constexpr uint8_t kFallbackBootAAttr6 = 0x7au; // prio=2, act=0, tries=7, succ=1, unboot=0 -> guaranteed healthy fallback
static constexpr uint8_t kDirectBootAAttr6   = 0x7fu; // prio=3, act=1, tries=7, succ=1, unboot=0 -> Slot A active & successful
static constexpr uint8_t kDirectBootBAttr6   = 0x82u; // prio=2, act=0, tries=0, succ=0, unboot=1 -> Slot B unbootable

// Qualcomm SM8850 (TB-323FU) active boot Type GUID: 20117f86-e985-4357-b9ee-374bc1d8487d
static constexpr uint8_t kPtnBootGuid[16] = {
  0x86, 0x7f, 0x11, 0x20, 0x85, 0xe9, 0x57, 0x43,
  0xb9, 0xee, 0x37, 0x4b, 0xc1, 0xd8, 0x48, 0x7d,
};
// Qualcomm SM8850 (TB-323FU) inactive swap Type GUID: 77036cd4-03d5-42bb-8ed1-37e5a88baa34
static constexpr uint8_t kPtnSwapGuid[16] = {
  0xd4, 0x6c, 0x03, 0x77, 0xd5, 0x03, 0xbb, 0x42,
  0x8e, 0xd1, 0x37, 0xe5, 0xa8, 0x8b, 0xaa, 0x34,
};

enum class RequestAction : uint8_t {
  Ignore,        // key "baldur-force-slot-a" absent
  NotPrivileged, // caller is not root
  BadArgument,   // value is not an integer in {1, 2}
  Execute,       // value == 1
  DryRun,        // value == 2
};

static inline RequestAction judgeSlotRequest (bool hasKey, bool isRoot, bool isNumber, uint64_t value)
{
  if (!hasKey) return RequestAction::Ignore;
  if (!isRoot) return RequestAction::NotPrivileged;
  if (!isNumber) return RequestAction::BadArgument;
  if (value == 1u) return RequestAction::Execute;
  if (value == 2u) return RequestAction::DryRun;
  return RequestAction::BadArgument;
}

struct Lun4WriteRanges {
  uint64_t priHdrLba = 0;   // must be 1
  uint64_t priEntLba = 0;   // must be >= 2
  uint64_t bakEntLba = 0;   // must be > priEntLba + entryBlocks
  uint64_t bakHdrLba = 0;   // must be >= bakEntLba + entryBlocks && <= UINT32_MAX
  uint32_t entryBlocks = 0; // must be 1..kMaxEntryBlocks
};

static inline bool lun4WriteRangesValid (const Lun4WriteRanges &r)
{
  if (r.priHdrLba != 1u) return false;
  if (r.entryBlocks < 1u || r.entryBlocks > kMaxEntryBlocks) return false;
  if (r.priEntLba < 2u || r.priEntLba > 0xFFFFFFFFULL - r.entryBlocks) return false;
  if (r.bakEntLba <= r.priEntLba + r.entryBlocks) return false;
  if (r.bakEntLba > 0xFFFFFFFFULL - r.entryBlocks) return false;
  if (r.bakHdrLba < r.bakEntLba + r.entryBlocks || r.bakHdrLba > 0xFFFFFFFFULL) return false;
  return true;
}

static inline bool rangeContains (uint64_t first, uint64_t count, uint64_t lba, uint32_t blocks)
{
  if (!blocks || !count) return false;
  if (lba < first) return false;
  const uint64_t off = lba - first;
  return off < count && static_cast<uint64_t> (blocks) <= count - off;
}

// Strict LUN 4 GPT-only write gate shared by RootCommands.h and host unit tests.
// Rejects PMBR (LBA 0), any partition payload block, any out-of-range block, or any write while disarmed.
static inline bool lun4WriteAllowed (bool armed, const Lun4WriteRanges &r, uint64_t lba, uint32_t blocks)
{
  if (!armed || !blocks || lba == 0u || !lun4WriteRangesValid (r)) return false;
  if (lba > 0xFFFFFFFFULL || blocks > 0x10000u || lba + blocks - 1u > 0xFFFFFFFFULL) return false;
  return rangeContains (r.priHdrLba, 1u, lba, blocks) ||
         rangeContains (r.priEntLba, r.entryBlocks, lba, blocks) ||
         rangeContains (r.bakEntLba, r.entryBlocks, lba, blocks) ||
         rangeContains (r.bakHdrLba, 1u, lba, blocks);
}

static inline uint32_t rd32 (const uint8_t *p)
{
  return static_cast<uint32_t> (p[0]) |
         (static_cast<uint32_t> (p[1]) << 8) |
         (static_cast<uint32_t> (p[2]) << 16) |
         (static_cast<uint32_t> (p[3]) << 24);
}

static inline uint64_t rd64 (const uint8_t *p)
{
  return static_cast<uint64_t> (rd32 (p)) | (static_cast<uint64_t> (rd32 (p + 4)) << 32);
}

static inline void wr32 (uint8_t *p, uint32_t v)
{
  p[0] = static_cast<uint8_t> (v & 0xffu);
  p[1] = static_cast<uint8_t> ((v >> 8) & 0xffu);
  p[2] = static_cast<uint8_t> ((v >> 16) & 0xffu);
  p[3] = static_cast<uint8_t> ((v >> 24) & 0xffu);
}

static inline uint32_t crc32 (const uint8_t *data, size_t len)
{
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    c ^= data[i];
    for (unsigned b = 0; b < 8u; ++b) {
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
  }
  return ~c;
}

static inline uint32_t headerCrc32 (const uint8_t *hdr, uint32_t hdrSize)
{
  uint32_t c = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < hdrSize; ++i) {
    const uint8_t byte = (i >= 16u && i < 20u) ? 0u : hdr[i];
    c ^= byte;
    for (unsigned b = 0; b < 8u; ++b) {
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
  }
  return ~c;
}

static inline bool isZero16 (const uint8_t *p)
{
  uint8_t acc = 0;
  for (unsigned i = 0; i < 16u; ++i) acc |= p[i];
  return acc == 0;
}

static inline bool nameEqUtf16 (const uint8_t *entry, const char *ascii)
{
  unsigned i = 0;
  for (; ascii[i] != '\0'; ++i) {
    if (i >= 36u) return false;
    if (entry[56u + i * 2u] != static_cast<uint8_t> (ascii[i]) || entry[56u + i * 2u + 1u] != 0u) return false;
  }
  if (i >= 36u) return true;
  return entry[56u + i * 2u] == 0u && entry[56u + i * 2u + 1u] == 0u;
}

struct GptHeader {
  uint32_t revision = 0;
  uint32_t headerSize = 0;
  uint32_t headerCrc = 0;
  uint32_t reserved = 0;
  uint64_t myLba = 0;
  uint64_t alternateLba = 0;
  uint64_t firstUsable = 0;
  uint64_t lastUsable = 0;
  uint8_t diskGuid[16] = {};
  uint64_t entriesLba = 0;
  uint32_t entryCount = 0;
  uint32_t entrySize = 0;
  uint32_t entriesCrc = 0;
  uint32_t entryBlocks = 0;
};

static inline bool parseAndVerifyHeader (const uint8_t *buf, uint64_t expectedMyLba, GptHeader *out, const char **why)
{
  static const uint8_t kSig[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
  if (memcmp (buf, kSig, 8) != 0) { *why = "bad-sig"; return false; }
  GptHeader h = {};
  h.revision = rd32 (buf + 8);
  h.headerSize = rd32 (buf + 12);
  h.headerCrc = rd32 (buf + 16);
  h.reserved = rd32 (buf + 20);
  h.myLba = rd64 (buf + 24);
  h.alternateLba = rd64 (buf + 32);
  h.firstUsable = rd64 (buf + 40);
  h.lastUsable = rd64 (buf + 48);
  memcpy (h.diskGuid, buf + 56, 16);
  h.entriesLba = rd64 (buf + 72);
  h.entryCount = rd32 (buf + 80);
  h.entrySize = rd32 (buf + 84);
  h.entriesCrc = rd32 (buf + 88);

  if (h.revision != kGptRevision1) { *why = "bad-rev"; return false; }
  if (h.headerSize < kMinHeaderBytes || h.headerSize > kSectorBytes) { *why = "bad-hsz"; return false; }
  if (h.reserved != 0u) { *why = "bad-rsv"; return false; }
  if (headerCrc32 (buf, h.headerSize) != h.headerCrc) { *why = "bad-hcrc"; return false; }
  if (h.myLba != expectedMyLba) { *why = "bad-mylba"; return false; }
  if (h.entrySize != kEntryBytes) { *why = "bad-entsz"; return false; }
  if (h.entryCount < 2u || h.entryCount > kMaxEntries) { *why = "bad-nent"; return false; }
  const uint32_t entryBytes = h.entryCount * kEntryBytes;
  h.entryBlocks = (entryBytes + kSectorBytes - 1u) / kSectorBytes;
  if (h.entryBlocks < 1u || h.entryBlocks > kMaxEntryBlocks) { *why = "bad-eblk"; return false; }
  if (h.firstUsable > h.lastUsable) { *why = "bad-usable"; return false; }
  *out = h;
  return true;
}

static inline bool validateHeaderGeometry (const GptHeader &pri, const GptHeader &bak, const char **why)
{
  if (pri.myLba != 1u) { *why = "pri-mylba"; return false; }
  if (pri.alternateLba <= 6u || pri.alternateLba > 0xFFFFFFFFULL) { *why = "pri-altlba"; return false; }
  if (bak.myLba != pri.alternateLba || bak.alternateLba != 1u) { *why = "bak-lba-link"; return false; }
  if (bak.headerSize != pri.headerSize) { *why = "mismatch-hsz"; return false; }
  if (bak.firstUsable != pri.firstUsable) { *why = "mismatch-firstu"; return false; }
  if (bak.lastUsable != pri.lastUsable) { *why = "mismatch-lastu"; return false; }
  if (bak.entryCount != pri.entryCount) { *why = "mismatch-nent"; return false; }
  if (bak.entrySize != pri.entrySize) { *why = "mismatch-entsz"; return false; }
  if (memcmp (bak.diskGuid, pri.diskGuid, 16) != 0) { *why = "mismatch-guid"; return false; }
  if (pri.entriesLba < 2u || pri.entriesLba > 0xFFFFFFFFULL - pri.entryBlocks) { *why = "pri-entlba"; return false; }
  if (pri.entriesLba + pri.entryBlocks > pri.firstUsable) { *why = "pri-ent-overlap"; return false; }
  if (pri.lastUsable >= pri.alternateLba) { *why = "lastu-oob"; return false; }
  if (bak.entriesLba <= bak.lastUsable || bak.entriesLba > 0xFFFFFFFFULL - bak.entryBlocks) { *why = "bak-entlba"; return false; }
  if (bak.entriesLba + bak.entryBlocks > bak.myLba) { *why = "bak-ent-overlap"; return false; }
  if (bak.entriesLba <= pri.entriesLba + pri.entryBlocks) { *why = "pri-bak-overlap"; return false; }
  return true;
}

static inline bool validateHeaderPair (const GptHeader &pri, const GptHeader &bak, const char **why)
{
  if (!validateHeaderGeometry (pri, bak, why)) return false;
  if (bak.entriesCrc != pri.entriesCrc) { *why = "mismatch-ecrc"; return false; }
  return true;
}

static inline bool isFallbackBootAHealthy (uint8_t a6)
{
  // prio=2 (0b10), act=0, tries>=1, succ=1, unboot=0
  return (a6 & 0xc7u) == 0x42u && ((a6 >> 3) & 7u) >= 1u;
}

enum class SwitchPlan : uint8_t {
  AblFallback = 0, // Slot B active in GUIDs/BootLUN -> boot_b=0x07, boot_a=0x7a (ABL HandleActiveSlotUnbootable swaps all LUNs)
  DirectSlotA = 1, // Slot A already active in GUIDs -> boot_a=0x7f, boot_b=0x82
};

enum class Status : uint8_t {
  Ok = 0,
  AlreadyArmed,
  DryRunOk,
  NotReady,
  NotWritable,
  InvalidGpt,
  IoError,
  VerifyFailed,
  NoMemory,
};

struct Result {
  Status status = Status::NotReady;
  SwitchPlan plan = SwitchPlan::AblFallback;
  bool bootLunOk = false;
  uint8_t bootLun = 0;
  bool bootLunGuidMismatch = false;
  char guidOwner = '?';      // 'A', 'B', or '?'
  uint8_t origA6 = 0;
  uint8_t origB6 = 0;
  uint8_t bakA6 = 0;
  uint8_t bakB6 = 0;
  bool priBakAttr6Diff = false;
  bool bakStale = false;
  const char *bakStaleReason = "";
  uint32_t bakDiffBytes = 0;
  uint8_t newA6 = 0;
  uint8_t newB6 = 0;
  int idxA = -1;
  int idxB = -1;
  uint32_t priHdrCrc = 0;
  uint32_t bakHdrCrc = 0;
  uint32_t entriesCrc = 0;
  int divEntry = -1;         // first non-attr6 divergence entry index (or -2 for trailing pad)
  uint32_t divOffset = 0;
  uint8_t divPriByte = 0;
  uint8_t divBakByte = 0;
  char lun0Slot = '?';       // 'A', 'B', 'X'(both), '0'(none), '?'(unreadable)
  char lun1Active = '?';     // '1', '0', '?'
  char lun2Active = '?';     // '1', '0', '?'
  char lun4UefiSlot = '-';   // 'A', 'B', 'X', '0', '-'
  const char *detail = "";

  bool succeeded () const
  {
    return status == Status::Ok || status == Status::AlreadyArmed || status == Status::DryRunOk;
  }

  void formatStatus (char *out, size_t cap) const
  {
    if (!out || !cap) return;
    const char *tag = "err";
    switch (status) {
      case Status::Ok:           tag = "ok"; break;
      case Status::AlreadyArmed: tag = "ok(already-armed)"; break;
      case Status::DryRunOk:     tag = "dry-run"; break;
      case Status::NotReady:     tag = "err(not-ready)"; break;
      case Status::NotWritable:  tag = "err(not-writable)"; break;
      case Status::InvalidGpt:   tag = "refuse"; break;
      case Status::IoError:      tag = "err(io)"; break;
      case Status::VerifyFailed: tag = "err(verify)"; break;
      case Status::NoMemory:     tag = "err(nomem)"; break;
    }
    const char *planStr = (plan == SwitchPlan::AblFallback) ? "abl-fallback" : "direct-slot-a";
    char bootLunStr[24];
    if (!bootLunOk) {
      snprintf (bootLunStr, sizeof (bootLunStr), "err");
    } else if (bootLun == 1u) {
      snprintf (bootLunStr, sizeof (bootLunStr), "1(A)");
    } else if (bootLun == 2u) {
      snprintf (bootLunStr, sizeof (bootLunStr), bootLunGuidMismatch ? "2(B-MISMATCH)" : "2(B)");
    } else {
      snprintf (bootLunStr, sizeof (bootLunStr), "%u", static_cast<unsigned> (bootLun));
    }
    if (!succeeded ()) {
      if (divEntry != -1) {
        snprintf (out, cap, "%s reason=%s(e=%d,o=%u,p=%02x,b=%02x) bootLun=%s guid=%c a:%02x b:%02x lun0=%c lun1=%c lun2=%c uefi=%c",
                  tag, (detail && *detail) ? detail : "div", divEntry, static_cast<unsigned> (divOffset),
                  static_cast<unsigned> (divPriByte), static_cast<unsigned> (divBakByte),
                  bootLunStr, guidOwner,
                  static_cast<unsigned> (origA6), static_cast<unsigned> (origB6),
                  lun0Slot, lun1Active, lun2Active, lun4UefiSlot);
        return;
      }
      snprintf (out, cap, "%s reason=%s bootLun=%s guid=%c a:%02x b:%02x lun0=%c lun1=%c lun2=%c uefi=%c",
                tag, (detail && *detail) ? detail : "unknown", bootLunStr, guidOwner,
                static_cast<unsigned> (origA6), static_cast<unsigned> (origB6),
                lun0Slot, lun1Active, lun2Active, lun4UefiSlot);
      return;
    }
    char bakDiffStr[48];
    if (bakStale) {
      snprintf (bakDiffStr, sizeof (bakDiffStr), " bak=stale(%s,diff=%u,%02x/%02x)",
                (bakStaleReason && *bakStaleReason) ? bakStaleReason : "bad",
                static_cast<unsigned> (bakDiffBytes),
                static_cast<unsigned> (bakA6), static_cast<unsigned> (bakB6));
    } else if (priBakAttr6Diff) {
      snprintf (bakDiffStr, sizeof (bakDiffStr), " bakdiff=%02x/%02x",
                static_cast<unsigned> (bakA6), static_cast<unsigned> (bakB6));
    } else {
      bakDiffStr[0] = '\0';
    }
    snprintf (out, cap,
              "%s plan=%s bootLun=%s guid=%c idx=%d/%d a:%02x->%02x b:%02x->%02x%s pri=%08x bak=%08x ent=%08x lun0=%c lun1=%c lun2=%c uefi=%c",
              tag, planStr, bootLunStr, guidOwner, idxA, idxB,
              static_cast<unsigned> (origA6), static_cast<unsigned> (newA6),
              static_cast<unsigned> (origB6), static_cast<unsigned> (newB6),
              bakDiffStr,
              static_cast<unsigned> (priHdrCrc), static_cast<unsigned> (bakHdrCrc), static_cast<unsigned> (entriesCrc),
              lun0Slot, lun1Active, lun2Active, lun4UefiSlot);
  }
};

struct SlotIo {
  void *ctx = nullptr;
  bool writesEnabled = false;
  bool (*read4k) (void *ctx, uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) = nullptr;
  bool (*armLun4GptWrite) (void *ctx, const Lun4WriteRanges &ranges) = nullptr;
  void (*disarmLun4GptWrite) (void *ctx) = nullptr;
  bool (*writeLun4Gpt4k) (void *ctx, uint64_t lba, uint32_t blocks, const void *src) = nullptr;
  bool (*syncLun4) (void *ctx) = nullptr;
  bool (*queryBootLunEn) (void *ctx, uint8_t *outVal) = nullptr;
  void *(*alloc4k) (void *ctx, size_t bytes) = nullptr;
  void (*free4k) (void *ctx, void *ptr, size_t bytes) = nullptr;
};

namespace detail {

struct BufGuard {
  SlotIo *io = nullptr;
  uint8_t *ptr = nullptr;
  size_t bytes = 0;
  ~BufGuard ()
  {
    if (io && ptr && io->free4k) io->free4k (io->ctx, ptr, bytes);
  }
  bool alloc (SlotIo &s, size_t n)
  {
    io = &s;
    bytes = n;
    ptr = static_cast<uint8_t *> (s.alloc4k (s.ctx, n));
    if (ptr) memset (ptr, 0, n);
    return ptr != nullptr;
  }
};

struct ArmGuard {
  SlotIo *io = nullptr;
  bool armed = false;
  ~ArmGuard () { disarm (); }
  bool arm (SlotIo &s, const Lun4WriteRanges &r)
  {
    io = &s;
    if (!s.armLun4GptWrite || !s.armLun4GptWrite (s.ctx, r)) return false;
    armed = true;
    return true;
  }
  void disarm ()
  {
    if (armed && io && io->disarmLun4GptWrite) {
      io->disarmLun4GptWrite (io->ctx);
    }
    armed = false;
  }
};

static inline char pairActiveCode (int actA, int actB)
{
  if (actA < 0 && actB < 0) return '-';
  const bool a = actA > 0;
  const bool b = actB > 0;
  if (a && b) return 'X';
  if (a) return 'A';
  if (b) return 'B';
  return '0';
}

// Read-only diagnostic probe of LUN 0 (vbmeta_system_a/b), LUN 1 (xbl_a), LUN 2 (xbl_b).
// Never writes, never fails the main LUN 4 operation.
static inline void probeSecondaryLunsReadOnly (SlotIo &io, uint8_t *tmpHdr, uint8_t *tmpEnt, Result *res)
{
  // LUN 0: check vbmeta_system_a / vbmeta_system_b active bit (first 32 entries fit in 1 4K block).
  {
    GptHeader h = {};
    const char *why = "";
    if (io.read4k (io.ctx, 0, 1, 1, tmpHdr) && parseAndVerifyHeader (tmpHdr, 1, &h, &why) &&
        h.entriesLba >= 2u && h.entriesLba <= 0xFFFFFFFFULL && io.read4k (io.ctx, 0, h.entriesLba, 1, tmpEnt)) {
      const uint32_t limit = h.entryCount < 32u ? h.entryCount : 32u;
      int actA = -1, actB = -1;
      for (uint32_t i = 0; i < limit; ++i) {
        const uint8_t *e = tmpEnt + i * kEntryBytes;
        if (isZero16 (e)) continue;
        if (nameEqUtf16 (e, "vbmeta_system_a")) actA = (e[kAttr6Offset] & 0x04u) ? 1 : 0;
        else if (nameEqUtf16 (e, "vbmeta_system_b")) actB = (e[kAttr6Offset] & 0x04u) ? 1 : 0;
      }
      res->lun0Slot = pairActiveCode (actA, actB);
    }
  }
  // LUN 1: xbl_a active bit
  {
    GptHeader h = {};
    const char *why = "";
    if (io.read4k (io.ctx, 1, 1, 1, tmpHdr) && parseAndVerifyHeader (tmpHdr, 1, &h, &why) &&
        h.entriesLba >= 2u && h.entriesLba <= 0xFFFFFFFFULL && io.read4k (io.ctx, 1, h.entriesLba, 1, tmpEnt)) {
      const uint32_t limit = h.entryCount < 32u ? h.entryCount : 32u;
      for (uint32_t i = 0; i < limit; ++i) {
        const uint8_t *e = tmpEnt + i * kEntryBytes;
        if (isZero16 (e)) continue;
        if (nameEqUtf16 (e, "xbl_a")) {
          res->lun1Active = (e[kAttr6Offset] & 0x04u) ? '1' : '0';
          break;
        }
      }
    }
  }
  // LUN 2: xbl_b active bit
  {
    GptHeader h = {};
    const char *why = "";
    if (io.read4k (io.ctx, 2, 1, 1, tmpHdr) && parseAndVerifyHeader (tmpHdr, 1, &h, &why) &&
        h.entriesLba >= 2u && h.entriesLba <= 0xFFFFFFFFULL && io.read4k (io.ctx, 2, h.entriesLba, 1, tmpEnt)) {
      const uint32_t limit = h.entryCount < 32u ? h.entryCount : 32u;
      for (uint32_t i = 0; i < limit; ++i) {
        const uint8_t *e = tmpEnt + i * kEntryBytes;
        if (isZero16 (e)) continue;
        if (nameEqUtf16 (e, "xbl_b")) {
          res->lun2Active = (e[kAttr6Offset] & 0x04u) ? '1' : '0';
          break;
        }
      }
    }
  }
}

static inline bool verifyOnlyHeaderCrcFieldsChanged (const uint8_t *orig, const uint8_t *mod)
{
  for (uint32_t i = 0; i < kSectorBytes; ++i) {
    if ((i >= 16u && i < 20u) || (i >= 88u && i < 92u)) continue;
    if (orig[i] != mod[i]) return false;
  }
  return true;
}

static inline bool verifyOnlyTwoAttr6BytesChanged (const uint8_t *orig, const uint8_t *mod, size_t len, size_t offA, size_t offB)
{
  for (size_t i = 0; i < len; ++i) {
    if (i == offA || i == offB) continue;
    if (orig[i] != mod[i]) return false;
  }
  return true;
}

static inline void wr64 (uint8_t *p, uint64_t v)
{
  wr32 (p, static_cast<uint32_t> (v & 0xFFFFFFFFu));
  wr32 (p + 4, static_cast<uint32_t> (v >> 32));
}

static inline void buildBackupHeaderFromPrimary (const uint8_t *priHdrBuf, const GptHeader &pri, uint32_t entriesCrc,
                                                 uint8_t *bakHdrBuf, GptHeader *bakOut)
{
  memcpy (bakHdrBuf, priHdrBuf, kSectorBytes);
  const uint64_t bakEntLba = pri.alternateLba - pri.entryBlocks;
  wr64 (bakHdrBuf + 24, pri.alternateLba);
  wr64 (bakHdrBuf + 32, 1u);
  wr64 (bakHdrBuf + 72, bakEntLba);
  wr32 (bakHdrBuf + 88, entriesCrc);
  wr32 (bakHdrBuf + 16, 0u);
  const uint32_t hcrc = headerCrc32 (bakHdrBuf, pri.headerSize);
  wr32 (bakHdrBuf + 16, hcrc);
  *bakOut = pri;
  bakOut->myLba = pri.alternateLba;
  bakOut->alternateLba = 1u;
  bakOut->entriesLba = bakEntLba;
  bakOut->entriesCrc = entriesCrc;
  bakOut->headerCrc = hcrc;
}

} // namespace detail

static inline Result executeForceSlotA (SlotIo &io, bool dryRun)
{
  Result res = {};
  if (!io.read4k || !io.alloc4k || !io.free4k) {
    res.status = Status::NotReady;
    res.detail = "io-not-ready";
    return res;
  }

  // Query UFS bBootLunEn (IDN 0x00, read-only) up front for diagnostics and slot awareness.
  if (io.queryBootLunEn) {
    uint8_t val = 0;
    if (io.queryBootLunEn (io.ctx, &val)) {
      res.bootLunOk = true;
      res.bootLun = val;
    }
  }

  detail::BufGuard priHdr, bakHdr, origPriHdr, origBakHdr, rbHdr;
  if (!priHdr.alloc (io, kSectorBytes) || !bakHdr.alloc (io, kSectorBytes) ||
      !origPriHdr.alloc (io, kSectorBytes) || !origBakHdr.alloc (io, kSectorBytes) ||
      !rbHdr.alloc (io, kSectorBytes)) {
    res.status = Status::NoMemory;
    res.detail = "alloc-hdr";
    return res;
  }

  // Read-only secondary LUN diagnostic probe (reusing origPriHdr/origBakHdr before snapshotting).
  detail::probeSecondaryLunsReadOnly (io, origPriHdr.ptr, origBakHdr.ptr, &res);
  memset (origPriHdr.ptr, 0, kSectorBytes);
  memset (origBakHdr.ptr, 0, kSectorBytes);

  // 1. Read & strictly verify LUN 4 Primary GPT header (LBA 1). Primary GPT is authoritative and MUST be 100% valid.
  if (!io.read4k (io.ctx, 4, 1, 1, priHdr.ptr)) {
    res.status = Status::IoError;
    res.detail = "read-pri-hdr";
    return res;
  }
  GptHeader pri = {};
  const char *why = "";
  if (!parseAndVerifyHeader (priHdr.ptr, 1u, &pri, &why)) {
    res.status = Status::InvalidGpt;
    res.detail = why;
    return res;
  }
  if (pri.alternateLba <= 6u || pri.alternateLba > 0xFFFFFFFFULL) {
    res.status = Status::InvalidGpt;
    res.detail = "pri-altlba";
    return res;
  }
  if (pri.entriesLba < 2u || pri.entriesLba > 0xFFFFFFFFULL - pri.entryBlocks) {
    res.status = Status::InvalidGpt;
    res.detail = "pri-entlba";
    return res;
  }
  if (pri.entriesLba + pri.entryBlocks > pri.firstUsable) {
    res.status = Status::InvalidGpt;
    res.detail = "pri-ent-overlap";
    return res;
  }
  if (pri.lastUsable >= pri.alternateLba || pri.alternateLba - pri.entryBlocks <= pri.lastUsable ||
      pri.alternateLba - pri.entryBlocks <= pri.entriesLba + pri.entryBlocks) {
    res.status = Status::InvalidGpt;
    res.detail = "lastu-oob";
    return res;
  }

  // 2. Allocate & read Primary entry array FIRST and verify Primary entries CRC + boot_a/boot_b before inspecting Backup.
  const size_t entryBytes = static_cast<size_t> (pri.entryCount) * kEntryBytes;
  const size_t entryPad = static_cast<size_t> (pri.entryBlocks) * kSectorBytes;
  detail::BufGuard priEnt, bakEnt, origEnt;
  if (!priEnt.alloc (io, entryPad) || !bakEnt.alloc (io, entryPad) || !origEnt.alloc (io, entryPad)) {
    res.status = Status::NoMemory;
    res.detail = "alloc-entries";
    return res;
  }
  if (!io.read4k (io.ctx, 4, pri.entriesLba, pri.entryBlocks, priEnt.ptr)) {
    res.status = Status::IoError;
    res.detail = "read-pri-entries";
    return res;
  }
  if (crc32 (priEnt.ptr, entryBytes) != pri.entriesCrc) {
    res.status = Status::InvalidGpt;
    res.detail = "pri-ecrc-mismatch";
    return res;
  }

  // 3. Locate unique boot_a and boot_b (plus optional uefi_a/uefi_b for diagnostics) in verified Primary GPT.
  int idxA = -1, idxB = -1;
  int countA = 0, countB = 0;
  int uefiActA = -1, uefiActB = -1;
  for (uint32_t i = 0; i < pri.entryCount; ++i) {
    const uint8_t *e = priEnt.ptr + static_cast<size_t> (i) * kEntryBytes;
    if (isZero16 (e)) continue;
    if (nameEqUtf16 (e, "boot_a")) {
      idxA = static_cast<int> (i);
      ++countA;
    } else if (nameEqUtf16 (e, "boot_b")) {
      idxB = static_cast<int> (i);
      ++countB;
    } else if (nameEqUtf16 (e, "uefi_a")) {
      uefiActA = (e[kAttr6Offset] & 0x04u) ? 1 : 0;
    } else if (nameEqUtf16 (e, "uefi_b")) {
      uefiActB = (e[kAttr6Offset] & 0x04u) ? 1 : 0;
    }
  }
  res.lun4UefiSlot = detail::pairActiveCode (uefiActA, uefiActB);

  if (countA != 1 || countB != 1 || idxA < 0 || idxB < 0 || idxA == idxB) {
    res.status = Status::InvalidGpt;
    res.detail = (countA == 0) ? "missing-boot-a"
               : (countB == 0) ? "missing-boot-b"
                               : "duplicate-boot-entry";
    return res;
  }

  const size_t offEntryA = static_cast<size_t> (idxA) * kEntryBytes;
  const size_t offEntryB = static_cast<size_t> (idxB) * kEntryBytes;
  const uint8_t *ea = priEnt.ptr + offEntryA;
  const uint8_t *eb = priEnt.ptr + offEntryB;

  res.idxA = idxA;
  res.idxB = idxB;
  res.origA6 = ea[kAttr6Offset];
  res.origB6 = eb[kAttr6Offset];
  res.priHdrCrc = pri.headerCrc;
  res.entriesCrc = pri.entriesCrc;

  auto entryValid = [&] (const uint8_t *e) -> bool {
    if (isZero16 (e) || isZero16 (e + 16)) return false;
    const uint64_t first = rd64 (e + 32);
    const uint64_t last = rd64 (e + 40);
    return first >= pri.firstUsable && last <= pri.lastUsable && first <= last;
  };
  if (!entryValid (ea) || !entryValid (eb)) {
    res.status = Status::InvalidGpt;
    res.detail = "bad-boot-bounds";
    return res;
  }

  // 4. Read & verify LUN 4 Backup GPT header (alternateLba) and entries.
  //    - If Backup header is CRC-valid but disagrees on structural geometry/diskGuid -> REFUSE (real conflict!).
  //    - If Backup header + entries are BOTH CRC-valid: every byte outside boot_a/boot_b attr[6] MUST match Primary,
  //      else REFUSE (conflicting valid partition tables!).
  //    - If Backup header OR Backup entries fail their OWN CRC while Primary GPT is 100% CRC-valid (e.g. ABL/9008
  //      left a stale Backup GPT after updating Primary): mark bakStale=true and rebuild Backup cleanly from Primary
  //      per UEFI GPT spec 5.3.2 on execute!
  if (!io.read4k (io.ctx, 4, pri.alternateLba, 1, bakHdr.ptr)) {
    res.status = Status::IoError;
    res.detail = "read-bak-hdr";
    return res;
  }
  GptHeader bak = {};
  bool bakHdrRebuilt = false;
  const size_t allowOffA = offEntryA + kAttr6Offset;
  const size_t allowOffB = offEntryB + kAttr6Offset;

  if (!parseAndVerifyHeader (bakHdr.ptr, pri.alternateLba, &bak, &why)) {
    res.bakStale = true;
    res.bakStaleReason = why;
    bakHdrRebuilt = true;
    detail::buildBackupHeaderFromPrimary (priHdr.ptr, pri, pri.entriesCrc, bakHdr.ptr, &bak);
    if (!validateHeaderGeometry (pri, bak, &why)) {
      res.status = Status::InvalidGpt;
      res.detail = why;
      return res;
    }
    if (io.read4k (io.ctx, 4, bak.entriesLba, pri.entryBlocks, bakEnt.ptr)) {
      res.bakA6 = bakEnt.ptr[allowOffA];
      res.bakB6 = bakEnt.ptr[allowOffB];
      for (size_t i = 0; i < entryPad; ++i) {
        if (priEnt.ptr[i] != bakEnt.ptr[i]) res.bakDiffBytes++;
      }
    }
  } else {
    if (!validateHeaderGeometry (pri, bak, &why)) {
      res.status = Status::InvalidGpt;
      res.detail = why;
      return res;
    }
    if (!io.read4k (io.ctx, 4, bak.entriesLba, pri.entryBlocks, bakEnt.ptr)) {
      res.status = Status::IoError;
      res.detail = "read-bak-entries";
      return res;
    }
    res.bakA6 = bakEnt.ptr[allowOffA];
    res.bakB6 = bakEnt.ptr[allowOffB];
    res.bakHdrCrc = bak.headerCrc;

    if (crc32 (bakEnt.ptr, entryBytes) != bak.entriesCrc) {
      res.bakStale = true;
      res.bakStaleReason = "bak-ecrc";
      for (size_t i = 0; i < entryPad; ++i) {
        if (priEnt.ptr[i] != bakEnt.ptr[i]) res.bakDiffBytes++;
      }
    } else {
      for (size_t i = 0; i < entryPad; ++i) {
        if (priEnt.ptr[i] == bakEnt.ptr[i]) continue;
        if (i == allowOffA || i == allowOffB) {
          res.priBakAttr6Diff = true;
          continue;
        }
        res.divEntry = (i < entryBytes) ? static_cast<int> (i / kEntryBytes) : -2;
        res.divOffset = (i < entryBytes) ? static_cast<uint32_t> (i % kEntryBytes) : static_cast<uint32_t> (i - entryBytes);
        res.divPriByte = priEnt.ptr[i];
        res.divBakByte = bakEnt.ptr[i];
        res.status = Status::InvalidGpt;
        res.detail = "pri-bak-entries-diverge";
        return res;
      }
    }
  }

  // 5. Inspect Qualcomm Type GUID ownership & bBootLunEn to choose the mismatch-free plan.
  const bool aHasBootGuid = (memcmp (ea, kPtnBootGuid, 16) == 0);
  const bool aHasSwapGuid = (memcmp (ea, kPtnSwapGuid, 16) == 0);
  const bool bHasBootGuid = (memcmp (eb, kPtnBootGuid, 16) == 0);
  const bool bHasSwapGuid = (memcmp (eb, kPtnSwapGuid, 16) == 0);

  if ((aHasSwapGuid && bHasSwapGuid) || (aHasBootGuid && bHasBootGuid)) {
    res.status = Status::InvalidGpt;
    res.detail = aHasSwapGuid ? "both-swap-guid" : "both-boot-guid";
    return res;
  }

  if (bHasBootGuid && aHasSwapGuid) {
    res.guidOwner = 'B';
    res.plan = SwitchPlan::AblFallback;
    res.bootLunGuidMismatch = (res.bootLunOk && res.bootLun == 1u);
  } else if (aHasBootGuid && bHasSwapGuid) {
    res.guidOwner = 'A';
    res.plan = SwitchPlan::DirectSlotA;
    res.bootLunGuidMismatch = (res.bootLunOk && res.bootLun == 2u);
  } else {
    res.guidOwner = '?';
    if (res.bootLunOk && res.bootLun == 2u) {
      res.plan = SwitchPlan::AblFallback;
    } else if (!res.bootLunOk && (res.origB6 & 0x04u) != 0u) {
      res.plan = SwitchPlan::AblFallback;
    } else {
      res.plan = SwitchPlan::DirectSlotA;
    }
  }

  bool alreadyArmed = false;
  if (res.plan == SwitchPlan::AblFallback) {
    const bool priArmed = (res.origB6 == kFallbackBootBAttr6) && isFallbackBootAHealthy (res.origA6);
    alreadyArmed = priArmed && !res.priBakAttr6Diff && !res.bakStale;
    res.newA6 = priArmed ? res.origA6 : kFallbackBootAAttr6;
    res.newB6 = kFallbackBootBAttr6;
  } else {
    const bool priArmed = (res.origA6 == kDirectBootAAttr6) && (res.origB6 == kDirectBootBAttr6);
    alreadyArmed = priArmed && !res.priBakAttr6Diff && !res.bakStale;
    res.newA6 = kDirectBootAAttr6;
    res.newB6 = kDirectBootBAttr6;
  }

  if (dryRun) {
    res.status = Status::DryRunOk;
    return res;
  }
  if (alreadyArmed) {
    res.status = Status::AlreadyArmed;
    return res;
  }
  if (!io.writesEnabled || !io.armLun4GptWrite || !io.disarmLun4GptWrite || !io.writeLun4Gpt4k || !io.syncLun4) {
    res.status = Status::NotWritable;
    res.detail = "writes-disabled";
    return res;
  }

  // 6. Snapshot originals, mutate ONLY boot_a/boot_b attr[6] and recompute CRCs.
  memcpy (origPriHdr.ptr, priHdr.ptr, kSectorBytes);
  memcpy (origBakHdr.ptr, bakHdr.ptr, kSectorBytes);
  memcpy (origEnt.ptr, priEnt.ptr, entryPad);

  priEnt.ptr[offEntryA + kAttr6Offset] = res.newA6;
  priEnt.ptr[offEntryB + kAttr6Offset] = res.newB6;

  const uint32_t newEntCrc = crc32 (priEnt.ptr, entryBytes);
  wr32 (priHdr.ptr + 88, newEntCrc);
  wr32 (priHdr.ptr + 16, 0u);
  const uint32_t newPriCrc = headerCrc32 (priHdr.ptr, pri.headerSize);
  wr32 (priHdr.ptr + 16, newPriCrc);

  wr32 (bakHdr.ptr + 88, newEntCrc);
  wr32 (bakHdr.ptr + 16, 0u);
  const uint32_t newBakCrc = headerCrc32 (bakHdr.ptr, bak.headerSize);
  wr32 (bakHdr.ptr + 16, newBakCrc);

  // 7. Pre-write self-audit:
  //    - ALWAYS prove ONLY boot_a/boot_b attr[6] changed in Primary entries and ONLY CRC fields changed in Primary header.
  //    - When Backup was not stale, ALSO prove ONLY boot_a/boot_b attr[6] changed vs original Backup entries.
  //    - When Backup header was not rebuilt, prove ONLY CRC fields changed in Backup header.
  //    - ALWAYS prove both final headers + entry array pass full GPT validation with matching entriesCrc!
  GptHeader chkPri = {}, chkBak = {};
  if (!detail::verifyOnlyTwoAttr6BytesChanged (origEnt.ptr, priEnt.ptr, entryPad, allowOffA, allowOffB) ||
      (!res.bakStale && !detail::verifyOnlyTwoAttr6BytesChanged (bakEnt.ptr, priEnt.ptr, entryPad, allowOffA, allowOffB)) ||
      !detail::verifyOnlyHeaderCrcFieldsChanged (origPriHdr.ptr, priHdr.ptr) ||
      (!bakHdrRebuilt && !detail::verifyOnlyHeaderCrcFieldsChanged (origBakHdr.ptr, bakHdr.ptr)) ||
      !parseAndVerifyHeader (priHdr.ptr, 1u, &chkPri, &why) ||
      !parseAndVerifyHeader (bakHdr.ptr, pri.alternateLba, &chkBak, &why) ||
      !validateHeaderPair (chkPri, chkBak, &why) ||
      crc32 (priEnt.ptr, entryBytes) != chkPri.entriesCrc) {
    res.status = Status::InvalidGpt;
    res.detail = "self-audit-failed";
    return res;
  }

  // 8. Arm LUN 4 GPT-only write gate and write Backup first, then Primary, syncing after each.
  Lun4WriteRanges ranges = {};
  ranges.priHdrLba = 1u;
  ranges.priEntLba = pri.entriesLba;
  ranges.bakEntLba = bak.entriesLba;
  ranges.bakHdrLba = bak.myLba;
  ranges.entryBlocks = pri.entryBlocks;
  if (!lun4WriteRangesValid (ranges)) {
    res.status = Status::InvalidGpt;
    res.detail = "invalid-write-ranges";
    return res;
  }

  {
    detail::ArmGuard armGuard;
    if (!armGuard.arm (io, ranges)) {
      res.status = Status::NotWritable;
      res.detail = "arm-refused";
      return res;
    }
    if (!io.writeLun4Gpt4k (io.ctx, ranges.bakEntLba, ranges.entryBlocks, priEnt.ptr)) {
      res.status = Status::IoError;
      res.detail = "write-bak-entries";
      return res;
    }
    if (!io.writeLun4Gpt4k (io.ctx, ranges.bakHdrLba, 1u, bakHdr.ptr)) {
      res.status = Status::IoError;
      res.detail = "write-bak-hdr";
      return res;
    }
    if (!io.syncLun4 (io.ctx)) {
      res.status = Status::IoError;
      res.detail = "sync-bak";
      return res;
    }
    if (!io.writeLun4Gpt4k (io.ctx, ranges.priEntLba, ranges.entryBlocks, priEnt.ptr)) {
      res.status = Status::IoError;
      res.detail = "write-pri-entries";
      return res;
    }
    if (!io.writeLun4Gpt4k (io.ctx, ranges.priHdrLba, 1u, priHdr.ptr)) {
      res.status = Status::IoError;
      res.detail = "write-pri-hdr";
      return res;
    }
    if (!io.syncLun4 (io.ctx)) {
      res.status = Status::IoError;
      res.detail = "sync-pri";
      return res;
    }
    armGuard.disarm ();
  }

  // 9. Readback verification: confirm every single written block on LUN 4 matches byte-for-byte.
  if (!io.read4k (io.ctx, 4, ranges.priHdrLba, 1u, rbHdr.ptr) || memcmp (rbHdr.ptr, priHdr.ptr, kSectorBytes) != 0) {
    res.status = Status::VerifyFailed;
    res.detail = "verify-pri-hdr";
    return res;
  }
  if (!io.read4k (io.ctx, 4, ranges.priEntLba, ranges.entryBlocks, bakEnt.ptr) || memcmp (bakEnt.ptr, priEnt.ptr, entryPad) != 0) {
    res.status = Status::VerifyFailed;
    res.detail = "verify-pri-entries";
    return res;
  }
  if (!io.read4k (io.ctx, 4, ranges.bakHdrLba, 1u, rbHdr.ptr) || memcmp (rbHdr.ptr, bakHdr.ptr, kSectorBytes) != 0) {
    res.status = Status::VerifyFailed;
    res.detail = "verify-bak-hdr";
    return res;
  }
  if (!io.read4k (io.ctx, 4, ranges.bakEntLba, ranges.entryBlocks, bakEnt.ptr) || memcmp (bakEnt.ptr, priEnt.ptr, entryPad) != 0) {
    res.status = Status::VerifyFailed;
    res.detail = "verify-bak-entries";
    return res;
  }

  res.priHdrCrc = newPriCrc;
  res.bakHdrCrc = newBakCrc;
  res.entriesCrc = newEntCrc;
  res.status = Status::Ok;
  return res;
}

} // namespace baldur_slot
