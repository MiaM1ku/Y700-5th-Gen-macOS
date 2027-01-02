// SPDX-License-Identifier: APSL-2.0
// Host test for LLCC ISLAND1 planning, bank-count calculation and the ss3 gate (sm8750_pm_blockers.h, sm8750_pm_policy.h).

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sm8750_pm_blockers.h"
#include "sm8750_pm_policy.h"

static void
test_already_reserved(void)
{
	struct sm8750_llcc_plan p = sm8750_llcc_plan_island1(
	    0x06000000u, 4u << 28, 0u, SM8750_LLCC_ISLAND1_RES, SM8750_LLCC_ISLAND1_BONUS,
	    SM8750_LLCC_ISLAND1_ATTR2, 0x7c00u, 0x1000u, 0x1000u);
	assert(p.status == SM8750_LLCC_PLAN_ALREADY_RESERVED);
	assert(p.banks == 4u);
}

static void
test_bank_count_not_hardcoded_4(void)
{
	/* Verify attr3_want scales inversely with num_banks read from bank0 COMMON_STATUS0[31:28]. */
	struct sm8750_llcc_plan p2 = sm8750_llcc_plan_island1(0x06000000u, 2u << 28, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(p2.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(p2.banks == 2u);
	assert(p2.attr3_want == (((7936ULL * 1024ULL) / 2ULL) >> 6));

	struct sm8750_llcc_plan p4 = sm8750_llcc_plan_island1(0x06000000u, 4u << 28, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(p4.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(p4.banks == 4u);
	assert(p4.attr3_want == (((7936ULL * 1024ULL) / 4ULL) >> 6));
	assert(p2.attr3_want != p4.attr3_want);

	struct sm8750_llcc_plan p8 = sm8750_llcc_plan_island1(0x06000000u, 8u << 28, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(p8.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(p8.banks == 8u);
	assert(p8.attr3_want == (((7936ULL * 1024ULL) / 8ULL) >> 6));
	assert(sm8750_llcc_verify_island1(&p8, p8.attr0_want, p8.attr1_want, p8.attr2_want, p8.attr3_want,
	    p8.mru0_want, p8.alloc3_want));
}

/*
 * SM8850: llcc-qcom.c kaanapali_data ISLAND1 (max_cap 7936, priority 7, fixed_size, bonus_ways 0x7fffffff, no res_ways) with
 * the version and COMMON_STATUS0 a TB323FU reads. The slice the plan writes must be the one the ss3 gate lets through.
 */
static void
test_sm8850_slice_passes_the_gate(void)
{
	struct sm8750_llcc_plan p = sm8750_llcc_plan_island1(0x06030000u, 0x40400609u, 2u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(p.status == SM8750_LLCC_PLAN_PROGRAM);
	assert(p.attr0_want == 0u && p.attr1_want == 0x7fffffffu);
	assert(p.attr2_want == 0x7100u && p.attr3_want == 0x7c00u);
	assert(sm8750_pm_llcc_island_ok(p.attr0_want, p.attr1_want));

	/* .mru_uncap_en and .vict_prio: bit 12 of ALGO_MRU0 and ALGO_ALLOC3. The bits of the other slices stay. */
	assert(SM8750_LLCC_V6_MRU0_OFF == 0x42018u && SM8750_LLCC_V6_ALLOC3_OFF == 0x42040u);
	p = sm8750_llcc_plan_island1(0x06030000u, 0x40400609u, 2u, 0u, 0u, 0u, 0u, 0x2000u, 0x6u);
	assert(p.mru0_want == 0x3000u && p.alloc3_want == 0x1006u);
	assert(sm8750_llcc_verify_island1(&p, 0u, 0x7fffffffu, 0x7100u, 0x7c00u, 0x3000u, 0x1006u));
	assert(!sm8750_llcc_verify_island1(&p, 0u, 0x7fffffffu, 0x7100u, 0x7c00u, 0x2000u, 0x1006u));
	assert(!sm8750_llcc_verify_island1(&p, 0u, 0x7fffffffu, 0x7100u, 0x7c00u, 0x3000u, 0x6u));
	/* The right ways without one of both bits are not the whole slice yet. */
	assert(sm8750_llcc_plan_island1(0x06030000u, 0x40400609u, 2u, 0u, 0x7fffffffu, 0x7100u, 0x7c00u, 0x1000u, 0u).status ==
	    SM8750_LLCC_PLAN_PROGRAM);

	/* Not set up, and another chip's slices (eliza_data, sm8750_data). */
	assert(!sm8750_pm_llcc_island_ok(0u, 0u));
	assert(!sm8750_pm_llcc_island_ok(0x3ffu, 0u));
	assert(!sm8750_pm_llcc_island_ok(0x7fffffffu, 0u));
}

static void
test_refuse_cases(void)
{
	/* Active slice in TRP_STATUS (bit 0 set). */
	struct sm8750_llcc_plan active = sm8750_llcc_plan_island1(0x06000000u, 4u << 28, 1u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(active.status == SM8750_LLCC_PLAN_ACTIVE);

	/* Missing / invalid bank count in COMMON_STATUS0. */
	struct sm8750_llcc_plan bad_banks = sm8750_llcc_plan_island1(0x06000000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(bad_banks.status == SM8750_LLCC_PLAN_BAD_BANKS);

	/* Pre-v6 / unmapped LLCC HW_INFO. */
	struct sm8750_llcc_plan bad_hw = sm8750_llcc_plan_island1(0xffffffffu, 4u << 28, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
	assert(bad_hw.status == SM8750_LLCC_PLAN_BAD_HW);
}

int
main(void)
{
	test_already_reserved();
	test_bank_count_not_hardcoded_4();
	test_sm8850_slice_passes_the_gate();
	test_refuse_cases();
	puts("test_llcc_island: OK");
	return 0;
}
