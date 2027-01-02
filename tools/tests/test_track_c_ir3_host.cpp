// SPDX-License-Identifier: MIT
// Host unit & contract tests for Track C GPU Wave 4A — Mesa IR3 (mesa/0029..0034).
// Build & run:
//   g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/tests/test_track_c_ir3_host.cpp -o /tmp/test_track_c_ir3_host
//   /tmp/test_track_c_ir3_host [patch_dir]

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

void check_impl(bool cond, const char *expr, const char *file, int line) {
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", file, line, expr);
        ++g_failures;
    }
}

#define CHECK(cond) check_impl((cond), #cond, __FILE__, __LINE__)

// ---------------------------------------------------------------------------
// 1. Gen8 Delay-Slot Model & QCTDD10982019 Double-Pvtmem Sizing (Patch 0029)
// ---------------------------------------------------------------------------

struct DelaySlots {
    unsigned alu_to_alu;
    unsigned non_alu;
    unsigned cat3_src2_read;
};

DelaySlots model_delay_slots(unsigned gen, bool env_gen6_delays) {
    DelaySlots d{3, 6, 2};
    if (gen == 7 || (gen >= 8 && !env_gen6_delays)) {
        d.alu_to_alu = 2;
        d.non_alu = 5;
        d.cat3_src2_read = 1;
    }
    return d;
}

unsigned align_up(unsigned v, unsigned a) {
    return (v + a - 1u) & ~(a - 1u);
}

uint32_t model_pvtmem_size(uint32_t raw_bytes, unsigned gen, bool is_compute,
                           bool quirk_qctdd10982019, int env_override) {
    const unsigned fiber_align = gen >= 4 ? 512u : 128u;
    uint32_t sz = align_up(raw_bytes, fiber_align);
    if (sz > 0 && gen >= 8 && is_compute) {
        bool dbl = (env_override >= 0) ? (env_override != 0) : quirk_qctdd10982019;
        if (dbl && sz <= std::numeric_limits<uint32_t>::max() / 2u) {
            sz *= 2u;
        }
    }
    return sz;
}

uint64_t model_nm_pvtmem_total_bo(uint32_t pvtmem_bytes) {
    if (pvtmem_bytes == 0u) return 0ULL;
    uint32_t aligned = align_up(pvtmem_bytes, 512u);
    uint32_t per_item = 512u;
    while (per_item < aligned && per_item < (0xFFu << 9u)) {
        per_item <<= 1u;
    }
    uint64_t per_sp = (static_cast<uint64_t>(per_item) * 4096ULL + 4095ULL) & ~4095ULL;
    return 6ULL * per_sp;
}

