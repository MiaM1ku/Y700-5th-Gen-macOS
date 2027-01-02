// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/NativeUfs.cpp
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// SM8750 UFS: the store of the system disk on the macos partition. Hardware access is enabled by native-ufs-root=1.
#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
/* Newer XNU keeps the kernel memory and map protection interfaces in these headers. */
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif
#include <mach/mach_vm.h>
#include <sys/param.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <sys/sysctl.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <IOKit/IOMessage.h>
#include <sys/errno.h>

#include "../../common/block-io/DiskIdentity.h"
#include "../../common/privilege/CallerPrivilege.h"
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <stdarg.h>
#include <LogLine.h>
#include <BaldurUnitSeed.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <Sm8750PowerContract.h>   // UniXNU-piano: native-ufs-suspend=1 (RootPower.h)
#include "Baldur.h"
#include "BaldurSlotSwitch.h"
#include "UfsSleepClocks.h"
#include "RootDiagnostics.h"
#include "RootUnmap.h"
#include "TransferPoll.h"
#include "UfsAsyncQueue.h"
#include "UfsCpuQos.h"
#include "UfsReset.h"
#include "SmmuTakeover.h"
#include <Sm8750SmmuLock.h>

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
int sm8750_cpuidle_latency_hold (uint32_t max_exit_us);
void sm8750_cpuidle_latency_release (int handle);
void dcache_incoherent_io_flush64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
void dcache_incoherent_io_store64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
}

static UfsRootDiagnostics gRootDiagnostic;
// UniXNU-piano: every bring-up stage also goes to the console (the native-run log mailbox), so a stall shows where it is.
static inline void rootStage (const char *stage)
{
  gRootDiagnostic.stage = stage;
  IOLog ("NativeUfs: stage %s\n", stage);
}

static bool gRootDiagnosticEnabled;
static void rootDiagnosticFailure (const char *reason, UfsFault cause = UfsFault::None);

extern "C" {
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
volatile uint32_t native_ufs_coherent = 0;
volatile int32_t native_ufs_coherent_probe = 0;
}


namespace {
#include "RootTransportLayout.h"
struct UfsSuspendAbort;
}
class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  bool startRoot (IOService *provider);
  bool fPowerJoined = false;   // UniXNU-piano: in the power tree (native-ufs-suspend=1, RootPower.h)
  bool fPowerSeenOn = false;   // the first setPowerState(on) came (an off before it is no system sleep)
  void joinPower (void);
  void leavePower (void);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  IOReturn setPowerState (unsigned long state, IOService *device) override;
  IOReturn setProperties (OSObject *properties) override;
  void cancelSleep (const UfsSuspendAbort &abort);
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

static bool contains (const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8750-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8750-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

static uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static UfsSmmuState gSmmuState;
static uint64_t *gSmmuTableVirt = nullptr;

// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/NativeUfs.cpp
// qian, 2026-10-23: NativeUfs: baldur UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
static void configureStorageStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                              uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys (UFS_SMMU_BASE, UFS_SMMU_SIZE, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  static IOBufferMemoryDescriptor *table;
  if (!table) {
    table = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), 8192, 4096);
  }
  uint64_t *entry = table ? static_cast<uint64_t *> (table->getBytesNoCopy ()) : nullptr;
  IOByteCount contiguous = 0;
  uint64_t tablePhys = table ? table->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone) : 0;
  if (contiguous < 8192 || !entry || !tablePhys || (tablePhys & 4095)) {
    panic ("NATIVE_UFS smmu: identity table allocation");
  }
  // Hardware 2026-10-23: a single level-1 page with T0SZ for the 36-bit IDR2.IAS faulted
  // (FSR TF, FSYNR0.PLVL=0): the walk really starts at level 0. Page 0 therefore works as
  // either: entry 0 is a table pointing at page 1 (level 0 reading: 0..512 GiB), entries
  // 1.. are 1 GiB blocks (level 1 reading; DMA never sits in the first GiB). Page 1 holds
  // the 512 level-1 blocks. Block: nG (bit 11, private ASID), AttrIndx 0 (write-back), AP=01, IS, AF.
  constexpr uint64_t block = kUfsSmmuBlockWbIs;
  for (unsigned index = 0; index < 512; index++) {
    entry[index] = index ? ((uint64_t (index) << 30) | block) : ((tablePhys + 4096) | 3);
    entry[512 + index] = (uint64_t (index) << 30) | block;
  }
  cacheClean (entry, 8192);
  gSmmuTableVirt = entry;

  unsigned index = 0, bank = 0, asid = 0;
  uint32_t cbar = 0, sctlr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard (0x55465330u);
    if (!smmuGuard.held) {
      panic ("NATIVE_UFS smmu: apps SMMU lock timeout (owner=%#x)",
             __atomic_load_n (&sm8750_apps_smmu_owner, __ATOMIC_ACQUIRE));
    }
    UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
    gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
    gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
    gRootDiagnostic.smmuSlot = plan.slot;
    if (plan.error) {
      gRootDiagnostic.stage = "SMMU planning";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
      rootDiagnosticFailure (plan.error);
      panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x idr0=%x idr1=%x idr2=%x", plan.error, plan.slot, plan.smr, plan.s2cr,
             read32 (smmu, 0x20), gRootDiagnostic.smmuId1, gRootDiagnostic.smmuId2);
    }
    bank = plan.bank;
    index = plan.slot;
    const unsigned banks = gRootDiagnostic.smmuId1 & 255U;
    uintptr_t cb = smmu + (plan.pages + bank) * 4096;
    auto readGr = [smmu](unsigned offset) { return read32 (smmu, offset); };
    auto writeGr = [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    const char *failure = prepareUfsContext (plan, readGr, writeGr);
    cbar = readGr (0x1000 + 4 * bank);
    sctlr = read32 (cb, 0);
    gRootDiagnostic.cbar = cbar;
    gRootDiagnostic.cba2r = readGr (0x1800 + 4 * bank);
    if (failure) {
      gRootDiagnostic.stage = "SMMU readback";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      rootDiagnosticFailure (failure);
      panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
             gRootDiagnostic.cba2r);
    }
    // Allocate a private non-zero ASID not held by any other active apps_smmu bank (never alias ASID 0).
    asid = ufsSmmuFreeAsid (plan.pages, banks, bank, readGr);
    if (!asid) {
      panic ("NATIVE_UFS smmu: no free ASID (banks=%u bank=%u)", banks, bank);
    }
    unsigned ias = ufsSmmuAddressBits (read32 (smmu, 0x28) & 15);
    if (ias < 32 || ias > 39) {
      panic ("NATIVE_UFS smmu: identity map needs 32..39-bit input, idr2=%x", read32 (smmu, 0x28));
    }
    auto put = [cb] (unsigned offset, uint32_t value) {
      write32 (cb, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    const uint32_t tcr2 = ((read32 (smmu, 0x28) >> 4) & 7) | (7U << 15);
    const uint32_t ttbr0Lo = static_cast<uint32_t> (tablePhys);
    const uint32_t ttbr0Hi = static_cast<uint32_t> (tablePhys >> 32) | (asid << 16);
    const uint32_t ttbr1Hi = asid << 16;
    const uint32_t tcr = (64 - ias) | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);  // T0SZ, WB walks, IS, 4K, EPD1
    put (0x0, 0);                                         // SCTLR off while programming
    // TCR2: PASize = IDR2.OAS, SEP = upstream (7). Hardware 2026-10-23: with SEP=0 (sign bit 31)
    // the DMA address 0x8c806a000 was taken as a TTBR1 address and faulted at level 0 (EPD1).
    put (0x10, tcr2);
    put (0x20, ttbr0Lo);                                  // TTBR0 with private non-zero ASID
    put (0x24, ttbr0Hi);
    put (0x28, 0);
    put (0x2c, ttbr1Hi);
    put (0x30, tcr);
    put (0x34, 0);
    put (0x38, kUfsSmmuMairWb);                           // MAIR0: attr0 WB, attr1 NC, attr2 device
    put (0x3c, 0);
    put (0x58, read32 (cb, 0x58));                        // clear stale FSR
    put (0x618, ~0U);                                     // TLBIALL
    put (0x7f0, ~0U);                                     // TLBSYNC
    for (unsigned loops = 0; (read32 (cb, 0x7f4) & 1) && loops < 100000; loops++) IODelay (1);
    if (read32 (cb, 0x7f4) & 1) panic ("NATIVE_UFS: context TLB sync timeout");
    put (0x0, kUfsSmmuSctlrIdentity);                     // M | TRE | AFE | CFRE | CFIE, faults terminate
    sctlr = read32 (cb, 0x0);
    if (sctlr != kUfsSmmuSctlrIdentity || read32 (cb, 0x30) != tcr ||
        read32 (cb, 0x20) != ttbr0Lo || read32 (cb, 0x24) != ttbr0Hi || read32 (cb, 0x2c) != ttbr1Hi) {
      panic ("NATIVE_UFS smmu: identity context readback sctlr=%x tcr=%x ttbr0=%x/%x ttbr1hi=%x",
             sctlr, read32 (cb, 0x30), read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x2c));
    }
    gRootDiagnostic.sctlr = sctlr;
    failure = attachUfsStream (plan, stream, readGr, writeGr);
    if (failure) panic ("NATIVE_UFS smmu: %s slot=%u bank=%u", failure, index, bank);
    // Complete the firmware-to-driver translation handoff before restarting UFS.
    writeGr (0x68, ~0U); // TLBIALLNSNH
    writeGr (0x70, ~0U); // sTLBGSYNC (Qualcomm requires a non-WZR write)
    uint64_t deadline;
    clock_interval_to_deadline (100, kMillisecondScale, &deadline);
    while (readGr (0x74) & 1) {
      if (mach_absolute_time () >= deadline) panic ("NATIVE_UFS smmu: global TLB sync timeout");
    }
    gRootDiagnostic.smr = readGr (0x800 + 4 * index);
    gRootDiagnostic.s2cr = readGr (0xc00 + 4 * index);
    gSmmuState = {};
    gSmmuState.valid = true;
    gSmmuState.stream = stream;
    gSmmuState.slot = index;
    gSmmuState.bank = bank;
    gSmmuState.pages = plan.pages;
    gSmmuState.banks = banks;
    gSmmuState.asid = asid;
    gSmmuState.cbar = cbar;
    gSmmuState.cba2r = 1U;
    gSmmuState.tcr2 = tcr2;
    gSmmuState.tcr = tcr;
    gSmmuState.mair0 = kUfsSmmuMairWb;
    gSmmuState.sctlr = sctlr;
    gSmmuState.tablePhys = tablePhys;
  }
  IOLog ("NativeUfs: stage-1 active SID=%x slot=%u bank=%u asid=%u cbar=%08x sctlr=%x\n",
         stream, index, bank, asid, cbar, sctlr);
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

