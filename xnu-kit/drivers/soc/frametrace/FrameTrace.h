// SPDX-License-Identifier: BSD-2-Clause-Patent
// Frame timeline ring shared by the GPU (Sm8750Gpu) and display (NativeGopDisplay) drivers and read by userland/bench.
//
// Off by default. While off, a trace point costs one relaxed load of the ring's `on` word and a predicted branch: no clock read,
// no store, no lock. Root turns a ring on with machdep.baldur_trace_<name>_on=1 (the first time allocates the entries, every time
// clears them) and off with 0; machdep.baldur_trace_<name> returns an BaldurTraceHeader followed by the raw slots. Writers take a
// slot with one atomic add and never wait; a reader turns the ring off and lets in-flight writers finish before it reads.
// Times are mach_absolute_time() ticks, the clock userland reads with mach_absolute_time(); the header carries the timebase.
#pragma once
#include <stdint.h>

#define BALDUR_TRACE_MAGIC 0x31525445u  // "ETR1"
#define BALDUR_TRACE_VERSION 1u

// Event kinds. a/b/c meaning per kind; 0 when unused.
enum {
  // GPU ring (Sm8750Gpu)
  kBaldurTraceGpuSubmit = 1,   // a: fence handed out, b: submitting pid, c: queue
  kBaldurTraceGpuRetire = 2,   // a: newest completed fence seen by this pass, b: previous one, c: 1 when the pass came from a poll
  kBaldurTraceGpuFreq = 3,     // a: MHz, b: busy permille (0 on a vote), c: GMU level | bus level << 8 | (1 << 16 on a vote)
  kBaldurTraceGpuIrq = 4,          // a: RBBM_INT_0_STATUS, b: memptrs fence, c: bit0 IFPC, bit1 GX on, [31:16] keep-alive us (all 0: GX off)
  kBaldurTraceGpuRetireWork = 5,   // a: completed fence, b: interrupt-to-work us, c: work us
  kBaldurTraceGpuSubmitState = 6,  // a: fence, b: phase | IFPC << 4 | DCVS idle << 5 | woke << 6 | RPMh state << 8 | GX clk << 16 | level << 24,
                                  // c: acquire us [19:0] | wptr retries << 20
  kBaldurTraceGpuDeadline = 7,     // c[3:0] 0 armed (a: fence, b: us to the deadline, c: us to the trigger << 8),
                                  // 1 fired (a: fence, b: target MHz, c: old level << 8 | new level << 16 | bus << 24),
                                  // 2 expired (b: MHz handed back to, c: boost level << 8 | next level << 16)
  kBaldurTraceGpuIdleExit = 8,     // a: submit-to-vote us, b: idle window ms, c: old level | new level << 8 | bus << 16 | closed window << 24
  kBaldurTraceGpuDisplayHold = 9,  // a: op (1 take, 2 full, 3 end, 4 abandon, 5 sync), b: ticket or pid, c: count or seqno
  // 10..15: free for GPU kinds
  // Display ring (NativeGopDisplay, 16..31)
  kBaldurTraceSwapSubmit = 16,   // a: swap id (IOMobileFramebuffer swap_submit, before the family's fence gate)
  kBaldurTraceSwapProgram = 17,  // a: swap id, b: GPU fence the frame waits for (0: none), c: content generation (low 32 bits)
  kBaldurTraceFenceDone = 18,    // a: content, b: fence, c: bit0 retired, bit1 GPU answered, bit2 fenced, bit3 refresh job
  kBaldurTraceFlipRequest = 19,  // a: content (Sm8750Dpu flip call starts)
  kBaldurTraceFlipDone = 20,     // a: content, b: Sm8750Dpu result | latched << 16, c: flush-to-latch us (the call returned)
  kBaldurTraceShown = 21,        // a: content, b: 1 flip latched, 0 copy completed, c: signed us delta (+264 cont time - latchAbs; 0x80000000 if 0)
  kBaldurTraceSwapStart = 22,    // a: swap id, b: return code, c: kLastCompletedSwap
  kBaldurTraceSwapWait = 23,     // a: swap id, b: (familyRet & 0xffff) | ((ourRet & 0xffff) << 16), c: packed kLastCompletedSwap & options
  kBaldurTraceVsync = 24,        // a: hw vsync seq, b: delta us since previous vsync, c: bit0 baldur_vsync_lock, bit1 hw active
  kBaldurTraceUnfinished = 25,   // a: content, b: fence, c: bit0 refresh | bit1 bootBack | bit2 preserved | (total << 8)
};

typedef struct BaldurTraceEntry {
  uint64_t t;
  uint32_t kind, a, b, c;
} BaldurTraceEntry;

typedef struct BaldurTraceHeader {
  uint32_t magic, version, entryBytes, capacity;
  uint32_t on, numer, denom, reserved;
  uint64_t next;  // slots written since the last clear; slot i lives at index i % capacity
  uint64_t now;   // mach_absolute_time() when the header was read
} BaldurTraceHeader;

