// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for the LUN 0 root layout and publication of the
// separate macos and diagnostic ranges. The GPT fixtures use the tablet's
// geometry and an independent CRC32 and GUID encoder.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <strings.h>
#include <vector>

#include "Baldur.h"
#include "RootDiagnostics.h"
#include "UfsAsyncQueue.h"

namespace {
// The kernel types and services RootLayout.h uses (RootCommands.h and NativeUfs.cpp provide them in the driver).
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnIOError = 1;
struct PartitionRange {
  uint64_t first, last;
  bool contains (uint64_t lba, uint32_t blocks) const {
    return first && blocks && lba >= first && lba <= last && blocks - 1 <= last - lba;
  }
};
PartitionRange gAllowedData, gAllowedDiag;
UfsRootDiagnostics gRootDiagnostic;
struct IOLock { bool held = false; } gHostLock, gIrqLock, gTimeoutLock;
void IOLockLock (IOLock *lock) { assert (!lock->held); lock->held = true; }
void IOLockUnlock (IOLock *lock) { assert (lock->held); lock->held = false; }
struct Host { IOLock *lock = &gHostLock; bool ready = true, down = false; } gHost;
struct Power { bool timerFailed = false, on = true, clocksUp = true; } gPower;
bool gRootDiagnosticEnabled;
const char *native_ufs_root_failure;
unsigned gPanics;
unsigned gLogLines;
void IOLog (const char *, ...) { assert (!gHostLock.held && !gIrqLock.held); ++gLogLines; }
void IOSleep (unsigned) { assert (!gHostLock.held && !gIrqLock.held); }
void panic (const char *, const char *) { ++gPanics; }
void rootStage (const char *stage) { gRootDiagnostic.stage = stage; }

struct Mmio {
  uint32_t reg[0x5c / 4] = {};
  uint32_t hcsOnStatusRead = 0;
  unsigned uecdlReads = 0, ueAcks = 0;
  uint32_t read32 (unsigned offset) {
    assert (gPower.on && gPower.clocksUp);
    if (offset == 0x20 && hcsOnStatusRead) {
      assert (gHostLock.held && !gAllowedData.first && !gAllowedDiag.first);
      reg[0x30 / 4] = hcsOnStatusRead;
      hcsOnStatusRead = 0;
    }
    const uint32_t value = reg[offset / 4];
    if (offset == kUfsUecdlOffset) {
      ++uecdlReads;
      reg[offset / 4] = 0;
    }
    return value;
  }
  void write32 (unsigned offset, uint32_t value)
  {
    assert (gPower.on && gPower.clocksUp);
    if (offset == 0x20) {
      if (value & kUfsUicError) ++ueAcks;
      reg[offset / 4] &= ~value;
    } else reg[offset / 4] = value;
  }
} gMmio;
UfsSdbQueue<Mmio> gQueue {gMmio};

struct Port {
  unsigned scheduled = 0, goodReads = 0;
  bool sawPublication = false;
  void lockIrq () { IOLockLock (&gIrqLock); }
  void unlockIrq ();
  void lockTimeout () { IOLockLock (&gTimeoutLock); }
  void unlockTimeout () { IOLockUnlock (&gTimeoutLock); }
  uint64_t now () { return 1; }
  uint32_t readOcs (unsigned) { return 0; }
  void wakeDirect (unsigned, int status, uint32_t ocs, bool live)
  {
    assert (!gIrqLock.held && status == kUfsAsyncOk && !ocs && !live);
    ++goodReads;
  }
  void armTimeout (uint64_t) {}
  void cancelTimeout () {}
  void scheduleDelivery (unsigned) { assert (false); }
  void prepareRequeue (unsigned) { assert (false); }
  void scheduleRecovery () { assert (!gIrqLock.held); ++scheduled; }
} gPort;
UfsAsyncEngine<UfsSdbQueue<Mmio>, Port> gEngine {gQueue, gPort};

bool hostInterruptMode () { return gQueue.irqReady; }
bool hostAsyncRecovering () { return gEngine.isRecovering (); }
bool hostAsyncDown () { return gEngine.isDown (); }
bool hostPowerUsableLocked ()
{
  assert (gHostLock.held);
  return gPower.on && gPower.clocksUp && gHost.ready && !gHost.down && !hostAsyncDown ();
}
UfsAhit &hostAhit () { return gQueue.ahit; }
bool hostCaptureUecdl (uint32_t is, bool recheck)
{
  assert (gHostLock.held && gIrqLock.held == hostInterruptMode ());
  UfsAhit &ahit = hostAhit ();
  const bool paInit = ahit.captureUecdl (is, [] { return gMmio.read32 (kUfsUecdlOffset); }, recheck);
  if (ahit.uecdlSnapshot ()) gRootDiagnostic.uic[1] = ahit.uecdl ();
  return paInit;
}
void hostFailLocked ()
{
  assert (gHostLock.held && !hostInterruptMode ());
  gHost.ready = false;
  gHost.down = true;
}
bool gRecoveryWorks;
unsigned gResets;

bool runRecovery ()
{
  IOLockLock (&gHostLock);
  assert (gEngine.isRecovering ());
  ++gResets;
  const bool timerOnly = gQueue.ahit.timerOnly (gMmio.reg[0x20 / 4]);
  if (gRecoveryWorks) {
    // A successful HCE stop and restart begins a clean interval with AHIT off.
    gPort.lockIrq ();
    gMmio.reg[0x18 / 4] = gMmio.reg[0x20 / 4] = gMmio.reg[kUfsUecdlOffset / 4] = 0;
    gMmio.reg[0x30 / 4] = 0x10f;
    gQueue.ahit.pending = 0;
    gQueue.ahit.forgetUecdl ();
    gQueue.ahit.publish (0);
    gPort.unlockIrq ();
  }
  gEngine.finishRecovery (gRecoveryWorks, gRecoveryWorks, [&] (bool ok) {
    assert (gHostLock.held && !gIrqLock.held && ok == gRecoveryWorks);
    gPower.timerFailed = !ok && timerOnly;
    gHost.ready = ok;
    gHost.down = !ok;
    IOLockUnlock (&gHostLock);
  });
  return gRecoveryWorks;
}

bool hostRecoverFault (const char *, uint32_t checkBit)
{
  assert (!gHostLock.held && !gIrqLock.held && hostInterruptMode () && checkBit == ~0U);
  if (gEngine.startRecovery (checkBit) || gEngine.isRecovering ()) return runRecovery ();
  return !hostAsyncDown ();
}

#include "RootFailure.h"

struct Read { uint8_t lun; uint64_t lba; uint32_t blocks; };
std::map<uint64_t, std::vector<uint8_t>> gBlocks;
std::vector<Read> gReads;
uint64_t gFailLba = UINT64_MAX;
void (*gCompleteRead) (uint64_t) = nullptr;

IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  gReads.push_back ({lun, lba, blocks});
  if (lba <= gFailLba && gFailLba < lba + blocks) return kIOReturnIOError;
  for (uint32_t i = 0; i < blocks; ++i) {
    auto block = gBlocks.find (lba + i);
    uint8_t *at = static_cast<uint8_t *> (dst) + i * 4096;
    if (block == gBlocks.end ()) memset (at, 0, 4096);
    else memcpy (at, block->second.data (), 4096);
  }
  if (gCompleteRead) gCompleteRead (lba);
  return kIOReturnSuccess;
}

