// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootCommands.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// Shared production command path. Included inside the root transport namespace.
// The host harness replaces only MMIO, DMA synchronization, clock and lock primitives.
// One command slot (RootTransportLayout.h): its request list entry, command descriptor and data area.
struct UfsSlot {
  unsigned index;
  uint32_t entry, bit;     // request list entry and its doorbell bit
  uint8_t *utrd, *ucd, *data;
  uint64_t ucdPhys, dataPhys;
};
// The geometry of every slot, set once at bring-up (hostSlotGeometry), and the request list's form: in a cached region (each entry
// cleaned and invalidated by its own line) or on its own write-combined page (no cache maintenance).
static UfsSlot gSlotGeom[kSlots];
static bool gListUncached = false;
// Proven by hostProbeSnoop: true only when all 6 two-way coherency probe reads pass without fault.
static bool gUfsCoherent = false;
// Set while hostProbeSnoop runs: UTRD/UCD keep software cache maintenance so probe commands still work on an
// incoherent controller, while the data buffer skips software cache maintenance to test write snooping.
static bool gUfsProbing = false;
// Set during rounds 3..5 of hostProbeSnoop: DRAM holds READ(10) LBA 0 while CPU cache only holds LBA 1.
static bool gUfsProbeCommand = false;
static int8_t gEntrySlot[32] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                 -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
// Descriptors still owned by the controller, even if the doorbell reads clear before the OCS is valid.
// The separate reset list shares doorbell bits with the normal list but owns different descriptors.
static volatile uint64_t gPolledOutstanding = 0;
static IOLock *gSlotLock = nullptr;
static void hostFailLocked ();

static uint64_t hostPolledSlotBit (const UfsSlot &slot)
{
  return uint64_t (slot.bit) << (slot.utrd == gSlotGeom[slot.index].utrd ? 0 : 32);
}

[[maybe_unused]] static uint32_t hostPolledOutstandingMask ()
{
  const uint64_t owned = __atomic_load_n (&gPolledOutstanding, __ATOMIC_ACQUIRE);
  return static_cast<uint32_t> (owned | (owned >> 32));
}

static void hostSlotGeometry (unsigned index, uint8_t *utrd, uint32_t entry, uint8_t *ucd, uint64_t ucdPhys, uint8_t *data,
                              uint64_t dataPhys)
{
  UfsSlot &slot = gSlotGeom[index];
  slot.index = index; slot.entry = entry; slot.bit = 1U << entry;
  slot.utrd = utrd; slot.ucd = ucd; slot.data = data; slot.ucdPhys = ucdPhys; slot.dataPhys = dataPhys;
  gEntrySlot[entry] = static_cast<int8_t> (index);
}

