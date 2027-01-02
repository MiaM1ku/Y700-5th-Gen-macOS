// SPDX-License-Identifier: APSL-2.0
// Host test on sm8750_rpmh.h as the whole series leaves it: SM8850 holds no bus vote for the SoCCP in the SLEEP set.

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sm8750_rpmh.h"

/* A cmd-db with one BCM slave: header, entries, aux data (struct bcm_db: le32 unit, le16 width, u8 vcd). */
struct cmddb {
	struct sm8750_cmddb_header hdr;
	struct sm8750_cmddb_entry  bcms[8];
	uint8_t                    aux[64];
};

static void
set_bcm(struct cmddb *db, uint32_t i, const char *name, uint32_t addr, uint32_t unit, uint8_t width, uint8_t vcd)
{
	memcpy(db->bcms[i].id, name, strlen(name));
	db->bcms[i].addr = addr;
	db->bcms[i].len = 8u;
	db->bcms[i].offset = (uint16_t)(i * 8u);
	memcpy(&db->aux[i * 8u], &unit, sizeof(unit));
	db->aux[i * 8u + 4u] = width;
	db->aux[i * 8u + 6u] = vcd;
}

static uint32_t
word(const struct sm8750_rpmh_tcs_batch batches[2], uint32_t addr)
{
	for (uint32_t b = 0; b < 2u; b++) {
		for (uint32_t c = 0; c < batches[b].count; c++) {
			if (batches[b].cmds[c].addr == addr) {
				return batches[b].cmds[c].data & ~SM8750_BCM_COMMIT_BIT;
			}
		}
	}
	return UINT32_MAX;
}

static uint32_t emitted;

static void
emit_line(void *ctx, const char *line)
{
	(void)ctx;
	emitted++;
	assert(strstr(line, "SoCCP") == NULL);
}

int
main(void)
{
	static struct cmddb db;
	static struct sm8750_rpmh_cache cache;
	struct sm8750_rpmh_flush_plan plan;

	db.hdr.version = 1u;
	memcpy(db.hdr.magic, (const uint8_t[]){ 0xdbu, 0x30u, 0x03u, 0x0cu }, 4u);
	db.hdr.header[0].slv_id = SM8750_CMD_DB_SLV_BCM;
	db.hdr.header[0].header_offset = (uint16_t)(offsetof(struct cmddb, bcms) - sizeof(db.hdr));
	db.hdr.header[0].data_offset = (uint16_t)(offsetof(struct cmddb, aux) - sizeof(db.hdr));
	db.hdr.header[0].cnt = 8u;
	/* The path SN3, SN0, SH1, SH0, MC0, ACV, and two BCMs off it. */
	set_bcm(&db, 0u, "MC0", 0x50000u, 4800000u, 16u, 0u);
	set_bcm(&db, 1u, "SH0", 0x50004u, 4800000u, 64u, 1u);
	set_bcm(&db, 2u, "SH1", 0x50008u, 4800000u, 64u, 1u);
	set_bcm(&db, 3u, "SN0", 0x50010u, 530000u, 16u, 3u);
	set_bcm(&db, 4u, "SN2", 0x50018u, 530000u, 16u, 3u);
	set_bcm(&db, 5u, "SN3", 0x5001Cu, 530000u, 16u, 3u);
	set_bcm(&db, 6u, "MM0", 0x50028u, 4800000u, 32u, 4u);
	set_bcm(&db, 7u, "ACV", 0x50068u, 1u, 0u, 13u);
	assert(sm8750_rpmh_seed_from_cmddb(&cache, &db, sizeof(db)));
	assert(sm8750_rpmh_seed_boot_word(&cache, 0x50008u, 0x20000001u));
	assert(sm8750_rpmh_seed_boot_word(&cache, 0x50018u, 0x20004001u));
	assert(sm8750_rpmh_seed_boot_word(&cache, 0x50028u, 0x22e6109fu));

	/* The first suspend already, with nothing read from the SoCCP: the boot words are 0 asleep and back at the wake. */
	assert(sm8750_rpmh_plan_flush(&cache, 16u, &plan) == KERN_SUCCESS);
	assert(word(plan.sleep, 0x50008u) == 0u && word(plan.wake, 0x50008u) == 0x20000001u);
	assert(word(plan.sleep, 0x50018u) == 0u && word(plan.wake, 0x50018u) == 0x20004001u);
	assert(word(plan.sleep, 0x50028u) == 0u && word(plan.wake, 0x50028u) == 0x22e6109fu);
	/* The rest of the path: 0 asleep, nothing held for the SoCCP. */
	assert(word(plan.sleep, 0x50000u) == 0u && word(plan.sleep, 0x50004u) == 0u);
	assert(word(plan.sleep, 0x50010u) == 0u && word(plan.sleep, 0x5001Cu) == 0u);
	assert(word(plan.sleep, 0x50068u) == 0u);

	/* A driver's vote on the path is the awake value only. */
	assert(sm8750_rpmh_cache_update(&cache, SM8750_RPMH_STATE_ACTIVE, 0x5001Cu, SM8750_BCM_TCS_CMD(1u, 1u, 5u, 5u)));
	assert(sm8750_rpmh_plan_flush(&cache, 16u, &plan) == KERN_SUCCESS);
	assert(word(plan.sleep, 0x5001Cu) == 0u && word(plan.wake, 0x5001Cu) == SM8750_BCM_TCS_CMD(0u, 1u, 5u, 5u));

	sm8750_rpmh_emit_boot_votes(&cache, emit_line, NULL);
	assert(emitted == 2u);
	puts("test_no_soccp_vote_asleep: OK");
	return 0;
}
