// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU exit-latency QoS hold while UFS commands are in flight.
// Mirrors Linux ufs-qcom's dev_pm_qos vote: keeps CPUs in WFI while I/O is active so
// interrupt-driven completions do not pay deep idle exit latencies (ret 129 us, cl5 1983 us),
// then releases the hold after a short idle linger so idle power is preserved.
//
// Port:
//   uint64_t now();
//   uint64_t ticks(uint32_t us);
//   int hold(uint32_t limitUs);     // < 0 if unavailable
//   void release(int handle);
//   bool wanted();                  // true while interrupt-mode commands are active
//   void arm(uint64_t delayTicks);  // one-shot timer calling ufsCpuQosTimer
//   void cancel();                  // cancel armed timer (quiesce / suspend)
//   void lock();
//   void unlock();
#pragma once
#include <stdint.h>
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(UFS_QOS_HOST_TEST)
#if defined(__has_include)
#if __has_include(<pexpert/pexpert.h>)
#include <pexpert/pexpert.h>
#endif
#endif
#endif

static constexpr uint32_t kUfsCpuQosLimitUs = 44U;         // < ret's 129 us exit -> WFI only while active
static constexpr uint32_t kUfsCpuQosLingerUs = 10000U;     // 10 ms idle linger before releasing hold
static constexpr uint32_t kUfsCpuQosMaxHoldUs = 250000U;   // 250 ms bounded continuous hold cap once idle
static constexpr uint32_t kUfsCpuQosMaxLingerUs = 100000U; // 100 ms upper bound for tunable linger
static constexpr uint32_t kUfsCpuQosMaxHoldCapUs = 5000000U; // 5 s upper bound for tunable hold cap
static constexpr uint32_t kUfsCpuQosTailUs = 1000U;        // 1 ms short tail once burst hold cap is reached

struct UfsCpuQos {
  uint32_t limitUs = kUfsCpuQosLimitUs;
  uint32_t lingerUs = kUfsCpuQosLingerUs;
  uint32_t maxHoldUs = kUfsCpuQosMaxHoldUs;
  uint32_t inflight = 0;
  uint64_t lastIdle = 0;
  int handle = -1;
  bool armed = false;
  bool quiesced = false;
  bool disabled = false;
  bool bootArgsChecked = false;
  uint64_t holds = 0;
  uint64_t releases = 0;
  uint64_t cappedReleases = 0;
  uint64_t heldTicks = 0;
  uint64_t since = 0;
  uint64_t burstOps = 0;
  uint64_t underflows = 0;
};

static inline void ufsCpuQosConfigure (UfsCpuQos &q, bool enabled, uint32_t limitUs = kUfsCpuQosLimitUs,
                                       uint32_t lingerUs = kUfsCpuQosLingerUs,
                                       uint32_t maxHoldUs = kUfsCpuQosMaxHoldUs)
{
  q.bootArgsChecked = true;
  q.disabled = !enabled || !limitUs;
  __atomic_store_n (&q.limitUs, q.disabled ? 0U : limitUs, __ATOMIC_RELEASE);
  q.lingerUs = lingerUs > kUfsCpuQosMaxLingerUs ? kUfsCpuQosMaxLingerUs : lingerUs;
  q.maxHoldUs = maxHoldUs > kUfsCpuQosMaxHoldCapUs ? kUfsCpuQosMaxHoldCapUs : maxHoldUs;
}

static inline void ufsCpuQosResolveBootArgsLocked (UfsCpuQos &q)
{
  if (q.bootArgsChecked) return;
  q.bootArgsChecked = true;
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(UFS_QOS_HOST_TEST)
  uint32_t enabled = 1U;
  if (PE_parse_boot_argn ("native-ufs-qos", &enabled, sizeof (enabled)) && enabled == 0U) {
    q.disabled = true;
    __atomic_store_n (&q.limitUs, 0U, __ATOMIC_RELEASE);
    return;
  }
  uint32_t linger = q.lingerUs;
  if (PE_parse_boot_argn ("native-ufs-qos-linger-us", &linger, sizeof (linger))) {
    q.lingerUs = linger > kUfsCpuQosMaxLingerUs ? kUfsCpuQosMaxLingerUs : linger;
  }
  uint32_t maxHold = q.maxHoldUs;
  if (PE_parse_boot_argn ("native-ufs-qos-max-hold-us", &maxHold, sizeof (maxHold))) {
    q.maxHoldUs = maxHold > kUfsCpuQosMaxHoldCapUs ? kUfsCpuQosMaxHoldCapUs : maxHold;
  }
#endif
}

template <class Port>
static inline void ufsCpuQosTakeLocked (Port &port, UfsCpuQos &q)
{
  ufsCpuQosResolveBootArgsLocked (q);
  const uint32_t limit = __atomic_load_n (&q.limitUs, __ATOMIC_ACQUIRE);
  if (q.quiesced || q.disabled || __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 || !limit || !port.wanted ()) return;
  const int h = port.hold (limit);
  if (h < 0) return;
  __atomic_store_n (&q.handle, h, __ATOMIC_SEQ_CST);
  ++q.holds;
  __atomic_store_n (&q.since, port.now (), __ATOMIC_RELEASE);
}

