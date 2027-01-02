// SPDX-License-Identifier: BSD-2-Clause-Patent
// The thread-load snapshots advance only on real context switches.
governor::Tracker tracker;
// Shared by scheduler callbacks and the thermal work loop.
struct SchedState {
    scmi::Domain domains[2]{};
    scmi::FastChannel fcSet[2]{};
    int8_t coreDomain[governor::Tracker::kCores]{};
    uint64_t domainMask[2]{};
    uint32_t maxKhz[2]{};
    uint32_t curKhz[2]{};
    governor::SchedutilDomain sched[2]{};
    IOSimpleLock *fcLock[2]{};
    uint64_t levelChanges[2]{};
    uint64_t cswUpdates[2]{};
    uint64_t inputBoostDurationAbs = 0;
    uint64_t inputBoosts = 0;
    uint32_t callbackState = 0;  // bit 0 admits callbacks, the upper bits count users
    uint32_t fastSwitchReady = 0;
    governor::DvfsDampener dampener[2]{};
    uint64_t churnSuppressed[2]{};
    uint64_t crossClusterAssists = 0;
    uint64_t lastInputBoostAbs = 0;
    uint32_t cpufreqOptEnabled = 1;
} schedState;
// Admission and counting share one atomic operation so stop cannot see zero
// between an entrant observing the open gate and acquiring its reference.
constexpr uint32_t kOpen = 1, kUser = 2;
struct CallbackScope {
    const bool admitted = (__atomic_fetch_add(&schedState.callbackState, kUser, __ATOMIC_ACQUIRE) & kOpen) != 0;
    ~CallbackScope() { __atomic_fetch_sub(&schedState.callbackState, kUser, __ATOMIC_RELEASE); }
    bool accepts(uint64_t timestamp) const {
        // XNU samples the event before it loads the function pointer. A saved
        // pointer invoked after restart still carries the previous run's time.
        return admitted && timestamp > tracker.base;
    }
};
// Serialises a domain's fast-channel writers (Linux sugov_update_shared's update_lock): the scheduler
// callbacks on its cores and the thermal poll. Allocated once and never freed.
struct FcGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
    explicit FcGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~FcGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    FcGuard(const FcGuard &) = delete;
    FcGuard &operator=(const FcGuard &) = delete;
};
// The scheduler keeps 64 bytes per thread for the controller (osfmk/arm/thread.h perfcontrol_state).
static_assert(sizeof(governor::ThreadLoad) <= 64, "perfcontrol state");
governor::ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread) {
    return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE ?
        static_cast<governor::ThreadLoad *>(thread->perfctl_state) : nullptr;
}
governor::ThreadClassTier classifyThreadClass(const struct perfcontrol_thread_data *thread) {
    if (!thread) return governor::ThreadClassTier::IdleOrBg;
    const int cls = thread->perfctl_class;
    // Strictly isolate IDLE, BACKGROUND and UTILITY (mds_stores, mediaanalysisd, coresymbolicationd)
    // from interactive floors and cross-cluster Prime assist.
    if (cls == PERFCONTROL_CLASS_IDLE ||
        cls == PERFCONTROL_CLASS_BACKGROUND ||
        cls == PERFCONTROL_CLASS_UTILITY) {
        return governor::ThreadClassTier::IdleOrBg;
    }
#ifdef KERNEL
    // Real XNU osfmk/kern/sched_perfcontrol.h: REALTIME, UI, ABOVEUI are interactive latency-critical tiers;
    // NONUI and KERNEL are standard foreground/system tiers.
    if (cls == PERFCONTROL_CLASS_REALTIME ||
        cls == PERFCONTROL_CLASS_UI ||
        cls == PERFCONTROL_CLASS_ABOVEUI) {
        return governor::ThreadClassTier::Interactive;
    }
    return governor::ThreadClassTier::Foreground;
#else
    // Host stand-in: registered_callbacks.inc defines IDLE/UTILITY/BACKGROUND/NONUI(6).
    // Values >= 7 (XNU UI=7, ABOVEUI=8, or host RT alias) map to Interactive; NONUI(6) maps to Foreground.
    if (cls >= 7) return governor::ThreadClassTier::Interactive;
    return governor::ThreadClassTier::Foreground;
#endif
}
bool interactiveFloorEligible(const struct perfcontrol_thread_data *thread) {
    return classifyThreadClass(thread) != governor::ThreadClassTier::IdleOrBg;
}
void updateFrequency(perfcontrol_event event, uint32_t cpu, uint64_t timestamp,
                     governor::ThreadLoad *off, governor::ThreadLoad *on, bool floorEligible,
                     governor::ThreadClassTier tier = governor::ThreadClassTier::Foreground) {
    const int8_t d = cpu < governor::Tracker::kCores ? schedState.coreDomain[cpu] : -1;
    const uint32_t curKhz = d >= 0 ? __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED) : 0;
    const uint32_t maxKhz = d >= 0 ? schedState.maxKhz[d] : 0;
    const bool quantum = event == QUANTUM_EXPIRY;
    // A quantum continues the same run. liveKhz() projects it from the last real switch.
    if (!quantum) tracker.contextSwitch(cpu, timestamp, off, on, curKhz, maxKhz, floorEligible, tier);
    if (d < 0 || !schedState.domains[d].count ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2) return;
    const bool optEnabled = __atomic_load_n(&schedState.cpufreqOptEnabled, __ATOMIC_ACQUIRE) != 0u;
    auto &ds = schedState.sched[d];
    const uint64_t now = mach_absolute_time();
    if (!ds.shouldUpdate(now, true)) return;
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t thermalCapKhz =
        capIdx < schedState.domains[d].count ? schedState.domains[d].levels[capIdx].khz : maxKhz;
    uint32_t reqKhz =
        tracker.domainDemandKhz(schedState.domainMask[d], timestamp, curKhz, maxKhz, thermalCapKhz, unsigned(d));
    bool crossAssisted = false;
    if (optEnabled && d == 1 && schedState.domainMask[0]) {
        const uint32_t perfUtilPm = tracker.domainInteractiveUtilPermille(schedState.domainMask[0], timestamp, false);
        const uint32_t assistKhz =
            governor::crossClusterAssistKhz(1u, perfUtilPm, perfUtilPm > 0u, maxKhz, thermalCapKhz, true);
        if (assistKhz > reqKhz) {
            reqKhz = assistKhz;
            crossAssisted = true;
        }
    }
    unsigned target = scmi::slowestAtLeast(schedState.domains[d], reqKhz);
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    target = ds.clampLevel(target);
    const bool rising = target > curTarget;
    if (target != curTarget && (!quantum || rising) && ds.shouldUpdate(now, rising)) {
        const bool satBurst =
            optEnabled && (tracker.domainMaxWallUtilPermille(schedState.domainMask[d], timestamp) >= governor::kTargetPermille);
        const uint32_t inFloor = optEnabled ? tracker.inputBoostFloorKhz(unsigned(d), now) : 0u;
        const uint32_t burstFloor = optEnabled ? tracker.domainInteractiveFloorKhz(schedState.domainMask[d], timestamp) : 0u;
        const uint32_t boostFloor = inFloor > burstFloor ? inFloor : burstFloor;
        const bool rampingToBoostFloor = boostFloor > 0u && curKhz < boostFloor;
        const bool interBoost =
            optEnabled && (rampingToBoostFloor ||
                           (tier == governor::ThreadClassTier::Interactive && curTarget == 0u));
        auto commit = [&] {
            if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
                !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2 ||
                !schedState.fcSet[d].ready()) return;
            const unsigned liveCur = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            unsigned effTarget = target;
            if (optEnabled) {
                const governor::DampenInput din{
                    liveCur,
                    target,
                    schedState.domains[d].count - 1u,
                    now,
                    __atomic_load_n(&ds.lastUpdate, __ATOMIC_ACQUIRE),
                    ds.upRateLimitAbs,
                    ds.downRateLimitAbs,
                    quantum,
                    satBurst,
                    interBoost || crossAssisted,
                    true,
                };
                const auto damp = schedState.dampener[d].evaluate(din);
                if (damp.suppressed) {
                    __atomic_fetch_add(&schedState.churnSuppressed[d], 1u, __ATOMIC_RELAXED);
                    return;
                }
                effTarget = damp.targetLevel;
            }
            const auto request = quantum ? governor::FastRequest::RiseOnly : governor::FastRequest::Demand;
            const int appliedTarget = ds.commitFast(schedState.fcSet[d], schedState.domains[d], effTarget,
                                                    mach_absolute_time, request);
            if (appliedTarget >= 0) {
                if (optEnabled) schedState.dampener[d].recordCommit(liveCur, unsigned(appliedTarget));
                __atomic_store_n(&schedState.curKhz[d], schedState.domains[d].levels[appliedTarget].khz, __ATOMIC_RELEASE);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                if (!quantum) __atomic_fetch_add(&schedState.cswUpdates[d], 1u, __ATOMIC_RELAXED);
                if (crossAssisted) __atomic_fetch_add(&schedState.crossClusterAssists, 1u, __ATOMIC_RELAXED);
            }
        };
        if (quantum) {
            // XNU thread_quantum_expire runs at splsched. Never wait on another domain writer here.
            if (!IOSimpleLockTryLock(schedState.fcLock[d])) return;
            commit();
            IOSimpleLockUnlock(schedState.fcLock[d]);
        } else {
            FcGuard guard(schedState.fcLock[d]);
            commit();
        }
    }

    // Proactive Perf -> Prime cross-cluster assist for saturated Interactive/UI/RT bursts.
    // Runs strictly AFTER fcLock[0] is released using non-blocking TryLock on fcLock[1] (zero lock-order risk).
    if (optEnabled && d == 0 && !quantum && tier == governor::ThreadClassTier::Interactive &&
        schedState.domains[1].count && schedState.fcSet[1].ready() && schedState.fcLock[1]) {
        const uint32_t perfInterPm = tracker.domainInteractiveUtilPermille(schedState.domainMask[0], timestamp, true);
        if (perfInterPm >= governor::kCrossClusterAssistTriggerPermille) {
            auto &ds1 = schedState.sched[1];
            const auto &dom1 = schedState.domains[1];
            const uint32_t capIdx1 = __atomic_load_n(&ds1.maxLevel, __ATOMIC_ACQUIRE);
            const uint32_t thermalCapKhz1 = capIdx1 < dom1.count ? dom1.levels[capIdx1].khz : schedState.maxKhz[1];
            const uint32_t assistKhz =
                governor::crossClusterAssistKhz(1u, perfInterPm, true, schedState.maxKhz[1], thermalCapKhz1, true);
            const unsigned assistTarget = ds1.clampLevel(scmi::slowestAtLeast(dom1, assistKhz));
            if (assistTarget > __atomic_load_n(&ds1.nextLevel, __ATOMIC_RELAXED) && ds1.shouldUpdate(now, true)) {
                if (IOSimpleLockTryLock(schedState.fcLock[1])) {
                    if ((__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) &&
                        __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) &&
                        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) == 2 &&
                        schedState.fcSet[1].ready()) {
                        const unsigned liveCur1 = __atomic_load_n(&ds1.nextLevel, __ATOMIC_RELAXED);
                        const int applied1 = ds1.commitFast(schedState.fcSet[1], dom1, assistTarget,
                                                            mach_absolute_time, governor::FastRequest::RiseOnly);
                        if (applied1 >= 0) {
                            schedState.dampener[1].recordCommit(liveCur1, unsigned(applied1));
                            __atomic_store_n(&schedState.curKhz[1], dom1.levels[applied1].khz, __ATOMIC_RELEASE);
                            __atomic_fetch_add(&schedState.levelChanges[1], 1u, __ATOMIC_RELAXED);
                            __atomic_fetch_add(&schedState.crossClusterAssists, 1u, __ATOMIC_RELAXED);
                        }
                    }
                    IOSimpleLockUnlock(schedState.fcLock[1]);
                }
            }
        }
    }
}
void contextSwitch(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                   struct perfcontrol_thread_data *offcore, struct perfcontrol_thread_data *oncore,
                   struct perfcontrol_cpu_counters *, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    updateFrequency(event, cpu, timestamp, threadLoad(offcore), threadLoad(oncore),
                    interactiveFloorEligible(oncore), classifyThreadClass(oncore));
}
void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    if (event == QUANTUM_EXPIRY && threadLoad(thread))
        updateFrequency(event, cpu, timestamp, nullptr, nullptr, false, classifyThreadClass(thread));
}
void boostInputNow() {
    CallbackScope scope;
    if (!scope.admitted ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2) return;
    const uint64_t duration = __atomic_load_n(&schedState.inputBoostDurationAbs, __ATOMIC_RELAXED);
    if (!duration) return;
    const uint64_t now = mach_absolute_time();
    const bool optEnabled = __atomic_load_n(&schedState.cpufreqOptEnabled, __ATOMIC_ACQUIRE) != 0u;
    const uint64_t prevBoost = __atomic_exchange_n(&schedState.lastInputBoostAbs, now, __ATOMIC_ACQ_REL);
    const uint64_t effDuration = governor::adaptiveInputBoostDurationAbs(now, prevBoost, duration, optEnabled);
    tracker.boostInput(now, effDuration);
    __atomic_fetch_add(&schedState.inputBoosts, 1u, __ATOMIC_RELAXED);
    for (unsigned d = 0; d < 2; ++d) {
        const auto &dom = schedState.domains[d];
        if (!dom.count || !schedState.fcSet[d].ready() || !schedState.fcLock[d]) continue;
        auto &ds = schedState.sched[d];
        const unsigned target = ds.clampLevel(scmi::slowestAtLeast(dom, governor::inputBoostTargetKhz(d)));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(now, true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) != 2 ||
            !schedState.fcSet[d].ready()) return;
        const unsigned liveCur = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
        const int appliedTarget = ds.commitFast(schedState.fcSet[d], dom, target,
                                                mach_absolute_time, governor::FastRequest::RiseOnly);
        if (appliedTarget >= 0) {
            if (optEnabled) schedState.dampener[d].recordCommit(liveCur, unsigned(appliedTarget));
            __atomic_store_n(&schedState.curKhz[d], dom.levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        }
    }
}
struct sched_perfcontrol_callbacks callbacks;