// Slots 0..count-1 of region A with the request list at its offset 0 (entry 2s).
static void hostSlotGeometryRegionA (unsigned count)
{
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  gListUncached = false;
  for (unsigned s = 0; s < count && s < kRegionSlots; ++s)
    hostSlotGeometry (s, gHost.virt + ufsSlotUtrdOffset (s), ufsSlotEntry (s), gHost.virt + ufsSlotUcdOffset (s),
                      gHost.phys + ufsSlotUcdOffset (s), gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
}

static UfsSlot ufsSlot (unsigned index) { return gSlotGeom[index]; }
static bool hostSlotClear (const UfsSlot &slot);
static bool hostPolledSlotClearLocked (const UfsSlot &slot);

// Polling covers bring-up, failed IRQ setup, the wake probe and reset commands.
struct HardwareTransferPort {
  const UfsSlot &slot;
  uint64_t deadline;
  uint32_t doorbell () { return (read32 (gHost.hc, 0x58) & slot.bit) ? 1U : 0U; }
  uint32_t interrupt () { return read32 (gHost.hc, 0x20); }
  uint32_t completedOcs () {
    if (!gListUncached && !gUfsCoherent)
      cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    else
      ufsCoherentAcquire ();
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  bool expired () { return mach_absolute_time () >= deadline; }
  void delay () { IODelay (2); }
};

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// Issue the UPIU already placed in the slot's command descriptor through its request list entry. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Commands of different slots run concurrently:
// each touches only its own entry, descriptor and data area, and rings only its own doorbell bit (writing 0 bits has no effect).
// hostSubmit's halves: hostIssue rings the doorbell (*deadline: when the command times out); hostAwait polls for its completion.
// One caller may have commands of several slots outstanding between them.
// The PRDT points to the slot's own data area or to client pages whose owner can retain them on a live failure.
struct UfsPrd { uint64_t addr; uint32_t bytes; };
static constexpr unsigned kMaxPrds = (kUcdStride - kPrdtOffset) / 16;
static constexpr uint32_t kXferMax = 1U << 20, kPrdMax = 256U << 10;
static bool gZeroCopy = true;

// UniXNU-piano: dataSynced (native-ufs-direct's reads, hostReadPrd only): the PRDT names physical pages the caller cleans before and
// invalidates after the command itself (they have no single kernel address), so the data's cache maintenance here is skipped.
struct PartitionRange {
  uint64_t first, last;
  bool fits (uint64_t blocks) const {
    return first && blocks && blocks <= last - first + 1;
  }
  bool contains (uint64_t lba, uint32_t blocks) const {
    return first && blocks && lba >= first && lba <= last && blocks - 1 <= last - lba;
  }
};

// Published only after the complete LUN 0 GPT has been validated and its macos partition found.
static PartitionRange gAllowedData;
static PartitionRange gAllowedDiag;
static PartitionRange gAllowedEsp;
static uint64_t gStoreRegionFirst, gStoreRegionBlocks;
// The first window block UNMAP may touch (the store's page area; native_ufs_store_unmap_open), 0 while unmap is off.
static uint64_t gStoreUnmapFloor;
// Tightly-scoped LUN 4 GPT-only write gate for Force-Slot-A (armed only during verified Primary/Backup GPT writes).
static bool gLun4GptWriteArmed = false;
static baldur_slot::Lun4WriteRanges gLun4GptRanges = {};
static unsigned storeMode ();

static bool hostLun4GptWriteArm (const baldur_slot::Lun4WriteRanges &ranges)
{
#if NATIVE_UFS_DATA_WRITES
  if (!baldur_slot::lun4WriteRangesValid (ranges)) return false;
  gLun4GptRanges = ranges;
  __atomic_store_n (&gLun4GptWriteArmed, true, __ATOMIC_RELEASE);
  return true;
#else
  (void) ranges;
  return false;
#endif
}

static void hostLun4GptWriteDisarm (void)
{
  __atomic_store_n (&gLun4GptWriteArmed, false, __ATOMIC_RELEASE);
  gLun4GptRanges = {};
}

static IOReturn hostPrepareTransfer (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                     uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                                     bool dataSynced = false)
{
  *ocs = 15;
  // Check the final UPIU before filling the transfer descriptor or ringing the doorbell. WRITE(10) and UNMAP are the only commands
  // that change the medium: LUN 0 store/diag windows, or LUN 4 GPT header/entries while explicitly armed for Force-Slot-A.
  if (direction == 1 || (slot.ucd[0] == 1 && (slot.ucd[16] == 0x2a || slot.ucd[16] == 0x42))) {
#if NATIVE_UFS_DATA_WRITES
    const uint8_t *cdb = slot.ucd + 16;
    if (slot.ucd[0] != 1 || slot.ucd[1] != 0x20 || direction != 1) return kIOReturnNotWritable;
    if (slot.ucd[2] == 4) {
      const uint64_t lba = (uint32_t (cdb[2]) << 24) | (uint32_t (cdb[3]) << 16) |
                           (uint32_t (cdb[4]) << 8) | cdb[5];
      const uint32_t blocks = (uint32_t (cdb[7]) << 8) | cdb[8];
      const bool armed = __atomic_load_n (&gLun4GptWriteArmed, __ATOMIC_ACQUIRE);
      if (cdb[0] != 0x2a || dataBytes != blocks * 4096U ||
          !baldur_slot::lun4WriteAllowed (armed, gLun4GptRanges, lba, blocks)) {
        return kIOReturnNotWritable;
      }
    } else if (slot.ucd[2] != 0 || storeMode () != 2) {
      return kIOReturnNotWritable;
    } else if (cdb[0] == 0x42) {
      // UNMAP (RootUnmap.h): its blocks are named in the parameter list, which is sent from the slot's data area (never a caller's
      // pages: what is checked here is what the controller sends), and they must lie in the window's page area.
      uint64_t lba = 0;
      uint32_t blocks = 0;
      if (prds || !gStoreUnmapFloor ||
          !ufsUnmapAllowed (cdb, slot.data, dataBytes, gStoreRegionFirst + gStoreUnmapFloor, gStoreRegionFirst + gStoreRegionBlocks,
                            &lba, &blocks) ||
          !gAllowedData.contains (lba, blocks)) return kIOReturnNotWritable;
    } else {
      const uint64_t lba = (uint32_t (cdb[2]) << 24) | (uint32_t (cdb[3]) << 16) |
                           (uint32_t (cdb[4]) << 8) | cdb[5];
      const uint32_t blocks = (uint32_t (cdb[7]) << 8) | cdb[8];
      const bool inStore = gAllowedData.contains (lba, blocks) && lba >= gStoreRegionFirst &&
                           lba - gStoreRegionFirst < gStoreRegionBlocks &&
                           blocks <= gStoreRegionBlocks - (lba - gStoreRegionFirst);
      const bool inDiag = gAllowedDiag.contains (lba, blocks);
      const bool inEsp = gAllowedEsp.contains (lba, blocks);
      if (cdb[0] != 0x2a || dataBytes != blocks * 4096U || !(inStore || inDiag || inEsp)) return kIOReturnNotWritable;
    }
#else
    return kIOReturnNotWritable;
#endif
  }
  if (prds > kMaxPrds || (prds && !buffer && !dataSynced) || (dataSynced && (!prds || buffer || (direction != 1 && direction != 2))))
    return kIOReturnBadArgument;
  if (!timeoutUs || dataBytes > (prds ? kXferMax : kDataMax) || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  if (!hostSlotClear (slot)) return kIOReturnNotReady;
  gRootDiagnostic.command++;
  gRootDiagnostic.type = slot.ucd[0];
  gRootDiagnostic.lun = slot.ucd[2];
  gRootDiagnostic.opcode = slot.ucd[gRootDiagnostic.type == 1 ? 16 : 12];
  gRootDiagnostic.scsi = 0xffff;
  gRootDiagnostic.response = 0;
  gRootDiagnostic.protocol = 0;
  gRootDiagnostic.residual = 0;
  gRootDiagnostic.sense = 0;
  uint8_t *utrd = slot.utrd;
  uint64_t ucdPhys = slot.ucdPhys;
  uint32_t *words = reinterpret_cast<uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  // I (bit 24): the completion sets IS.UTRCS and raises the interrupt (UFSHCI UTRD dword 0; Linux ufshcd UTP_REQ_DESC_INT_CMD).
  words[0] = 0x10000000U | (direction << 25) | (hostInterruptMode () ? 1U << 24 : 0U);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdPhys);
  words[5] = static_cast<uint32_t> (ucdPhys >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  const unsigned entries = dataBytes ? (prds ? prds : 1U) : 0U;
  words[7] = entries | ((kPrdtOffset >> 2) << 16);
  if (dataBytes) {
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    uint64_t sum = 0;
    for (unsigned i = 0; i < entries; ++i) {
      const uint64_t address = prds ? prd[i].addr : slot.dataPhys;
      const uint32_t bytes = prds ? prd[i].bytes : dataBytes;
      if (!bytes || bytes > kPrdMax || (bytes & 3) || (address & 3)) return kIOReturnBadArgument;
      table[4 * i] = static_cast<uint32_t> (address);
      table[4 * i + 1] = static_cast<uint32_t> (address >> 32);
      table[4 * i + 2] = 0;
      table[4 * i + 3] = bytes - 1;
      sum += bytes;
    }
    if (sum != dataBytes) return kIOReturnBadArgument;
  }
  if (gUfsCoherent) {
    ufsCoherentRelease ();
  } else {
    if (!gListUncached) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd, kPrdtOffset + 16 * (entries ? entries : 1U));
    if (gUfsProbing && gUfsProbeCommand) {
      // Two-way runtime coherency probe (read direction): DRAM has LBA=0; CPU cache only gets LBA=1.
      *const_cast<volatile uint8_t *> (slot.ucd + 16 + 5) = 1;
    }
    if (gUfsProbing) {
      ufsCoherentRelease ();
    } else if (dataBytes && !dataSynced) {
      if (direction == 1) cacheClean (prds ? buffer : slot.data, dataBytes);
      else cacheCivac (prds ? buffer : slot.data, dataBytes);
    }
  }
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, deadline);
  return kIOReturnSuccess;
}

static IOReturn hostIssueAsyncDirect (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                      uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                                      bool dataSynced = false)
{
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced);
  if (prep != kIOReturnSuccess) return prep;
  if (!hostAsyncSubmitDirect (slot, *deadline)) return recordTransport (kIOReturnNotReady, *ocs);
  return kIOReturnSuccess;
}

static IOReturn hostIssueAsync (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                uint32_t *ocs, UfsAsyncCallback cb, void *ctx, const UfsPrd *prd = nullptr, unsigned prds = 0,
                                const void *buffer = nullptr, bool dataSynced = false)
{
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced);
  if (prep != kIOReturnSuccess) return prep;
  if (!hostAsyncSubmit (slot, *deadline, cb, ctx)) return recordTransport (kIOReturnNotReady, *ocs);
  return kIOReturnSuccess;
}

static IOReturn hostIssue (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                           uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                           bool dataSynced = false)
{
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced);
  if (prep != kIOReturnSuccess) return prep;
  const bool owner = hostRecoverOwner ();
  if (!owner) IOLockLock (gSlotLock);
  if (!gHost.down) hostWrite (0x20, kUfsIrqUtrcs);  // preserve error evidence
  const bool clear = hostPolledSlotClearLocked (slot);
  if (clear) {
    __atomic_or_fetch (&gPolledOutstanding, hostPolledSlotBit (slot), __ATOMIC_RELEASE);
    hostWrite (0x58, slot.bit);
  }
  if (!owner) IOLockUnlock (gSlotLock);
  return clear ? kIOReturnSuccess : kIOReturnNotReady;
}

