// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for Task A4 SwapChainTimeline display-disable resilience & bounded VBlank waits.
// Verifies kDefaultMaxBlockBudgetNs, computeBoundedWaitBudgetNs(), abortAllPending(),
// isDisplayQuiescing() / setDisplayQuiescing(), opt-out guard (baldur-swap-wait-bound=0),
// and full backward compatibility with existing swap retirement & power-wait semantics.
#include "SwapChainTimeline.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace gopswap;

namespace {

void testBoundedVblankWaitAndOptOut()
{
    SwapChainTimeline tl;
    assert(!tl.isDisplayQuiescing());
    assert(tl.boundUnboundedVblankWait);
    assert(tl.maxBlockBudgetNs == kDefaultMaxBlockBudgetNs);

    // 1. mode > kSwapWaitPowerOff with targetSwapID == 0 and timeoutMs == 0 must receive a bounded budget,
    // never an unbounded waitBudgetNs == 0 that can stall WindowServer during panel disable.
    const auto dVbl = tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, /*queueActive=*/false);
    assert(dVbl.verdict == WaitVerdict::BlockForRetirement);
    assert(dVbl.waitBudgetNs == kDefaultMaxBlockBudgetNs);
    assert(dVbl.waitBudgetNs == 2000ULL * kNsPerMs);

    // 2. Explicit non-zero caller timeouts are preserved verbatim (never shortened or expanded).
    const auto dShort = tl.evaluate(0u, kSwapWaitForVblank, 16u, tl.vblankCount, false);
    assert(dShort.verdict == WaitVerdict::BlockForRetirement && dShort.waitBudgetNs == 16ULL * kNsPerMs);
    const auto dLong = tl.evaluate(0u, kSwapWaitForVblank, 5000u, tl.vblankCount, false);
    assert(dLong.verdict == WaitVerdict::BlockForRetirement && dLong.waitBudgetNs == 5000ULL * kNsPerMs);

    // 3. Explicit targetSwapID != 0 with timeoutMs == 0 keeps family compatibility (waitBudgetNs == 0)
    // while display is active (not quiescing).
    tl.noteSubmit(7u);
    const auto dSwap = tl.evaluate(7u, kSwapWaitCompleted, 0u, tl.vblankCount, true);
    assert(dSwap.verdict == WaitVerdict::BlockForRetirement && dSwap.waitBudgetNs == 0ULL);

    // 4. Custom non-zero max block budget is honored; 0 falls back safely to kDefaultMaxBlockBudgetNs.
    tl.setBoundUnboundedWait(true, 750ULL * kNsPerMs);
    const auto dCustom = tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false);
    assert(dCustom.verdict == WaitVerdict::BlockForRetirement && dCustom.waitBudgetNs == 750ULL * kNsPerMs);
    tl.setBoundUnboundedWait(true, 0ULL);
    assert(tl.maxBlockBudgetNs == kDefaultMaxBlockBudgetNs);

    // 5. Opt-out guard (baldur-swap-wait-bound=0): restores raw unbounded waitBudgetNs == 0 and survives reset().
    tl.setBoundUnboundedWait(false);
    const auto dOptOut = tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false);
    assert(dOptOut.verdict == WaitVerdict::BlockForRetirement && dOptOut.waitBudgetNs == 0ULL);
    tl.reset();
    assert(!tl.boundUnboundedVblankWait);
    const auto dOptOutAfterReset = tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false);
    assert(dOptOutAfterReset.verdict == WaitVerdict::BlockForRetirement && dOptOutAfterReset.waitBudgetNs == 0ULL);

    std::puts("PASS: bounded VBlank wait budget, explicit timeout preservation, and opt-out guard");
}

