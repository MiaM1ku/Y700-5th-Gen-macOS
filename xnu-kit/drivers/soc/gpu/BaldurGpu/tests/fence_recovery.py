# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the driver's wait and publication paths against a virtual XNU clock."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
probe = (root / "BaldurGpuProbe.cpp").read_text()
agx = (root / "BaldurAgxAccelerator.cpp").read_text()


def definition(signature, source=probe):
    start = source.index("\n" + signature)
    return source[start:source.index("\n}", start) + 2] + "\n"


stub = r"""
#include <cassert>
#include <cstring>
#include "BaldurGpuDiag.h"
#include "BaldurRecoveryGuard.h"
using event_t = int *;
using IOSimpleLock = bool;
using IOInterruptState = int;
using IOReturn = int;
constexpr int kIOReturnSuccess=0, kIOReturnTimeout=1, kIOReturnNotResponding=2,
              kIOReturnBadArgument=3, kIOReturnNotReady=4;
struct OSSymbol {
    bool isEqualTo(const char *s) const { return !strcmp(s, "sm8750-gpu-fence-wait"); }
};
int baldur_gpu_set_ceiling(uintptr_t, uintptr_t) { return 0; }
constexpr int THREAD_WAITING=1, THREAD_UNINT=1, THREAD_AWAKENED=1, THREAD_CONTINUE_NULL=0;
constexpr unsigned NSEC_PER_MSEC=1000000, kFenceOff=0;
int gFenceEvent, gWaiterDrainEvent, gRecoveryDoneEvent;
bool locked, gIrqAttached=true, gApiUp=true, fail;
bool *gStatLock=&locked;
int IOSimpleLockLockDisableInterrupt(bool *p) { assert(!*p); *p=true; return 0; }
void IOSimpleLockUnlockEnableInterrupt(bool *p, int) { assert(*p); *p=false; }
uint32_t gIrqMasked, gStatSeq, gRestartDone, gRestartLost, gBeforeResetRetired;
uint32_t slot=42, gLastFence=50;
volatile uint32_t *gFenceView=&slot;
SharedStatLine line, *gStatLine=&line;
BaldurFencePage page, *gFencePage=&page;
baldur_gpu_recovery::RecoveryGuard gRecovery;
bool opd2515_gpu_agx_up() { return gApiUp; }
uint64_t now, wake, resetAt;
void clock_interval_to_deadline(unsigned ms,int,uint64_t *out) { *out=now+uint64_t(ms)*NSEC_PER_MSEC; }
uint64_t mach_absolute_time() { return now; }
int assert_wait_deadline(event_t,int,uint64_t d) { wake=d; return THREAD_WAITING; }
void clear_wait(int,int) {}
void thread_wakeup(event_t) {}
int current_thread() { return 0; }
void thread_block(int) {
    assert(!locked && wake>now && wake-now<=10*NSEC_PER_MSEC);
    if (!resetAt || wake<resetAt) { now=wake; return; }
    assert(!gRecovery.waiters());
    now=resetAt;
    resetAt=0;
    if (!fail) { slot=gLastFence; gApiUp=true; ++gRestartDone; }
    else ++gRestartLost;
    gRecovery.endRecovery(!fail);
}
"""

cases = r"""
void checkStatus(uint32_t expected, bool lost) {
    statPublish();
    uint32_t direct;
    opd2515_gpu_agx_status(nullptr,nullptr,nullptr,&direct);
    assert(!locked && direct==expected && line.global_retired==expected && page.retired==expected);
    assert(bool(page.flags & kBaldurFenceFlagLost)==lost);
}
int display(uintptr_t deadline) {
    OSSymbol name;
    int result=-1, status=-1;
    assert(baldur_gpu_platform_function(&name,(void *)49,(void *)deadline,&status,nullptr,&result));
    assert(result==kIOReturnSuccess);
    return status;
}
void begin(bool failure) {
    fail=failure;
    slot=42;
    beginFenceRecovery(gStatLock);
    resetAt=now+82*NSEC_PER_MSEC;
    for (slot=0; slot<2; ++slot) checkStatus(42,false);
}
int main() {
    assert(opd2515_gpu_wait(42,0)==0);
    assert(opd2515_gpu_wait(49,0)==-2 && now==0);
    assert(opd2515_gpu_wait(49,13)==-2 && now==13*NSEC_PER_MSEC);
    assert(display(0)==kIOReturnTimeout && now==2013ull*NSEC_PER_MSEC);
    // Simulate recovery completing immediately after a failed waiter admission.
    gRecovery.waitGate=baldur_gpu_recovery::RecoveryGuard::kGateClosed;
    assert(display(now+1000)==kIOReturnSuccess && slot==gLastFence);
    begin(false);
    const auto deadline=now+50000;
    now+=30000;
    assert(display(deadline)==kIOReturnTimeout && now==deadline);
    assert(display(deadline-1)==kIOReturnTimeout && now==deadline);
    assert(opd2515_gpu_wait(49,10)==-2 && now==deadline+10*NSEC_PER_MSEC);
    assert(display(0)==kIOReturnSuccess && !resetAt);
    checkStatus(50,false);
    begin(true);
    assert(display(resetAt+1)==kIOReturnNotResponding);
    checkStatus(0,true);
    assert(!gRecovery.waiters());
}
"""

code = definition("struct SharedStatLine {") + ";\n" + stub
for signature in ("static void beginFenceRecovery(", "static uint32_t visibleRetired(", "void statPublish() {", "static bool armBoundedWait(",
                  "static int waitRecoveryUntil(", "bool waitIfRecovering(", "bool opd2515_gpu_wait_if_recovering(uint32_t maxMs) {",
                  "int baldur_gpu_wait_until(uint32_t fence, uint64_t deadline) {", "int opd2515_gpu_wait(uint32_t fence, uint32_t ms) {",
                  "void opd2515_gpu_agx_status(uint32_t *lost, uint32_t *back, uint32_t *issued, uint32_t *retired) {"):
    code += definition(signature)
code += definition("static bool\nbaldur_gpu_platform_function(", agx) + cases
admission = "if (!waiter.entered) {"
assert code.count(admission) == 1
code = code.replace(admission, admission + """
            if (gApiUp && gRecovery.gateClosed()) {
                slot=gLastFence;
                gRecovery.endRecovery(true);
            }
""")
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "test"
    subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-include", "stdint.h", "-I", root, "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