static IOReturn hostCompleteTransfer (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, int asyncStatus, uint32_t ocsVal, bool isLive,
                                      uint32_t *ocs, const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  *ocs = ocsVal;
  if (isLive) {
    // The controller may still own this command's pages. Interrupt mode gets here only once a recovery failed; a polled command
    // other than the error handler's has no recovery behind it.
    if (live) *live = true;
    const IOReturn err = asyncStatus == kUfsAsyncTimeout ? kIOReturnTimeout : kIOReturnIOError;
    return recordTransport (err, *ocs);
  }
  if (gUfsCoherent) {
    ufsCoherentAcquire ();
  } else {
    cacheInvalidate (slot.ucd, kPrdtOffset);
    if (gUfsProbing) {
      ufsCoherentAcquire ();
    } else if (direction == 2 && dataBytes && !dataSynced) {
      cacheInvalidate (buffer ? buffer : slot.data, dataBytes);
    }
  }
  gRootDiagnostic.response = loadBe32 (slot.ucd + kRspOffset);
  return recordTransport ((asyncStatus == kUfsAsyncOk && *ocs == 0) ? kIOReturnSuccess : kIOReturnIOError, *ocs);
}

// *live (when given): set when this command was rung and did not complete (a timeout or a transfer error): the controller may still
// own its data pages. The only such case; a refusal before the doorbell or a completed command with a bad response leaves it false.
static IOReturn hostAwait (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint64_t deadline, uint32_t *ocs,
                           const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  HardwareTransferPort port = { slot, deadline };
  UfsTransferPoll state;
  const bool owner = hostRecoverOwner ();
  const uint32_t fatalMask = hostAhit ().fatalMask (owner);
  UfsTransferEnd end = pollUfsTransfer (port, state, fatalMask);
  const bool stillOwned = state.ocs == kUfsOcsInvalid;
  if (!stillOwned) __atomic_and_fetch (&gPolledOutstanding, ~hostPolledSlotBit (slot), __ATOMIC_RELEASE);
  const bool ue = state.interruptSeen & kUfsUicError;
  if (end != UfsTransferEnd::Completed || ue) {
    if (!owner) IOLockLock (gSlotLock);
    UfsAhit &ahit = hostAhit ();
    ahit.pending |= state.interruptSeen & fatalMask;
    if (ue && hostCaptureUecdl (state.interruptSeen, true)) {
      // Link failure and descriptor ownership are independent.
      ahit.reject (UfsFault::Link);
      end = UfsTransferEnd::Fatal;
    } else if (end == UfsTransferEnd::Completed) ahit.forgetUecdl ();
    if (!owner) {
      if (end != UfsTransferEnd::Completed) hostFailLocked ();
      IOLockUnlock (gSlotLock);
    }
  }
  gRootDiagnostic.polls = state.polls;
  gRootDiagnostic.dbSeen = state.doorbellSeen;
  gRootDiagnostic.isSeen = state.interruptSeen;
  const int asyncStatus = end == UfsTransferEnd::Completed ? kUfsAsyncOk
                        : end == UfsTransferEnd::Timeout ? kUfsAsyncTimeout : kUfsAsyncFatal;
  return hostCompleteTransfer (slot, direction, dataBytes, asyncStatus, state.ocs, stillOwned, ocs, buffer, dataSynced, live);
}

static IOReturn hostSubmit (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs,
                            const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                            bool *live = nullptr)
{
  uint64_t deadline = 0;
  if (hostInterruptMode ()) {
    hostCpuQosBegin ();
    IOReturn result = hostIssueAsyncDirect (slot, direction, dataBytes, timeoutUs, &deadline, ocs, prd, prds, buffer, dataSynced);
    if (result != kIOReturnSuccess) {
      hostCpuQosEnd ();
      return result;
    }
    int waitStatus = kUfsAsyncIoError;
    uint32_t waitOcs = kUfsOcsInvalid;
    bool waitLive = false;
    hostAsyncWaitDirect (slot.index, &waitStatus, &waitOcs, &waitLive);
    hostCpuQosEnd ();
    return hostCompleteTransfer (slot, direction, dataBytes, waitStatus, waitOcs, waitLive, ocs, prds ? buffer : nullptr, dataSynced, live);
  }
  IOReturn result = hostIssue (slot, direction, dataBytes, timeoutUs, &deadline, ocs, prd, prds, buffer, dataSynced);
  return result != kIOReturnSuccess ? result : hostAwait (slot, direction, dataBytes, deadline, ocs, prds ? buffer : nullptr, dataSynced, live);
}

static bool hostSlotOwnedByPoll (const UfsSlot &slot)
{
  return (__atomic_load_n (&gPolledOutstanding, __ATOMIC_ACQUIRE) & hostPolledSlotBit (slot)) != 0;
}

static bool hostPolledSlotClearLocked (const UfsSlot &slot)
{
  UfsAhit &ahit = hostAhit ();
  if (gHost.down || hostAsyncDown () || ahit.awaitingList || hostSlotOwnedByPoll (slot)) return false;
  const bool owner = hostRecoverOwner ();
  const bool busy = read32 (gHost.hc, 0x58) & slot.bit;
  // Reset and wake control commands require a verified manual interval.
  const uint32_t timer = owner ? read32 (gHost.hc, 0x18) : 0;
  const uint32_t is = read32 (gHost.hc, 0x20);
  const uint32_t pending = is & ahit.fatalMask (owner);
  const bool paInit = (is & kUfsUicError) && hostCaptureUecdl (is, true);
  const bool listLost = !ufsTransferListReady (read32 (gHost.hc, 0x30));
  if (timer) hostUicFault (is, timer);
  if (paInit || listLost) ahit.reject (UfsFault::Link);
  if (!busy && !pending && !ahit.unsafe ()) return true;
  ahit.pending |= pending;
  gRootDiagnostic.isSeen = is;
  recordTransport (busy ? kIOReturnBusy : kIOReturnIOError, kUfsOcsInvalid);
  if (!owner) hostFailLocked ();
  return false;
}

// A polled descriptor remains in use until completion or HCE stop. IRQ-mode faults go through the shared recovery owner.
static bool hostSlotClear (const UfsSlot &slot)
{
  if (!hostInterruptMode ()) {
    if (hostRecoverOwner ()) return hostPolledSlotClearLocked (slot);
    if (!gSlotLock) return false;
    IOLockLock (gSlotLock);
    const bool clear = hostPolledSlotClearLocked (slot);
    IOLockUnlock (gSlotLock);
    return clear;
  }
  for (bool recovered = false;; recovered = true) {
    if (gHost.down || hostAsyncDown () || hostSlotOwnedByPoll (slot)) return false;
    if (hostAsyncRecovering ()) return true;
    const bool busy = read32 (gHost.hc, 0x58) & slot.bit;
    const bool fatal = (read32 (gHost.hc, 0x20) & hostAhit ().fatalMask ()) || hostAhit ().unsafe ();
    if (!busy && !fatal) return true;
    recordTransport (busy ? kIOReturnBusy : kIOReturnIOError, kUfsOcsInvalid);
    if (recovered || !hostRecoverFault ("a free slot's doorbell or a fatal status before a command", slot.bit)) return false;
  }
}

static bool hostClearUcd (const UfsSlot &slot)
{
  if (!hostSlotClear (slot)) return false;
  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

// A response that does not match its command fails that command (Linux: DID_ERROR, sent again by the SCSI midlayer); the controller
// finished it, so nothing else is affected.
static IOReturn hostProtocolError (uint32_t reason)
{
  gRootDiagnostic.protocol = reason;
  return recordTransport (kIOReturnIOError, gRootDiagnostic.ocs);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (const UfsSlot &slot, uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1);
  if (rsp[3] != tag) return hostProtocolError (2);
  if (rsp[2] != lun) return hostProtocolError (3);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4);
  return kIOReturnSuccess;
}