namespace {

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys;
  uint32_t dmaBytes;
  IOLock *lock;   // the command slot pool's (RootCommands.h)
  bool ready;
  bool down = false;
  uintptr_t smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
// Command slots in use (1 to kSlots), for the log.
extern "C" volatile uint32_t native_ufs_slots = 0;

static inline void hostReadUicErrors (uint32_t (&errors)[5]);
static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = uint64_t (read32 (gHost.hc, 0x50)) |
                          (uint64_t (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    hostReadUicErrors (gRootDiagnostic.uic);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = uint64_t (read32 (gHost.cb, 0x60)) |
                            (uint64_t (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivac (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static inline void ufsCoherentRelease (void)
{
  __asm__ volatile ("dmb oshst" ::: "memory");
}

static inline void ufsCoherentAcquire (void)
{
  __asm__ volatile ("dmb oshld" ::: "memory");
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

static bool hostAsyncRecovering (void);
static bool hostRecoverOwner (void);
static void hostPolledOwner (bool on);
static void hostPauseIrq (bool paused);
static UfsAhit &hostAhit ();
static void hostAhitLock ();
static void hostAhitUnlock ();
static void hostFailDrainedIrqLocked (bool clocksUp);
static void hostPowerLog (const char *format, ...) __attribute__((format(printf, 1, 2)));
#include "RootQueue.h"

// Completion interrupt, async engine, DMA cache, and CPU QoS hooks of RootCommands.h / RootPower.h; defined after them.
struct UfsSlot;
struct UfsPrd;
static uint64_t gDmaLimit = 0;
static bool hostInterruptMode (void);
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx);
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline);
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live);
static void hostAsyncDisarmTimeout (void);
static bool hostAsyncDown (void);
static uint32_t hostOutstandingMask (void);
static void hostDmaCleanPhys (const UfsPrd *prd, unsigned prds);
static void hostDmaCivacPhys (const UfsPrd *prd, unsigned prds);
static void hostDmaInvalPhys (const UfsPrd *prd, unsigned prds);
static void hostCpuQosBegin (void);
static void hostCpuQosEnd (void);
static void hostCpuQosQuiesce (void);
static void hostCpuQosResume (void);
static void hostAccountStoreOp (bool write, uint64_t t0);
// The error handler (after RootPower.h).
static bool hostRecoverFault (const char *reason, uint32_t checkBit = 0);
static bool hostStartRecovery (uint32_t checkBit);
static bool hostResetLocked (const char *reason);
static void hostRequeueLater (unsigned slotIndex);
static uint64_t hostMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
#include "RootCommands.h"

// UniXNU-piano: the power contract's UFS side (RootPower.h: native-ufs-suspend=1, native-ufs-ahit=MS) and its port.
static void hostPowerLog (const char *format, ...)
{
  va_list ap;
  va_start (ap, format);
  baldur_log::vlogf ("NativeUfs: ", format, ap);
  va_end (ap);
}
// The root disk cannot come back: say so on the console first (the mailbox keeps it), then a panic rather than a system that hangs on
// its next file access.
static void hostPowerPanic (const char *text)
{
  baldur_log::logLine ("NativeUfs: ", text);
  IOSleep (200);
  panic ("NativeUfs: %s", text);
}
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount);
static bool hostPowerRestoreClocks (const char **why);
static bool hostPowerClocksUp (void);
static bool hostPowerVerifySmmu (const char **why);
#include "RootPower.h"

// ---- Completion interrupt and async queue --------------------------------------------------------------------------
// The controller's interrupt (GIC SPI 265, level high) with UTRCS and fatal error bits enabled (Linux ufshcd_intr /
// ufshcd_transfer_req_compl). Completions are reaped in primary IRQ context and callbacks delivered on a deferred
// thread_call; a fatal status or a missed deadline runs the error handler (hostRecoverRun) on its own thread_call.
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled (uint32_t, bool);
constexpr uint32_t kUfsIrq = kUfsSpi + 32;
static volatile uint32_t gIrqCount = 0;
static bool gIrqMode = false;
extern "C" volatile uint64_t native_ufs_irq_sleeps = 0, native_ufs_irqs = 0;
extern "C" volatile uint32_t native_ufs_irq_mode = 0;

static IOSimpleLock *gIrqLock = nullptr;
static IOInterruptState gIrqSavedState = false;
static constexpr unsigned kDeliveryWorkers = 4;
static thread_call_t gDeliveryCalls[kDeliveryWorkers] = {};
static volatile uint32_t gDeliveryNext = 0;
static thread_call_t gTimeoutCall = nullptr;
static IOLock *gTimeoutLock = nullptr;
static thread_call_t gRecoverCall = nullptr;
static thread_call_t gRequeueCalls[kSlots] = {};   // a BUSY command's queue delay, per slot

// Per-slot direct primary-IRQ waiter state (zero thread_call hop for synchronous callers).
struct UfsDirectWait {
  volatile uint32_t done;
  int status;
  uint32_t ocs;
  bool live;
};
static UfsDirectWait gDirectWait[kSlots];

static UfsCpuQos gCpuQos;
static IOSimpleLock *gCpuQosLock = nullptr;
static thread_call_t gCpuQosCall = nullptr;

struct XnuCpuQosPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t ticks (uint32_t us) {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (us, kMicrosecondScale, &abs);
    return abs;
  }
  int hold (uint32_t limitUs) { return sm8750_cpuidle_latency_hold (limitUs); }
  void release (int handle) { sm8750_cpuidle_latency_release (handle); }
  bool wanted () { return hostInterruptMode (); }
  void arm (uint64_t delayTicks) {
    if (gCpuQosCall) thread_call_enter_delayed (gCpuQosCall, mach_absolute_time () + delayTicks);
  }
  void cancel () {
    if (gCpuQosCall) thread_call_cancel (gCpuQosCall);
  }
  void lock () { IOSimpleLockLock (gCpuQosLock); }
  void unlock () { IOSimpleLockUnlock (gCpuQosLock); }
};
static XnuCpuQosPort gCpuQosPort;

static void hostCpuQosTimerFn (thread_call_param_t, thread_call_param_t)
{
  if (gCpuQosLock) ufsCpuQosTimer (gCpuQosPort, gCpuQos);
}
static void hostCpuQosBegin (void)
{
  if (gCpuQosLock) ufsCpuQosBegin (gCpuQosPort, gCpuQos);
}
static void hostCpuQosEnd (void)
{
  if (gCpuQosLock) ufsCpuQosEnd (gCpuQosPort, gCpuQos);
}
static void hostCpuQosQuiesce (void)
{
  if (gCpuQosLock) ufsCpuQosQuiesce (gCpuQosPort, gCpuQos);
}
static void hostCpuQosResume (void)
{
  if (gCpuQosLock) ufsCpuQosResume (gCpuQosPort, gCpuQos);
}

struct XnuUfsMmio {
  uint32_t read32 (unsigned offset) {
    const uint32_t v = ::read32 (gHost.hc, offset);
    // Match Linux arm64 readl() / __iormb() (arch/arm64/include/asm/io.h):
    // order subsequent Normal-NC UTRD OCS loads after Device-memory MMIO reads (UTRLDBR 0x58).
    __asm__ volatile ("dmb oshld" ::: "memory");
    return v;
  }
  void write32 (unsigned offset, uint32_t value) {
    __asm__ volatile ("dsb sy" ::: "memory");
    ::write32 (gHost.hc, offset, value);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
};
static XnuUfsMmio gUfsMmio;
static UfsSdbQueue<XnuUfsMmio> gUfsQueue = { gUfsMmio };

struct XnuUfsAsyncPort {
  void lockIrq () { gIrqSavedState = IOSimpleLockLockDisableInterrupt (gIrqLock); }
  void unlockIrq () {
    const IOInterruptState s = gIrqSavedState;
    IOSimpleLockUnlockEnableInterrupt (gIrqLock, s);
  }
  uint64_t now () { return mach_absolute_time (); }
  uint32_t readOcs (unsigned slotIndex) {
    const UfsSlot &slot = gSlotGeom[slotIndex];
    if (!gListUncached && !gUfsCoherent) {
      cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    } else if (gUfsCoherent) {
      ufsCoherentAcquire ();
    } else {
      __asm__ volatile ("dsb oshld" ::: "memory");
    }
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  void wakeDirect (unsigned slotIndex, int status, uint32_t ocs, bool live) {
    UfsDirectWait &w = gDirectWait[slotIndex];
    w.status = status;
    w.ocs = ocs;
    w.live = live;
    __atomic_store_n (&w.done, 1U, __ATOMIC_SEQ_CST);
    thread_wakeup_prim (reinterpret_cast<event_t> (&w), TRUE, THREAD_AWAKENED);
  }
  void scheduleDelivery (unsigned count) {
    if (!count) return;
    const unsigned n = count < kDeliveryWorkers ? count : kDeliveryWorkers;
    const uint32_t base = __atomic_fetch_add (&gDeliveryNext, n, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < n; ++i) {
      thread_call_t call = gDeliveryCalls[(base + i) % kDeliveryWorkers];
      if (call) thread_call_enter (call);
    }
  }
  void armTimeout (uint64_t deadline) {
    if (gTimeoutCall) thread_call_enter_delayed (gTimeoutCall, deadline);
  }
  void cancelTimeout () {
    if (gTimeoutCall) thread_call_cancel (gTimeoutCall);
  }
  void lockTimeout () { IOLockLock (gTimeoutLock); }
  void unlockTimeout () { IOLockUnlock (gTimeoutLock); }
  void scheduleRecovery () { if (gRecoverCall) thread_call_enter (gRecoverCall); }
  void prepareRequeue (unsigned slotIndex) { hostPrepareRequeue (slotIndex); }
};
static XnuUfsAsyncPort gUfsAsyncPort;
static UfsAsyncEngine<UfsSdbQueue<XnuUfsMmio>, XnuUfsAsyncPort> gAsyncEngine (gUfsQueue, gUfsAsyncPort);

static UfsAhit &hostAhit () { return gUfsQueue.ahit; }
static void hostAhitLock () { if (gIrqMode) gUfsAsyncPort.lockIrq (); }
static void hostAhitUnlock ()
{
  if (!gIrqMode) return;
  if (!hostAsyncRecovering () && !gHost.down && !hostAsyncDown ()) gUfsQueue.enableInterrupts ();
  gUfsAsyncPort.unlockIrq ();
}
static void hostFailDrainedIrqLocked (bool clocksUp)
{
  if (gIrqMode) gAsyncEngine.failDrainedLocked (clocksUp);
}
static bool hostInterruptMode (void) { return gIrqMode && !hostRecoverOwner (); }
static void hostPauseIrq (bool paused) { if (gIrqMode) gAsyncEngine.pauseInterrupts (paused); }
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
{
  return gAsyncEngine.submit (slot.index, slot.entry, deadline, cb, ctx);
}
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline)
{
  UfsDirectWait &w = gDirectWait[slot.index];
  w.status = kUfsAsyncIoError;
  w.ocs = kUfsOcsInvalid;
  w.live = false;
  __atomic_store_n (&w.done, 0U, __ATOMIC_SEQ_CST);
  return gAsyncEngine.submitDirect (slot.index, slot.entry, deadline);
}
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live)
{
  UfsDirectWait &w = gDirectWait[slotIndex];
  while (!__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
    assert_wait (reinterpret_cast<event_t> (&w), THREAD_UNINT);
    if (__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      break;
    }
    __atomic_fetch_add (&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
    thread_block (THREAD_CONTINUE_NULL);
  }
  *status = w.status;
  *ocs = w.ocs;
  *live = w.live;
}
static void hostAsyncDisarmTimeout (void) { if (gIrqMode) gAsyncEngine.disarmTimeout (); }
static bool hostAsyncDown (void) { return gAsyncEngine.isDown (); }
static uint32_t hostOutstandingMask (void)
{
  return gAsyncEngine.outstandingMask () | hostPolledOutstandingMask ();
}

static void hostDeliverCompletions (thread_call_param_t, thread_call_param_t)
{
  gAsyncEngine.drainCompletions ();
}

static void hostTimeoutWatchdog (thread_call_param_t, thread_call_param_t)
{
  gAsyncEngine.checkTimeouts (mach_absolute_time ());
}

// ---- The error handler (Linux ufshcd_err_handler; UfsReset.h has the reset) ---------------------------------------------
static thread_t gRecoverOwner = nullptr;
static ufs_reset::Snapshot gLinkSnapshot;
extern "C" volatile uint64_t native_ufs_recoveries = 0, native_ufs_recover_failures = 0;
static bool hostAsyncRecovering (void) { return gAsyncEngine.isRecovering (); }
static bool hostStartRecovery (uint32_t checkBit) { return gAsyncEngine.startRecovery (checkBit); }
static void hostPolledOwner (bool on)
{
  __atomic_store_n (&gRecoverOwner, on ? current_thread () : nullptr, __ATOMIC_RELEASE);
}
static bool hostRecoverOwner (void)
{
  const thread_t owner = __atomic_load_n (&gRecoverOwner, __ATOMIC_ACQUIRE);
  return owner && owner == current_thread ();
}

struct XnuResetPort {
  UfsSlot slot;
  uint64_t resetList = 0;
  bool timerFault = false;
  bool restarted = false;
  void stopped ()
  {
    restarted = false;
    hostAhit ().onHceStop ();
    __atomic_store_n (&gPolledOutstanding, 0U, __ATOMIC_RELEASE);
  }
  bool paInit (uint32_t is) const { return hostCaptureUecdl (is, true); }
  bool timerOnly (uint32_t is, uint32_t hcs) const { return restarted && hostResetTimerOnly (is, hcs); }
  bool beforeStopTimerOnly (uint32_t is, uint32_t hcs, bool priorTimerFault) const
  {
    return hostBeforeStopTimerOnly (is, hcs, priorTimerFault);
  }
  bool independentPowerError (uint32_t hcs) const { return hostAhit ().independentPowerError (hcs); }
  bool timerOff ()
  {
    restarted = true;
    const bool ok = hostSetAhit (0);
    timerFault = hostAhit ().fault == UfsFault::Timer;
    return ok;
  }
  uint32_t read32 (unsigned offset) { return ::read32 (gHost.hc, offset); }
  void write32 (unsigned offset, uint32_t value) { hostWrite (offset, value); }
  void delayUs (unsigned us) { IODelay (us); }
  void sleepMs (unsigned ms) { IOSleep (ms); }
  bool waitRegister (unsigned offset, uint32_t mask, uint32_t value, unsigned ms) { return hostWaitRegister (offset, mask, value, ms); }
  bool uic (uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *value, uint32_t follow, const char **why)
  {
    return hostResetUic (command, arg1, arg3, value, follow, why);
  }
  bool startQueue (const char **why) { return hostStartQueue (why, resetList); }
  bool nop (uint32_t timeoutUs) { return hostNopOn (slot, timeoutUs) == kIOReturnSuccess; }
  bool query (uint8_t opcode, uint8_t idn, uint32_t *value) { return hostQueryOn (slot, opcode, idn, value) == kIOReturnSuccess; }
  // The bring-up's timeout for these (START STOP UNIT).
  int scsi (uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t *status)
  {
    const IOReturn r = hostScsiDir (slot, lun, cdb, length, 0, 0, 500000, status);
    return r == kIOReturnSuccess ? 0 : *status != 0xffff ? 1 : -1;
  }
  void failed (unsigned attempt, const char *step, const char *why, uint32_t is, uint32_t hcs)
  {
    hostPowerLog ("recover: host reset attempt %u of %u FAILED at %s: %s (IS %08x HCS %08x HCE %08x)", attempt, ufs_reset::kHostResets,
                  step, why, is, hcs, read32 (0x34));
  }
};

// One UIC command at a time. The power path waits for this owner under gHost.lock.
static bool hostResetLocked (const char *reason)
{
  const uint64_t t0 = mach_absolute_time ();
  const uint32_t is = read32 (gHost.hc, 0x20), hcs = read32 (gHost.hc, 0x30), db = read32 (gHost.hc, 0x58);
  const bool initiatingTimerFault = hostResetEntryTimerOnly (is, hcs);
  uint32_t uec[5];
  hostReadUicErrors (uec);
  hostPolledOwner (true);
  XnuResetPort port { hostRecoverySlot () };
  port.resetList = ufsRecoveryList (port.slot, gSlotPool.count);
  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  bool linkOk = ufs_reset::resetAndRestore (port, gLinkSnapshot, &step, &why, &stopped, &attempts, initiatingTimerFault);
  if (!stopped) hostCheckFailedStop (port.timerFault, uec);
  if (linkOk && port.resetList) {
    step = "restore request list";
    linkOk = hostResetListDone (port.resetList, &why);
    if (!linkOk) {
      const uint32_t listIs = read32 (gHost.hc, 0x20), listHcs = read32 (gHost.hc, 0x30);
      port.timerFault = port.timerOnly (listIs, listHcs);
    }
  }
  if (!linkOk) { gPower.lastStep = step; gPower.lastWhy = why; }
  unsigned rung = 0;
  const bool ok = hostFinishRecovery (gAsyncEngine, gIrqMode, linkOk, stopped, port.timerFault, &rung, [&] {
    if (linkOk && gHost.down) { step = gPower.lastStep; why = gPower.lastWhy; }
    hostPolledOwner (false);
    IOLockUnlock (gHost.lock);
  });
  __atomic_fetch_add (ok ? &native_ufs_recoveries : &native_ufs_recover_failures, 1, __ATOMIC_RELAXED);
  if (ok)
    hostPowerLog ("recover: %s (IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): host reset in %u attempt(s), %llu us; "
                  "%u commands rung again (%llu timeouts, %llu fatal so far)", reason, is, hcs, db, uec[0], uec[1], uec[2], uec[3], uec[4],
                  attempts, (unsigned long long) hostMicros (mach_absolute_time () - t0), rung,
                  (unsigned long long) gAsyncEngine.timeouts, (unsigned long long) gAsyncEngine.fatalCount);
  else
    hostPowerLog ("recover: %s (IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): NOT recovered after %u host resets "
                  "(%s: %s); the controller %s; every held command failed, the transport is down", reason, is, hcs, db, uec[0],
                  uec[1], uec[2], uec[3], uec[4], attempts, step, why, stopped ? "stopped the old transfers" : "did not stop");
  return ok;
}

static void hostRecoverCall (thread_call_param_t, thread_call_param_t)
{
  hostRecoverRun ("a fatal status or a command timeout");
}

static void hostRequeueCall (thread_call_param_t slot, thread_call_param_t)
{
  hostStoreAsyncRetry (&gAsyncStoreReqs[reinterpret_cast<uintptr_t> (slot)]);
}
static void hostRequeueLater (unsigned slotIndex)
{
  uint64_t deadline = 0;
  clock_interval_to_deadline (kUfsQueueDelayMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed (gRequeueCalls[slotIndex], deadline);
}

// native-ufs-perf=1: the link as the boot firmware left it, once after the bring-up.
static bool gPerf = false;

static void hostInterrupt (void *)
{
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  gAsyncEngine.handleInterrupt ();
}

// Direction-appropriate cache maintenance over physical PRD ranges: translates DRAM pages via the
// kernel physical aperture (per 4 KiB page, never crossing a ptov_table boundary) with one final dsb sy,
// falling back to dcache_incoherent_io_{store,flush}64 for addresses outside [gPhysBase, gPhysBase + gPhysSize).
enum : unsigned { kDmaCacheClean = 0, kDmaCacheCivac = 1, kDmaCacheInval = 2 };
static void hostDmaCachePhys (const UfsPrd *prd, unsigned prds, unsigned op)
{
  const uint64_t physBase = static_cast<uint64_t> (gPhysBase);
  const uint64_t physSize = static_cast<uint64_t> (gPhysSize);
  if (op == kDmaCacheInval) __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned i = 0; i < prds; ++i) {
    const uint64_t basePa = prd[i].addr;
    const uint32_t len = prd[i].bytes;
    if (physSize && basePa >= physBase && len <= physSize && basePa - physBase <= physSize - len) {
      for (uint32_t off = 0; off < len; off += 4096) {
        const vm_offset_t va = ml_static_ptovirt (static_cast<vm_offset_t> (basePa + off));
        const uint32_t step = (len - off < 4096U) ? (len - off) : 4096U;
        uintptr_t addr = static_cast<uintptr_t> (va) & ~uintptr_t (63);
        const uintptr_t end = static_cast<uintptr_t> (va) + step;
        if (op == kDmaCacheClean) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc cvac, %0" :: "r" (addr) : "memory");
        } else if (op == kDmaCacheCivac) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc civac, %0" :: "r" (addr) : "memory");
        } else {
          for (; addr < end; addr += 64) __asm__ volatile ("dc ivac, %0" :: "r" (addr) : "memory");
        }
      }
    } else {
      unsigned int result = 0;
      if (op == kDmaCacheClean) dcache_incoherent_io_store64 (basePa, len, 0, &result);
      else dcache_incoherent_io_flush64 (basePa, len, 0, &result);
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}
static void hostDmaCleanPhys (const UfsPrd *prd, unsigned prds)
{
  if (gUfsCoherent) { ufsCoherentRelease (); return; }
  hostDmaCachePhys (prd, prds, kDmaCacheClean);
}
static void hostDmaCivacPhys (const UfsPrd *prd, unsigned prds)
{
  if (gUfsCoherent) { ufsCoherentRelease (); return; }
  hostDmaCachePhys (prd, prds, kDmaCacheCivac);
}
static void hostDmaInvalPhys (const UfsPrd *prd, unsigned prds)
{
  if (gUfsCoherent) { ufsCoherentAcquire (); return; }
  hostDmaCachePhys (prd, prds, kDmaCacheInval);
}
extern "C" void native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }

static void hostEnableInterrupt (void)
{
  if (gIrqMode) return;
  gUfsQueue.maskInterrupts ();
  if (!gIrqLock) gIrqLock = IOSimpleLockAlloc ();
  if (!gCpuQosLock) gCpuQosLock = IOSimpleLockAlloc ();
  if (!gCpuQosCall) gCpuQosCall = thread_call_allocate_with_priority (hostCpuQosTimerFn, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) {
      gDeliveryCalls[i] = thread_call_allocate_with_priority (hostDeliverCompletions, nullptr, THREAD_CALL_PRIORITY_KERNEL);
    }
  }
  if (!gTimeoutCall) gTimeoutCall = thread_call_allocate_with_priority (hostTimeoutWatchdog, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  if (!gTimeoutLock) gTimeoutLock = IOLockAlloc ();
  if (!gRecoverCall) gRecoverCall = thread_call_allocate_with_priority (hostRecoverCall, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  for (uintptr_t i = 0; i < kSlots; ++i)
    if (!gRequeueCalls[i])
      gRequeueCalls[i] = thread_call_allocate_with_priority (hostRequeueCall, reinterpret_cast<thread_call_param_t> (i),
                                                             THREAD_CALL_PRIORITY_KERNEL);
  if (!gIrqLock || !gTimeoutLock || !gCpuQosLock || !gCpuQosCall || !gTimeoutCall || !gRecoverCall) return;
  for (unsigned i = 0; i < kSlots; ++i) {
    if (!gRequeueCalls[i]) return;
  }
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) return;
  }
  gAsyncEngine.reset (gSlotPool.count);
  uint32_t readback = 0;
  uint64_t router = 0;
  if (!gUfsQueue.startInterrupts (
        [&] { return armcpu_spi_attach (kUfsIrq, false, hostInterrupt, nullptr, &readback, &router) == kIOReturnSuccess; },
        [] { return armcpu_spi_set_enabled (kUfsIrq, true) == kIOReturnSuccess; },
        [] (auto publish) {
          gUfsAsyncPort.lockIrq ();
          gIrqMode = true;
          publish ();
          gUfsAsyncPort.unlockIrq ();
        })) return;
  native_ufs_irq_mode = 1;
  IOLog ("NativeUfs: interrupt mode enabled (INTID %u, IE %08x, %u data slots + 1 recovery slot, %u delivery workers, cpu qos %u us)\n",
         kUfsIrq, kUfsIrqEnableMask, gSlotPool.poolCount (), kDeliveryWorkers, kUfsCpuQosLimitUs);
}

// The request list on a write-combined page of its own (RootTransportLayout.h): every entry serves a slot, and region A's slots use
// entries 0..n-1. With 32 entries and region A's 16 slots, region B adds slots 16..31. Any refusal (allocation, address beyond the
// stream's bypass width or 32 bits without 64-bit addressing, mapping) keeps region A's list and entries 0, 2, ...
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile uint32_t native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own write-combined page, 2 also region B
static bool hostReachable (uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const uint32_t idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (uint32_t bytes, IOOptionBits cache, bool wide, uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  cacheCivac (*virt, bytes);
  return dma;
}
static void hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide, bool uncached)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *cached = nullptr; uint64_t listPhys = 0;
  const IOOptionBits cacheMode = uncached ? kIOMapWriteCombineCache : 0;
  IOBufferMemoryDescriptor *list = hostContiguous (4096, cacheMode, wide, &cached, &listPhys);
  if (!list) return;
  OSSharedPtr<IOMemoryMap> map;
  uint8_t *listVirt = cached;
  if (uncached) {
    map = OSSharedPtr<IOMemoryMap> (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
    listVirt = map ? reinterpret_cast<uint8_t *> (map->getVirtualAddress ()) : nullptr;
    if (!listVirt) { list->release (); return; }
  }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = uncached;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr; uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotPool.count;
}

static bool ufsCoherenceWanted (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 1;
    const bool present = PE_parse_boot_argn ("native-ufs-coherent", &value, sizeof (value));
    cached = ufsCoherenceWantedValue (present, value) ? 1 : 0;
  }
  return cached != 0;
}