void test_delay_slots_and_pvtmem() {
    // Gen6 baseline: {3, 6, 2}
    auto d6 = model_delay_slots(6, false);
    CHECK(d6.alu_to_alu == 3 && d6.non_alu == 6 && d6.cat3_src2_read == 2);

    // Gen7: always {2, 5, 1}
    auto d7 = model_delay_slots(7, true);
    CHECK(d7.alu_to_alu == 2 && d7.non_alu == 5 && d7.cat3_src2_read == 1);

    // Gen8 (Adreno 840) default: {2, 5, 1}; opt-out NM_IR3_A8XX_GEN6_DELAYS=1 -> {3, 6, 2}
    auto d8 = model_delay_slots(8, false);
    auto d8_fb = model_delay_slots(8, true);
    CHECK(d8.alu_to_alu == 2 && d8.non_alu == 5 && d8.cat3_src2_read == 1);
    CHECK(d8_fb.alu_to_alu == 3 && d8_fb.non_alu == 6 && d8_fb.cat3_src2_read == 2);

    // NOP savings on a dependent ALU->ALU->MAD(src2)->TEX sequence:
    // Gen6: 3 + 2 + 6 = 11 delay slots vs Gen8: 2 + 1 + 5 = 8 delay slots (27% fewer)
    unsigned slots_gen6 = d8_fb.alu_to_alu + d8_fb.cat3_src2_read + d8_fb.non_alu;
    unsigned slots_gen8 = d8.alu_to_alu + d8.cat3_src2_read + d8.non_alu;
    CHECK(slots_gen6 == 11 && slots_gen8 == 8 && slots_gen8 < slots_gen6);

    // QCTDD10982019 pvtmem sizing:
    // Zero spill stays zero regardless of quirk/override.
    CHECK(model_pvtmem_size(0, 8, true, true, -1) == 0u);
    CHECK(model_pvtmem_size(0, 8, true, false, 1) == 0u);
    // A830 (a8xx_gen1, quirk=true): compute doubles aligned pvtmem, FS unchanged.
    CHECK(model_pvtmem_size(128, 8, true, true, -1) == 1024u);
    CHECK(model_pvtmem_size(600, 8, true, true, -1) == 2048u);
    CHECK(model_pvtmem_size(128, 8, false, true, -1) == 512u);
    // A830 with NM_IR3_A8XX_DOUBLE_PVTMEM=0 rollback -> 1x.
    CHECK(model_pvtmem_size(128, 8, true, true, 0) == 512u);
    // A840 (a8xx_gen2, quirk=false): default 1x preserves 256 MiB BO cap on 6656 B spill.
    CHECK(model_pvtmem_size(6656, 8, true, false, -1) == 6656u);
    CHECK(model_pvtmem_size(6657, 8, true, false, -1) == 7168u);
    CHECK(model_nm_pvtmem_total_bo(model_pvtmem_size(6656, 8, true, false, -1)) == 192ULL << 20);
    // A840 with NM_IR3_A8XX_DOUBLE_PVTMEM=1 silicon test override -> 2x.
    CHECK(model_pvtmem_size(128, 8, true, false, 1) == 1024u);
    CHECK(model_pvtmem_size(1024, 8, true, false, 1) == 2048u);
}

// ---------------------------------------------------------------------------
// 2. Bary.f -> Kill Cycle-Safe DAG & Pressure-Aware (sy) Scheduler (Patch 0030)
// ---------------------------------------------------------------------------

struct DagNode {
    int id = 0;
    int block = 0;
    bool is_kill = false;
    bool is_baryf = false;
    bool unused = false;
    bool scheduled = false;
    bool null_node = false;
    unsigned visit_gen = 0;
    std::vector<int> edges; // from -> child (from must precede child)
};

bool dag_reaches(std::vector<DagNode> &nodes, int from, int to, unsigned gen) {
    if (from == to) return true;
    if (nodes[from].visit_gen == gen) return false;
    nodes[from].visit_gen = gen;
    for (int ch : nodes[from].edges) {
        if (dag_reaches(nodes, ch, to, gen)) return true;
    }
    return false;
}

bool model_add_kill_input_deps(std::vector<DagNode> &nodes, unsigned gpu_gen,
                               int &edges_added) {
    unsigned visit_gen = 0;
    for (auto &nd : nodes) nd.visit_gen = 0;
    bool error = false;
    edges_added = 0;

    for (auto &kn : nodes) {
        if (!kn.is_kill || kn.null_node) continue;
        for (auto &bn : nodes) {
            if (!bn.is_baryf) continue;
            if (bn.block != kn.block) {
                if (!bn.scheduled && gpu_gen < 5) error = true;
                continue;
            }
            if (bn.unused || bn.scheduled || bn.null_node) continue;
            ++visit_gen;
            if (dag_reaches(nodes, kn.id, bn.id, visit_gen)) {
                if (gpu_gen < 6) error = true;
                continue;
            }
            bn.edges.push_back(kn.id);
            ++edges_added;
        }
    }
    return !error;
}

int model_max_outstanding_sy(int live_half_units, bool pressure_sched) {
    if (!pressure_sched) return 8;
    unsigned live_vec4 = live_half_units > 0
                             ? (static_cast<unsigned>(live_half_units) + 7u) / 8u
                             : 0u;
    if (live_vec4 >= 28u) return 2;
    if (live_vec4 >= 18u) return 4;
    if (live_vec4 >= 13u) return 6;
    return 8;
}

bool model_use_look_past_fetch(int live_half_units, int remaining_tex,
                               bool pressure_sched) {
    unsigned live_vec4 = live_half_units > 0
                             ? (static_cast<unsigned>(live_half_units) + 7u) / 8u
                             : 0u;
    return !pressure_sched || live_vec4 >= 13u || remaining_tex >= 8;
}