// Bring-up commands (NOP, query, the wake-up SCSI commands) run on slot 0 before any other command can start; the error handler's on
// its own slot (hostRecoverySlot).
static IOReturn hostNopOn (const UfsSlot &slot, uint32_t timeoutUs)
{
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  slot.ucd[3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (slot, 0, 0, timeoutUs, &ocs);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (slot, 0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[6] || rsp[7]) return hostProtocolError (7);
  return kIOReturnSuccess;
}
static IOReturn hostNop (void) { return hostNopOn (ufsSlot (0), 200000); }

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
// The task tag is the slot's request list entry, unique among the commands in flight. hostScsiIssue builds and rings the command,
// hostScsiAwait waits for it and checks its response; hostScsiDir runs both.
static IOReturn hostScsiPrepare (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                                 uint32_t dataBytes, unsigned prds, uint32_t *scsiStatus)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > (prds ? kXferMax : kDataMax) || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  return kIOReturnSuccess;
}

static IOReturn hostScsiCheckResponse (const UfsSlot &slot, uint8_t lun, uint32_t dataBytes, uint32_t *scsiStatus,
                                       uint32_t *got = nullptr)
{
  *scsiStatus = 0xffff;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  IOReturn status = hostResponseHeader (slot, 0x21, lun, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  *scsiStatus = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRootDiagnostic.scsi = *scsiStatus;
  gRootDiagnostic.residual = loadBe32 (rsp + 12);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      gRootDiagnostic.sense = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      gRootDiagnostic.sense = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
  }
  // Response UPIU flags: bit 6 O (overflow), bit 5 U (underflow); the residual counts the bytes not transferred.
  const uint32_t residual = gRootDiagnostic.residual;
  const bool shortAnswer = got && (rsp[1] & 0x60) == 0x20 && residual && residual <= dataBytes;
  if (!*scsiStatus && ((rsp[1] & 0x60) || residual) && !shortAnswer) return hostProtocolError (6);
  if (got) *got = shortAnswer ? dataBytes - residual : dataBytes;
  IOReturn result = *scsiStatus == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}

static IOReturn hostScsiDir (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                             uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus,
                             const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                             bool *live = nullptr, uint32_t *got = nullptr)
{
  IOReturn status = hostScsiPrepare (slot, lun, cdb, cdbLength, direction, dataBytes, prds, scsiStatus);
  if (status != kIOReturnSuccess) return status;
  uint32_t ocs = 0xf;
  status = hostSubmit (slot, direction ? direction : 0U, dataBytes, timeoutUs, &ocs, prd, prds, buffer, dataSynced, live);
  if (status != kIOReturnSuccess) return status;
  return hostScsiCheckResponse (slot, lun, dataBytes, scsiStatus, got);
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (ufsSlot (0), lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query request: 0x03 READ ATTRIBUTE, 0x05 READ FLAG, 0x06 SET FLAG. Returns the value field.
static IOReturn hostQueryOn (const UfsSlot &slot, uint8_t opcode, uint8_t idn, uint32_t *value, bool *live = nullptr)
{
  if (!value || (opcode != 3 && opcode != 5 && opcode != 6)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = tag;
  ucd[5] = opcode == 6 ? 0x81 : 0x01; // standard write / read request (header dword 1, byte 1)
  ucd[12] = opcode;
  ucd[13] = idn;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs, nullptr, 0, nullptr, false, live);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (slot, 0x36, 0, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] || rsp[15]) return hostProtocolError (5);
  if (rsp[6] != 0) {
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}
static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value) { return hostQueryOn (ufsSlot (0), opcode, idn, value); }

// ---- Command slots ------------------------------------------------------------------------------------------------
// UfsSlotPool manages the 31 normal data slots (0..30) and reserves slot 31 for the error handler's own commands.
static UfsSlotPool gSlotPool;
// With the pool empty, takers queue in arrival order and a freed slot goes straight to the oldest of them (no thread can be passed over).
struct UfsSlotWaiter { UfsSlotWaiter *next; int slot; };
static UfsSlotWaiter *gSlotWaitHead = nullptr, *gSlotWaitTail = nullptr;
// Queue hold for system sleep (RootPower.h, native-ufs-suspend=1; under gSlotLock).
static bool gHostHeld = false;
static uint64_t gHoldWaits = 0;

static UfsSlotWaiter *hostFailStateLocked ()
{
  if (gHost.down) return nullptr;
  gHost.down = true;
  gHost.ready = false;
  gHostHeld = true;
  UfsSlotWaiter *waiter = gSlotWaitHead;
  gSlotWaitHead = gSlotWaitTail = nullptr;
  return waiter;
}

static void hostFailWakeLocked (UfsSlotWaiter *waiter)
{
  if (!gSlotLock) return;
  IOLockWakeup (gSlotLock, &gHostHeld, false);
  while (waiter) {
    IOLockWakeup (gSlotLock, waiter, true);
    waiter = waiter->next;
  }
}

static void hostFailLocked ()
{
  if (gHost.down) return;
  hostFailWakeLocked (hostFailStateLocked ());
}

static void hostSlotsInit (unsigned count, IOLock *lock)
{
  gSlotPool.init (count);
  gSlotLock = lock;
}

static bool hostSlotTake (UfsSlot *slot)
{
  if (!gSlotLock) return false;
  IOLockLock (gSlotLock);
  while (gHostHeld && !gHost.down) {
    ++gHoldWaits;
    IOLockSleep (gSlotLock, &gHostHeld, THREAD_UNINT);
  }
  if (!gHost.ready || gHost.down || hostAsyncDown ()) {
    IOLockUnlock (gSlotLock);
    return false;
  }
  int index = gSlotPool.tryAlloc (false);
  if (index < 0) {
    ++gSlotPool.waits;
    UfsSlotWaiter waiter = { nullptr, -1 };
    if (gSlotWaitTail) gSlotWaitTail->next = &waiter; else gSlotWaitHead = &waiter;
    gSlotWaitTail = &waiter;
    while (waiter.slot < 0 && !gHost.down) IOLockSleep (gSlotLock, &waiter, THREAD_UNINT);
    index = waiter.slot;
    if (index >= 0 && gHost.down) {
      // The slot was handed off before the waiter could reacquire the lock.
      gSlotPool.free (static_cast<unsigned> (index));
      index = -1;
    }
  }
  if (index >= 0) *slot = ufsSlot (static_cast<unsigned> (index));
  IOLockUnlock (gSlotLock);
  return index >= 0;
}

static void hostSlotGive (const UfsSlot &slot, bool live = false)
{
  if (live) return;
  IOLockLock (gSlotLock);
  if (UfsSlotWaiter *waiter = gSlotWaitHead) {
    gSlotWaitHead = waiter->next;
    if (!gSlotWaitHead) gSlotWaitTail = nullptr;
    waiter->slot = static_cast<int> (slot.index);
    IOLockWakeup (gSlotLock, waiter, true);
  } else {
    gSlotPool.free (slot.index);
  }
  IOLockUnlock (gSlotLock);
}

// The error handler uses the reserved slot where available; on single-slot hosts it binds a separate list.
static UfsSlot hostRecoverySlot (void) { return ufsSlot (gSlotPool.count > 1 ? gSlotPool.recoverySlot : 0); }

// A command the error handler's reset took back, before its second ring: only the OCS and the response are reset; the UPIU, the
// PRDT and the data are as they were sent.
static void hostPrepareRequeue (unsigned index)
{
  const UfsSlot &slot = gSlotGeom[index];
  reinterpret_cast<volatile uint32_t *> (slot.utrd)[2] = 0x0fU;
  memset (slot.ucd + kRspOffset, 0, kPrdtOffset - kRspOffset);
  if (gUfsCoherent) {
    ufsCoherentRelease ();
  } else {
    if (!gListUncached) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd + kRspOffset, kPrdtOffset - kRspOffset);
  }
}