#include "RootLayout.h"

void Port::unlockIrq ()
{
  const int outcome = __atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE);
  if (!sawPublication && (gLayoutReady || outcome > 0)) {
    assert (gHostLock.held && gIrqLock.held);
    assert (outcome == 1 && gLayoutReady && gAllowedData.first && gStoreGeometry.entryCount);
    sawPublication = true;
  }
  IOLockUnlock (&gIrqLock);
}

uint32_t crc32 (const uint8_t *data, size_t bytes)
{
  static uint32_t table[256];
  if (!table[1])
    for (uint32_t n = 0; n < 256; ++n) {
      uint32_t c = n;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320U ^ (c >> 1) : c >> 1;
      table[n] = c;
    }
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < bytes; ++i) crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
  return ~crc;
}

void put32 (uint8_t *at, uint32_t v) { for (int i = 0; i < 4; ++i) at[i] = uint8_t (v >> (8 * i)); }
void put64 (uint8_t *at, uint64_t v) { for (int i = 0; i < 8; ++i) at[i] = uint8_t (v >> (8 * i)); }

// A GUID string in GPT's mixed-endian byte order.
void putGuid (uint8_t *at, const char *text)
{
  unsigned v[16];
  sscanf (text, "%2x%2x%2x%2x-%2x%2x-%2x%2x-%2x%2x-%2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
          &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15]);
  static const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
  for (int i = 0; i < 16; ++i) at[i] = uint8_t (v[order[i]]);
}

constexpr const char *kApfs = "7C3457EF-0000-11AA-AA11-00306543ECAC";
constexpr const char *kLinux = "0FC63DAF-8483-4772-8E79-3D69D8477DE4";
constexpr const char *kEsp = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B";
constexpr const char *kUnused = "00000000-0000-0000-0000-000000000000";

