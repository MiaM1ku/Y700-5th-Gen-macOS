// SPDX-License-Identifier: APSL-2.0
// Host test for the storage's vote on cx.lvl: 0 asleep, NOM again at every wake (sm8750_rpmh.h).

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sm8750_rpmh.h"

#define CX 0x30000u
#define MX 0x30010u

struct cmddb {
	struct sm8750_cmddb_header hdr;
	struct sm8750_cmddb_entry  arcs[2];
	uint16_t                  levels[2][20];
};

/* cmd-db's lists on a TB323FU, padded with zeros. */
static const uint16_t cx_levels[20] = { 0u, 16u, 56u, 64u, 128u, 192u, 256u, 320u, 384u, 416u, 432u, 448u, 480u };
static const uint16_t mx_levels[20] = { 0u, 16u, 56u, 64u, 128u, 192u, 256u, 320u, 384u, 416u, 448u, 452u, 456u };

static uint32_t
word(const struct sm8750_rpmh_tcs_batch batches[2], uint32_t addr)
{
	for (uint32_t b = 0; b < 2u; b++) {
		for (uint32_t c = 0; c < batches[b].count; c++) {
			if (batches[b].cmds[c].addr == addr) {
				return batches[b].cmds[c].data;
			}
		}
	}
	return UINT32_MAX;
}

static void
seed(struct sm8750_rpmh_cache *cache, const uint16_t cx[20], uint16_t len)
{
	static struct cmddb db;
	static const uint8_t magic[4] = { 0xdbu, 0x30u, 0x03u, 0x0cu };
	memset(&db, 0, sizeof(db));
	memset(cache, 0, sizeof(*cache));
	db.hdr.version = 1u;
	memcpy(db.hdr.magic, magic, sizeof(magic));
	db.hdr.header[0].slv_id = SM8750_CMD_DB_SLV_ARC;
	db.hdr.header[0].header_offset = (uint16_t)(offsetof(struct cmddb, arcs) - sizeof(struct sm8750_cmddb_header));
	db.hdr.header[0].data_offset = (uint16_t)(offsetof(struct cmddb, levels) - sizeof(struct sm8750_cmddb_header));
	db.hdr.header[0].cnt = 2u;
	memcpy(db.arcs[0].id, "cx.lvl", 6);
	db.arcs[0].addr = CX;
	db.arcs[0].len = len;
	memcpy(db.levels[0], cx, sizeof(db.levels[0]));
	memcpy(db.arcs[1].id, "mx.lvl", 6);
	db.arcs[1].addr = MX;
	db.arcs[1].len = 40u;
	db.arcs[1].offset = 40u;
	memcpy(db.levels[1], mx_levels, sizeof(db.levels[1]));
	assert(sm8750_rpmh_seed_from_cmddb(cache, &db, sizeof(db)));
}

static uint32_t
wake_word(struct sm8750_rpmh_cache *cache, uint32_t addr)
{
	struct sm8750_rpmh_flush_plan plan;
	assert(sm8750_rpmh_plan_flush(cache, 16u, &plan) == KERN_SUCCESS);
	assert(word(plan.sleep, addr) == 0u);
	return word(plan.wake, addr);
}

int
main(void)
{
	static struct sm8750_rpmh_cache cache;

	seed(&cache, cx_levels, 40u);
	assert(wake_word(&cache, CX) == 6u);
	assert(wake_word(&cache, MX) == UINT32_MAX);            /* nobody's in Linux either: as before */
	assert(sm8750_rpmh_proxy_word(&cache, CX, UINT32_MAX) == 6u);   /* a proxy vote taken back leaves the storage's */
	assert(sm8750_rpmh_proxy_word(&cache, CX, 12u) == 12u);

	/* A word found in a TCS wins. */
	sm8750_rpmh_seed_tcs_slot(&cache, SM8750_RPMH_STATE_ACTIVE, CX, 7u);
	assert(wake_word(&cache, CX) == 7u);

	/* Between two levels the higher one; above all of them the last; no list, no vote. */
	static const uint16_t gap[20] = { 0u, 192u, 320u }, low[20] = { 0u, 64u, 128u };
	seed(&cache, gap, 40u);
	assert(wake_word(&cache, CX) == 2u);
	seed(&cache, low, 40u);
	assert(wake_word(&cache, CX) == 2u);
	seed(&cache, cx_levels, 0u);
	assert(wake_word(&cache, CX) == UINT32_MAX);

	puts("test_cx_vote_at_wake: OK");
	return 0;
}