// As with the batch submit API, terminal failure is 0 and transient refusal is -1.
static int hostSlotTryTakeBatch (unsigned wanted, unsigned *outSlots)
{
  if (!gSlotLock) return 0;
  IOLockLock (gSlotLock);
  const int status = !gHost.ready || gHost.down || hostAsyncDown () ? 0 :
    !gHostHeld && !gSlotWaitHead && gSlotPool.tryAllocBatch (wanted, outSlots, false) ? 1 : -1;
  IOLockUnlock (gSlotLock);
  return status;
}

// Per-slot PRDT storage (allocated once at start off kernel stack and out of kext __DATA;
// 256 PRDs = 4 KiB per slot, owned exclusively while slot is held).
static UfsPrd (*gSlotPrds)[kMaxPrds] = nullptr;

// After a command that did not succeed (UfsAsyncQueue.h ufsRetryVerdict): true when it is sent again, after the queue delay for a BUSY.
static bool hostRetry (IOReturn status, uint32_t scsi, bool live, unsigned *errors, uint64_t t0)
{
  if (gHost.down || hostAsyncDown ()) return false;
  const UfsRetry verdict = ufsRetryVerdict (status == kIOReturnNotReady && (scsi == 0x08 || scsi == 0x28),
                                            status == kIOReturnIOError, live, *errors, hostMicros (mach_absolute_time () - t0));
  if (verdict == UfsRetry::Busy) IOSleep (kUfsQueueDelayMs);
  if (verdict == UfsRetry::Again) ++*errors;
  return verdict != UfsRetry::Final;
}

// Borrowed buffers may be released on return, including when the controller still owns the slot's data area.
static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!dst || !ufsRangeFitsRead10 (lba, blocks)) return kIOReturnBadArgument;
  if (blocks > kDataMax / 4096) {
    const uint32_t step = kDataMax / 4096;
    for (uint32_t done = 0; done < blocks;) {
      const uint32_t chunk = blocks - done > step ? step : blocks - done;
      IOReturn status = hostRead4k (lun, lba + done, chunk, static_cast<uint8_t *> (dst) + uint64_t (done) * 4096);
      if (status != kIOReturnSuccess) return status;
      done += chunk;
    }
    return kIOReturnSuccess;
  }
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, lun, cdb, 10, 2, blocks * 4096U, kUfsScsiTimeoutUs, &scsi, nullptr, 0, nullptr, false, &live);
    if (!hostRetry (status, scsi, live, &errors, t0)) break;
  }
  if (status == kIOReturnSuccess) {
    memcpy (dst, slot.data, blocks * 4096U);
  }
  hostSlotGive (slot, live);
  return status;
}

// UniXNU-piano, native-ufs-direct=1: a window read DMAs straight into the client's pages. hostPrdsFromSegments builds the PRDT of
// `bytes` at `offset` of a client buffer from its physical segments (segments(at, &length): the address of byte `at` and how many bytes
// follow contiguously; 0: none). It qualifies only when every segment starts on a page and every piece is whole pages (so the caller's
// cache maintenance never shares a line with other data), every address is below `limit` (the stream's reach) and the table fits
// kMaxPrds entries of at most kPrdMax; 0 otherwise (the caller then reads through its bounce). Adjacent segments merge.
// When `prd` is nullptr, validates without storing entries (zero stack usage).
template <class Segments>
static unsigned hostPrdsFromSegments (Segments &segments, uint64_t offset, uint64_t bytes, UfsPrd *prd, uint64_t limit)
{
  if (!bytes || (bytes & 4095) || bytes > kXferMax) return 0;
  unsigned count = 0;
  uint64_t prevAddr = 0;
  uint32_t prevBytes = 0;
  for (uint64_t at = 0; at < bytes;) {
    uint64_t length = 0;
    const uint64_t address = segments (offset + at, &length);
    if (!address || (address & 4095) || length < 4096) return 0;
    if (length > bytes - at) length = bytes - at;
    if ((length & 4095) || address >= limit || limit - address < length) return 0;
    for (uint64_t done = 0; done < length;) {
      const uint64_t piece = length - done;
      if (count && prevAddr + prevBytes == address + done && prevBytes < kPrdMax) {
        const uint64_t room = kPrdMax - prevBytes, take = piece < room ? piece : room;
        prevBytes += static_cast<uint32_t> (take);
        if (prd) prd[count - 1].bytes = prevBytes;
        done += take;
      } else {
        if (count == kMaxPrds) return 0;
        const uint64_t take = piece < kPrdMax ? piece : kPrdMax;
        prevAddr = address + done;
        prevBytes = static_cast<uint32_t> (take);
        if (prd) {
          prd[count].addr = prevAddr;
          prd[count].bytes = prevBytes;
        }
        ++count;
        done += take;
      }
    }
    at += length;
  }
  return count;
}

// READ(10) of `blocks` 4096-byte blocks straight into physical segments described by `segments` at `baseOffset`.
// Uses per-slot PRDT storage (zero stack array) and physmap cache clean/invalidate.
template <class Segments>
static IOReturn hostReadSegments (uint8_t lun, uint64_t lba, uint32_t blocks, Segments &segments, uint64_t baseOffset,
                                  uint64_t limit, bool *live = nullptr)
{
  if (live) *live = false;
  if (!ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096)
    return kIOReturnBadArgument;
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  UfsPrd *prd = gSlotPrds[slot.index];
  const unsigned prds = hostPrdsFromSegments (segments, baseOffset, uint64_t (blocks) * 4096, prd, limit);
  if (!prds) {
    hostSlotGive (slot);
    return kIOReturnIOError;
  }
  hostDmaCivacPhys (prd, prds);
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  bool cmdLive = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, lun, cdb, 10, 2, blocks * 4096U, kUfsScsiTimeoutUs, &scsi, prd, prds, nullptr, true, &cmdLive);
    if (!hostRetry (status, scsi, cmdLive, &errors, t0)) break;
    hostDmaCivacPhys (prd, prds);
  }
  if (live) *live = cmdLive;
  if (!cmdLive) hostDmaInvalPhys (prd, prds);
  hostSlotGive (slot, cmdLive);
  return status;
}