struct Part { const char *type; uint64_t first, last; const char *name; };
constexpr uint64_t kDiagnosticFirst = 98252800;

// The tablet's LUN 0 (boards/baldur/board.toml): 124196864 sectors of 4096 bytes, entries at LBA 2..5, last usable LBA 124196858.
struct Gpt {
  uint64_t backup = 124196863, firstUsable = 6, lastUsable = 124196858, entriesLba = 2;
  uint32_t count = 128, revision = 0x00010000;
  std::vector<Part> parts = {{kLinux, 6, 3617585, "android"},
                             {kLinux, 3617586, 56046385, "userdata"},
                             {kLinux, 56047616, 71776255, "linux_rootfs"},
                             {kLinux, 71776256, 97990655, "linux_data"},
                             {kEsp, 97990656, 98252799, "macos_esp"},
                             {kApfs, kDiagnosticFirst, 98254847, "macos_nvram"},
                             {kApfs, 98254848, 124196858, "macos"}};
  size_t lastSlot = 0;  // when set, the last partition's entry index
  bool breakHeaderCrc = false, breakEntriesCrc = false;

  void write () const
  {
    gBlocks.clear ();
    gReads.clear ();
    // At least the largest table the parser accepts; the CRC covers the declared count.
    std::vector<uint8_t> entries (size_t (count > 128 ? count + 31 : 128) / 32 * 32 * 128);
    for (size_t i = 0; i < parts.size (); ++i) {
      uint8_t *e = entries.data () + (lastSlot && i + 1 == parts.size () ? lastSlot : i) * 128;
      putGuid (e, parts[i].type);
      put64 (e + 16, 0x1000 + i);
      put64 (e + 32, parts[i].first);
      put64 (e + 40, parts[i].last);
      for (size_t c = 0; parts[i].name[c]; ++c) e[56 + 2 * c] = uint8_t (parts[i].name[c]);
    }
    std::vector<uint8_t> header (4096);
    memcpy (header.data (), "EFI PART", 8);
    put32 (&header[8], revision);
    put32 (&header[12], 92);
    put64 (&header[24], 1);
    put64 (&header[32], backup);
    put64 (&header[40], firstUsable);
    put64 (&header[48], lastUsable);
    put64 (&header[72], entriesLba);
    put32 (&header[80], count);
    put32 (&header[84], 128);
    put32 (&header[88], crc32 (entries.data (), size_t (count) * 128) ^ breakEntriesCrc);
    put32 (&header[16], crc32 (header.data (), 92) ^ breakHeaderCrc);
    gBlocks[1] = header;
    for (size_t b = 0; b < entries.size () / 4096; ++b)
      gBlocks[entriesLba + b].assign (entries.begin () + b * 4096, entries.begin () + (b + 1) * 4096);
  }
};

struct Found { bool ok; const char *why; StoreLayout layout; IOReturn readStatus = -1; };

Found find (const Gpt &gpt)
{
  gpt.write ();
  gRootDiagnostic = {};
  Found found {false, "", {}};
  found.ok = findStoreLayout (&found.layout, &found.why, found.readStatus);
  return found;
}

bool refused (const Gpt &gpt, const char *why, IOReturn readStatus = kIOReturnSuccess)
{
  Found found = find (gpt);
  return !found.ok && !strcmp (found.why, why) && !gRootDiagnostic.first && found.readStatus == readStatus;
}

void testTabletLayout ()
{
  Gpt gpt;
  const unsigned lines = gLogLines;
  Found found = find (gpt);
  assert (found.ok && found.readStatus == kIOReturnSuccess);
  assert (gLogLines - lines == gpt.parts.size ());  // one console line per used entry
  assert (found.layout.macos.first == 98254848 && found.layout.macos.last == 124196858);
  assert (gRootDiagnostic.first == 98254848 && gRootDiagnostic.last == 124196858);
  // The persistent store compares these GPT facts before and after it writes.
  assert (found.layout.gptEntriesLba == 2 && found.layout.gptEntryCount == 128);
  assert (found.layout.gptHeaderCrc == le32 (gBlocks[1].data () + 16));
  assert (found.layout.gptEntriesCrc == le32 (gBlocks[1].data () + 88));
  // One header read and one read of the four entry blocks, all on LUN 0: the parser fits the driver's scratch.
  assert (gReads.size () == 2);
  assert (gReads[0].lun == 0 && gReads[0].lba == 1 && gReads[0].blocks == 1);
  assert (gReads[1].lun == 0 && gReads[1].lba == 2 && gReads[1].blocks == 4);
  assert (!strcmp (gRootDiagnostic.stage, "GPT entries"));
  // An Android and macOS layout: the partition may start anywhere in the usable range.
  gpt.parts = {{kLinux, 6, 3617585, "android"}, {kApfs, 66269184, 124196858, "macos"}};
  found = find (gpt);
  assert (found.ok && found.layout.macos.first == 66269184 && found.layout.macos.last == 124196858);
}