void test_bary_kill_dag_and_pressure_sched() {
    // Case A: cross-block bary.f + kill -> allowed on gen >= 5, error on gen 4.
    {
        std::vector<DagNode> n(2);
        n[0] = {0, 0, true, false, false, false, false, 0, {}};
        n[1] = {1, 1, false, true, false, false, false, 0, {}};
        int added = 0;
        CHECK(model_add_kill_input_deps(n, 8, added) && added == 0);
        CHECK(!model_add_kill_input_deps(n, 4, added));
    }
    // Case B: same-block bary.f depends on kill (interpolateAtOffset after demote) ->
    // cycle skipped cleanly on gen 8 (zero cycle!), errors on gen 5.
    {
        std::vector<DagNode> n(3);
        n[0] = {0, 0, true, false, false, false, false, 0, {1}};  // kill -> atomic
        n[1] = {1, 0, false, false, false, false, false, 0, {2}}; // atomic -> bary.f
        n[2] = {2, 0, false, true, false, false, false, 0, {}};   // bary.f
        int added = 0;
        CHECK(model_add_kill_input_deps(n, 8, added) && added == 0);
        // Verify DAG stays acyclic: bary.f must NOT have edge back to kill.
        CHECK(n[2].edges.empty());
        CHECK(!model_add_kill_input_deps(n, 5, added));
    }
    // Case C: independent same-block bary.f + NULL/scheduled stale bary.f entries.
    {
        std::vector<DagNode> n(4);
        n[0] = {0, 0, true, false, false, false, false, 0, {}};
        n[1] = {1, 0, false, true, false, false, false, 0, {}}; // valid -> edge added
        n[2] = {2, 0, false, true, false, false, true, 0, {}};  // NULL node -> skipped
        n[3] = {3, 0, false, true, false, true, false, 0, {}};  // already scheduled -> skipped
        int added = 0;
        CHECK(model_add_kill_input_deps(n, 8, added) && added == 1);
        CHECK(n[1].edges.size() == 1 && n[1].edges[0] == 0);
        CHECK(n[2].edges.empty() && n[3].edges.empty());
    }
    // Pressure-aware (sy) throttling at A840 wave tiers (16 / 21 / 32 vec4s)
    CHECK(model_max_outstanding_sy(0, true) == 8);
    CHECK(model_max_outstanding_sy(12 * 8, true) == 8);
    CHECK(model_max_outstanding_sy(13 * 8, true) == 6);
    CHECK(model_max_outstanding_sy(17 * 8, true) == 6);
    CHECK(model_max_outstanding_sy(18 * 8, true) == 4);
    CHECK(model_max_outstanding_sy(27 * 8, true) == 4);
    CHECK(model_max_outstanding_sy(28 * 8, true) == 2);
    CHECK(model_max_outstanding_sy(40 * 8, true) == 2);
    // Rollback NM_IR3_A8XX_PRESSURE_SCHED=0 restores fixed 8
    CHECK(model_max_outstanding_sy(32 * 8, false) == 8);
    // Adaptive look-past-fetch: active for wide blurs (>= 8 tex) or pressure >= 13 vec4s,
    // disabled on low-pressure small shaders to avoid 85/11,179 spill regressions.
    CHECK(!model_use_look_past_fetch(8 * 8, 3, true));
    CHECK(model_use_look_past_fetch(8 * 8, 129, true));
    CHECK(model_use_look_past_fetch(14 * 8, 2, true));
    CHECK(model_use_look_past_fetch(4 * 8, 1, false));
}

// ---------------------------------------------------------------------------
// 3. A840 FS Occupancy Target & Merge-Set-Safe Spill Tracking (Patch 0033)
// ---------------------------------------------------------------------------

unsigned a840_reg_dependent_max_waves(bool is_fs, unsigned reg_count,
                                      bool double_threadsize) {
    if (!reg_count) return 32u;
    unsigned pairs = 128u / (reg_count * (double_threadsize ? 2u : 1u));
    if (is_fs && pairs > 1u) pairs &= ~1u; // has_fs_wave_pair_mode
    return pairs * 2u;                     // wave_granularity = 2
}