template <class Port>
static inline void ufsCpuQosGiveLocked (Port &port, UfsCpuQos &q)
{
  const int h = __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST);
  if (h < 0) return;
  __atomic_store_n (&q.handle, -1, __ATOMIC_SEQ_CST);
  port.release (h);
  ++q.releases;
  const uint64_t t = port.now ();
  const uint64_t start = __atomic_load_n (&q.since, __ATOMIC_ACQUIRE);
  if (t > start) q.heldTicks += t - start;
}

// Command entered flight (thread context). Fast path: one atomic add + one atomic load.
template <class Port>
static inline void ufsCpuQosBegin (Port &port, UfsCpuQos &q)
{
  __atomic_add_fetch (&q.inflight, 1U, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n (&q.limitUs, __ATOMIC_RELAXED)) return;
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0) {
    __atomic_fetch_add (&q.burstOps, 1ULL, __ATOMIC_RELAXED);
    return;
  }
  port.lock ();
  if (__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST) > 0) ufsCpuQosTakeLocked (port, q);
  port.unlock ();
}

// Command left flight (thread context). Last one arms the one-shot linger timer.
template <class Port>
static inline void ufsCpuQosEnd (Port &port, UfsCpuQos &q)
{
  uint32_t cur = __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST);
  for (;;) {
    if (cur == 0U) {
      __atomic_fetch_add (&q.underflows, 1ULL, __ATOMIC_RELAXED);
      return;
    }
    if (__atomic_compare_exchange_n (&q.inflight, &cur, cur - 1U, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      if (cur > 1U) return;
      break;
    }
  }
  const uint64_t now = port.now ();
  __atomic_store_n (&q.lastIdle, now, __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) < 0) return;
  if (!__atomic_exchange_n (&q.armed, true, __ATOMIC_SEQ_CST)) {
    uint64_t delay = port.ticks (q.lingerUs);
    const uint32_t maxHoldUs = __atomic_load_n (&q.maxHoldUs, __ATOMIC_RELAXED);
    if (maxHoldUs) {
      const uint64_t cap = port.ticks (maxHoldUs);
      const uint64_t start = __atomic_load_n (&q.since, __ATOMIC_ACQUIRE);
      if (now >= start) {
        const uint64_t held = now - start;
        if (held >= cap) {
          const uint64_t tail = port.ticks (kUfsCpuQosTailUs);
          if (tail < delay) delay = tail;
        } else if (cap - held < delay) {
          delay = cap - held;
        }
      }
    }
    port.arm (delay);
  }
}

// One-shot linger timer: release once idle for lingerUs or once the bounded continuous hold cap
// elapses while idle, else re-arm for the remaining window.
template <class Port>
static inline void ufsCpuQosTimer (Port &port, UfsCpuQos &q)
{
  uint64_t rearmDelay = 0;
  port.lock ();
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  const uint64_t now = port.now (), linger = port.ticks (q.lingerUs);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 && !__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) {
    const uint64_t idle = __atomic_load_n (&q.lastIdle, __ATOMIC_SEQ_CST);
    const uint64_t start = __atomic_load_n (&q.since, __ATOMIC_ACQUIRE);
    const uint64_t cap = q.maxHoldUs ? port.ticks (q.maxHoldUs) : 0ULL;
    const bool idleExpired = (now >= idle && now - idle >= linger);
    const bool holdCapped = (cap != 0ULL && now >= start && now - start >= cap);
    if (idleExpired || holdCapped) {
      if (holdCapped && !idleExpired) ++q.cappedReleases;
      ufsCpuQosGiveLocked (port, q);
      if (!q.quiesced && !q.disabled && __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) ufsCpuQosTakeLocked (port, q);
    } else {
      rearmDelay = (idle > now) ? linger : (idle + linger - now);
      if (cap != 0ULL && now >= start && cap > (now - start)) {
        const uint64_t capRemain = cap - (now - start);
        if (capRemain < rearmDelay) rearmDelay = capRemain;
      }
      __atomic_store_n (&q.armed, true, __ATOMIC_SEQ_CST);
    }
  }
  port.unlock ();
  if (rearmDelay) port.arm (rearmDelay);
}

// Release immediately and suppress new holds during system sleep.
template <class Port>
static inline void ufsCpuQosQuiesce (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = true;
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  ufsCpuQosGiveLocked (port, q);
  port.unlock ();
  port.cancel ();
}

// Allow holds again after resume.
template <class Port>
static inline void ufsCpuQosResume (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = false;
  if (!q.disabled && __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) ufsCpuQosTakeLocked (port, q);
  port.unlock ();
}