void testNoSystemDisk ()
{
  Gpt gpt;
  // Earlier versions kept the system volume and the Data overlay in two partitions: neither is the system disk.
  gpt.parts.back () = {kApfs, 98254848, 110835711, "macos_root"};
  gpt.parts.push_back ({kApfs, 110835712, 124196858, "macos_data"});
  assert (refused (gpt, "no macos partition"));
  // Only the Apple APFS type with the exact name counts.
  gpt = {};
  gpt.parts.back ().type = kLinux;
  assert (refused (gpt, "no macos partition"));
  gpt = {};
  gpt.parts.back ().name = "macos1";
  assert (refused (gpt, "no macos partition"));
  gpt = {};
  gpt.parts.back ().name = "maco";
  assert (refused (gpt, "no macos partition"));
  gpt = {};
  gpt.parts.back ().name = "MACOS";
  assert (refused (gpt, "no macos partition"));
  gpt = {};
  gpt.parts.pop_back ();
  assert (refused (gpt, "no macos partition"));
}

void testEntryCount ()
{
  // Every entry of the declared count is searched, in each of the four entry blocks.
  Gpt gpt;
  gpt.lastSlot = 127;
  Found found = find (gpt);
  assert (found.ok && found.layout.macos.first == 98254848);
  // A table of eight entries is one block; entries past the declared count are not part of the table.
  gpt = {};
  gpt.count = 8;
  found = find (gpt);
  assert (found.ok && gReads.size () == 2 && gReads[1].blocks == 1);
  gpt.count = 4;
  assert (refused (gpt, "no macos partition"));
  assert (gReads.size () == 2 && gReads[1].blocks == 1);
  // An entry with no type GUID is unused, whatever its name.
  gpt = {};
  gpt.parts.back ().type = kUnused;
  found = find (gpt);
  assert (!found.ok && !strcmp (found.why, "no macos partition"));
}

void testDuplicate ()
{
  Gpt gpt;
  gpt.parts.back () = {kApfs, 98254848, 110835711, "macos"};
  gpt.parts.push_back ({kApfs, 110835712, 124196858, "macos"});
  Found found = find (gpt);
  assert (!found.ok && !strcmp (found.why, "duplicate macos partition"));
  assert (!gRootDiagnostic.first);
}

void testPartitionChecks ()
{
  Gpt gpt;
  gpt.parts.back ().last = 124196859;
  assert (refused (gpt, "GPT partition bounds"));
  gpt = {};
  gpt.parts.back ().first = 124196858 + 1;
  gpt.parts.back ().last = 124196858;
  assert (refused (gpt, "GPT partition bounds"));
  gpt = {};
  gpt.parts[0].first = 5;
  assert (refused (gpt, "GPT partition bounds"));
  // A write range that overlaps another partition is refused whichever entry comes first.
  gpt = {};
  gpt.parts.back ().first = 98254847;
  assert (refused (gpt, "GPT partition overlap"));
  gpt = {};
  gpt.parts.insert (gpt.parts.begin (), gpt.parts.back ());
  gpt.parts.back () = {kLinux, 124196000, 124196858, "linux_tail"};
  assert (refused (gpt, "GPT partition overlap"));
}

void testHeaderChecks ()
{
  Gpt gpt;
  gpt.breakHeaderCrc = true;
  assert (refused (gpt, "GPT header CRC/revision"));
  gpt = {};
  gpt.revision = 0x00020000;
  assert (refused (gpt, "GPT header CRC/revision"));
  gpt = {};
  gpt.breakEntriesCrc = true;
  assert (refused (gpt, "GPT entries CRC"));
  gpt = {};
  gpt.write ();
  gBlocks[1][0] = 'X';
  Found found {false, "", {}};
  gRootDiagnostic = {};
  found.ok = findStoreLayout (&found.layout, &found.why, found.readStatus);
  assert (!found.ok && !strcmp (found.why, "GPT header") && gReads.size () == 1 && found.readStatus == kIOReturnSuccess);
  gpt = {};
  gpt.entriesLba = 65;
  assert (refused (gpt, "GPT geometry"));
  gpt = {};
  gpt.count = 129;
  assert (refused (gpt, "GPT geometry"));
  gpt = {};
  gpt.count = 0;
  assert (refused (gpt, "GPT geometry"));
  // The path reads with READ(10): a backup header past its 32-bit LBA range is refused, as is a usable range that
  // runs into the entries or the backup entries.
  gpt = {};
  gpt.backup = uint64_t (UINT32_MAX) + 1;
  assert (refused (gpt, "GPT usable range"));
  gpt = {};
  gpt.firstUsable = 5;
  assert (refused (gpt, "GPT usable range"));
  gpt = {};
  gpt.lastUsable = 124196859;
  gpt.parts.back ().last = 124196859;
  assert (refused (gpt, "GPT usable range"));
}