static bool hostSwitchSmmuCbar (uint32_t newCbar, const char **why)
{
  if (!gHost.smmu || !gSmmuState.valid) {
    if (why) *why = "SMMU state not initialized";
    return false;
  }
  Sm8750AppsSmmuGuard smmuGuard (0x55465332u);
  if (!smmuGuard.held) {
    if (why) *why = "apps SMMU lock timeout";
    return false;
  }
  const uintptr_t smmu = gHost.smmu;
  auto readGr = [smmu] (unsigned offset) { return read32 (smmu, offset); };
  auto writeGr = [smmu] (unsigned offset, uint32_t value) {
    write32 (smmu, offset, value);
    __asm__ volatile ("dsb sy" ::: "memory");
  };
  auto syncWait = [smmu] (unsigned statusOffset) -> bool {
    uint64_t deadline = 0;
    clock_interval_to_deadline (100, kMillisecondScale, &deadline);
    while (read32 (smmu, statusOffset) & 1U) {
      if (mach_absolute_time () >= deadline) return false;
      IODelay (1);
    }
    return true;
  };
  const char *err = switchUfsSmmuCbar (gSmmuState, newCbar, readGr, writeGr, syncWait);
  gRootDiagnostic.cbar = gSmmuState.cbar;
  if (err) {
    if (why) *why = err;
    return false;
  }
  return true;
}