unsigned model_fs_target_full_pressure(unsigned pressure, unsigned limit,
                                       bool env_fs_occ) {
    unsigned reg_count = (pressure + 7u) / 8u;
    unsigned target = reg_count;
    unsigned reg_dep = a840_reg_dependent_max_waves(true, reg_count, false);
    unsigned target_waves = std::min(32u, reg_dep);

    constexpr unsigned fs_tier_vec4 = 128u / 4u; // 32
    if (env_fs_occ && reg_count > fs_tier_vec4 && reg_count <= fs_tier_vec4 + 8u) {
        return std::min(reg_count * 8u, limit);
    }
    while (target <= limit / 8u &&
           a840_reg_dependent_max_waves(true, target, false) >= target_waves) {
        ++target;
    }
    return (target - 1u) * 8u;
}

unsigned model_fs_spill_limit(unsigned max_pressure_full, unsigned min_pressure_full,
                              unsigned branchstack_waves, bool env_fs_occ) {
    unsigned limit_full = 384u; // 48 vec4s
    if (!env_fs_occ) return limit_full;
    unsigned reg_count = (max_pressure_full + 7u) / 8u;
    constexpr unsigned tier_vec4 = 32u;
    constexpr unsigned tier_limit = tier_vec4 * 8u; // 256
    if (reg_count > tier_vec4 && reg_count <= tier_vec4 + 8u &&
        max_pressure_full <= limit_full &&
        branchstack_waves >= a840_reg_dependent_max_waves(true, tier_vec4, false) &&
        min_pressure_full <= tier_limit) {
        return tier_limit;
    }
    return limit_full;
}

struct SimReg {
    unsigned name = 0;
    bool has_merge_set = false;
    unsigned spill_slot = ~0u;
    bool can_remat = false;
};

struct SimBlockSpill {
    bool visited = false;
    std::set<unsigned> live_out_regs; // in register file at exit
    std::vector<bool> spilled_bits;   // dedicated-slot residency at exit
};

bool has_dedicated_spill_slot(const SimReg &r) {
    return !r.has_merge_set && r.spill_slot != ~0u;
}

bool is_pred_spilled(const SimBlockSpill &st, const SimReg &r,
                     unsigned defs_count, bool track) {
    return track && has_dedicated_spill_slot(r) &&
           r.name < defs_count && r.name < st.spilled_bits.size() &&
           st.spilled_bits[r.name];
}