void testEspDiscovery ()
{
  // Default tablet layout has a verified EFI System Partition named macos_esp.
  Gpt gpt;
  Found found = find (gpt);
  assert (found.ok);
  assert (found.layout.esp.first == 97990656 && found.layout.esp.last == 98252799);
  assert (found.layout.esp.contains (97990656, 1));
  assert (found.layout.esp.contains (98252799, 1));
  assert (!found.layout.esp.contains (97990655, 1));
  assert (!found.layout.esp.contains (98252800, 1));
  assert (!found.layout.esp.contains (98252799, 2));

  // Wrong type GUID for macos_esp must not expose esp, while still booting macos.
  gpt = {};
  gpt.parts[4].type = kLinux;
  found = find (gpt);
  assert (found.ok && found.layout.esp.first == 0 && found.layout.esp.last == 0);

  // Duplicate macos_esp entries must disable esp publication without breaking macos boot.
  gpt = {};
  gpt.parts[3].last = 96999999;
  gpt.parts.insert (gpt.parts.begin () + 4, {kEsp, 97000000, 97100000, "macos_esp"});
  found = find (gpt);
  assert (found.ok && found.layout.esp.first == 0 && found.layout.esp.last == 0);

  // Layout without macos_esp still succeeds with empty esp range.
  gpt = {};
  gpt.parts = {{kLinux, 6, 3617585, "android"}, {kApfs, 66269184, 124196858, "macos"}};
  found = find (gpt);
  assert (found.ok && found.layout.esp.first == 0 && found.layout.esp.last == 0);
}

void testReadFailures ()
{
  Gpt gpt;
  gFailLba = 1;
  assert (refused (gpt, "GPT header read", kIOReturnIOError));
  assert (gReads.size () == 1);
  gFailLba = 4;
  assert (refused (gpt, "GPT entries read", kIOReturnIOError));
  assert (gReads.size () == 2);
  gFailLba = UINT64_MAX;
}

enum class FaultTime {
  None, EntriesRead, Validation, BaseStart, BaseStartFailure, DiagnosticRead, DiagnosticValidation,
  PowerIrq, PowerRecovery, PowerOff, ClocksGated, EntriesStatus, PowerStatus, PublicationStatusRead
};
FaultTime gFaultTime;

constexpr uint32_t kPaInitError = 0x80002000;
struct UicEvent {
  uint32_t is = 0, dl = 0;
  void latch () const {
    gMmio.reg[0x20 / 4] |= is;
    gMmio.reg[kUfsUecdlOffset / 4] = dl;
  }
} gUicEvent;

void completeIrqRead (uint64_t lba)
{
  assert (gEngine.submitDirect (0, 0, 100));
  const bool fault = gReads.size () == 3
    ? gFaultTime == FaultTime::DiagnosticRead || gFaultTime == FaultTime::DiagnosticValidation
    : lba != 1 && (gFaultTime == FaultTime::EntriesRead || gFaultTime == FaultTime::Validation);
  gMmio.reg[0x58 / 4] = 0;
  gMmio.reg[0x20 / 4] = kUfsIrqUtrcs | (fault ? kUfsHibern8 : 0);
  const unsigned previous = gPort.goodReads;
  gEngine.handleInterrupt ();
  assert (gPort.goodReads == previous + 1);
  if (fault) {
    assert (gEngine.isRecovering () && gPort.scheduled == 1);
    if (gFaultTime == FaultTime::Validation || gFaultTime == FaultTime::DiagnosticValidation) runRecovery ();
  }
}

void completeRootRead (uint64_t lba)
{
  if (hostInterruptMode ()) completeIrqRead (lba);
  if (lba != 1 && gFaultTime == FaultTime::EntriesStatus) gUicEvent.latch ();
}

