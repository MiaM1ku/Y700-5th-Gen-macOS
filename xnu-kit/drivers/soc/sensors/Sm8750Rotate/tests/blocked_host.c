/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* sm8750-rotated's timer while no rotation can be applied (a boot or a sleeping display with the tablet held turned). */
#include "AutoRotate.h"
#include <assert.h>
#include <stdio.h>

static unsigned wakeups(int edge, uint64_t blocked_ms, int *applied)
{
    ParConfig c;
    ParAgent a;
    par_defaults(&c);
    par_init(&a, &c);
    const uint64_t start = 100000;
    unsigned n = 0;
    *applied = -1;
    par_observed(&a, 0, start);
    par_edge(&a, edge, start);
    par_touch_done(&a, 0, 1, start);
    for (uint64_t t = start; t < start + blocked_ms + 2000;) {
        ++n;
        const ParDecision d = par_step(&a, t, t >= start + blocked_ms);
        if (d.apply >= 0) {
            *applied = d.apply;
            assert(t <= start + blocked_ms + c.blocked_retry_ms);
            break;
        }
        const uint64_t at = par_deadline(&a, t);
        if (!at) break;
        t = at <= t ? t + 1 : at;
    }
    return n;
}

int main(void)
{
    int applied;
    assert(wakeups(PS_EDGE_TOP, 10000, &applied) <= 2 && applied == -1);
    const unsigned left = wakeups(PS_EDGE_LEFT, 10000, &applied);
    assert(left <= 24 && applied == 90);
    const unsigned right = wakeups(PS_EDGE_RIGHT, 10000, &applied);
    assert(right <= 24 && applied == 270);
    printf("blocked_host: ok (%u and %u wakeups in 10 s held turned)\n", left, right);
    return 0;
}
