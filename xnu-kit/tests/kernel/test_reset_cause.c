// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the reset cause's policy (baldur_reset_cause.h): which cause a later reset path writes over, the byte it shares with
// the wake reason, and the text the next boot logs.

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "baldur_reset_cause.h"

// The cause as a boot sees it: NONE at its start, then each reset path in turn (baldur_reset_cause_set, bit 7 included).
static uint8_t
run(const uint8_t *causes, unsigned n)
{
	uint8_t now = BALDUR_RESET_NONE;
	bool orderly = false;
	for (unsigned i = 0; i < n; i++) {
		orderly |= causes[i] == BALDUR_RESET_RESTART || causes[i] == BALDUR_RESET_POWER_OFF;
		const uint8_t value = baldur_reset_cause_value(causes[i], orderly);
		if (baldur_reset_cause_replaces(value, now)) {
			now = value;
		}
	}
	return now;
}

int
main(void)
{
	const uint8_t all[] = {BALDUR_RESET_RESTART, BALDUR_RESET_POWER_OFF, BALDUR_RESET_TIMED, BALDUR_RESET_GUARD,
		               BALDUR_RESET_GUARD_CPU, BALDUR_RESET_GUARD_HALT, BALDUR_RESET_PANIC};
	/* Every cause replaces NONE and keeps to the high half; NONE is never written over a cause. */
	for (unsigned i = 0; i < sizeof all; i++) {
		assert(baldur_reset_cause_replaces(all[i], BALDUR_RESET_NONE));
		assert(!baldur_reset_cause_replaces(all[i], all[i]));
		assert((all[i] & ~BALDUR_RESET_MASK) == 0 && (baldur_reset_cause_value(all[i], true) & ~BALDUR_RESET_MASK) == 0);
		assert(strcmp(baldur_reset_cause_text(all[i]), "an unknown value") != 0);
	}
	assert(!baldur_reset_cause_replaces(BALDUR_RESET_NONE, BALDUR_RESET_NONE));
	assert(!baldur_reset_cause_replaces(BALDUR_RESET_NONE, BALDUR_RESET_RESTART));

	/* reboot(2) then PE_halt_restart: the restart stays. */
	const uint8_t restart[] = {BALDUR_RESET_RESTART, BALDUR_RESET_RESTART};
	assert(run(restart, 2) == BALDUR_RESET_RESTART);
	/* A panic during a restart, and the panic restart's PE_halt_restart after it: the panic stays, with bit 7. */
	const uint8_t panic_in_restart[] = {BALDUR_RESET_RESTART, BALDUR_RESET_PANIC, BALDUR_RESET_RESTART};
	assert(run(panic_in_restart, 3) == 0xf0);
	/* A panic outside any shutdown, then its own restart: 0x70. */
	const uint8_t panic_alone[] = {BALDUR_RESET_PANIC, BALDUR_RESET_RESTART};
	assert(run(panic_alone, 2) == BALDUR_RESET_PANIC);
	/* The guard ends a restart that hung: the guard's reset, with bit 7. */
	const uint8_t hung[] = {BALDUR_RESET_RESTART, BALDUR_RESET_GUARD_HALT};
	assert(run(hung, 2) == (BALDUR_RESET_GUARD_HALT | BALDUR_RESET_ORDERLY));
	/* The timed reset and the guard rank alike: the later one is what the next boot reads. */
	const uint8_t timed_guard[] = {BALDUR_RESET_TIMED, BALDUR_RESET_GUARD_CPU};
	assert(run(timed_guard, 2) == BALDUR_RESET_GUARD_CPU);
	/* An orderly restart never writes over a guard's or a panic's cause. */
	const uint8_t guard_then_restart[] = {BALDUR_RESET_GUARD, BALDUR_RESET_RESTART};
	assert(run(guard_then_restart, 2) == BALDUR_RESET_GUARD);

	/* The shared byte: a cause leaves the wake reason (low half) alone, and the wake reason fits under the cause. */
	assert(baldur_reset_cause_merge(0x09, BALDUR_RESET_PANIC) == 0x79);
	assert(baldur_reset_cause_merge(0xf3, BALDUR_RESET_NONE) == 0x03);
	assert(baldur_reset_cause_merge(0x15, BALDUR_RESET_RESTART | 0x0f) == 0x15);

	/* The texts the boot logs, read from the byte with the wake reason in it. */
	assert(strstr(baldur_reset_cause_text(BALDUR_RESET_NONE), "no kernel path made") != NULL);
	assert(!strcmp(baldur_reset_cause_text(0x79), "a kernel panic"));
	assert(!strcmp(baldur_reset_cause_text(0x12), "an orderly restart"));
	/* Bit 7 names the shutdown; it rides only on the causes past one. */
	assert(!strcmp(baldur_reset_cause_text(0xf0), "a kernel panic") &&
	    !strcmp(baldur_reset_cause_during(0xf0), " during an orderly restart or power-off"));
	assert(!strcmp(baldur_reset_cause_during(BALDUR_RESET_PANIC), "") && !strcmp(baldur_reset_cause_during(BALDUR_RESET_RESTART), ""));
	assert(baldur_reset_cause_rank(0x90) == -1 && baldur_reset_cause_rank(0x80) == -1 &&
	    !strcmp(baldur_reset_cause_text(0x90), "an unknown value"));
	assert(baldur_reset_cause_value(BALDUR_RESET_RESTART, true) == BALDUR_RESET_RESTART);
	return 0;
}