void testPublication (FaultTime fault, bool recovered, bool corruptGpt = false, bool interrupts = true,
                      uint64_t diagnosticBlocks = 128, uint32_t diagnosticLun = 0, UicEvent uic = {}, bool detailed = true,
                      uint32_t powerHcs = 0x10f, uint32_t timer = ufsAhitEncode (5))
{
  Gpt gpt;
  gpt.breakEntriesCrc = corruptGpt;
  gpt.write ();
  gRootDiagnostic = {};
  gPort = {};
  gMmio = {};
  gHost = {};
  gPower = {};
  gQueue.irqReady = interrupts;
  gQueue.ahit = {};
  gQueue.ahit.publish (timer);
  gMmio.reg[0x18 / 4] = gQueue.ahit.active ();
  gMmio.reg[0x30 / 4] = 0xf;
  gEngine.reset (1);
  gFaultTime = fault;
  gUicEvent = uic;
  gRecoveryWorks = recovered;
  gResets = gPanics = 0;
  gRootOutcome = 0;
  gLayoutReady = false;
  gStoreGeometry = {};
  gAllowedData = gAllowedDiag = {};
  native_ufs_root_failure = nullptr;
  gRootDiagnosticEnabled = detailed;
  gCompleteRead = completeRootRead;

  const bool diagnosticFault = fault == FaultTime::DiagnosticRead || fault == FaultTime::DiagnosticValidation;
  const bool powerFault = fault == FaultTime::PowerIrq || fault == FaultTime::PowerRecovery;
  const bool powerUnavailable = fault == FaultTime::PowerOff || fault == FaultTime::ClocksGated;
  const bool paInit = uic.dl == kPaInitError;
  const bool listLost = powerHcs == 0x10d || powerHcs == 0x10e;
  const bool statusFault = paInit || (timer && (uic.is & kUfsHibern8));
  const bool entriesFault = fault == FaultTime::EntriesRead || fault == FaultTime::Validation ||
                            (fault == FaultTime::EntriesStatus && statusFault);
  const bool finalFault = listLost || powerFault || (fault == FaultTime::PowerStatus && statusFault);
  bool powerOwner = false;
  unsigned starts = 0, lookups = 0, prepares = 0, stops = 0, seeds = 0, diagnostics = 0, services = 0;
  unsigned positive = 0, negative = 0;
  const auto notify = [&] (bool ready) {
    assert (!gHostLock.held && !gIrqLock.held);
    assert (__atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE) == (ready ? 1 : -1));
    assert (!diagnostics && !services && powerOwner == ready);
    if (ready) {
      assert (seeds == 1 && gPower.on && gPower.clocksUp);
      ++positive;
    } else {
      assert (!seeds && native_ufs_root_failure);
      ++negative;
    }
  };
  const bool root = startRootLayout (gQueue, gPort, [&] {
    assert (!gHostLock.held && !gIrqLock.held && !gLayoutReady);
    ++starts;
    if (fault == FaultTime::BaseStart) gMmio.reg[0x20 / 4] |= kUfsHibern8;
    return fault != FaultTime::BaseStartFailure;
  }, [&] (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) {
    assert (!gHostLock.held && !gIrqLock.held && !gLayoutReady && !gAllowedDiag.first);
    assert (starts == 1 && !strcmp (name, "macos_nvram"));
    ++lookups;
    if (diagnosticFault) {
      uint8_t entries[4096];
      assert (hostRead4k (0, gpt.entriesLba, 1, entries) == kIOReturnSuccess);
      assert (le64 (entries + 5 * 128 + 32) == kDiagnosticFirst);
    }
    if (!diagnosticBlocks) return false;
    *lun = diagnosticLun;
    *first = kDiagnosticFirst;
    *blocks = diagnosticBlocks;
    return true;
  }, [&] {
    assert (!gHostLock.held && !gIrqLock.held && !gLayoutReady && !gRootOutcome);
    ++prepares;
    assert (!gEngine.isRecovering () && gHost.ready);
    powerOwner = true;
    if (fault == FaultTime::PublicationStatusRead) gMmio.hcsOnStatusRead = powerHcs;
    else gMmio.reg[0x30 / 4] = powerHcs;
    if (fault == FaultTime::PowerStatus || (fault == FaultTime::PowerIrq && uic.is)) uic.latch ();
    if (powerFault) {
      if (!uic.is) gMmio.reg[0x20 / 4] = kUfsHibern8;
      gEngine.handleInterrupt ();
      assert (gEngine.isRecovering ());
      if (fault == FaultTime::PowerRecovery) runRecovery ();
    }
    // After clock gating only evidence recorded before the loss is available.
    if (powerUnavailable) {
      assert (!gQueue.ahit.pending);
      gQueue.ahit.pending = uic.is;
    }
    if (fault == FaultTime::PowerOff) gPower.on = false;
    if (fault == FaultTime::ClocksGated) gPower.clocksUp = false;
  }, [&] {
    assert (!gHostLock.held && !gIrqLock.held && !gLayoutReady && !gRootOutcome);
    powerOwner = false;
    ++stops;
  }, [&] (const StoreLayout &layout) {
    assert (!gHostLock.held && !gIrqLock.held && !gEngine.isRecovering ());
    assert (__atomic_load_n (&gLayoutReady, __ATOMIC_ACQUIRE));
    assert (gAllowedData.first == layout.macos.first && gStoreGeometry.entriesCrc == layout.gptEntriesCrc);
    ++seeds;
    notify (true);
    if (gAllowedDiag.first) ++diagnostics;
    ++services;
  });
  if (!root && rootRecordFailure ()) notify (false);
  assert (!rootRecordFailure ());

  const bool startCalled = !corruptGpt && (recovered || !entriesFault);
  const bool baseStarted = startCalled && fault != FaultTime::BaseStartFailure;
  const bool powerPrepared = baseStarted && (recovered || (fault != FaultTime::BaseStart && !diagnosticFault));
  const bool published = powerPrepared && !powerUnavailable && (recovered || !finalFault);
  const bool diagnosticPublished = published && !diagnosticLun && diagnosticBlocks >= 64;
  assert (root == published && gLayoutReady == published && gPort.sawPublication == (published && interrupts));
  assert (powerOwner == published && seeds == unsigned (published) && services == unsigned (published));
  assert (positive == unsigned (published) && negative == unsigned (!published) && diagnostics == unsigned (diagnosticPublished));
  assert (starts == unsigned (startCalled) && lookups == unsigned (baseStarted));
  assert (prepares == unsigned (powerPrepared) && stops == unsigned (baseStarted && !published));
  assert (gAllowedDiag.first == (diagnosticPublished ? kDiagnosticFirst : 0));
  assert (gAllowedDiag.last == (diagnosticPublished ? kDiagnosticFirst + 63 : 0));
  assert (gResets == unsigned (interrupts && (entriesFault || fault == FaultTime::BaseStart || diagnosticFault || finalFault)));
  const unsigned reads = diagnosticFault ? 3 : 2;
  assert (gReads.size () == reads && gPort.goodReads == (interrupts ? reads : 0U));
  if (!interrupts && fault == FaultTime::BaseStart) {
    assert (gHost.down && !gHost.ready && hostAhit ().pending == kUfsHibern8);
    assert (gRootDiagnostic.isSeen == kUfsHibern8 && gMmio.reg[0x20 / 4] == kUfsHibern8);
  }
  if (uic.is & kUfsUicError) {
    assert (gMmio.uecdlReads == 1 && !gMmio.ueAcks && !gMmio.reg[kUfsUecdlOffset / 4]);
    assert (gRootDiagnostic.uic[1] == uic.dl && gPort.scheduled == unsigned (fault == FaultTime::PowerIrq));
    if (paInit) {
      assert (gRootDiagnostic.isSeen == uic.is && !gPower.timerFailed);
      assert (gHost.down == !published && !gEngine.isRecovering ());
      if (!published) {
        assert (gQueue.ahit.unsafe () && gQueue.ahit.fault == UfsFault::Link && gQueue.ahit.uecdl () == uic.dl);
        assert (gMmio.reg[0x20 / 4] == uic.is);
      } else {
        assert (!gQueue.ahit.active () && !gQueue.ahit.uecdlSnapshot () && !gMmio.reg[0x20 / 4]);
      }
    }
  } else assert (!gMmio.uecdlReads);
  if (listLost) {
    assert (!gMmio.hcsOnStatusRead);
    assert (!gPower.timerFailed && gHost.down == !published && !gEngine.isRecovering ());
    assert (gMmio.reg[0x30 / 4] == (published ? 0x10fU : powerHcs));
    if (!published) {
      assert (gQueue.ahit.unsafe () && gQueue.ahit.fault == UfsFault::Link);
      assert (gRootDiagnostic.hcs == powerHcs && gMmio.reg[0x20 / 4] == uic.is);
    }
  }
  const bool diagnosticFailure = corruptGpt || fault == FaultTime::BaseStartFailure || ((paInit || listLost) && !published) ||
                                 (powerUnavailable && !uic.is);
  assert (gPanics == unsigned (detailed && diagnosticFailure));
  if (published) assert (!native_ufs_root_failure && gStoreGeometry.entryCount == 128);
  else {
    assert (!gAllowedData.first && !gStoreGeometry.entryCount);
    const char *why = corruptGpt ? "GPT entries CRC" : fault == FaultTime::BaseStartFailure
      ? "IOService start failed" : "transport unavailable before root publication";
    assert (native_ufs_root_failure && !strcmp (native_ufs_root_failure, why));
  }
  gCompleteRead = nullptr;
}