void test_fs_occupancy_and_spill_tracking() {
    // Exact A840 FS occupancy table with has_fs_wave_pair_mode
    CHECK(a840_reg_dependent_max_waves(true, 8, false) == 32u);
    CHECK(a840_reg_dependent_max_waves(true, 16, false) == 16u);
    CHECK(a840_reg_dependent_max_waves(true, 21, false) == 12u);
    CHECK(a840_reg_dependent_max_waves(true, 32, false) == 8u);
    CHECK(a840_reg_dependent_max_waves(true, 33, false) == 4u); // 2x cliff!
    CHECK(a840_reg_dependent_max_waves(true, 48, false) == 4u);

    // baldur_occupancy.c compatibility: low-pressure FS (8 half-regs) stays 64!
    CHECK(model_fs_target_full_pressure(8, 384, true) == 64u);
    CHECK(model_fs_target_full_pressure(256, 384, true) == 256u);

    // Cliff band 33..40 vec4s (264..320 half-regs):
    // 1) Pre-RA tightening lowers spill limit to 256 (32 vec4s -> 8 waves) when feasible
    CHECK(model_fs_spill_limit(36 * 8, 20 * 8, 32, true) == 256u);
    CHECK(model_fs_spill_limit(40 * 8, 32 * 8, 8, true) == 256u);
    // 2) Respects min_pressure > 256 (no spill assertion failure)
    CHECK(model_fs_spill_limit(36 * 8, 33 * 8, 32, true) == 384u);
    // 3) Respects branchstack cap < 8 waves
    CHECK(model_fs_spill_limit(36 * 8, 20 * 8, 4, true) == 384u);
    // 4) Above cliff band (> 40 vec4s) does not force aggressive spilling
    CHECK(model_fs_spill_limit(44 * 8, 20 * 8, 32, true) == 384u);
    // 5) Fallback target calculation caps 33..40 at reg_count instead of 48 vec4s
    CHECK(model_fs_target_full_pressure(35 * 8, 384, true) == 35u * 8u);
    // 6) Rollback NM_IR3_A8XX_FS_OCC=0 restores baseline 48 vec4s (384)
    CHECK(model_fs_spill_limit(36 * 8, 20 * 8, 32, false) == 384u);
    CHECK(model_fs_target_full_pressure(35 * 8, 384, false) == 384u);

    // Merge-set-safe per-block spill bitset propagation
    constexpr unsigned NDEFS = 8;
    SimReg r_plain{2, false, 16, false};
    SimReg r_merge{3, true, 32, false};   // merge_set -> NEVER tracked cross-block
    SimReg r_unspilled{4, false, ~0u, false};
    SimReg r_oob{99, false, 64, false};   // out-of-range def->name -> guarded!

    SimBlockSpill p0{true, {2, 3}, std::vector<bool>(NDEFS, false)};
    SimBlockSpill p1{true, {}, std::vector<bool>(NDEFS, false)}; // r_plain spilled on p1
    p0.spilled_bits[2] = true;
    p0.spilled_bits[3] = true; // even if marked, merge_set must reject

    CHECK(is_pred_spilled(p0, r_plain, NDEFS, true));
    CHECK(!is_pred_spilled(p0, r_merge, NDEFS, true));
    CHECK(!is_pred_spilled(p0, r_unspilled, NDEFS, true));
    CHECK(!is_pred_spilled(p0, r_oob, NDEFS, true));
    CHECK(!is_pred_spilled(p0, r_plain, NDEFS, false)); // NM_IR3_SPILL_TRACK=0

    // Multi-pred join: p0 has r_plain live+spilled, p1 has r_plain not live (spilled).
    auto all_preds_spilled = [&](const SimReg &r, const std::vector<SimBlockSpill> &preds) {
        if (!has_dedicated_spill_slot(r)) return false;
        for (const auto &p : preds) {
            if (!p.visited) return false;
            if (p.live_out_regs.count(r.name) && !is_pred_spilled(p, r, NDEFS, true))
                return false;
        }
        return true;
    };
    CHECK(all_preds_spilled(r_plain, {p0, p1}));
    CHECK(!all_preds_spilled(r_merge, {p0, p1}));
    // If p0 did NOT spill r_plain, join MUST NOT mark already_spilled!
    p0.spilled_bits[2] = false;
    CHECK(!all_preds_spilled(r_plain, {p0, p1}));
}

// ---------------------------------------------------------------------------
// 4. 64-Bit Division 32-bit Fast-Path + Tight Bit-Loop Oracle (Patch 0034)
// ---------------------------------------------------------------------------

int ufind_msb64(uint64_t x) {
    if (x == 0) return -1;
    return 63 - __builtin_clzll(x);
}

void sim_udiv64_mod64(uint64_t n, uint64_t d, uint64_t &q, uint64_t &r,
                      int &loop_iters) {
    loop_iters = 0;
    uint32_t n_lo = static_cast<uint32_t>(n);
    uint32_t n_hi = static_cast<uint32_t>(n >> 32);
    uint32_t d_lo = static_cast<uint32_t>(d);
    uint32_t d_hi = static_cast<uint32_t>(d >> 32);

    if ((n_hi | d_hi) == 0u) {
        // 32-bit fast path (guard d_lo==0 in host simulation to avoid SIGFPE)
        uint32_t q32 = (d_lo == 0u) ? 0xFFFFFFFFu : (n_lo / d_lo);
        q = q32;
        r = static_cast<uint32_t>(n_lo - q32 * d_lo);
        return;
    }

    int bit = ufind_msb64(n) - ufind_msb64(d);
    // Exact NIR u64 shl semantics when bit in [0..63] (undefined only when bit < 0,
    // in which case the loop breaks immediately before reading part!).
    uint64_t part = (bit >= 0 && bit < 64) ? (d << bit) : 0ULL;
    uint64_t rest = n;
    uint64_t quot = 0ULL;

    while (bit >= 0) {
        ++loop_iters;
        CHECK(loop_iters <= 65); // guaranteed bounded termination even for d == 0!
        bool fits = rest >= part;
        rest = fits ? (rest - part) : rest;
        quot = (quot << 1) | (fits ? 1ULL : 0ULL);
        part >>= 1;
        --bit;
    }
    q = quot;
    r = rest;
}