// Mandatory 6-read two-way runtime coherency probe before dropping per-I/O software cache maintenance.
// Entered with queue running in proven incoherent mode (CBAR=0x10000, Region A); returns false only on a fatal
// transport/queue error. On any probe failure or CBAR rejection, rolls back cleanly to CBAR=0x10000 + WC UTRL
// and stays in safe software cache-maintenance mode (gUfsCoherent = false).
static bool probeUfsCoherence (unsigned regionSlots, unsigned entries, bool wide, const char **why)
{
  uint8_t *ref = static_cast<uint8_t *> (IOMallocAligned (4096, 4096));
  uint8_t *ref0 = static_cast<uint8_t *> (IOMallocAligned (4096, 4096));
  uint8_t *probeVirt = nullptr;
  uint64_t probePhys = 0;
  IOBufferMemoryDescriptor *probeDma = (ref && ref0) ? hostContiguous (4096, 0, wide, &probeVirt, &probePhys) : nullptr;
  auto cleanupRefs = [&] () {
    if (ref) { IOFreeAligned (ref, 4096); ref = nullptr; }
    if (ref0) { IOFreeAligned (ref0, 4096); ref0 = nullptr; }
    if (probeDma && !gHost.down) { probeDma->release (); probeDma = nullptr; }
  };

  int prepFail = 0;
  const char *prepReason = nullptr;
  if (!ref || !ref0 || !probeDma) {
    prepFail = -10;
    prepReason = "probe buffer allocation";
  } else {
    bzero (ref, 4096);
    bzero (ref0, 4096);
    if (hostRead4k (0, 1, 1, ref) != kIOReturnSuccess || hostRead4k (0, 0, 1, ref0) != kIOReturnSuccess) {
      prepFail = -10;
      prepReason = "reference block read failed";
    } else if (memcmp (ref, ref0, 4096) == 0) {
      prepFail = -11;
      prepReason = "LBA 0 and LBA 1 identical";
    }
  }
  if (prepFail) {
    native_ufs_coherent = 0;
    native_ufs_coherent_probe = prepFail;
    IOLog ("NativeUfs: coherency probe skipped (%s, code %d); staying in software cache-maintenance mode\n",
           prepReason, prepFail);
    cleanupRefs ();
    if (gHost.down) {
      *why = "coherency reference read transport down";
      return false;
    }
    if (!hostStopQueue (why)) return false;
    hostSlotsUpgrade (regionSlots, entries, wide, /*uncached=*/true);
    return hostStartQueue (why);
  }

  if (!hostStopQueue (why)) {
    cleanupRefs ();
    return false;
  }
  const char *cbarWhy = nullptr;
  if (!hostSwitchSmmuCbar (kUfsSmmuCbarStage1, &cbarWhy)) {
    native_ufs_coherent = 0;
    native_ufs_coherent_probe = -13;
    IOLog ("NativeUfs: stage-1 coherent CBAR %#x rejected (%s); staying in software cache-maintenance mode\n",
           kUfsSmmuCbarStage1, cbarWhy ? cbarWhy : "error");
    cleanupRefs ();
    hostSlotsUpgrade (regionSlots, entries, wide, /*uncached=*/true);
    return hostStartQueue (why);
  }
  if (!hostStartQueue (why)) {
    const char *rbWhy = nullptr;
    (void) hostSwitchSmmuCbar (kUfsSmmuCbarBypass, &rbWhy);
    cleanupRefs ();
    return false;
  }

  int outcome = 0;
  auto faulted = [] () -> bool { return gHost.cb && (read32 (gHost.cb, 0x58) & kUfsSmmuFaults) != 0; };
  const bool coherent = hostProbeSnoop (probeVirt, probePhys, ref, ref0, faulted, &outcome);
  native_ufs_coherent = coherent ? 1U : 0U;
  native_ufs_coherent_probe = outcome;
  cleanupRefs ();

  if (gHost.down) {
    IOLog ("NativeUfs: two-way coherency probe transport failure (code %d)\n", outcome);
    *why = "coherency probe transport down";
    return false;
  }
  if (coherent) {
    IOLog ("NativeUfs: two-way coherency probe PASSED (6/6 reads: writes+reads snoop CPU caches); coherent DMA enabled "
           "(bank=%u asid=%u cbar=%08x)\n", gSmmuState.bank, gSmmuState.asid, gSmmuState.cbar);
  } else {
    const int round = (outcome <= -1 && outcome >= -6) ? -outcome : 0;
    const char *phase = round >= 1 && round <= 3 ? "write-snoop" : round >= 4 && round <= 6 ? "read-snoop" : "setup";
    IOLog ("NativeUfs: two-way coherency probe FAILED (code %d, round %d/6, %s); rolling back CBAR to %#x and staying in "
           "software cache-maintenance mode\n", outcome, round, phase, kUfsSmmuCbarBypass);
  }

  if (!hostStopQueue (why)) return false;
  if (!coherent) {
    const char *rbWhy = nullptr;
    if (!hostSwitchSmmuCbar (kUfsSmmuCbarBypass, &rbWhy)) {
      IOLog ("NativeUfs: CBAR rollback to %#x FAILED (%s)\n", kUfsSmmuCbarBypass, rbWhy ? rbWhy : "error");
      *why = rbWhy ? rbWhy : "SMMU CBAR rollback failed";
      return false;
    }
  }
  hostSlotsUpgrade (regionSlots, entries, wide, /*uncached=*/!coherent);
  return hostStartQueue (why);
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool ufsBusClocksOn (unsigned gdsc, unsigned axi, unsigned ahb, unsigned aggre)
{
  auto on = [](unsigned v) { return (v & 3) && (!(v & 0x80000000U) || (v & 2)); };
  return (gdsc & 0x80000000U) && on (axi) && on (ahb) && on (aggre);
}

static bool hostBringUp (const char **why)
{
  if (gHost.down) {
    *why = "transport down";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
  if (!gSlotPrds) {
    *why = "slot PRDT allocation";
    return false;
  }
  // UniXNU-piano: never touch the controller with its power domain or bus clocks off (a stalled bus access hangs the CPU).
  {
    rootStage ("GCC power and clocks");
    OSSharedPtr<IOMemoryMap> gccMap;
    uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
    if (!gcc) {
      *why = "GCC map";
      return false;
    }
    uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000), axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
    uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000), aggre = read32 (gcc, GCC_AGGRE_UFS_PHY_AXI_ENABLE - 0x77000);
    IOLog ("NativeUfs: GCC gdsc=%08x axi=%08x ahb=%08x aggre=%08x\n", gdsc, axi, ahb, aggre);
    if (!ufsBusClocksOn (gdsc, axi, ahb, aggre)) {
      *why = "UFS power/clocks off after the firmware; cold initialization required";
      return false;
    }
  }
  rootStage ("controller map");
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  IOLog ("NativeUfs: HC cap=%08x ver=%08x hcs=%08x hce=%08x is=%08x\n", read32 (gHost.hc, 0x00), read32 (gHost.hc, 0x08),
         read32 (gHost.hc, 0x30), read32 (gHost.hc, 0x34), read32 (gHost.hc, 0x20));
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  rootStage ("DMA allocation");
  // All kSlots command slots when the region is physically contiguous and addressable, else slot 0's original layout alone. The
  // request list must also have entries for them (CAP.NUTRS, entries 0, 2, ...).
  const bool wide = read32 (gHost.hc, 0) & 0x01000000;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  // Smaller regions keep the same layout for their first slots: 16, then 8, then 1.
  const uint32_t sizes[3] = { uint32_t (kDmaBytes), uint32_t (kDmaBytesEightSlots), uint32_t (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOLog ("NativeUfs: DMA attempt %u: %u bytes (slots %u, wide %d)\n", attempt, bytes, slots, wide);
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, 4096);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    IOLog ("NativeUfs: DMA virt=%p phys=%llx contiguous=%llx\n", virt, (unsigned long long) phys, (unsigned long long) contiguous);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  IOLog ("NativeUfs: DMA region %u bytes, %u slots\n", gHost.dmaBytes, regionSlots);
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotPool.count;
  IOLog ("NativeUfs: slots initialised (%u)\n", gSlotPool.count);
  bzero (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleared\n");
  cacheCivac (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleaned to PoC\n");
  uint32_t report[3] = { 0, 0, 0 };
  rootStage ("SMMU and request list");
  if (!hostStopQueue (why)) return false;
  configureStorageStream (kUfsStream, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * 4096;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  {
    uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
    const uint32_t idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const uint64_t width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  const bool wantCoherent = ufsCoherenceWanted ();
  if (!wantCoherent) hostSlotsUpgrade (regionSlots, entries, wide, /*uncached=*/true);
  if (!hostStartQueue (why)) return false;
  rootStage ("NOP OUT");
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  rootStage ("power mode query");
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    rootStage ("device wake");
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  rootStage ("LUN ready");
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      if (!wantCoherent) {
        native_ufs_coherent = 0;
        native_ufs_coherent_probe = 0;
        IOLog ("NativeUfs: coherent DMA disabled by native-ufs-coherent=0 (software cache maintenance active; bank=%u asid=%u)\n",
               gSmmuState.bank, gSmmuState.asid);
      } else {
        rootStage ("coherency probe");
        if (!probeUfsCoherence (regionSlots, entries, wide, why)) {
          gHost.ready = false;
          return false;
        }
      }
      // What a host reset restores (UfsReset.h): taken with the link as the boot firmware left it and AHIT 0 (hostWakeLink).
      XnuResetPort port { ufsSlot (0) };
      gLinkSnapshot = ufs_reset::take (port);
      IOLog ("NativeUfs: link snapshot for the error handler: %u of %u local and %u of %u device attributes\n",
             unsigned (__builtin_popcount (gLinkSnapshot.localOk)), ufs_reset::kLocals, unsigned (__builtin_popcount (gLinkSnapshot.peerOk)),
             ufs_reset::kPeers);
      hostEnableInterrupt ();
      // UniXNU-piano: native-ufs-ahit=MS, the runtime auto-hibernate timer (RootPower.h); without it AHIT stays 0 as hostWakeLink left it.
      uint32_t ahitMs = 0;
      PE_parse_boot_argn ("native-ufs-ahit", &ahitMs, sizeof (ahitMs));
      if (!hostAutoHibernateStart (ahitMs)) { *why = "auto-hibernate not verified"; return false; }
      return true;
    }
    if (gHost.down) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

#include "RootFailure.h"

// Persistent Data uses the dedicated GPT partition.
namespace {
#include "RootLayout.h"

static bool layoutReady ()
{
  return __atomic_load_n (&gLayoutReady, __ATOMIC_ACQUIRE);
}
static unsigned storeMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("data-persist", &value, sizeof (value)) || value > 2) value = 0;
#if !NATIVE_UFS_DATA_WRITES
    if (value == 2) value = 0;
#endif
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}
}

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }

// Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why, may be null).
// The window starts at the partition's first block whatever its size, so every store on a partition has its header in the same
// block: a kernel whose Data size differs from the installed store's (a build for another layout) finds that header and keeps
// the store (PersistOverlay checkHeader 3), where a window placed by its own size would start inside the other store's pages.
extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!storeMode ()) reason = "off";
  else if (!layoutReady () || !gHost.ready) reason = "no macos partition layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else if (!gAllowedData.fits (blocks) || !ufsRangeFitsRead10 (gAllowedData.first, blocks)) reason = "the macos partition is smaller than the store";
  else {
    gStoreRegionFirst = gAllowedData.first;
    gStoreRegionBlocks = blocks;
    if (firstLba) *firstLba = gStoreRegionFirst;
    ok = 1;
  }
  if (why) *why = reason;
  return ok;
}