// ---- Persistent store and log windows ------------------------------------------------------------------------------
// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; the range must lie inside one open window.
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = true)
{
#if !NATIVE_UFS_DATA_WRITES
  (void) lun; (void) lba; (void) blocks; (void) src; (void) fua;
  return kIOReturnNotWritable;
#else
  if (!src || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096 || lun != 0 ||
      !(gAllowedData.contains (lba, blocks) || gAllowedDiag.contains (lba, blocks) || gAllowedEsp.contains (lba, blocks))) {
    return kIOReturnBadArgument;
  }
  if (blocks > kDataMax / 4096) {
    for (uint32_t done = 0; done < blocks; done += kDataMax / 4096) {
      const uint32_t chunk = blocks - done > kDataMax / 4096 ? kDataMax / 4096 : blocks - done;
      IOReturn status = hostWrite4k (lun, lba + done, chunk, static_cast<const uint8_t *> (src) + uint64_t (done) * 4096, fua);
      if (status != kIOReturnSuccess) return status;
    }
    return kIOReturnSuccess;
  }
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  gRootDiagnostic.lba = lba;
  memcpy (slot.data, src, blocks * 4096U);
  uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, 0, cdb, 10, 1, blocks * 4096U, kUfsScsiTimeoutUs, &scsi, nullptr, 0, nullptr, false, &live);
    if (!hostRetry (status, scsi, live, &errors, t0)) break;
  }
  hostSlotGive (slot, live);
  return status;
#endif
}

// Runtime-safe read-only UFS Query READ ATTRIBUTE using a pooled slot.
static IOReturn hostQueryReadAttr (uint8_t idn, uint32_t *value)
{
  if (!value) return kIOReturnBadArgument;
  if (!gHost.ready || gHost.down || hostAsyncDown ()) return kIOReturnNotReady;
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  bool live = false;
  const IOReturn status = hostQueryOn (slot, 0x03, idn, value, &live);
  hostSlotGive (slot, live);
  return status;
}

// Strictly-scoped LUN 4 GPT-only WRITE(10) (FUA=true) for Force-Slot-A; refused unless gLun4GptWriteArmed covers [lba, blocks].
static IOReturn hostWriteLun4Gpt4k (uint64_t lba, uint32_t blocks, const void *src)
{
#if !NATIVE_UFS_DATA_WRITES
  (void) lba; (void) blocks; (void) src;
  return kIOReturnNotWritable;
#else
  const bool armed = __atomic_load_n (&gLun4GptWriteArmed, __ATOMIC_ACQUIRE);
  if (!gHost.ready || gHost.down || hostAsyncDown ()) return kIOReturnNotReady;
  if (!src || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096 ||
      !baldur_slot::lun4WriteAllowed (armed, gLun4GptRanges, lba, blocks)) {
    return kIOReturnNotWritable;
  }
  if (blocks > kDataMax / 4096) {
    for (uint32_t done = 0; done < blocks; done += kDataMax / 4096) {
      const uint32_t chunk = blocks - done > kDataMax / 4096 ? kDataMax / 4096 : blocks - done;
      IOReturn status = hostWriteLun4Gpt4k (lba + done, chunk, static_cast<const uint8_t *> (src) + uint64_t (done) * 4096);
      if (status != kIOReturnSuccess) return status;
    }
    return kIOReturnSuccess;
  }
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  gRootDiagnostic.lba = lba;
  memcpy (slot.data, src, blocks * 4096U);
  uint8_t cdb[10] = { 0x2a, 0x08, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, 4, cdb, 10, 1, blocks * 4096U, kUfsScsiTimeoutUs, &scsi, nullptr, 0, nullptr, false, &live);
    if (!hostRetry (status, scsi, live, &errors, t0)) break;
  }
  hostSlotGive (slot, live);
  return status;
#endif
}

// SYNCHRONIZE CACHE(10) for `lun` on `slot` (based on lenzhang/UniXNU-xiaomipad8pro 223b22cc).
static IOReturn hostSyncOn (const UfsSlot &slot, uint32_t timeoutUs = kUfsScsiTimeoutUs, uint8_t lun = 0, bool *isLive = nullptr)
{
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, lun, cdb, 10, 0, 0, timeoutUs, &scsi, nullptr, 0, nullptr, false, &live);
    if (!hostRetry (status, scsi, live, &errors, t0)) break;
  }
  if (isLive) *isLive = live;
  return status;
}

static IOReturn hostSyncCacheLun (uint8_t lun)
{
  if (!gHost.ready || gHost.down || hostAsyncDown ()) return kIOReturnNotReady;
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  bool live = false;
  const IOReturn status = hostSyncOn (slot, kUfsScsiTimeoutUs, lun, &live);
  hostSlotGive (slot, live);
  return status;
}

static IOReturn hostSyncCache (void)
{
  return hostSyncCacheLun (0);
}

// Non-blocking asynchronous READ(10)/WRITE(10) on LUN 0: submitter rings the doorbell and
// returns immediately; completion callback runs on a deferred delivery thread and frees the slot.
// Zero per-command heap allocation: public callback and accounting state live directly in gAsyncStoreReqs[slot].
using UfsStorePublicCb = void (*) (void *ctx, int ok, bool live);

struct UfsAsyncStoreReq {
  UfsSlot slot;
  bool write = false;
  bool fua = false;
  bool physPages = false;
  uint32_t dataBytes = 0;
  unsigned prds = 0;
  void *buffer = nullptr;
  uint8_t cdb[10] = {};
  unsigned errors = 0;
  uint64_t storeT0 = 0;
  UfsStorePublicCb cb = nullptr;
  void *ctx = nullptr;
};
static UfsAsyncStoreReq gAsyncStoreReqs[kSlots];

static void hostStoreAsyncComplete (void *rawCtx, int asyncStatus, uint32_t ocsVal, bool isLive);

static void hostStoreAsyncFinish (UfsAsyncStoreReq *req, IOReturn status, bool live)
{
  if (status == kIOReturnSuccess && !req->write && !req->physPages) {
    memcpy (req->buffer, req->slot.data, req->dataBytes);
  }
  hostAccountStoreOp (req->write, req->storeT0);
  hostCpuQosEnd ();
  UfsStorePublicCb cb = req->cb;
  void *ctx = req->ctx;
  const UfsSlot slot = req->slot;
  hostSlotGive (slot, live);
  if (cb) cb (ctx, status == kIOReturnSuccess ? 1 : 0, live);
}

// The same command again on its slot (its PRDT rebuilt for a caller's buffer).
static bool hostStoreAsyncReissue (UfsAsyncStoreReq *req)
{
  if (gHost.down || hostAsyncDown ()) return false;
  const uint32_t dir = req->write ? 1U : 2U;
  uint32_t scsi = 0xffff, ocs = 15;
  const unsigned prds = req->prds;
  if (hostScsiPrepare (req->slot, 0, req->cdb, 10, dir, req->dataBytes, prds, &scsi) != kIOReturnSuccess)
    return false;
  const UfsPrd *prd = prds ? gSlotPrds[req->slot.index] : nullptr;
  if (req->physPages && !req->write) hostDmaCivacPhys (prd, prds);
  uint64_t deadline = 0;
  return hostIssueAsync (req->slot, dir, req->dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs, hostStoreAsyncComplete, req,
                         prd, prds, nullptr, req->physPages) == kIOReturnSuccess;
}

// A BUSY's queue delay has passed (hostRequeueLater).
static void hostStoreAsyncRetry (UfsAsyncStoreReq *req)
{
  if (!hostStoreAsyncReissue (req)) hostStoreAsyncFinish (req, kIOReturnIOError, false);
}