void testAbortAllPendingAndDisplayQuiescing()
{
    SwapChainTimeline tl;
    tl.noteSubmit(100u);
    tl.noteSubmit(101u);
    tl.noteSubmit(102u);
    assert(tl.outstandingCount == 3u && tl.aborted == 0u && !tl.isDisplayQuiescing());

    // While active, waits on outstanding swaps and VBlank block as expected.
    assert(tl.evaluate(101u, kSwapWaitCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::BlockForRetirement);
    assert(tl.evaluate(0u, kSwapWaitAllCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::BlockForRetirement);
    assert(tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false).verdict == WaitVerdict::BlockForRetirement);

    // Display enters disable/teardown: abortAllPending() clears all in-flight swaps and sets displayQuiescing.
    const uint32_t cancelled = tl.abortAllPending();
    assert(cancelled == 3u && tl.aborted == 3u && tl.outstandingCount == 0u && tl.isDisplayQuiescing());

    // All swap & VBlank waits wake immediately with CompleteNow (even if caller still passes queueActive=true).
    assert(tl.evaluate(100u, kSwapWaitCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::CompleteNow);
    assert(tl.evaluate(102u, kSwapWaitBufferReleased, 0u, tl.vblankCount, true).verdict == WaitVerdict::CompleteNow);
    assert(tl.evaluate(0u, kSwapWaitAllCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::CompleteNow);
    assert(tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false).verdict == WaitVerdict::CompleteNow);
    assert(tl.evaluate(0u, kSwapWaitForVblank | kSwapWaitNonBlocking, 0u, tl.vblankCount, true).verdict ==
           WaitVerdict::CompleteNow);

    // Power-state waits MUST still delegate to IOPM / power state machine even while quiescing!
    assert(tl.evaluate(0u, kSwapWaitPowerOn, 5000u, tl.vblankCount, false).verdict == WaitVerdict::DelegatePowerState);
    assert(tl.evaluate(0u, kSwapWaitPowerOff, 5000u, tl.vblankCount, false).verdict == WaitVerdict::DelegatePowerState);

    // Calling abortAllPending() again is idempotent (0 newly aborted).
    assert(tl.abortAllPending() == 0u && tl.aborted == 3u && tl.isDisplayQuiescing());

    // Display powers back on: clearing displayQuiescing restores normal blocking wait behavior.
    tl.setDisplayQuiescing(false);
    assert(!tl.isDisplayQuiescing());
    tl.noteSubmit(103u);
    assert(tl.evaluate(103u, kSwapWaitCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::BlockForRetirement);
    assert(tl.evaluate(0u, kSwapWaitForVblank, 0u, tl.vblankCount, false).verdict == WaitVerdict::BlockForRetirement);
    tl.noteFinished(103u, 50000ULL);
    assert(tl.evaluate(103u, kSwapWaitCompleted, 0u, tl.vblankCount, false).verdict == WaitVerdict::CompleteNow);

    // Opt-out disables quiescing short-circuit so baldur-swap-wait-bound=0 gives exact legacy behavior.
    tl.setBoundUnboundedWait(false);
    tl.noteSubmit(104u);
    tl.setDisplayQuiescing(true);
    assert(tl.evaluate(104u, kSwapWaitCompleted, 0u, tl.vblankCount, true).verdict == WaitVerdict::BlockForRetirement);

    std::puts("PASS: abortAllPending(), displayQuiescing wakeup, power delegation, and resume");
}

void testDeadlinePassedAndVblankCompletion()
{
    SwapChainTimeline tl;
    const uint64_t entry = tl.vblankCount;
    assert(tl.evaluate(0u, kSwapWaitForVblank, 0u, entry, false, /*deadlinePassed=*/true).verdict ==
           WaitVerdict::TimedOut);
    tl.noteVblank(1ULL, 16666667ULL);
    const auto done = tl.evaluate(0u, kSwapWaitForVblank, 0u, entry, false, /*deadlinePassed=*/true);
    assert(done.verdict == WaitVerdict::CompleteNow && done.vblankCount == 1ULL &&
           done.vblankTimestampNs == 16666667ULL);

    std::puts("PASS: deadlinePassed timeout & VBlank completion precedence");
}

}  // namespace

int main()
{
    testBoundedVblankWaitAndOptOut();
    testAbortAllPendingAndDisplayQuiescing();
    testDeadlinePassedAndVblankCompletion();
    std::puts("PASS: swap_timeline_stability_host (all scenarios verified)");
    return 0;
}