// NativeRamBlock waits for NativeUfsRoot before opening its store. The outcome also orders the failure reason.
extern "C" int native_ufs_store_result (const char **why)
{
  const int outcome = __atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE);
  if (why) *why = outcome < 0 ? native_ufs_root_failure : nullptr;
  return outcome;
}

// Store window commands, in mach_absolute_time ticks: count and time of reads, writes and cache flushes, and the longest single call.
extern "C" volatile uint64_t native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;
static void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0)
{
  const uint64_t spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = native_ufs_store_max_ticks;
  while (spent > seen && !__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}
namespace {
static void hostAccountStoreOp (bool write, uint64_t t0)
{
  storeAccount (write ? &native_ufs_store_wr_ops : &native_ufs_store_rd_ops,
                write ? &native_ufs_store_wr_ticks : &native_ufs_store_rd_ticks, t0);
}
}

// The store's header block and the partition's size before the store is opened (NativeRamBlock takes the disk's size from them).
extern "C" int native_ufs_store_header (void *block, uint64_t *partitionBlocks)
{
  if (!block || !partitionBlocks || !storeMode () || !layoutReady () || !gHost.ready || !gAllowedData.first) return 0;
  *partitionBlocks = gAllowedData.last - gAllowedData.first + 1;
  return hostRead4k (0, gAllowedData.first, 1, block) == kIOReturnSuccess;
}
extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) { ok = 0; break; }
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0);
  return ok;
}

static int storeWrite (uint64_t rel, uint32_t blocks, const void *src, bool fua)
{
  if (storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) { ok = 0; break; }
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0);
  return ok;
}

// Forced unit access: durable on completion (used for store header and metadata).
extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, true);
}

// Write-back data write (no FUA); durability is enforced by native_ufs_store_sync() (SYNCHRONIZE CACHE(10)).
extern "C" int native_ufs_store_write_cached (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, false);
}

// Borrowed async buffers use a single kDataMax staging slot in IRQ mode. The polling path chunks up to kXferMax.
// Returns: 1 submitted (callback will fire once), -1 refused before submission (caller may fall back to chunked
// sync I/O), 0 store/transport error.
extern "C" int native_ufs_store_read_async (uint64_t rel, uint32_t blocks, void *dst,
                                            void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || !gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel ||
      !gHost.ready || gHost.down || hostAsyncDown ()) return 0;
  if (blocks > kXferMax / 4096) return -1;
  const IOReturn r = hostStoreSubmitAsync (false, false, gStoreRegionFirst + rel, blocks, dst, cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

extern "C" int native_ufs_store_write_async (uint64_t rel, uint32_t blocks, const void *src, int fua,
                                             void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel || !gHost.ready || gHost.down || hostAsyncDown ()) return 0;
  if (blocks > kXferMax / 4096) return -1;
  const IOReturn r = hostStoreSubmitAsync (true, fua != 0, gStoreRegionFirst + rel, blocks, const_cast<void *> (src), cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

// Atomic all-or-nothing non-blocking zero-copy batch submission directly into client physical pages.
// Returns: -1 refused before any doorbell (fallback), 0 transport/bounds error, >0 sub-commands submitted.
extern "C" int native_ufs_store_submit_pages_batch_async (int write, int fua, uint64_t rel, uint32_t blocks,
                                                          void *mdPtr, uint64_t baseOffset,
                                                          void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || !mdPtr || !gStoreRegionBlocks || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  if (write && storeMode () != 2) return 0;
  IOMemoryDescriptor *md = static_cast<IOMemoryDescriptor *> (mdPtr);
  struct Segments {
    IOMemoryDescriptor *md;
    uint64_t operator() (uint64_t at, uint64_t *length) {
      IOByteCount seg = 0;
      const addr64_t addr = md->getPhysicalSegment (at, &seg, kIOMemoryMapperNone);
      *length = seg;
      return addr;
    }
  } segments = { md };
  return hostStoreSubmitPagesBatchAsync (write != 0, fua != 0, gStoreRegionFirst + rel, blocks,
                                         segments, baseOffset, cb, ctx);
}

// Per-layer UFS timing counters in mach_absolute_time ticks for diagnostics:
// out[0]=completions, out[1]=devTicks (submit->IRQ), out[2]=irq2cbCount, out[3]=irq2cbTicks, out[4]=qosHolds, out[5]=qosHeldTicks.
extern "C" void native_ufs_perf_snapshot (uint64_t out[6])
{
  if (!out) return;
  out[0] = __atomic_load_n (&gAsyncEngine.completions, __ATOMIC_RELAXED);
  out[1] = __atomic_load_n (&gAsyncEngine.devTicks, __ATOMIC_RELAXED);
  out[2] = __atomic_load_n (&gAsyncEngine.irq2cbCount, __ATOMIC_RELAXED);
  out[3] = __atomic_load_n (&gAsyncEngine.irq2cbTicks, __ATOMIC_RELAXED);
  out[4] = __atomic_load_n (&gCpuQos.holds, __ATOMIC_RELAXED);
  uint64_t held = __atomic_load_n (&gCpuQos.heldTicks, __ATOMIC_RELAXED);
  if (gCpuQosLock) {
    IOSimpleLockLock (gCpuQosLock);
    held = gCpuQos.heldTicks;
    if (gCpuQos.handle >= 0) {
      const uint64_t now = mach_absolute_time ();
      if (now > gCpuQos.since) held += now - gCpuQos.since;
    }
    IOSimpleLockUnlock (gCpuQosLock);
  }
  out[5] = held;
}

extern "C" int native_ufs_store_sync (void)
{
  if (storeMode () != 2 || !gStoreRegionBlocks) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const int ok = hostSyncCache () == kIOReturnSuccess ? 1 : 0;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0);
  return ok;
}

// ---- macos_esp (LUN 0 EFI System Partition) safe block interface for in-macOS OTA updates --------------------------
extern "C" int native_ufs_esp_open (uint64_t *blocks, const char **why)
{
  const char *reason = "";
  if (blocks) *blocks = 0;
  if (!layoutReady () || !gHost.ready || gHost.down) {
    reason = "UFS host not ready";
  } else if (!gAllowedEsp.first || gAllowedEsp.last < gAllowedEsp.first) {
    reason = "no verified macos_esp partition";
  } else {
    const uint64_t count = gAllowedEsp.last - gAllowedEsp.first + 1;
    if (!ufsRangeFitsRead10 (gAllowedEsp.first, static_cast<uint32_t> (count > UINT32_MAX ? UINT32_MAX : count)) ||
        count > (1ULL << 22)) {
      reason = "macos_esp geometry out of range";
    } else {
      if (blocks) *blocks = count;
      if (why) *why = nullptr;
      return 1;
    }
  }
  if (why) *why = reason;
  return 0;
}

extern "C" int native_ufs_esp_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gAllowedEsp.first || !dst || !blocks || !gHost.ready || gHost.down) return 0;
  const uint64_t total = gAllowedEsp.last - gAllowedEsp.first + 1;
  if (rel >= total || blocks > total - rel) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, gAllowedEsp.first + rel, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_esp_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (storeMode () != 2 || !gAllowedEsp.first || !src || !blocks || !gHost.ready || gHost.down) return 0;
  const uint64_t total = gAllowedEsp.last - gAllowedEsp.first + 1;
  if (rel >= total || blocks > total - rel) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, gAllowedEsp.first + rel, chunk, src, true) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_esp_sync (void)
{
  if (!gAllowedEsp.first || !gHost.ready || gHost.down) return 0;
  return hostSyncCache () == kIOReturnSuccess ? 1 : 0;
}

// Unmap of the store's freed pages (RootUnmap.h). native_ufs_store_unmap_open asks LUN 0, once the window is open read-write, what
// Linux's sd asks it: READ CAPACITY(16), the Block Limits and the Logical Block Provisioning VPD pages. When the LU supports UNMAP
// it returns 1 with the blocks per command in *maxBlocks, and native_ufs_store_unmap may then unmap the window's blocks from `floor`
// on (the caller's page area; the window blocks below it, the store's header and bitmap, never). 0 with the reason in *why otherwise,
// and nothing is ever unmapped.
static uint32_t gStoreUnmapMax;
static uint64_t gStoreUnmapFailures;   // the first four get a console line
extern "C" int native_ufs_store_unmap_open (uint64_t floor, uint32_t *maxBlocks, const char **why)
{
  const char *reason = "";
  *maxBlocks = 0;
#if !NATIVE_UFS_DATA_WRITES
  (void) floor;
  reason = "this NativeUfs writes nothing";
#else
  if (storeMode () != 2) reason = "the store is not read-write";
  else if (!layoutReady () || !gHost.ready) reason = "no macos partition layout";
  else if (!gStoreRegionBlocks) reason = "no store window";
  else if (gStoreUnmapFloor) reason = "already open";
  else if (floor < 2 || floor >= gStoreRegionBlocks) reason = "no page area in the window";
  else {
    uint8_t rc16[32] = {}, b0[64] = {}, b2[8] = {};
    uint32_t rc16Bytes = 0, b0Bytes = 0, b2Bytes = 0, rcScsi = 0, b0Scsi = 0, b2Scsi = 0;
    // READ CAPACITY(16) (SBC-4: 9Eh, service action 10h, allocation length in bytes 10..13); INQUIRY with EVPD (SPC-4: 12h, page
    // code in byte 2, allocation length in bytes 3..4). An LU that refuses a page answers CHECK CONDITION: the page is absent.
    const uint8_t readCapacity[16] = { 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sizeof rc16, 0, 0 };
    const uint8_t blockLimits[6] = { 0x12, 1, 0xb0, 0, sizeof b0, 0 };
    const uint8_t provisioning[6] = { 0x12, 1, 0xb2, 0, sizeof b2, 0 };
    const IOReturn rc = hostScsiReadShort (0, readCapacity, sizeof readCapacity, sizeof rc16, rc16, &rc16Bytes, &rcScsi);
    if (rc == kIOReturnSuccess && hostScsiReadShort (0, blockLimits, sizeof blockLimits, sizeof b0, b0, &b0Bytes, &b0Scsi) != kIOReturnSuccess)
      b0Bytes = 0;
    if (rc == kIOReturnSuccess && hostScsiReadShort (0, provisioning, sizeof provisioning, sizeof b2, b2, &b2Bytes, &b2Scsi) != kIOReturnSuccess)
      b2Bytes = 0;
    UfsUnmapLimits limits;
    const uint32_t max = ufsUnmapSupport (rc16, rc16Bytes, b0, b0Bytes, b2, b2Bytes, &limits, &reason);
    IOLog ("NativeUfs: unmap probe: READ CAPACITY(16) %#x/%#x (%u bytes) LBPME %u LBPRZ %u; Block Limits VPD %#x (%u bytes): max %u "
           "blocks, %u descriptors, granularity %u, alignment %u; Provisioning VPD %#x (%u bytes) LBPU %u\n", rc, rcScsi, rc16Bytes,
           rc16[14] >> 7 & 1, rc16[14] >> 6 & 1, b0Scsi, b0Bytes, limits.deviceMaxBlocks, limits.maxDescriptors, limits.granularity,
           limits.alignment, b2Scsi, b2Bytes, b2Bytes >= 8 ? b2[5] >> 7 : 0);
    if (max) {
      gStoreUnmapMax = max;
      gStoreUnmapFloor = floor;
      *maxBlocks = max;
    }
  }
#endif
  if (why) *why = reason;
  return *maxBlocks != 0;
}