static void hostStoreAsyncComplete (void *rawCtx, int asyncStatus, uint32_t ocsVal, bool isLive)
{
  auto *req = static_cast<UfsAsyncStoreReq *> (rawCtx);
  const uint32_t dir = req->write ? 1U : 2U;
  uint32_t ocs = 15;
  bool live = false;
  IOReturn status = hostCompleteTransfer (req->slot, dir, req->dataBytes, asyncStatus, ocsVal, isLive, &ocs,
                                          nullptr, req->physPages, &live);
  if (!req->write && req->physPages && !live) {
    hostDmaInvalPhys (gSlotPrds[req->slot.index], req->prds);
  }
  uint32_t scsi = 0xffff;
  if (status == kIOReturnSuccess) {
    status = hostScsiCheckResponse (req->slot, 0, req->dataBytes, &scsi);
  }
  if (status != kIOReturnSuccess && !gHost.down && !hostAsyncDown ()) {
    // Not in the delivery thread: a BUSY waits for its queue delay on the slot's own thread call.
    switch (ufsRetryVerdict (status == kIOReturnNotReady && (scsi == 0x08 || scsi == 0x28), status == kIOReturnIOError, live,
                             req->errors, hostMicros (mach_absolute_time () - req->storeT0))) {
      case UfsRetry::Busy: hostRequeueLater (req->slot.index); return;
      case UfsRetry::Again:
        ++req->errors;
        if (hostStoreAsyncReissue (req)) return;
        status = kIOReturnIOError;
        break;
      case UfsRetry::Final: break;
    }
  }
  hostStoreAsyncFinish (req, status, live);
}

static IOReturn hostStoreSubmitAsync (bool write, bool fua, uint64_t lba, uint32_t blocks, void *buf,
                                      UfsStorePublicCb cb, void *ctx)
{
  if (!gHost.ready || gHost.down || hostAsyncDown ()) return kIOReturnNotReady;
  if (!cb || !buf || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096) return kIOReturnBadArgument;
  if (write) {
#if !NATIVE_UFS_DATA_WRITES
    return kIOReturnNotWritable;
#else
    if (!gAllowedData.contains (lba, blocks)) return kIOReturnNotWritable;
#endif
  }
  const uint32_t dataBytes = blocks * 4096U;
  if (!hostInterruptMode ()) {
    const uint64_t t0 = mach_absolute_time ();
    IOReturn status = write ? hostWrite4k (0, lba, blocks, buf, fua) : hostRead4k (0, lba, blocks, buf);
    hostAccountStoreOp (write, t0);
    if (status == kIOReturnNotReady && (gHost.down || hostAsyncDown ())) return status;
    cb (ctx, status == kIOReturnSuccess ? 1 : 0, false);
    return kIOReturnSuccess;
  }
  if (dataBytes > kDataMax) return kIOReturnUnsupported;  // callers use the chunked synchronous path
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  UfsAsyncStoreReq &req = gAsyncStoreReqs[slot.index];
  req.slot = slot;
  req.write = write;
  req.fua = fua;
  req.physPages = false;
  req.dataBytes = dataBytes;
  req.prds = 0;
  req.buffer = buf;
  req.errors = 0;
  req.storeT0 = mach_absolute_time ();
  req.cb = cb;
  req.ctx = ctx;
  req.cdb[0] = write ? 0x2a : 0x28;
  req.cdb[1] = (write && fua) ? 0x08 : 0x00;
  req.cdb[2] = static_cast<uint8_t> (lba >> 24);
  req.cdb[3] = static_cast<uint8_t> (lba >> 16);
  req.cdb[4] = static_cast<uint8_t> (lba >> 8);
  req.cdb[5] = static_cast<uint8_t> (lba);
  req.cdb[6] = 0;
  req.cdb[7] = static_cast<uint8_t> (blocks >> 8);
  req.cdb[8] = static_cast<uint8_t> (blocks);
  req.cdb[9] = 0;
  gRootDiagnostic.lba = lba;
  if (write) memcpy (slot.data, buf, dataBytes);
  uint32_t scsi = 0xffff, ocs = 15;
  uint64_t deadline = 0;
  hostCpuQosBegin ();
  IOReturn status = hostScsiPrepare (slot, 0, req.cdb, 10, write ? 1U : 2U, dataBytes, 0, &scsi);
  if (status == kIOReturnSuccess) {
    status = hostIssueAsync (slot, write ? 1U : 2U, dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs,
                             hostStoreAsyncComplete, &req);
  }
  if (status != kIOReturnSuccess) {
    hostCpuQosEnd ();
    hostSlotGive (slot);
    return status;
  }
  return kIOReturnSuccess;
}

// Atomic all-or-nothing non-blocking zero-copy batch submission directly into client physical pages.
// Splits `totalBlocks` uniformly into commands of up to kXferMax (1 MiB, up to 256 PRDs each).
// Returns:
//   -1 : refused before any doorbell (slots busy, segments unaligned/unreachable, > kMaxBatchCmds); caller falls back cleanly
//    0 : transport/bounds error before any doorbell
//   >0 : number of sub-commands submitted (each will invoke `cb` once)
static constexpr unsigned kMaxBatchCmds = 8;
template <class Segments>
static int hostStoreSubmitPagesBatchAsync (bool write, bool fua, uint64_t baseLba, uint32_t totalBlocks,
                                           Segments &segments, uint64_t baseOffset,
                                           UfsStorePublicCb cb, void *ctx)
{
  if (!gHost.ready || gHost.down || hostAsyncDown ()) return 0;
  if (!cb || !ufsRangeFitsRead10 (baseLba, totalBlocks)) return 0;
  if (write) {
#if !NATIVE_UFS_DATA_WRITES
    return 0;
#else
    if (!gAllowedData.contains (baseLba, totalBlocks)) return 0;
#endif
  }
  if (!hostInterruptMode () || !gZeroCopy || !gDmaLimit) return -1;
  const uint32_t maxBlocks = kXferMax / 4096;
  const unsigned numCmds = (totalBlocks + maxBlocks - 1U) / maxBlocks;
  if (numCmds > kMaxBatchCmds) return -1;

  unsigned slotIdx[kMaxBatchCmds];
  const int admitted = hostSlotTryTakeBatch (numCmds, slotIdx);
  if (admitted <= 0) return admitted;

  unsigned prdCounts[kMaxBatchCmds];
  uint32_t chunkBlocks[kMaxBatchCmds];
  uint32_t doneBlocks = 0;
  for (unsigned c = 0; c < numCmds; ++c) {
    const uint32_t n = (totalBlocks - doneBlocks) > maxBlocks ? maxBlocks : (totalBlocks - doneBlocks);
    chunkBlocks[c] = n;
    prdCounts[c] = hostPrdsFromSegments (segments, baseOffset + uint64_t (doneBlocks) * 4096,
                                         uint64_t (n) * 4096, gSlotPrds[slotIdx[c]], gDmaLimit);
    if (!prdCounts[c]) {
      for (unsigned j = 0; j < numCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]));
      return gHost.down || hostAsyncDown () ? 0 : -1;
    }
    doneBlocks += n;
  }

  int submitted = 0;
  doneBlocks = 0;
  const uint32_t dir = write ? 1U : 2U;
  for (unsigned c = 0; c < numCmds; ++c) {
    const UfsSlot slot = ufsSlot (slotIdx[c]);
    const uint32_t n = chunkBlocks[c];
    const uint32_t dataBytes = n * 4096U;
    const uint64_t lba = baseLba + doneBlocks;
    UfsPrd *prd = gSlotPrds[slot.index];

    if (write) hostDmaCleanPhys (prd, prdCounts[c]);
    else hostDmaCivacPhys (prd, prdCounts[c]);

    UfsAsyncStoreReq &req = gAsyncStoreReqs[slot.index];
    req.slot = slot;
    req.write = write;
    req.fua = fua;
    req.physPages = true;
    req.dataBytes = dataBytes;
    req.prds = prdCounts[c];
    req.buffer = nullptr;
    req.errors = 0;
    req.storeT0 = mach_absolute_time ();
    req.cb = cb;
    req.ctx = ctx;
    req.cdb[0] = write ? 0x2a : 0x28;
    req.cdb[1] = (write && fua) ? 0x08 : 0x00;
    req.cdb[2] = static_cast<uint8_t> (lba >> 24);
    req.cdb[3] = static_cast<uint8_t> (lba >> 16);
    req.cdb[4] = static_cast<uint8_t> (lba >> 8);
    req.cdb[5] = static_cast<uint8_t> (lba);
    req.cdb[6] = 0;
    req.cdb[7] = static_cast<uint8_t> (n >> 8);
    req.cdb[8] = static_cast<uint8_t> (n);
    req.cdb[9] = 0;
    gRootDiagnostic.lba = lba;

    uint32_t scsi = 0xffff, ocs = 15;
    uint64_t deadline = 0;
    hostCpuQosBegin ();
    IOReturn status = hostScsiPrepare (slot, 0, req.cdb, 10, dir, dataBytes, prdCounts[c], &scsi);
    if (status == kIOReturnSuccess) {
      status = hostIssueAsync (slot, dir, dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs,
                               hostStoreAsyncComplete, &req, prd, prdCounts[c], nullptr, true);
    }
    if (status != kIOReturnSuccess) {
      hostCpuQosEnd ();
      for (unsigned j = c; j < numCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]));
      return submitted;
    }
    ++submitted;
    doneBlocks += n;
  }
  return submitted;
}