int64_t sim_idiv64(int64_t n, int64_t d) {
    bool neg = (n < 0) != (d < 0);
    uint64_t an = n < 0 ? (0ULL - static_cast<uint64_t>(n)) : static_cast<uint64_t>(n);
    uint64_t ad = d < 0 ? (0ULL - static_cast<uint64_t>(d)) : static_cast<uint64_t>(d);
    uint64_t q = 0, r = 0;
    int it = 0;
    sim_udiv64_mod64(an, ad, q, r, it);
    return neg ? static_cast<int64_t>(0ULL - q) : static_cast<int64_t>(q);
}

int64_t sim_irem64(int64_t n, int64_t d) {
    bool n_neg = n < 0;
    uint64_t an = n_neg ? (0ULL - static_cast<uint64_t>(n)) : static_cast<uint64_t>(n);
    uint64_t ad = d < 0 ? (0ULL - static_cast<uint64_t>(d)) : static_cast<uint64_t>(d);
    uint64_t q = 0, r = 0;
    int it = 0;
    sim_udiv64_mod64(an, ad, q, r, it);
    return n_neg ? static_cast<int64_t>(0ULL - r) : static_cast<int64_t>(r);
}

int64_t sim_imod64(int64_t n, int64_t d) {
    bool n_neg = n < 0;
    bool d_neg = d < 0;
    uint64_t an = n_neg ? (0ULL - static_cast<uint64_t>(n)) : static_cast<uint64_t>(n);
    uint64_t ad = d_neg ? (0ULL - static_cast<uint64_t>(d)) : static_cast<uint64_t>(d);
    uint64_t q = 0, r = 0;
    int it = 0;
    sim_udiv64_mod64(an, ad, q, r, it);
    int64_t rem = n_neg ? static_cast<int64_t>(0ULL - r) : static_cast<int64_t>(r);
    if (r == 0) return 0;
    return (n_neg == d_neg) ? rem : static_cast<int64_t>(static_cast<uint64_t>(rem) + static_cast<uint64_t>(d));
}

void test_int64_div_and_atomic64_shift() {
    // 32-bit fast path executes 0 loop iterations
    uint64_t q = 0, r = 0;
    int it = -1;
    sim_udiv64_mod64(5, 3, q, r, it);
    CHECK(q == 1 && r == 2 && it == 0);
    sim_udiv64_mod64(0xFFFFFFFFULL, 7ULL, q, r, it);
    CHECK(q == (0xFFFFFFFFULL / 7ULL) && r == (0xFFFFFFFFULL % 7ULL) && it == 0);

    // d == 0 termination check (must terminate in <= 65 steps!)
    sim_udiv64_mod64(1ULL << 40, 0ULL, q, r, it);
    CHECK(it > 0 && it <= 65);

    // Corner-case matrix
    const std::array<uint64_t, 14> vals = {
        0ULL, 1ULL, 2ULL, 3ULL, 7ULL, 0x7FFFFFFFULL, 0x80000000ULL,
        0xFFFFFFFFULL, 0x100000000ULL, 0x100000001ULL, 0x123456789ABCDEF0ULL,
        0x7FFFFFFFFFFFFFFFULL, 0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL};

    for (uint64_t n : vals) {
        for (uint64_t d : vals) {
            if (d == 0) continue;
            sim_udiv64_mod64(n, d, q, r, it);
            CHECK(q == n / d);
            CHECK(r == n % d);
        }
    }

    // Signed idiv / irem / imod corner cases (excluding INT64_MIN / -1 UB)
    const std::array<int64_t, 11> svals = {
        0, 1, -1, 7, -7, 0x7FFFFFFFLL, -0x80000000LL,
        0x100000003LL, -0x100000003LL,
        std::numeric_limits<int64_t>::max(),
        std::numeric_limits<int64_t>::min()};
    for (int64_t n : svals) {
        for (int64_t d : svals) {
            if (d == 0 || (n == std::numeric_limits<int64_t>::min() && d == -1)) continue;
            CHECK(sim_idiv64(n, d) == n / d);
            CHECK(sim_irem64(n, d) == n % d);
            int64_t expected_imod = n % d;
            if (expected_imod != 0 && ((n < 0) != (d < 0))) expected_imod += d;
            CHECK(sim_imod64(n, d) == expected_imod);
        }
    }

    // Deterministic xorshift64 fuzz (4096 random 64-bit divisions)
    uint64_t st = 0xA840B41D05202701ULL;
    auto next_u64 = [&]() {
        st ^= st << 13;
        st ^= st >> 7;
        st ^= st << 17;
        return st;
    };
    for (int k = 0; k < 4096; ++k) {
        uint64_t n = next_u64();
        uint64_t d = next_u64() >> (k % 60);
        if (d == 0) d = 1;
        sim_udiv64_mod64(n, d, q, r, it);
        CHECK(q == n / d && r == n % d);
    }

    // Gen8 64-bit SSBO atomic offset shift model (ir3_nir_lower_io_offsets.c)
    auto atomic64_shift = [](unsigned gen, bool env_shift) {
        return (gen == 7 || (gen >= 8 && env_shift)) ? 1 : 2;
    };
    CHECK(atomic64_shift(6, true) == 2);
    CHECK(atomic64_shift(7, false) == 1);
    CHECK(atomic64_shift(8, true) == 1);
    CHECK(atomic64_shift(8, false) == 2);
}