void testUicPublication ()
{
  constexpr uint32_t mixed = kUfsUicError | 0x20;
  for (FaultTime fault : { FaultTime::EntriesStatus, FaultTime::PowerStatus }) {
    for (uint32_t is : { kUfsUicError, mixed }) {
      testPublication (fault, false, false, false, 128, 0, {is, kPaInitError});
      testPublication (fault, false, false, true, 128, 0, {is, kPaInitError});
      testPublication (fault, true, false, true, 128, 0, {is, kPaInitError});
    }
  }
  for (bool recovered : {false, true})
    testPublication (FaultTime::PowerIrq, recovered, false, true, 128, 0, {mixed, kPaInitError});
  for (bool interrupts : {false, true}) {
    for (uint32_t dl : {0U, 0x80000800U, 0x2000U, ~0U})
      testPublication (FaultTime::PowerStatus, false, false, interrupts, 128, 0, {kUfsUicError, dl});
    testPublication (FaultTime::PowerStatus, false, false, interrupts, 128, 0, {mixed, 0x80000800U});
  }
}

void testTransferReadinessAtPublication ()
{
  for (uint32_t timer : { 0U, ufsAhitEncode (5) }) {
    for (bool interrupts : { false, true }) {
      // An automatic transition can leave UCRDY low and report BUSY.
      testPublication (FaultTime::PowerStatus, false, false, interrupts, 128, 0, {}, true, timer ? 0x307 : 0x10f, timer);
      for (uint32_t hcs : { 0x10dU, 0x10eU }) {
        testPublication (FaultTime::PowerStatus, false, false, interrupts, 128, 0, {}, true, hcs, timer);
        testPublication (FaultTime::PublicationStatusRead, false, false, interrupts, 128, 0, {}, true, hcs, timer);
        if (interrupts) testPublication (FaultTime::PowerStatus, true, false, interrupts, 128, 0, {}, true, hcs, timer);
        if (timer) testPublication (FaultTime::PowerStatus, false, false, interrupts, 128, 0, {0x20, 0}, true, hcs, timer);
      }
    }
  }
}
}