// UNMAP of the window's blocks [rel, rel + blocks), in commands of at most the LU's limit. Only inside the page area that
// native_ufs_store_unmap_open was given (and hostIssue checks every command again). 1 done, 0 refused or failed (the blocks then
// hold what they held, or zeros where the device got to them).
extern "C" int native_ufs_store_unmap (uint64_t rel, uint64_t blocks)
{
  uint64_t lba = 0;
  if (!gStoreUnmapFloor || !ufsUnmapWindowRun (gStoreRegionFirst, gStoreRegionBlocks, gStoreUnmapFloor, rel, blocks, &lba)) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > gStoreUnmapMax ? gStoreUnmapMax : static_cast<uint32_t> (blocks);
    uint32_t scsi = 0;
    const IOReturn status = hostUnmap4k (lba, chunk, &scsi);
    if (status != kIOReturnSuccess) {
      const uint64_t failures = __atomic_add_fetch (&gStoreUnmapFailures, 1, __ATOMIC_RELAXED);
      if (failures <= 4)
        IOLog ("NativeUfs: UNMAP of %u blocks at LBA %llu failed: %#x, SCSI status %#x, sense %05x%s\n", chunk, lba, status, scsi,
               gRootDiagnostic.sense, failures == 4 ? " (later failures are only counted by NativeRamBlock)" : "");
      return 0;
    }
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// The boot logger can query this ABI, but it has no storage window.
extern "C" int native_ufs_log_open (uint64_t *, uint64_t *, const char **why)
{
  if (why) *why = "disabled";
  return 0;
}
extern "C" int native_ufs_log_write (uint64_t, uint32_t, const void *) { return 0; }
extern "C" uint64_t native_ufs_export_blocks (void) { return 0; }
extern "C" int native_ufs_export_write (uint64_t, uint32_t, const void *) { return 0; }

// ---- UniPro attributes (read only) --------------------------------------------------------------------------------
// DME_GET through the UIC command registers (UFSHCI 5.6): wait for HCS.UCRDY, write UCMDARG1..3 and UICCMD, poll IS.UCCS, read the
// result code (UCMDARG2[7:0]) and the value (UCMDARG3). Interrupts stay masked, so completion is polled. Under the slot pool lock: one
// UIC command at a time. Returns 1 with *value, 0 on refusal, timeout or a nonzero result code (*value then holds 0xffff0000 | code).
extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value) return 0;
  IOLockLock (gHost.lock);
  *value = 0xffffffffU;
  // UniXNU-piano: not while a system sleep holds the queue (the link is going into, or is in, Hibern8: RootPower.h).
  const bool ok = !gHostHeld && !gHost.down && hostDmeGetLocked (attribute, selector, value);
  IOLockUnlock (gHost.lock);
  return ok;
}

extern "C" int native_ufs_part_find (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!gHost.ready || !name || !lun || !first || !blocks) return 0;
  uint8_t *buffer = static_cast<uint8_t *> (IOMalloc (4096));
  if (!buffer) return 0;
  int found = 0;
  const size_t length = strlen (name);
  for (uint32_t l = 0; l < 6 && !found; ++l) {
    if (hostRead4k (static_cast<uint8_t> (l), 1, 1, buffer) != kIOReturnSuccess || memcmp (buffer, "EFI PART", 8)) continue;
    uint64_t entriesLba;
    uint32_t count, size;
    memcpy (&entriesLba, buffer + 72, 8);
    memcpy (&count, buffer + 80, 4);
    memcpy (&size, buffer + 84, 4);
    if (size < 128 || size > 4096 || count > 512) continue;
    for (uint32_t i = 0; i < count && !found; ++i) {
      const uint64_t at = static_cast<uint64_t> (i) * size;
      if (i == 0 || at % 4096 < size) {
        if (hostRead4k (static_cast<uint8_t> (l), entriesLba + at / 4096, 1, buffer) != kIOReturnSuccess) break;
      }
      const uint8_t *entry = buffer + at % 4096;
      uint64_t firstLba, lastLba;
      memcpy (&firstLba, entry + 32, 8);
      memcpy (&lastLba, entry + 40, 8);
      if (!firstLba || lastLba < firstLba) continue;
      size_t n = 0;
      while (n < length && n < 36 && entry[56 + 2 * n] == static_cast<uint8_t> (name[n]) && entry[57 + 2 * n] == 0) ++n;
      if (n == length && (n == 36 || (entry[56 + 2 * n] == 0 && entry[57 + 2 * n] == 0))) {
        *lun = l;
        *first = firstLba;
        *blocks = lastLba - firstLba + 1;
        found = 1;
      }
    }
  }
  IOFree (buffer, 4096);
  return found;
}

// Reads `blocks` 4096-byte blocks from lba of the LUN (absolute, as native_ufs_part_find returned them).
extern "C" int native_ufs_part_read (uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!gHost.ready || !dst || lun > 5 || !ufsRangeFitsRead10 (lba, blocks)) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (static_cast<uint8_t> (lun), lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// Command slots: in use, the most taken at once, takes that waited for a free slot (RootCommands.h), for the log.
extern "C" void native_ufs_slot_stats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  *slots = gSlotPool.count; *peak = gSlotPool.peak; *waits = gSlotPool.waits;
}

extern "C" int native_ufs_log_sync (void) { return 0; }

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!layoutReady () || !gHost.ready) return 1;
  static uint8_t block[4096];
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  uint32_t headerBytes = le32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (block, headerBytes, true) != le32 (block + 16) ||
      le32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || hostRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32 (entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

// native-ufs-perf=1, once after the bring-up (no command is in flight then): the link as the boot firmware left it (UniPro PA
// attributes through DME_GET), the slots and the DMA reach.
static void perfLinkLine (void)
{
  static const uint16_t kAttr[] = { 0x1568, 0x1560, 0x1561, 0x1583, 0x1580, 0x1581, 0x1571, 0x156a, 0x1569, 0x1584 };
  uint32_t v[sizeof (kAttr) / sizeof (kAttr[0])];
  for (unsigned i = 0; i < sizeof (kAttr) / sizeof (kAttr[0]); ++i)
    if (!native_ufs_dme_get (kAttr[i], 0, &v[i])) v[i] = 0xffffffffU;
  IOLog ("NativeUfs: perf link: tx gear %u lanes %u of %u, rx gear %u lanes %u of %u, pwrmode %02x (rx<<4|tx: 1 fast, 2 slow, 4 fastauto,"
         " 5 slowauto), hs series %u (1 A, 2 B), termination tx %u rx %u; ahit %08x; slots %u, list mode %u, zero copy %d, dma limit %llx, "
         "coherent %u (probe %d, bank %u, asid %u, cbar %08x)\n",
         v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], read32 (gHost.hc, 0x18), native_ufs_slots, native_ufs_list_mode,
         gZeroCopy ? 1 : 0, static_cast<unsigned long long> (gDmaLimit),
         native_ufs_coherent, native_ufs_coherent_probe, gSmmuState.bank, gSmmuState.asid, gSmmuState.cbar);
}

// ---- System sleep: the power tree (UniXNU-piano, native-ufs-suspend=1; RootPower.h has the sequence) ----------------------------
// native-ufs-suspend=1 joins NativeUfs to the power tree once the macos partition is found (startRoot), so IOPMrootDomain takes it
// to off before a system sleep and back on after; the Data disk (NativeRamBlock) joins as its power child, so it is held and synced
// before the link goes down and released after the link is back. 0 (the default): not in the power tree at all, as before.
static uint32_t gPowerArg = 0;
// native-ufs-gdsc-sleep=1 (default 0): after gating the 9 GCC UFS branch clocks in Hibern8, also gate tcsr_ufs_clkref_en
// and collapse gcc_ufs_mem_phy_gdsc / gcc_ufs_phy_gdsc (with RETAIN_FF_ENABLE preserved) so VDD_CX can collapse.
static uint32_t gGdscSleepArg = 0;
// native-ufs-suspend-cancel=1 (default 0): a suspend NativeUfs had to abort for a state the system
// must not sleep in (RootPower.h ufsCancelWanted: the Data store not synced, I/O in flight, the cache not synced, a link that cannot
// enter Hibern8) asks the kernel to cancel the whole sleep (sm8750power::cancelSystemSleep; honoured by k27 0064 with
// sm8750-sleep-cancel=1, else refused and the sleep goes on with UFS up, as before).
static uint32_t gCancelArg = 0;
static uint32_t gCancels = 0, gCancelRefusals = 0;
// native-ufs-suspend-abort-test=N (a test's switch, default 0): suspend N is aborted as "I/O in flight" before anything is held or
// touched (no hold, no drain, no sync, no UIC command), so an unattended run proves the cancel path with the link never in Hibern8.
static uint32_t gAbortTest = 0;
static void rootNotify (bool ready)
{
  IOService::publishResource ("NativeUfsRoot", ready ? kOSBooleanTrue : kOSBooleanFalse);
}
static void rootReject ()
{
  if (rootRecordFailure ()) rootNotify (false);
}
static NativeUfs *gPowerOwner = nullptr;
static NativeUfs *gUfsService = nullptr;

// Publish persistent IOReg visibility for UFS Stage-1 coherent DMA state so diagnostics survive dmesg wrap.
// Must be called outside spinlocks / interrupts (allocates OSNumber/OSString via setProperty).
static void publishUfsCoherenceProps (IOService *svc)
{
  if (!svc) return;
  const unsigned coherent = native_ufs_coherent ? 1U : 0U;
  const int32_t probe = native_ufs_coherent_probe;
  const unsigned bank = gSmmuState.valid ? gSmmuState.bank : 0U;
  const unsigned asid = gSmmuState.valid ? gSmmuState.asid : 0U;
  const unsigned cbar = gSmmuState.valid ? static_cast<unsigned> (gSmmuState.cbar) : 0U;
  char smmuBuf[96];
  snprintf (smmuBuf, sizeof (smmuBuf), "coherent=%u probe=%d bank=%u asid=%u cbar=0x%08x",
            coherent, static_cast<int> (probe), bank, asid, cbar);
  svc->setProperty ("baldur-ufs-coherent", coherent ? kOSBooleanTrue : kOSBooleanFalse);
  svc->setProperty ("baldur-ufs-coherent-probe",
                    static_cast<unsigned long long> (static_cast<int64_t> (probe)), 64);
  svc->setProperty ("baldur-ufs-smmu", smmuBuf);
}
// UEFI's UFS clocks and power domains, read only, for the log: NativeUfs holds none of them and never writes GCC (GccUfs.h).
static OSSharedPtr<IOMemoryMap> gPowerGccMap, gPowerPhyGdscMap, gPowerTcsrMap;
static uintptr_t gPowerGcc = 0, gPowerPhyGdsc = 0, gPowerTcsr = 0;
static ufs_sleep_clocks::State gPowerClockState;