#if defined(KERNEL) && defined(__cplusplus)
struct BaldurTraceRing {
  volatile uint32_t on;   // bit 0 tracing; above it, twice the writers inside baldurTraceSlow (a stop waits for them)
  uint32_t capacity;  // a power of two
  volatile uint64_t next;
  BaldurTraceEntry *volatile entries;
};

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

static inline __attribute__((always_inline)) bool baldurTraceOn(const BaldurTraceRing *ring)
{
  return __builtin_expect((__atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u) != 0, 0);
}

static __attribute__((noinline, cold)) void baldurTraceSlow(BaldurTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b, uint32_t c)
{
  const uint32_t was = __atomic_fetch_add(&ring->on, 2u, __ATOMIC_SEQ_CST);   // one atomic: a stop sees this writer or it sees the stop
  BaldurTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (entries && (was & 1u)) {
    const uint64_t index = __atomic_fetch_add(&ring->next, 1, __ATOMIC_RELAXED);
    BaldurTraceEntry &e = entries[index & (ring->capacity - 1)];
    e.t = mach_absolute_time();
    e.kind = kind;
    e.a = a;
    e.b = b;
    e.c = c;
  }
  __atomic_fetch_sub(&ring->on, 2u, __ATOMIC_RELEASE);
}

static inline __attribute__((always_inline)) void baldurTrace(BaldurTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b = 0, uint32_t c = 0)
{
  if (!baldurTraceOn(ring)) return;
  baldurTraceSlow(ring, kind, a, b, c);
}

// Guard argument evaluation (e.g. proc_selfpid()) behind the relaxed `on` check so the disabled hot path executes no calls.
#define BALDUR_TRACE(ring, kind, a, b, c)                                       \
  do {                                                                         \
    BaldurTraceRing *_baldur_r = (ring);                                         \
    if (baldurTraceOn(_baldur_r)) baldurTraceSlow(_baldur_r, (kind), (a), (b), (c)); \
  } while (0)

// machdep.baldur_trace_<name>_on: read 0/1; write 1 clears and starts, 0 stops. Root only (the sysctl layer checks writes).
static inline int baldurTraceControl(BaldurTraceRing *ring, struct sysctl_oid *oid, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u);
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_fetch_and(&ring->on, ~1u, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&ring->on, __ATOMIC_ACQUIRE))   // in-flight slot writes finish before the ring is cleared
    IODelay(1);
  if (!value) return 0;
  BaldurTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) {
    entries = static_cast<BaldurTraceEntry *>(IOMallocZeroData(sizeof(BaldurTraceEntry) * ring->capacity));
    if (!entries) return ENOMEM;
    BaldurTraceEntry *expected = nullptr;
    if (!__atomic_compare_exchange_n(&ring->entries, &expected, entries, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      IOFreeData(entries, sizeof(BaldurTraceEntry) * ring->capacity);
      entries = expected;
      bzero(entries, sizeof(BaldurTraceEntry) * ring->capacity);
    }
  } else {
    bzero(entries, sizeof(BaldurTraceEntry) * ring->capacity);
  }
  __atomic_store_n(&ring->next, 0ull, __ATOMIC_RELAXED);
  __atomic_fetch_or(&ring->on, 1u, __ATOMIC_RELEASE);
  return 0;
}

// machdep.baldur_trace_<name>: the header, then all capacity slots (unwritten ones are zero before the first wrap).
static inline int baldurTraceRead(BaldurTraceRing *ring, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  BaldurTraceHeader h{};
  mach_timebase_info_data_t tb{};
  clock_timebase_info(&tb);
  h.magic = BALDUR_TRACE_MAGIC;
  h.version = BALDUR_TRACE_VERSION;
  h.entryBytes = sizeof(BaldurTraceEntry);
  h.capacity = ring->capacity;
  h.on = __atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u;
  h.numer = tb.numer;
  h.denom = tb.denom;
  h.next = __atomic_load_n(&ring->next, __ATOMIC_ACQUIRE);
  h.now = mach_absolute_time();
  BaldurTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) h.capacity = 0;
  int error = SYSCTL_OUT(req, &h, sizeof(h));
  if (!error && entries) error = SYSCTL_OUT(req, entries, sizeof(BaldurTraceEntry) * ring->capacity);
  return error;
}

// Registers machdep.baldur_trace_<name>_on and machdep.baldur_trace_<name>. The two oids and their names live as long as the driver.
static inline void baldurTraceRegister(struct sysctl_oid *oids, const char *control, const char *data, int (*controlHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                                      int (*dataHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
  oids[0].oid_parent = &sysctl__machdep_children;
  oids[0].oid_number = OID_AUTO;
  oids[0].oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[0].oid_name = control;
  oids[0].oid_handler = controlHandler;
  oids[0].oid_fmt = "I";
  oids[0].oid_descr = "frame timeline ring (0/1; 1 clears and starts)";
  oids[0].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[0]);
  oids[1].oid_parent = &sysctl__machdep_children;
  oids[1].oid_number = OID_AUTO;
  oids[1].oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[1].oid_name = data;
  oids[1].oid_handler = dataHandler;
  oids[1].oid_fmt = "S,BaldurTraceHeader";
  oids[1].oid_descr = "frame timeline ring: header and slots";
  oids[1].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[1]);
}
#endif