// ---------------------------------------------------------------------------
// 5. Structural & Contract Verification of All 6 Patch Files (mesa/0029..0034)
// ---------------------------------------------------------------------------

bool parse_hunk_header(const std::string &line, int &old_cnt, int &new_cnt) {
    // Format: @@ -a,b +c,d @@ ...  (b or d omitted means 1)
    if (line.rfind("@@ -", 0) != 0) return false;
    auto sp1 = line.find(' ', 4);
    if (sp1 == std::string::npos || line.compare(sp1, 2, " +") != 0) return false;
    auto sp2 = line.find(" @@", sp1 + 2);
    if (sp2 == std::string::npos) return false;

    auto parse_cnt = [](const std::string &tok) -> std::optional<int> {
        auto comma = tok.find(',');
        if (comma == std::string::npos) return 1;
        try {
            return std::stoi(tok.substr(comma + 1));
        } catch (...) {
            return std::nullopt;
        }
    };
    auto oc = parse_cnt(line.substr(4, sp1 - 4));
    auto nc = parse_cnt(line.substr(sp1 + 2, sp2 - (sp1 + 2)));
    if (!oc || !nc) return false;
    old_cnt = *oc;
    new_cnt = *nc;
    return true;
}

void test_patch_files(const fs::path &patch_dir) {
    const std::set<std::string> allowed_mesa_files = {
        "src/freedreno/ir3/ir3_compiler.c",
        "src/freedreno/ir3/ir3_sched.c",
        "src/freedreno/ir3/ir3_nir_opt_preamble.c",
        "src/freedreno/ir3/ir3_compiler_nir.c",
        "src/freedreno/ir3/ir3_ra.c",
        "src/freedreno/ir3/ir3_spill.c",
        "src/freedreno/ir3/ir3_nir.c",
        "src/freedreno/ir3/ir3_nir_lower_io_offsets.c",
    };

    struct PatchExpect {
        const char *filename;
        std::vector<const char *> required_tokens;
    };
    const std::vector<PatchExpect> expected = {
        {"0029-ir3-a8xx-delay-slots-and-pvtmem-erratum.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_A8XX_GEN6_DELAYS",
          "NM_IR3_A8XX_DOUBLE_PVTMEM",
          "QCTDD10982019"}},
        {"0030-ir3-bary-kill-dag-and-pressure-sched.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_A8XX_PRESSURE_SCHED",
          "max_outstanding_sy"}},
        {"0031-ir3-global-load-preamble-hoist.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_NO_GLOBAL_PREAMBLE",
          "promote_reorderable_load_global_cb"}},
        {"0032-ir3-reorder-read-barrier-and-predication.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_NO_REORDER_BARRIER",
          "NM_IR3_NO_LOCAL_PRED_FIX",
          "ir3_CMPS_U"}},
        {"0033-ir3-a8xx-fs-occupancy-and-spill-tracking.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_A8XX_FS_OCC",
          "NM_IR3_SPILL_TRACK",
          "has_dedicated_spill_slot"}},
        {"0034-ir3-int64-div-loop-and-late-load-opt.patch",
         {"SPDX-License-Identifier: MIT",
          "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
          "NM_IR3_INT64_LOOP",
          "NM_IR3_LATE_LOAD_OPT",
          "NM_IR3_A8XX_ATOMIC64_SHIFT",
          "ir3_nir_lower_int64_div"}},
    };

    std::set<std::string> touched_all;
    for (const auto &exp : expected) {
        fs::path p = patch_dir / exp.filename;
        CHECK(fs::is_regular_file(p));
        std::ifstream in(p);
        CHECK(in.is_open());
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string content = ss.str();

        for (const char *tok : exp.required_tokens) {
            CHECK(content.find(tok) != std::string::npos);
        }

        // Parse unified diff paths and validate every hunk line count
        std::istringstream ls(content);
        std::string line;
        int hunks = 0;
        bool in_hunk = false;
        int expect_old = 0, expect_new = 0;
        int seen_old = 0, seen_new = 0;

        auto finish_hunk = [&]() {
            if (in_hunk) {
                CHECK(seen_old == expect_old);
                CHECK(seen_new == expect_new);
                in_hunk = false;
            }
        };

        while (std::getline(ls, line)) {
            if (line.rfind("diff --git ", 0) == 0) {
                finish_hunk();
                CHECK(line.find(" a/src/freedreno/ir3/") != std::string::npos);
                CHECK(line.find(" b/src/freedreno/ir3/") != std::string::npos);
                continue;
            }
            if (line.rfind("--- a/", 0) == 0) {
                finish_hunk();
                std::string rel = line.substr(6);
                CHECK(rel.rfind("src/freedreno/", 0) == 0);
                CHECK(allowed_mesa_files.count(rel) == 1);
                touched_all.insert(rel);
                continue;
            }
            if (line.rfind("+++ b/", 0) == 0) {
                std::string rel = line.substr(6);
                CHECK(rel.rfind("src/freedreno/", 0) == 0);
                CHECK(allowed_mesa_files.count(rel) == 1);
                continue;
            }
            if (line.rfind("@@ -", 0) == 0) {
                finish_hunk();
                CHECK(parse_hunk_header(line, expect_old, expect_new));
                seen_old = seen_new = 0;
                in_hunk = true;
                ++hunks;
                continue;
            }
            if (in_hunk) {
                if (line.empty()) {
                    ++seen_old;
                    ++seen_new;
                } else if (line[0] == ' ') {
                    ++seen_old;
                    ++seen_new;
                } else if (line[0] == '-') {
                    ++seen_old;
                } else if (line[0] == '+') {
                    ++seen_new;
                } else if (line[0] == '\\') {
                    // "\ No newline at end of file"
                } else {
                    finish_hunk();
                }
                if (in_hunk && seen_old == expect_old && seen_new == expect_new) {
                    finish_hunk();
                }
            }
        }
        finish_hunk();
        CHECK(hunks > 0);
    }

    // Confirm all 8 exclusive Mesa source files are covered by 0029..0034.
    CHECK(touched_all == allowed_mesa_files);
}

} // namespace

int main(int argc, char **argv) {
    fs::path patch_dir = "patches/nativemetal/mesa";
    if (argc >= 2) {
        patch_dir = argv[1];
    }

    test_delay_slots_and_pvtmem();
    test_bary_kill_dag_and_pressure_sched();
    test_fs_occupancy_and_spill_tracking();
    test_int64_div_and_atomic64_shift();
    test_patch_files(patch_dir);

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d/%d checks failed.\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: track_c_gpu_ir3 host tests (%d checks passed, 0 failed).\n", g_checks);
    return 0;
}