// UNMAP (RootUnmap.h) of `blocks` blocks at `lba` on LUN 0, one descriptor; hostIssue confines it to the store window's page area.
// The timeout is Linux's for UNMAP (sd.c sd_setup_unmap_cmnd: SD_TIMEOUT, 30 s): a large unmap may take the device a while, and a
// command that times out stops the controller for every LUN (hostAwait).
static constexpr uint32_t kUnmapTimeoutUs = 30000000;
static IOReturn hostUnmap4k (uint64_t lba, uint32_t blocks, uint32_t *scsi)
{
  *scsi = 0xffff;
#if !NATIVE_UFS_DATA_WRITES
  (void) lba; (void) blocks;
  return kIOReturnNotWritable;
#else
  if (!blocks) return kIOReturnBadArgument;
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10];
  ufsUnmapCommand (cdb, slot.data, lba, blocks);
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, 0, cdb, 10, 1, kUfsUnmapListBytes, kUnmapTimeoutUs, scsi, nullptr, 0, nullptr, false, &live);
    if (!hostRetry (status, *scsi, live, &errors, t0)) break;
  }
  hostSlotGive (slot, live);
  return status;
#endif
}

#if NATIVE_UFS_DATA_WRITES   // only native_ufs_store_unmap_open's probe uses it
// A command that reads at most `bytes` (a multiple of 4, at most kDataMax) into dst on a pooled slot, taking a short answer:
// *got the bytes received. For the run-time probes (READ CAPACITY(16), INQUIRY); BUSY is retried as for reads.
static IOReturn hostScsiReadShort (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, uint32_t bytes, void *dst, uint32_t *got,
                                   uint32_t *scsi)
{
  *got = 0;
  *scsi = 0xffff;
  if (!dst || !bytes || bytes > kDataMax || (bytes & 3)) return kIOReturnBadArgument;
  UfsSlot slot;
  if (!hostSlotTake (&slot)) return kIOReturnNotReady;
  IOReturn status;
  bool live = false;
  unsigned errors = 0;
  for (const uint64_t t0 = mach_absolute_time ();;) {
    status = hostScsiDir (slot, lun, cdb, cdbLength, 2, bytes, 1000000, scsi, nullptr, 0, nullptr, false, &live, got);
    if (!hostRetry (status, *scsi, live, &errors, t0)) break;
  }
  if (status == kIOReturnSuccess) memcpy (dst, slot.data, *got);
  else *got = 0;
  hostSlotGive (slot, live);
  return status;
}
#endif

// Two-way runtime coherency proof (6 reads, zero writes to flash):
//   Rounds 0..2 (write direction): dirty every 64-byte cache line of `probe` in CPU cache without cleaning to DRAM,
//     then READ(10) LUN 0 LBA 1 without data-buffer cache maintenance. Match with `ref` proves UFS writes hit CPU caches.
//   Rounds 3..5 (read direction): build READ(10) LUN 0 LBA 0 and clean UCD to DRAM, then patch CDB LBA byte to 1 in
//     CPU cache only (`gUfsProbeCommand`). Match with `ref` (with `ref != ref0`) proves UFS reads hit CPU caches.
// If ANY of the 6 reads fails (transport/SCSI/SMMU fault/data mismatch) or `ref == ref0`, leaves `gUfsCoherent = false`,
// cleans `probe`, and reports a negative diagnostic code in `*outcomeOut` (-1..-6 for failing round 1..6, -10 bad args,
// -11 ref==ref0 indistinguishable, -12 transport down).
template <class Faulted>
static bool hostProbeSnoop (uint8_t *probe, uint64_t phys, const uint8_t *ref, const uint8_t *ref0,
                            Faulted faulted, int *outcomeOut = nullptr)
{
  if (outcomeOut) *outcomeOut = 0;
  if (!probe || !phys || (phys & 4095U) || !ref) {
    if (outcomeOut) *outcomeOut = -10;
    return false;
  }
  if (ref0 && memcmp (ref, ref0, 4096) == 0) {
    if (outcomeOut) *outcomeOut = -11;
    return false;
  }
  static constexpr uint8_t kFills[3] = { 0xa5, 0x5a, 0xc3 };
  bool ok = true;
  int outcome = 1;
  gUfsCoherent = false;
  gUfsProbing = true;
  for (unsigned r = 0; ok && r < 6; ++r) {
    gUfsProbeCommand = r >= 3;
    // Dirty every 64-byte cache line in CPU L1/L2 without cleaning to DRAM.
    memset (probe, kFills[r % 3], 4096);
    ufsCoherentRelease ();
    const UfsPrd prd = { phys, 4096U };
    UfsSlot slot;
    if (!hostSlotTake (&slot)) {
      ok = false;
      outcome = -12;
      break;
    }
    const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, static_cast<uint8_t> (gUfsProbeCommand ? 0 : 1), 0, 0, 1, 0 };
    uint32_t scsi = 0;
    bool live = false;
    const IOReturn st = hostScsiDir (slot, 0, cdb, 10, 2U, 4096U, 1000000U, &scsi, &prd, 1U, probe, false, &live);
    hostSlotGive (slot, live);
    if (st != kIOReturnSuccess || scsi != 0 || live || faulted () || memcmp (probe, ref, 4096) != 0) {
      ok = false;
      outcome = -static_cast<int> (r + 1);
    }
  }
  gUfsProbing = false;
  gUfsProbeCommand = false;
  if (!ok && !gHost.down) cacheCivac (probe, 4096);
  gUfsCoherent = ok && !gHost.down;
  if (!gUfsCoherent && outcome > 0) outcome = -12;
  if (outcomeOut) *outcomeOut = outcome;
  return gUfsCoherent;
}