namespace {
static void ufsMmioWrite (uintptr_t base, uint32_t off, uint32_t v)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (base, off, v);
  __asm__ volatile ("dsb sy" ::: "memory");
}
static ufs_sleep_clocks::Io hostPowerClockIo (void)
{
  return {
    nullptr, gPowerGcc != 0, gPowerPhyGdsc != 0, gPowerTcsr != 0,
    [] (void *, uint32_t off) { return read32 (gPowerGcc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerGcc, off, v); },
    [] (void *, uint32_t off) { return read32 (gPowerPhyGdsc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerPhyGdsc, off, v); },
    [] (void *) { return read32 (gPowerTcsr, TCSR_UFS_CLKREF_OFF); },
    [] (void *, uint32_t v) { ufsMmioWrite (gPowerTcsr, TCSR_UFS_CLKREF_OFF, v); },
    [] (void *, uint32_t us) { IODelay (us); },
  };
}
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount)
{
  const bool ok = ufs_sleep_clocks::gate (hostPowerClockIo (), gPowerClockState, gGdscSleepArg == 1, why);
  *gatedCount = ok ? ufs_sleep_clocks::gatedCount (gPowerClockState) : 0;
  if (!ok) IOLog ("NativeUfs: clock gate failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerRestoreClocks (const char **why)
{
  const bool ok = ufs_sleep_clocks::ungate (hostPowerClockIo (), gPowerClockState, why);
  if (!ok) IOLog ("NativeUfs: clock restore failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerClocksUp (void)
{
  return !gPowerClockState.active && !gPowerClockState.gatedMask && !gPowerClockState.memPhyCollapsed && !gPowerClockState.phyGdscCollapsed;
}
static bool hostPowerVerifySmmu (const char **why)
{
  if (!gSmmuState.valid || !gHost.smmu) return true;
  unsigned prevAsid = 0, bank = 0, asid = 0;
  uint32_t cbar = 0, sctlr = 0;
  const char *err = nullptr;
  {
    Sm8750AppsSmmuGuard smmuGuard (0x55465331u);
    if (!smmuGuard.held) {
      if (why) *why = "apps SMMU lock timeout";
      return false;
    }
    const uintptr_t smmu = gHost.smmu;
    auto readGr = [smmu] (unsigned offset) { return read32 (smmu, offset); };
    if (verifyUfsSmmuState (gSmmuState, readGr)) return true;
    if (gSmmuTableVirt) cacheClean (gSmmuTableVirt, 8192);
    auto writeGr = [smmu] (unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    auto syncWait = [smmu] (unsigned statusOffset) -> bool {
      uint64_t deadline = 0;
      clock_interval_to_deadline (100, kMillisecondScale, &deadline);
      while (read32 (smmu, statusOffset) & 1U) {
        if (mach_absolute_time () >= deadline) return false;
        IODelay (1);
      }
      return true;
    };
    prevAsid = gSmmuState.asid;
    err = restoreUfsSmmuState (gSmmuState, readGr, writeGr, syncWait);
    bank = gSmmuState.bank;
    asid = gSmmuState.asid;
    cbar = gSmmuState.cbar;
    sctlr = gSmmuState.sctlr;
    if (!err) gRootDiagnostic.cbar = cbar;
  }
  if (err) {
    hostPowerLog ("resume: SMMU restore FAILED: %s (bank=%u asid=%u cbar=%08x)",
                  err, bank, asid, cbar);
    if (why) *why = err;
    return false;
  }
  hostPowerLog ("resume: SMMU bank/ASID restored (bank=%u asid=%u->%u cbar=%08x sctlr=%08x)",
                bank, prevAsid, asid, cbar, sctlr);
  publishUfsCoherenceProps (gUfsService ? gUfsService : __atomic_load_n (&gPowerOwner, __ATOMIC_ACQUIRE));
  return true;
}
}

static void powerClockLine (const char *when)
{
  if (!gPowerGcc) return;
  const auto r = [] (unsigned offset) { return read32 (gPowerGcc, offset - 0x77000); };
  baldur_log::logf ("NativeUfs: ",
                   "%s: UFS clocks/GDSCs (gated %u, gdsc-sleep=%u): GDSC %08x/%08x, PHY GDSC %08x/%08x, AXI %08x, "
                   "AHB %08x, UniPro %08x, ICE %08x, TX symbol 0 %08x, RX symbol 0/1 %08x/%08x, PHY aux %08x, aggre AXI %08x", when,
                   ufs_sleep_clocks::gatedCount (gPowerClockState), gGdscSleepArg == 1 ? 1u : 0u,
                   r (GCC_UFS_PHY_GDSCR), r (GCC_UFS_PHY_GDSCR + 4),
                   gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 0) : 0, gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 4) : 0,
                   r (GCC_UFS_PHY_AXI_ENABLE), r (GCC_UFS_PHY_AHB_ENABLE),
                   r (GCC_UFS_PHY_UNIPRO_CORE_ENABLE), r (GCC_UFS_PHY_ICE_CORE_ENABLE), r (GCC_UFS_PHY_TX_SYMBOL0_ENABLE),
                   r (GCC_UFS_PHY_RX_SYMBOL0_ENABLE), r (GCC_UFS_PHY_RX_SYMBOL1_ENABLE), r (GCC_UFS_PHY_PHY_AUX_ENABLE),
                   r (GCC_AGGRE_UFS_PHY_AXI_ENABLE));
}

void NativeUfs::joinPower (void)
{
  gPowerGcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gPowerGccMap);
  gPowerPhyGdsc = mapPhys (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR, 0x1000, gPowerPhyGdscMap);
  if (gGdscSleepArg == 1) gPowerTcsr = mapPhys (TCSR_UFS_CLKREF_PAGE, 0x1000, gPowerTcsrMap);
  const IOReturn r = sm8750power::join (this);
  if (r != kIOReturnSuccess) {
    IOLog ("NativeUfs: power: native-ufs-suspend=1 but registerPowerDriver failed (%#x): no part in a system sleep\n", r);
    PMstop ();
    return;
  }
  fPowerJoined = true;
  __atomic_store_n (&gPowerOwner, this, __ATOMIC_RELEASE);
  IOLog ("NativeUfs: power: native-ufs-suspend=1: in the power tree; a system sleep holds and drains the queue, syncs the cache, "
         "turns auto-hibernate off and puts the link into Hibern8; any failure first undoes it and %s\n",
         gCancelArg ? "the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)" : "the sleep goes on with UFS up");
  powerClockLine ("power");
}

void NativeUfs::leavePower (void)
{
  if (!fPowerJoined) return;
  __atomic_store_n (&gPowerOwner, nullptr, __ATOMIC_RELEASE);
  PMstop ();
  fPowerJoined = false;
}

IOReturn NativeUfs::setPowerState (unsigned long state, IOService *)
{
  if (!fPowerJoined) return kIOPMAckImplied;
  if (state != sm8750power::kOff) {
    fPowerSeenOn = true;   // IOKit's initial change is to on (the root domain supplies it): nothing to undo then
    hostResume ();
  } else if (!fPowerSeenOn) {
    IOLog ("NativeUfs: power: an off before the first on (not a system sleep): ignored\n");
  } else if (__atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE) != 1) {
    IOLog ("NativeUfs: power: an off before root startup completes: ignored\n");
  } else {
    hostPowerOff (gAbortTest, gCancelArg == 1, [] { powerClockLine ("suspended"); },
                  [this] (const UfsSuspendAbort &abort) { cancelSleep (abort); });
  }
  return kIOPMAckImplied;
}

void NativeUfs::cancelSleep (const UfsSuspendAbort &abort)
{
  char why[96];
  snprintf (why, sizeof (why), "%s (%s: %s)", ufsAbortName (abort.kind), abort.step, abort.why);
  const IOReturn r = sm8750power::cancelSystemSleep ("NativeUfs", why);
  if (r == kIOReturnSuccess) ++gCancels;
  else ++gCancelRefusals;
  baldur_log::logf ("NativeUfs: ",
                   "power: suspend %u aborted (%s): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): %s "
                   "(%u cancelled, %u refused)", abort.number, why,
                   r == kIOReturnSuccess ? "cancelled, nothing is suspended" : r == kIOReturnUnsupported ?
                   "refused (sm8750-sleep-cancel=0, no sm8750-sleep, or a kernel before k27 0064)" :
                   r == kIOReturnNotReady ? "no system sleep in progress" : "too late", gCancels, gCancelRefusals);
}

// For NativeRamBlock, which asks once NativeUfsRoot is published: the power parent of the Data disk; nullptr when native-ufs-suspend
// is off or the join failed: the Data disk then takes no part either.
extern "C" IOService *native_ufs_power_parent (void)
{
  return __atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE) == 1
    ? __atomic_load_n (&gPowerOwner, __ATOMIC_ACQUIRE) : nullptr;
}

// From a power child's off (NativeRamBlock: its store's cache sync failed): the next suspend leaves the link up and says who.
extern "C" void native_ufs_power_veto (const char *who)
{
  __atomic_store_n (&gPowerVeto, who ? who : "a power child", __ATOMIC_RELEASE);
}

// Test only (native-ufs-fault-test=1, machdep.native_ufs_fault_test): writing 1 holds and drains the queue, then runs the error
// handler's host reset as a fault would (hostRecoverFault), so the recovery path can be run on the device without a real fault.
// Not registered without the boot argument.
static int sysctlFaultTest (struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = 0;
  const int err = sysctl_handle_int (oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1) return EINVAL;
  return hostFaultTest ();
}
static void registerFaultTest (void)
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int (CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "native_ufs_fault_test";
  oid.oid_handler = sysctlFaultTest;
  oid.oid_fmt = "I";
  oid.oid_descr = "Test only (native-ufs-fault-test=1): 1 runs the UFS error handler's host reset with the queue drained";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid (&oid);
}

static constexpr uint32_t kBaldurDiagBytes = kBaldurDiagBlocks * 4096U;
static uint8_t *gBaldurDiagBuf = nullptr;
static uint32_t gBaldurDiagLen = 0;