void registerPerfcontrol() {
    uint32_t optVal = 1u;
    (void)PE_parse_boot_argn("baldur-cpufreq-opt", &optVal, sizeof(optVal));
    __atomic_store_n(&schedState.cpufreqOptEnabled, optVal != 0u ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&schedState.lastInputBoostAbs, 0u, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; ++d) schedState.dampener[d].reset();
    callbacks = {};
    callbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
    callbacks.csw = contextSwitch;
    callbacks.state_update = stateUpdate;
    __atomic_fetch_or(&schedState.callbackState, kOpen, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(&callbacks, sizeof(governor::ThreadLoad));
}

void unregisterPerfcontrol() {
    __atomic_fetch_and(&schedState.callbackState, ~kOpen, __ATOMIC_ACQ_REL);
    sched_perfcontrol_register_callbacks(nullptr, 0);
    // XNU dispatches at splsched. Cross the IRQ-masked pointer load and return
    // on CPUs accepting IPIs. A secondary can schedule before its first IPI
    // (kern/startup.c, processor_start_thread), so also drain admitted users.
    cpu_broadcast_xcall_simple(FALSE, [](void *) {}, nullptr);
    while (__atomic_load_n(&schedState.callbackState, __ATOMIC_ACQUIRE) != 0)
        IOSleep(1);
}