int main ()
{
  assert (rootCrc32 (reinterpret_cast<const uint8_t *> ("123456789"), 9) == 0xcbf43926U);
  assert (crc32 (reinterpret_cast<const uint8_t *> ("123456789"), 9) == 0xcbf43926U);
  assert (!strcmp (kMacosName, "macos"));
  // The scratch the driver allocates; the parser reads at most four blocks (128 entries) into it.
  std::vector<uint8_t> scratch (4 * 4096);
  gScratch = scratch.data ();
  testTabletLayout ();
  testNoSystemDisk ();
  testEntryCount ();
  testDuplicate ();
  testPartitionChecks ();
  testHeaderChecks ();
  testEspDiscovery ();
  testReadFailures ();
  testPublication (FaultTime::None, false);
  for (FaultTime fault : { FaultTime::EntriesRead, FaultTime::Validation, FaultTime::BaseStart,
                          FaultTime::DiagnosticRead, FaultTime::DiagnosticValidation,
                          FaultTime::PowerIrq, FaultTime::PowerRecovery }) {
    testPublication (fault, false);
    testPublication (fault, true);
  }
  testPublication (FaultTime::Validation, false, true);
  testPublication (FaultTime::BaseStart, false, false, false);
  testPublication (FaultTime::BaseStartFailure, false);
  testPublication (FaultTime::None, false, false, true, 0);
  testPublication (FaultTime::None, false, false, true, 63);
  testPublication (FaultTime::None, false, false, true, 64);
  testPublication (FaultTime::None, false, false, true, 64, 1);
  for (FaultTime fault : { FaultTime::PowerOff, FaultTime::ClocksGated }) {
    for (bool detailed : { false, true }) {
      testPublication (fault, false, false, true, 128, 0, {kUfsHibern8, 0}, detailed);
      testPublication (fault, false, false, true, 128, 0, {}, detailed);
    }
  }
  testUicPublication ();
  testTransferReadinessAtPublication ();
  assert (gLogLines);
  puts ("root publication: ok");
}