static int b64Val (unsigned char c)
{
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int sysctlBaldurDiag (struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  char buf[1024];
  snprintf (buf, sizeof buf, "lba=%llu len=%u", (unsigned long long) gAllowedDiag.first, gBaldurDiagLen);
  const int err = sysctl_handle_string (oidp, buf, sizeof buf, req);
  if (err || !req->newptr) return err;
  if (!gHost.ready || gHost.down || !gAllowedDiag.first) return ENXIO;
  if (!strcmp (buf, "RESET")) {
    if (!gBaldurDiagBuf) gBaldurDiagBuf = static_cast<uint8_t *> (IOMallocAligned (kBaldurDiagBytes, 4096));
    if (!gBaldurDiagBuf) return ENOMEM;
    bzero (gBaldurDiagBuf, kBaldurDiagBytes);
    gBaldurDiagLen = 0;
    return 0;
  }
  if (!strcmp (buf, "FLUSH")) {
    if (!gBaldurDiagBuf) return EINVAL;
    uint32_t rem = kBaldurDiagBlocks;
    uint64_t lba = gAllowedDiag.first;
    const uint8_t *p = gBaldurDiagBuf;
    while (rem) {
      const uint32_t chunk = rem > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : rem;
      if (hostWrite4k (0, lba, chunk, p, true) != kIOReturnSuccess) return EIO;
      lba += chunk;
      p += uint64_t (chunk) * 4096ULL;
      rem -= chunk;
    }
    IOLog ("NativeUfs: baldur_diag flushed %u bytes to macos_nvram LBA %llu\n",
           gBaldurDiagLen, (unsigned long long) gAllowedDiag.first);
    return 0;
  }
  if (!gBaldurDiagBuf) return EINVAL;
  int vals[4];
  int nv = 0;
  int pad = 0;
  for (const char *s = buf; *s; ++s) {
    if (*s == '=') { vals[nv++] = 0; ++pad; }
    else {
      const int v = b64Val (static_cast<unsigned char> (*s));
      if (v < 0) continue;
      vals[nv++] = v;
    }
    if (nv == 4) {
      const uint32_t w = (uint32_t (vals[0]) << 18) | (uint32_t (vals[1]) << 12) | (uint32_t (vals[2]) << 6) | uint32_t (vals[3]);
      if (gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t ((w >> 16) & 0xff);
      if (pad < 2 && gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t ((w >> 8) & 0xff);
      if (pad < 1 && gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t (w & 0xff);
      nv = 0;
      pad = 0;
    }
  }
  return 0;
}

static void registerBaldurDiag (void)
{
  if (!gAllowedDiag.first) return;
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int (CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "baldur_diag";
  oid.oid_handler = sysctlBaldurDiag;
  oid.oid_fmt = "A";
  oid.oid_descr = "Write persistent diagnostic text to macos_nvram (sda16) for Android shell readback";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid (&oid);
  IOLog ("NativeUfs: baldur_diag ready on macos_nvram LBA %llu..%llu\n",
         (unsigned long long) gAllowedDiag.first, (unsigned long long) gAllowedDiag.last);
}

static IOLock *gSlotSwitchLock = nullptr;

static IOReturn slotStatusToIOReturn (baldur_slot::Status st)
{
  switch (st) {
    case baldur_slot::Status::Ok:
    case baldur_slot::Status::AlreadyArmed:
    case baldur_slot::Status::DryRunOk:
      return kIOReturnSuccess;
    case baldur_slot::Status::NotReady:
      return kIOReturnNotReady;
    case baldur_slot::Status::NotWritable:
      return kIOReturnNotWritable;
    case baldur_slot::Status::InvalidGpt:
      return kIOReturnInvalid;
    case baldur_slot::Status::NoMemory:
      return kIOReturnNoMemory;
    case baldur_slot::Status::IoError:
    case baldur_slot::Status::VerifyFailed:
      return kIOReturnIOError;
  }
  return kIOReturnError;
}

static baldur_slot::SlotIo slotIo (void)
{
  baldur_slot::SlotIo io = {};
#if NATIVE_UFS_DATA_WRITES
  io.writesEnabled = true;
#else
  io.writesEnabled = false;
#endif
  io.read4k = [] (void *, uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) -> bool {
    return hostRead4k (lun, lba, blocks, dst) == kIOReturnSuccess;
  };
  io.armLun4GptWrite = [] (void *, const baldur_slot::Lun4WriteRanges &ranges) -> bool {
    return hostLun4GptWriteArm (ranges);
  };
  io.disarmLun4GptWrite = [] (void *) {
    hostLun4GptWriteDisarm ();
  };
  io.writeLun4Gpt4k = [] (void *, uint64_t lba, uint32_t blocks, const void *src) -> bool {
    return hostWriteLun4Gpt4k (lba, blocks, src) == kIOReturnSuccess;
  };
  io.syncLun4 = [] (void *) -> bool {
    return hostSyncCacheLun (4) == kIOReturnSuccess;
  };
  io.queryBootLunEn = [] (void *, uint8_t *outVal) -> bool {
    uint32_t raw = 0;
    if (hostQueryReadAttr (baldur_slot::kUfsAttrBootLunEn, &raw) != kIOReturnSuccess) return false;
    *outVal = static_cast<uint8_t> (raw & 0xffu);
    return true;
  };
  io.alloc4k = [] (void *, size_t bytes) -> void * {
    return IOMallocAligned (bytes, 4096);
  };
  io.free4k = [] (void *, void *ptr, size_t bytes) {
    if (ptr) IOFreeAligned (ptr, bytes);
  };
  return io;
}

static baldur_slot::MenuRestart gMenuRestart;

static bool restartStorageReady (void)
{
  if (!gHost.ready || gHost.down || hostAsyncDown () || hostAsyncRecovering () ||
      gPower.state != UfsPower::On || !gSlotLock || !IOLockTryLock (gSlotLock)) return false;
  const bool idle = !gHostHeld && gSlotPool.isIdle () && !gSlotWaitHead && !hostOutstandingMask ();
  IOLockUnlock (gSlotLock);
  return idle;
}

static IOReturn menuPowerMessage (void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  if (type == kIOMessageSystemPagingOff) {
    gMenuRestart.pagingOff (thread_tid (current_thread ()));
  } else if (type == kIOMessageSystemWillRestart) {
    gMenuRestart.willRestart (thread_tid (current_thread ()), get_system_inshutdown (),
                              vfs_shutdown_finished (), panic_active ());
  }
  return kIOReturnSuccess;
}

// Register only after IOBSD and the writable Data disk are ready. NativeUfs
// itself can start before the PM root exists. The disk owns this notifier.
extern "C" IONotifier *native_ufs_restart_notifier (IOService *disk)
{
  unsigned menu = 0;
  if (!PE_parse_boot_argn ("baldur-menu", &menu, sizeof (menu)) || menu != 1 || storeMode () != 2) return nullptr;
  IONotifier *notifier = nullptr;
  if (IOService::getPMRootDomain ()) notifier = registerPrioritySleepWakeInterest (menuPowerMessage, disk);
  disk->setProperty ("baldur-restart-menu", notifier ? "enabled" : "unavailable");
  IOLog ("NativeUfs: restart menu %s\n", notifier ? "enabled" : "unavailable");
  return notifier;
}

// The priority notification identifies a normal restart. Only the Data disk's
// later shutdown callback can confirm the write-back bitmap reached the media.
extern "C" void native_ufs_restart_after_sync (bool synced)
{
  if (panic_active () || !ml_get_interrupts_enabled () || !gSlotSwitchLock || !IOLockTryLock (gSlotSwitchLock)) return;
  if (!gMenuRestart.takeAfterSync (synced)) {
    IOLockUnlock (gSlotSwitchLock);
    return;
  }
  if (restartStorageReady ()) {
    auto io = slotIo ();
    const auto result = baldur_slot::executeMenuOnce (io, false);
    char status[256];
    result.formatStatus (status, sizeof (status));
    IOLog ("NativeUfs: restart menu: %s\n", status);
  } else {
    IOLog ("NativeUfs: restart menu skipped, storage busy\n");
  }
  IOLockUnlock (gSlotSwitchLock);
}

IOReturn NativeUfs::setProperties (OSObject *properties)
{
  OSDictionary *dict = OSDynamicCast (OSDictionary, properties);
  if (!dict) return IOService::setProperties (properties);
  OSObject *reqObj = dict->getObject ("baldur-force-slot-a");
  if (!reqObj) return IOService::setProperties (properties);

  const bool isRoot = (callerPrivilege (current_task ()) == CallerPrivilege::Root);
  OSNumber *reqNum = OSDynamicCast (OSNumber, reqObj);
  const uint64_t reqVal = reqNum ? reqNum->unsigned64BitValue () : 0;
  const baldur_slot::RequestAction act = baldur_slot::judgeSlotRequest (true, isRoot, reqNum != nullptr, reqVal);
  if (act == baldur_slot::RequestAction::NotPrivileged) {
    IOLog ("NativeUfs: force-slot-a refused: caller is not root\n");
    return kIOReturnNotPrivileged;
  }
  if (act != baldur_slot::RequestAction::Execute && act != baldur_slot::RequestAction::DryRun) {
    return kIOReturnBadArgument;
  }
  if (!gSlotSwitchLock || !gHost.ready || gHost.down || hostAsyncDown ()) {
    setProperty ("baldur-slot-a-status", "err(not-ready) reason=host-not-ready");
    return kIOReturnNotReady;
  }

  const bool dryRun = (act == baldur_slot::RequestAction::DryRun);
  auto io = slotIo ();
  IOLockLock (gSlotSwitchLock);
  const baldur_slot::Result res = baldur_slot::executeForceSlotA (io, dryRun);
  if (!dryRun && res.succeeded ()) gMenuRestart.requestAndroid ();
  IOLockUnlock (gSlotSwitchLock);

  char statusBuf[256];
  res.formatStatus (statusBuf, sizeof (statusBuf));
  setProperty ("baldur-slot-a-status", statusBuf);
  IOLog ("NativeUfs: force-slot-a(%u): %s\n", dryRun ? 2U : 1U, statusBuf);
  return slotStatusToIOReturn (res.status);
}

bool NativeUfs::start (IOService *provider)
{
  unsigned rootMode = 0;
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  if (!PE_parse_boot_argn ("native-ufs-suspend", &gPowerArg, sizeof (gPowerArg)) || gPowerArg != 1) gPowerArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-gdsc-sleep", &gGdscSleepArg, sizeof (gGdscSleepArg)) || gGdscSleepArg != 1) gGdscSleepArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-cancel", &gCancelArg, sizeof (gCancelArg)) || gCancelArg != 1) gCancelArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-abort-test", &gAbortTest, sizeof (gAbortTest))) gAbortTest = 0;
  if (!rootMode) rootReject ();
  IOLog ("NativeUfs: start on %s root=%u system-part=%s\n", provider ? provider->getName () : "?", rootMode, kMacosName);
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if (!rootMode || !OSDynamicCast (IOPlatformExpertDevice, provider) || __atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE)) {
    return false;
  }
  if (!gScratch) {
    gScratch = static_cast<uint8_t *> (IOMallocAligned (kDataMax, 4096));
    if (!gScratch) {
      native_ufs_root_failure = "scratch allocation";
      rootReject ();
      return false;
    }
    bzero (gScratch, kDataMax);
  }
  if (!gSlotPrds) {
    gSlotPrds = static_cast<UfsPrd (*)[kMaxPrds]> (IOMallocZero (kSlots * kMaxPrds * sizeof (UfsPrd)));
    if (!gSlotPrds) {
      native_ufs_root_failure = "slot PRDT allocation";
      rootReject ();
      return false;
    }
  }
  if (!gSlotSwitchLock) {
    gSlotSwitchLock = IOLockAlloc ();
    if (!gSlotSwitchLock) {
      native_ufs_root_failure = "slot-switch lock allocation";
      rootReject ();
      return false;
    }
  }
  uint32_t perf = 0;
  PE_parse_boot_argn ("native-ufs-perf", &perf, sizeof (perf));
  gPerf = perf == 1;
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  const bool started = startRoot (provider);
  if (!started) rootReject ();
  uint32_t faultTest = 0;
  if (started && PE_parse_boot_argn ("native-ufs-fault-test", &faultTest, sizeof (faultTest)) && faultTest == 1) registerFaultTest ();
  return started;
}

// The radios derive this tablet's addresses from /chosen baldur-unit-seed after NativeUfsRoot is published.
static void publishUnitSeed (const StoreLayout &layout)
{
  uint8_t seed[baldurunit::kSeedBytes];
  bool ok = baldurunit::seedFromGuid (layout.macosGuid, seed);
  if (ok) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
    ok = chosen && chosen->setProperty (baldurunit::kSeedProperty, seed, sizeof (seed));
    OSSafeReleaseNULL (chosen);
  }
  IOLog ("NativeUfs: per-tablet address seed %s\n", ok ? "published" : "unavailable (the radios keep the image's placeholders)");
}

// Bring the controller up and find the macos partition, which holds the system disk's store (NativeRamBlock opens it and serves the
// disk). Soft-fails (logs; the store never opens).
bool NativeUfs::startRoot (IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why, hostStartupFault ());
    IOLog ("NativeUfs: bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  if (gPerf) perfLinkLine ();
  return startRootLayout (gUfsQueue, gUfsAsyncPort, [&] {
    native_ufs_root_step = 3;
    return IOService::start (provider);
  }, native_ufs_part_find, [&] {
    if (gPowerArg) joinPower ();   // UniXNU-piano: native-ufs-suspend=1
  }, [&] {
    leavePower ();
    IOService::stop (provider);
  }, [&] (const StoreLayout &layout) {
    unsigned espDiskArg = 1;
    if (!PE_parse_boot_argn ("baldur-esp-disk", &espDiskArg, sizeof (espDiskArg))) espDiskArg = 1;
    if (espDiskArg && layout.esp.first && layout.esp.last >= layout.esp.first) {
      gAllowedEsp = layout.esp;
      IOLog ("NativeUfs: macos_esp partition: LBA %llu..%llu (%llu MiB)\n",
             layout.esp.first, layout.esp.last, (layout.esp.last - layout.esp.first + 1) >> 8);
    } else {
      gAllowedEsp = { 0, 0 };
    }
    publishUnitSeed (layout);
    rootNotify (true);
    gUfsService = this;
    publishUfsCoherenceProps (this);
    IOLog ("NativeUfs: system disk partition %s: LBA %llu..%llu\n", kMacosName, layout.macos.first, layout.macos.last);
    registerBaldurDiag ();
    setProperty ("baldur-slot-a-status", "idle");
    registerService ();            // expose NativeUfs to IOServiceMatching("NativeUfs") for root-only baldur-force-slot-a
  });
}

void NativeUfs::stop (IOService *provider)
{
  hostCpuQosQuiesce ();
  hostAsyncDisarmTimeout ();
  leavePower ();
  if (gUfsService == this) gUfsService = nullptr;
  IOService::stop (provider);
}

