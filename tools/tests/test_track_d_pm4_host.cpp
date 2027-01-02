// SPDX-License-Identifier: MIT
// Track D (Wave 4B) Host Unit Test Suite — Patches 0037..0041
// Target: Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur / Adreno 840 Gen8)
//
// Linux (g++) and macOS (clang++) compatible. Links directly against the real nm/
// Gen7 (pm4-a740) and Gen8 (pm4-a8xx) PM4 emitters and UBWC 4.0 layout engine.
// Each env-var test runs inside an isolated fork() child so process-local static
// getenv() caches are freshly initialized per test case.
//
/*
 * Build & run example:
 *   NM=/srv/build/users/shp/y700-master-opt/nm_work/track_d_gpu_pm4/nm
 *   g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror \
 *     -fsanitize=address,undefined \
 *     -I"$NM/schema/include" \
 *     -I"$NM/cpp/pm4-a740/include" \
 *     -I"$NM/cpp/pm4-a8xx/include" \
 *     -I"$NM/cpp/pm4-a830/include" \
 *     -I"$NM/cpp/pm4-a740/third_party/mesa-registers/generated" \
 *     tools/tests/test_track_d_pm4_host.cpp \
 *     "$NM/cpp/pm4-a740/src/"{ib_writer,sysmem_3d,gmem_a740,emitter,descriptors_a740,ubwc_a740}.cpp \
 *     "$NM/cpp/pm4-a8xx/src/"{ib_writer_a8xx,sysmem_3d_a8xx,gmem_a8xx,emitter_a8xx,descriptors_a8xx}.cpp \
 *     "$NM/cpp/pm4-a830/src/descriptors_a830.cpp" \
 *     -o /tmp/test_track_d_pm4_host && /tmp/test_track_d_pm4_host
 */

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a740/gmem_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/mesa_a740_regs.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"
#include "pm4_a8xx/pm4_a8xx_cabi.h"

extern "C" const char *nm_pm4_a740_last_error_detail(void);
extern "C" const char *nm_pm4_a8xx_last_error_detail(void);

namespace {

int g_fail = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);          \
            std::fprintf(stderr, __VA_ARGS__);                                 \
            std::fprintf(stderr, "\n");                                        \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

constexpr uint64_t kAsGen = 9ULL;
constexpr uint32_t kA840 = NM_ADRENO840_CHIP_ID;
constexpr uint32_t kA830 = NM_ADRENO830_CHIP_ID;
constexpr uint32_t kA740 = NM_ADRENO740_CHIP_ID;
constexpr uint32_t kA750 = NM_ADRENO750_CHIP_ID;

constexpr uint64_t kVsVa = 0x0000000118000000ULL;
constexpr uint64_t kFsVa = 0x0000000118100000ULL;
constexpr uint64_t kCsVa = 0x0000000118200000ULL;
constexpr uint64_t kColorVa = 0x0000000120000000ULL;
constexpr uint64_t kDepthVa = 0x0000000124000000ULL;
constexpr uint64_t kLrzVa = 0x0000000128000000ULL;
constexpr uint64_t kVscVa = 0x0000000130000000ULL;
constexpr uint64_t kSrcBufVa = 0x0000000140000000ULL;
constexpr uint64_t kDstBufVa = 0x0000000148000000ULL;

bool run_forked(const char *name,
                const std::vector<std::pair<const char *, const char *>> &env_overrides,
                const std::function<void()> &fn) {
    std::fflush(stdout);
    std::fflush(stderr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        std::fprintf(stderr, "FAIL: fork() failed for %s\n", name);
        ++g_fail;
        return false;
    }
    if (pid == 0) {
        g_fail = 0;
        for (const auto &kv : env_overrides) {
            if (kv.second == nullptr) {
                ::unsetenv(kv.first);
            } else {
                ::setenv(kv.first, kv.second, 1);
            }
        }
        fn();
        std::fflush(stdout);
        std::fflush(stderr);
        ::_exit(g_fail == 0 ? 0 : 1);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
    }
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        std::fprintf(stderr, "FAIL: forked test '%s' exited with status=%d\n", name, status);
        ++g_fail;
    } else {
        std::printf("PASS: %s\n", name);
    }
    return ok;
}

NmResourceDescriptor make_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t size,
                              uint16_t fmt = NM_FMT_NONE, uint32_t w = 0, uint32_t h = 0,
                              uint32_t stride = 0, uint16_t layout = NM_LAYOUT_LINEAR) {
    NmResourceDescriptor d{};
    d.token.id = id;
    d.token.generation = 1;
    d.token.kind = kind;
    d.gpu_addr.va = va;
    d.gpu_addr.address_space_generation = kAsGen;
    d.gpu_addr.size_bytes = size;
    d.gpu_addr.align_bytes = 4096;
    d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    d.visibility.cpu_access_mask = 3;
    d.visibility.gpu_access_mask = 3;
    d.pixel_format = fmt;
    d.layout = layout;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

std::vector<uint8_t> build_batch(const std::vector<NmCommandRecord> &cmds,
                                 const std::vector<NmResourceDescriptor> &ress,
                                 const std::vector<NmRelocEntry> &rels,
                                 const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1;
    hdr.backend_kind = NM_BACKEND_LINUX_MSM;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING | NM_BATCH_FLAG_ALLOW_UBWC;
    hdr.address_space_generation = kAsGen;
    hdr.batch_id = 41;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());
    hdr.reloc_count = static_cast<uint32_t>(rels.size());
    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;
    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;
    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;
    hdr.fences_offset = off;
    hdr.fences_bytes = 0;
    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(off, 0u);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!rels.empty()) std::memcpy(out.data() + hdr.relocs_offset, rels.data(), hdr.relocs_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    const uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

uint32_t push_pod(std::vector<uint8_t> &buf, const void *ptr, size_t n) {
    const uint32_t off = static_cast<uint32_t>(buf.size());
    buf.resize(off + n);
    std::memcpy(buf.data() + off, ptr, n);
    return off;
}

NmPm4EmitConfig live_cfg(uint32_t chip_id, uint32_t vsc_bytes = 8u * 1024u * 1024u) {
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 1000000u;
    cfg.max_bo_refs_per_ib = 65536u;
    cfg.max_relocs_per_ib = 1048576u;
    cfg.max_segments = 128u;
    cfg.chip_id = chip_id;
    cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2;
    if (vsc_bytes > 0u) {
        cfg.vsc_bo_va = kVscVa;
        cfg.vsc_bo_bytes = vsc_bytes;
    }
    return cfg;
}

struct PipePayloadBundle {
    NmRenderPipelinePayload pl{};
    NmRenderPipelineMrtExtPayload mrt{};
    NmRenderPipelineLinkageExtPayload link{};
    NmRenderPipelineExt2Payload ext2{};
};

PipePayloadBundle make_base_pipe(uint16_t mrt0_fmt = NM_FMT_BGRA8_UNORM, bool blend = false) {
    PipePayloadBundle p{};
    p.pl.vs_va = kVsVa;
    p.pl.fs_va = kFsVa;
    p.pl.vs_instrlen = 2;
    p.pl.fs_instrlen = 2;
    p.pl.vs_full_regs = 4;
    p.pl.fs_full_regs = 4;
    p.pl.color_write_mask = 0xFu;
    p.pl.sample_count = 1;
    p.pl.mrt0_format = mrt0_fmt;
    p.pl.ps_output_regid = 0x20u;
    p.pl.blend_enable = blend ? 1u : 0u;
    p.pl.src_rgb_factor = 4u;
    p.pl.dst_rgb_factor = 5u;
    p.pl.src_alpha_factor = 4u;
    p.pl.dst_alpha_factor = 5u;
    p.mrt.mrt_count = (mrt0_fmt != NM_FMT_NONE) ? 1u : 0u;
    p.mrt.fs_depth_regid = 0xFCu;
    p.mrt.fs_smask_regid = 0xFCu;
    for (int i = 0; i < 8; ++i) {
        p.mrt.mrts[i].pixel_format = NM_FMT_NONE;
        p.mrt.mrts[i].ps_output_regid = 0xFCu;
    }
    if (mrt0_fmt != NM_FMT_NONE) {
        p.mrt.mrts[0].pixel_format = mrt0_fmt;
        p.mrt.mrts[0].color_write_mask = 0xFu;
        p.mrt.mrts[0].ps_output_regid = 0x20u;
        p.mrt.mrts[0].blend_enable = blend ? 1u : 0u;
        p.mrt.mrts[0].src_rgb_factor = 4u;
        p.mrt.mrts[0].dst_rgb_factor = 5u;
        p.mrt.mrts[0].src_alpha_factor = 4u;
        p.mrt.mrts[0].dst_alpha_factor = 5u;
    }
    p.link.layer_loc = 0xFCu;
    p.link.viewport_loc = 0xFCu;
    p.link.primid_loc = 0xFCu;
    p.link.viewid_loc = 0xFCu;
    p.link.fs_face_regid = 0xFCu;
    p.link.fs_sample_id_regid = 0xFCu;
    p.link.fs_sample_mask_in_regid = 0xFCu;
    p.link.fs_coord_xy_regid = 0xFCu;
    p.link.fs_coord_zw_regid = 0xFCu;
    p.link.fs_stencilref_regid = 0xFCu;
    for (int i = 0; i < 7; ++i) p.link.fs_ij_regid[i] = 0xFCu;
    return p;
}

uint32_t push_pipe_bundle(std::vector<uint8_t> &pay, const PipePayloadBundle &p, uint32_t &sz_out) {
    const uint32_t off = push_pod(pay, &p.pl, sizeof(p.pl));
    push_pod(pay, &p.mrt, sizeof(p.mrt));
    push_pod(pay, &p.link, sizeof(p.link));
    push_pod(pay, &p.ext2, sizeof(p.ext2));
    sz_out = static_cast<uint32_t>(pay.size()) - off;
    return off;
}

struct DecodedEvent {
    bool is_pkt7 = false;
    uint32_t word_idx = 0;
    uint32_t opcode = 0;
    uint32_t cnt = 0;
    std::vector<uint32_t> payload;
    // For register writes (from PKT4 or CP_CONTEXT_REG_BUNCH)
    uint32_t reg = 0;
    uint32_t val = 0;
};

std::vector<DecodedEvent> decode_stream(const uint32_t *words, uint32_t count) {
    std::vector<DecodedEvent> out;
    for (uint32_t i = 0; i < count;) {
        const uint32_t w = words[i];
        const uint32_t type = w >> 28u;
        if (type == 4u) {
            const uint32_t reg_base = (w >> 8u) & 0x3FFFFu;
            const uint32_t cnt = w & 0x7Fu;
            for (uint32_t k = 0; k < cnt && (i + 1u + k) < count; ++k) {
                DecodedEvent ev{};
                ev.is_pkt7 = false;
                ev.word_idx = i + 1u + k;
                ev.reg = reg_base + k;
                ev.val = words[i + 1u + k];
                out.push_back(ev);
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t op = (w >> 16u) & 0x7Fu;
            const uint32_t cnt = w & 0x3FFFu;
            DecodedEvent ev{};
            ev.is_pkt7 = true;
            ev.word_idx = i;
            ev.opcode = op;
            ev.cnt = cnt;
            for (uint32_t k = 0; k < cnt && (i + 1u + k) < count; ++k) {
                ev.payload.push_back(words[i + 1u + k]);
            }
            out.push_back(ev);
            if (op == CP_CONTEXT_REG_BUNCH) {
                for (uint32_t k = 0; k + 1u < ev.payload.size(); k += 2u) {
                    DecodedEvent rev{};
                    rev.is_pkt7 = false;
                    rev.word_idx = i + 1u + k;
                    rev.reg = ev.payload[k];
                    rev.val = ev.payload[k + 1u];
                    out.push_back(rev);
                }
            }
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return out;
}

struct EmitOut {
    NmEmitStatus st = NM_EMIT_OK;
    std::vector<uint32_t> words;
    std::vector<uint32_t> ib2_words;
    NmPm4PassEmitStats stats{};
};

EmitOut emit_batch_for(uint32_t chip_id, const std::vector<uint8_t> &batch,
                       const NmPm4EmitConfig &cfg) {
    EmitOut res{};
    NmPm4SegmentedResult r{};
    if (chip_id == kA840 || chip_id == kA830) {
        nm_pm4_a8xx_reset_pass_emit_stats();
        res.st = nm_pm4_a8xx_emit_batch_inprocess(batch.data(), batch.size(), kAsGen, &cfg, &r);
        if (res.st == NM_EMIT_OK) {
            res.words.assign(r.words, r.words + r.word_count);
            if (r.ib2_words && r.ib2_word_count) {
                res.ib2_words.assign(r.ib2_words, r.ib2_words + r.ib2_word_count);
            }
            nm_pm4_a8xx_get_pass_emit_stats(&res.stats);
        }
        nm_pm4_a8xx_result_free(&r);
    } else {
        nm_pm4_a740_reset_pass_emit_stats();
        res.st = nm_pm4_a740_emit_batch_inprocess(batch.data(), batch.size(), kAsGen, &cfg, &r);
        if (res.st == NM_EMIT_OK) {
            res.words.assign(r.words, r.words + r.word_count);
            if (r.ib2_words && r.ib2_word_count) {
                res.ib2_words.assign(r.ib2_words, r.ib2_words + r.ib2_word_count);
            }
            nm_pm4_a740_get_pass_emit_stats(&res.stats);
        }
        nm_pm4_a740_result_free(&r);
    }
    return res;
}

std::vector<uint8_t> make_simple_rp_batch(uint32_t w, uint32_t h,
                                          uint16_t color_fmt,
                                          uint32_t color_load,
                                          uint32_t color_store,
                                          bool has_depth,
                                          uint32_t depth_load,
                                          uint32_t depth_store,
                                          uint32_t draws,
                                          bool blend,
                                          bool scissored,
                                          bool prefer_gmem = true,
                                          uint32_t mrt_count = 1u,
                                          uint32_t alias_rt_ext2 = 0u,
                                          uint32_t repeat_passes = 1u,
                                          bool depth_linear = false) {
    std::vector<NmResourceDescriptor> ress;
    ress.push_back(make_res(1, NM_RES_SHADER_BINARY, kVsVa, 4096));
    ress.push_back(make_res(2, NM_RES_SHADER_BINARY, kFsVa, 4096));
    uint32_t col_res_start = 2;
    const uint32_t eff_mrt = (color_fmt != NM_FMT_NONE) ? mrt_count : 0u;
    const uint32_t bpp = (color_fmt == NM_FMT_RGBA16_FLOAT) ? 8u : 4u;
    const uint32_t stride = ((w * bpp) + 255u) & ~255u;
    const uint64_t col_sz = static_cast<uint64_t>(stride) * ((h + 31u) & ~31u);
    for (uint32_t m = 0; m < eff_mrt; ++m) {
        ress.push_back(make_res(10 + m, NM_RES_TEXTURE_2D,
                                kColorVa + static_cast<uint64_t>(m) * 0x01000000ULL,
                                std::max<uint64_t>(col_sz, 4096ULL),
                                color_fmt, w, h, stride, NM_LAYOUT_LINEAR));
    }
    uint32_t depth_res_idx = UINT32_MAX;
    const uint32_t d_stride = ((w * 4u) + 255u) & ~255u;
    const uint64_t d_sz = static_cast<uint64_t>(d_stride) * ((h + 63u) & ~63u);
    if (has_depth) {
        depth_res_idx = static_cast<uint32_t>(ress.size());
        ress.push_back(make_res(50, NM_RES_TEXTURE_2D, kDepthVa,
                                std::max<uint64_t>(d_sz, 4096ULL),
                                NM_FMT_DEPTH32_FLOAT, w, h, d_stride,
                                depth_linear ? NM_LAYOUT_LINEAR : NM_LAYOUT_TILED_6_3));
    }

    std::vector<uint8_t> pay;
    std::vector<NmCommandRecord> cmds;
    for (uint32_t pass = 0; pass < repeat_passes; ++pass) {
        NmRenderPassBeginPayload rp{};
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 1u;
        rp.render_mode = prefer_gmem ? NM_RENDER_MODE_GMEM : NM_RENDER_MODE_SYSMEM;
        rp.color_count = eff_mrt;
        for (uint32_t m = 0; m < rp.color_count; ++m) {
            auto &c = rp.colors[m];
            c.va = kColorVa + static_cast<uint64_t>(m) * 0x01000000ULL;
            c.size_bytes = std::max<uint64_t>(col_sz, 4096ULL);
            c.width = w;
            c.height = h;
            c.stride_bytes = stride;
            c.pixel_format = color_fmt;
            c.layout = NM_LAYOUT_LINEAR;
            c.load_action = color_load;
            c.store_action = color_store;
            c.clear_value[0] = 0x3F000000u;
        }
        if (has_depth) {
            rp.has_depth_stencil = 1u;
            rp.depth_stencil.va = kDepthVa;
            rp.depth_stencil.size_bytes = std::max<uint64_t>(d_sz, 4096ULL);
            rp.depth_stencil.width = w;
            rp.depth_stencil.height = h;
            rp.depth_stencil.stride_bytes = d_stride;
            rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
            rp.depth_stencil.layout = depth_linear ? NM_LAYOUT_LINEAR : NM_LAYOUT_TILED_6_3;
            rp.depth_stencil.load_action = depth_load;
            rp.depth_stencil.store_action = depth_store;
            rp.depth_stencil.clear_value[0] = 0x3F800000u;
        }
        const uint32_t rp_off = push_pod(pay, &rp, sizeof(rp));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bp.inline_args[0] = pass + 1u;
        bp.inline_args[1] = 1u; // unsplittable
        bp.inline_args[2] = 0u;
        bp.resource_start = col_res_start;
        bp.resource_count = rp.color_count + (has_depth ? 1u : 0u);
        bp.payload_offset = rp_off;
        bp.payload_bytes = sizeof(rp);
        cmds.push_back(bp);

        if (draws > 0u) {
            PipePayloadBundle pb = make_base_pipe(color_fmt, blend);
            pb.mrt.mrt_count = rp.color_count;
            for (uint32_t m = 0; m < rp.color_count; ++m) {
                pb.mrt.mrts[m].pixel_format = color_fmt;
                pb.mrt.mrts[m].color_write_mask = 0xFu;
                pb.mrt.mrts[m].ps_output_regid = 0x20u + m * 4u;
                pb.mrt.mrts[m].blend_enable = blend ? 1u : 0u;
                pb.mrt.mrts[m].src_rgb_factor = 4u;
                pb.mrt.mrts[m].dst_rgb_factor = 5u;
                pb.mrt.mrts[m].src_alpha_factor = 4u;
                pb.mrt.mrts[m].dst_alpha_factor = 5u;
            }
            pb.ext2.reserved0 = alias_rt_ext2;
            uint32_t p_sz = 0;
            const uint32_t p_off = push_pipe_bundle(pay, pb, p_sz);
            NmCommandRecord bind{};
            bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
            bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            bind.resource_start = 0;
            bind.resource_count = 2;
            bind.payload_offset = p_off;
            bind.payload_bytes = p_sz;
            cmds.push_back(bind);

            if (scissored) {
                NmViewportScissorPayload vp{};
                vp.origin_x = 0.0f;
                vp.origin_y = 0.0f;
                vp.width = static_cast<float>(w);
                vp.height = static_cast<float>(h);
                vp.znear = 0.0f;
                vp.zfar = 1.0f;
                vp.scissor_x = 0u;
                vp.scissor_y = 0u;
                vp.scissor_w = std::max(16u, w / 2u);
                vp.scissor_h = std::max(16u, h / 2u);
                vp.viewport_count = 1u;
                const uint32_t vp_off = push_pod(pay, &vp, sizeof(vp));
                NmCommandRecord svp{};
                svp.opcode = NM_CMD_SET_VIEWPORT_SCISSOR;
                svp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
                svp.payload_offset = vp_off;
                svp.payload_bytes = sizeof(vp);
                cmds.push_back(svp);
            }

            for (uint32_t d = 0; d < draws; ++d) {
                NmCommandRecord dr{};
                dr.opcode = NM_CMD_DRAW_PRIMITIVES;
                dr.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
                dr.inline_args[0] = NM_PRIM_TRIANGLE_STRIP;
                dr.inline_args[1] = (4ULL << 32u); // vertex_start=0, vertex_count=4
                dr.inline_args[2] = 1ULL;          // instance_count=1, base_instance=0
                cmds.push_back(dr);
            }
        }

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.inline_args[0] = pass + 1u;
        cmds.push_back(ep);
    }
    (void)depth_res_idx;
    return build_batch(cmds, ress, {}, pay);
}

// ============================================================================
// Group 1 — Patch 0037: GMEM FS state fix & Single-Tile GMEM Retention
// ============================================================================

void test_0037_gmem_fs_state_and_single_tile() {
    // 1A. GMEM binning pass emits SP_UPDATE_CNTL(.fs_state=true) + FS disable before VSC_BINNING_START
    auto check_fs_state_before_vsc = [](uint32_t chip, bool expect_update_cntl, bool expect_fs_disable) {
        // Multi-tile scissored pass with 6 draws so HW VSC binning runs on every chip:
        // A840 has 18 MiB GMEM (1920x1080 fits in 1 tile!), so use 3392x2400 on Gen8
        // and 1024x768 on Gen7 (3 MiB GMEM) so both trigger multi-tile HW VSC.
        const uint32_t w = (chip == kA840 || chip == kA830) ? 3392u : 1024u;
        const uint32_t h = (chip == kA840 || chip == kA830) ? 2400u : 768u;
        const auto batch = make_simple_rp_batch(
            w, h, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
            true, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_DONT_CARE,
            6u, false, true, true, 1u);
        const auto cfg = live_cfg(chip, 8u * 1024u * 1024u);
        const auto out = emit_batch_for(chip, batch, cfg);
        CHECK(out.st == NM_EMIT_OK, "chip=0x%x emit failed st=%d", chip, static_cast<int>(out.st));
        CHECK(out.stats.gmem_emitted == 1u, "chip=0x%x expected GMEM pass", chip);
        const auto evs = decode_stream(out.words.data(), static_cast<uint32_t>(out.words.size()));

        int vsc_start_idx = -1;
        for (size_t i = 0; i < evs.size(); ++i) {
            if (evs[i].is_pkt7 && evs[i].opcode == CP_EVENT_WRITE7 && !evs[i].payload.empty() &&
                (evs[i].payload[0] & 0xFFu) == VSC_BINNING_START) {
                vsc_start_idx = static_cast<int>(i);
                break;
            }
        }
        CHECK(vsc_start_idx > 10, "chip=0x%x expected VSC_BINNING_START in stream", chip);
        if (vsc_start_idx <= 0) return;

        bool saw_update_fs = false;
        bool saw_ps_cntl0_zero = false;
        bool saw_ps_cfg_zero = false;
        bool saw_ps_const_dis = false;
        const uint32_t reg_upd = (chip == kA840 || chip == kA830) ? REG_A8XX_SP_UPDATE_CNTL
                                                                  : REG_A7XX_SP_UPDATE_CNTL;
        const uint32_t reg_ps_const = REG_A7XX_SP_PS_CONST_CONFIG;
        const uint32_t want_ps_const = static_cast<uint32_t>(
            SP_PS_CONST_CONFIG(A7XX, .constlen = 4u, .enabled = false).value);
        const int scan_start = std::max(0, vsc_start_idx - 16);
        for (int i = scan_start; i < vsc_start_idx; ++i) {
            if (evs[i].is_pkt7) continue;
            if (evs[i].reg == reg_upd && (evs[i].val & A7XX_SP_UPDATE_CNTL_FS_STATE) != 0u) {
                saw_update_fs = true;
            }
            if (evs[i].reg == REG_A6XX_SP_PS_CNTL_0 && evs[i].val == 0u) {
                saw_ps_cntl0_zero = true;
            }
            if (evs[i].reg == REG_A6XX_SP_PS_CONFIG && evs[i].val == 0u) {
                saw_ps_cfg_zero = true;
            }
            if (evs[i].reg == reg_ps_const && evs[i].val == want_ps_const) {
                saw_ps_const_dis = true;
            }
        }
        CHECK(saw_update_fs == expect_update_cntl,
              "chip=0x%x SP_UPDATE_CNTL(.fs_state) got=%d want=%d", chip, saw_update_fs, expect_update_cntl);
        CHECK(saw_ps_cntl0_zero == expect_fs_disable,
              "chip=0x%x SP_PS_CNTL_0=0 got=%d want=%d", chip, saw_ps_cntl0_zero, expect_fs_disable);
        CHECK(saw_ps_cfg_zero == expect_fs_disable,
              "chip=0x%x SP_PS_CONFIG=0 got=%d want=%d", chip, saw_ps_cfg_zero, expect_fs_disable);
        CHECK(saw_ps_const_dis == expect_fs_disable,
              "chip=0x%x SP_PS_CONST_CONFIG(4,dis) got=%d want=%d", chip, saw_ps_const_dis, expect_fs_disable);
    };

    run_forked("0037_fs_state_fix_default_on_a840_a740_a750", {}, [&]() {
        check_fs_state_before_vsc(kA840, true, true);
        check_fs_state_before_vsc(kA740, true, true);
        check_fs_state_before_vsc(kA750, false, true);
    });

    run_forked("0037_fs_state_fix_opt_out", {{"NM_A840_GMEM_FS_STATE_FIX", "0"}}, [&]() {
        check_fs_state_before_vsc(kA840, false, false);
        check_fs_state_before_vsc(kA740, false, false);
    });

    // 1B. Single-tile (<= 18 MiB) A840 GMEM retention matrix
    run_forked("0037_single_tile_gmem_matrix_on", {}, [&]() {
        const auto cfg = live_cfg(kA840, 8u * 1024u * 1024u);
        auto check_mode = [&](const char *label, const std::vector<uint8_t> &b, bool want_gmem) {
            const auto out = emit_batch_for(kA840, b, cfg);
            CHECK(out.st == NM_EMIT_OK, "%s emit failed st=%d", label, static_cast<int>(out.st));
            CHECK((out.stats.gmem_emitted == 1u) == want_gmem,
                  "%s got gmem=%llu sysmem=%llu want_gmem=%d",
                  label, static_cast<unsigned long long>(out.stats.gmem_emitted),
                  static_cast<unsigned long long>(out.stats.sysmem_emitted), want_gmem);
        };
        // Unloaded depth 256x256 & 1024x1024 -> GMEM
        check_mode("depth_256_clear",
                   make_simple_rp_batch(256, 256, NM_FMT_NONE, 0, 0, true,
                                        NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE, 1, false, false),
                   true);
        check_mode("depth_1024_clear",
                   make_simple_rp_batch(1024, 1024, NM_FMT_NONE, 0, 0, true,
                                        NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE, 2, false, false),
                   true);
        // Unloaded color+depth 1024x1024 -> GMEM; loaded depth 1024x1024 -> SYSMEM
        check_mode("color_depth_1024_clear",
                   make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, true,
                                        NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE, 2, false, false),
                   true);
        check_mode("color_depth_1024_depth_load",
                   make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, true,
                                        NM_LOAD_ACTION_LOAD, NM_STORE_ACTION_STORE, 2, false, false),
                   false);
        // Unloaded <= 4B color >= 512x512 -> GMEM; 256x256 -> SYSMEM
        check_mode("color4B_512_clear",
                   make_simple_rp_batch(512, 512, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 1, false, false),
                   true);
        check_mode("color4B_1024_clear",
                   make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 2, false, false),
                   true);
        check_mode("color4B_256_clear",
                   make_simple_rp_batch(256, 256, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 1, false, false),
                   false);
        // Unloaded wide RGBA16F (8B) 1024x1024: blended -> GMEM, non-blended -> SYSMEM
        check_mode("wide_rgba16f_1024_blended",
                   make_simple_rp_batch(1024, 1024, NM_FMT_RGBA16_FLOAT, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 1, true, false),
                   true);
        check_mode("wide_rgba16f_1024_opaque",
                   make_simple_rp_batch(1024, 1024, NM_FMT_RGBA16_FLOAT, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 1, false, false),
                   false);
        // Zero-draw clear-only stays SYSMEM (Wave 2 0030 coexistence)
        check_mode("zero_draw_clear_1024",
                   make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 0, false, false),
                   false);
        // 5-MRT persistent LOAD/STORE stays SYSMEM (Wave 3 0035 coexistence)
        check_mode("five_mrt_load_store",
                   make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_LOAD,
                                        NM_STORE_ACTION_STORE, false, 0, 0, 2, false, false, true, 5u),
                   false);
    });

    run_forked("0037_single_tile_gmem_opt_out", {{"NM_A840_SINGLE_TILE_GMEM", "0"}}, [&]() {
        const auto cfg = live_cfg(kA840, 8u * 1024u * 1024u);
        const auto b = make_simple_rp_batch(1024, 1024, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR,
                                            NM_STORE_ACTION_STORE, false, 0, 0, 2, false, false);
        const auto out = emit_batch_for(kA840, b, cfg);
        CHECK(out.st == NM_EMIT_OK && out.stats.sysmem_emitted == 1u && out.stats.gmem_emitted == 0u,
              "NM_A840_SINGLE_TILE_GMEM=0 must restore SYSMEM");
    });
}

// ============================================================================
// Group 2 — Patch 0038: Gen8 Unaligned R2D Buffer Copy & False Barrier Elision
// ============================================================================

struct CopyRange {
    uint64_t src_va;
    uint64_t dst_va;
    uint64_t size;
};

std::vector<uint8_t> make_copy_batch(const std::vector<CopyRange> &copies,
                                     bool insert_blit_barriers,
                                     uint32_t barrier_dst_stage = NM_STAGE_BLIT,
                                     uint32_t barrier_hints = 0u) {
    std::vector<NmResourceDescriptor> ress;
    ress.push_back(make_res(100, NM_RES_BUFFER, kSrcBufVa, 64ULL * 1024ULL * 1024ULL));
    ress.push_back(make_res(101, NM_RES_BUFFER, kDstBufVa, 64ULL * 1024ULL * 1024ULL));
    std::vector<NmCommandRecord> cmds;
    for (size_t i = 0; i < copies.size(); ++i) {
        if (insert_blit_barriers && i > 0) {
            NmCommandRecord bar{};
            bar.opcode = NM_CMD_BARRIER;
            bar.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
            bar.inline_args[0] = NM_STAGE_BLIT;
            bar.inline_args[1] = barrier_dst_stage;
            bar.inline_args[2] = barrier_hints;
            cmds.push_back(bar);
        }
        NmCommandRecord c{};
        c.opcode = NM_CMD_BLIT_COPY_BUFFER;
        c.inline_args[0] = copies[i].src_va;
        c.inline_args[1] = copies[i].dst_va;
        c.inline_args[2] = copies[i].size;
        c.resource_start = 0;
        c.resource_count = 2;
        cmds.push_back(c);
    }
    return build_batch(cmds, ress, {}, {});
}

struct R2dCoverageStats {
    uint32_t cp_blit_cnt = 0;
    uint32_t cp_memcpy_cnt = 0;
    uint32_t cp_m2m_cnt = 0;
    uint32_t ccu_clean_color_cnt = 0;
    uint32_t wfi_cnt = 0;
    uint64_t total_bytes_copied = 0;
    bool all_fmt32_uint = true;
    bool saw_unaligned_src_img_buf = false;
    std::vector<std::pair<uint64_t, uint64_t>> dst_spans; // [dst_lo, dst_hi)
    std::vector<std::pair<uint64_t, uint64_t>> src_spans; // [src_lo, src_hi)
};

R2dCoverageStats simulate_r2d_stream(const std::vector<uint32_t> &words) {
    R2dCoverageStats s{};
    const auto evs = decode_stream(words.data(), static_cast<uint32_t>(words.size()));
    uint64_t cur_src_base = 0, cur_dst_base = 0;
    uint32_t cur_src_pitch = 0, cur_dst_pitch = 0;
    uint32_t cur_src_xmin = 0, cur_src_xmax = 0, cur_src_ymin = 0, cur_src_ymax = 0;
    uint32_t cur_dst_xmin = 0, cur_dst_xmax = 0, cur_dst_ymin = 0, cur_dst_ymax = 0;
    uint32_t cur_src_fmt = 0, cur_dst_fmt = 0;
    uint32_t cur_tpl_blt_cntl = 0;

    for (const auto &e : evs) {
        if (!e.is_pkt7) {
            if (e.reg == REG_A8XX_TPL1_A2D_BLT_CNTL) {
                cur_tpl_blt_cntl = e.val;
            } else if (e.reg == REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO) {
                cur_src_fmt = e.val & 0xFFu;
            } else if (e.reg == REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE) {
                cur_src_base = (cur_src_base & 0xFFFFFFFF00000000ULL) | e.val;
            } else if (e.reg == REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE + 1u) {
                cur_src_base = (cur_src_base & 0xFFFFFFFFULL) | (static_cast<uint64_t>(e.val) << 32u);
            } else if (e.reg == REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE + 2u) {
                // A7XX/A8XX TPL1_A2D_SRC_TEXTURE_PITCH stores byte pitch at shift 3 (bits [23:3]).
                cur_src_pitch = (e.val & 0x00FFFFF8u) >> 3u;
            } else if (e.reg == REG_A6XX_RB_A2D_DEST_BUFFER_INFO) {
                cur_dst_fmt = e.val & 0xFFu;
            } else if (e.reg == REG_A6XX_RB_A2D_DEST_BUFFER_BASE) {
                cur_dst_base = (cur_dst_base & 0xFFFFFFFF00000000ULL) | e.val;
            } else if (e.reg == REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 1u) {
                cur_dst_base = (cur_dst_base & 0xFFFFFFFFULL) | (static_cast<uint64_t>(e.val) << 32u);
            } else if (e.reg == REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 2u) {
                cur_dst_pitch = (e.val & 0xFFFFu) * 64u;
            } else if (e.reg == REG_A8XX_GRAS_A2D_SRC_XMIN) {
                cur_src_xmin = e.val >> 8u;
            } else if (e.reg == REG_A8XX_GRAS_A2D_SRC_XMAX) {
                cur_src_xmax = e.val >> 8u;
            } else if (e.reg == REG_A8XX_GRAS_A2D_SRC_YMIN) {
                cur_src_ymin = e.val >> 8u;
            } else if (e.reg == REG_A8XX_GRAS_A2D_SRC_YMAX) {
                cur_src_ymax = e.val >> 8u;
            } else if (e.reg == REG_A8XX_GRAS_A2D_DEST_TL) {
                cur_dst_xmin = e.val & 0x3FFFu;
                cur_dst_ymin = (e.val >> 16u) & 0x3FFFu;
            } else if (e.reg == REG_A8XX_GRAS_A2D_DEST_BR) {
                cur_dst_xmax = e.val & 0x3FFFu;
                cur_dst_ymax = (e.val >> 16u) & 0x3FFFu;
            }
        } else {
            if (e.opcode == CP_BLIT) {
                ++s.cp_blit_cnt;
                if (cur_src_fmt != FMT6_32_UINT || cur_dst_fmt != FMT6_32_UINT) {
                    s.all_fmt32_uint = false;
                }
                const uint32_t tex_type = (cur_tpl_blt_cntl & A8XX_TPL1_A2D_BLT_CNTL_TYPE__MASK) >>
                                          A8XX_TPL1_A2D_BLT_CNTL_TYPE__SHIFT;
                if (tex_type == A6XX_TEX_IMG_BUFFER) {
                    s.saw_unaligned_src_img_buf = true;
                }
                const uint32_t w = (cur_dst_xmax - cur_dst_xmin) + 1u;
                const uint32_t h = (cur_dst_ymax - cur_dst_ymin) + 1u;
                const uint32_t sw = (cur_src_xmax - cur_src_xmin) + 1u;
                const uint32_t sh = (cur_src_ymax - cur_src_ymin) + 1u;
                CHECK(w == sw && h == sh, "R2D src/dst rect mismatch (%ux%u vs %ux%u)", sw, sh, w, h);
                for (uint32_t row = 0; row < h; ++row) {
                    const uint64_t d_lo = cur_dst_base + static_cast<uint64_t>(cur_dst_ymin + row) * cur_dst_pitch +
                                          static_cast<uint64_t>(cur_dst_xmin) * 4ULL;
                    const uint64_t s_lo = cur_src_base + static_cast<uint64_t>(cur_src_ymin + row) * cur_src_pitch +
                                          static_cast<uint64_t>(cur_src_xmin) * 4ULL;
                    const uint64_t bytes = static_cast<uint64_t>(w) * 4ULL;
                    s.dst_spans.push_back({d_lo, d_lo + bytes});
                    s.src_spans.push_back({s_lo, s_lo + bytes});
                    s.total_bytes_copied += bytes;
                }
            } else if (e.opcode == CP_MEMCPY) {
                ++s.cp_memcpy_cnt;
            } else if (e.opcode == CP_MEM_TO_MEM) {
                ++s.cp_m2m_cnt;
            } else if (e.opcode == CP_EVENT_WRITE7 && !e.payload.empty() &&
                       (e.payload[0] & 0xFFu) == CCU_CLEAN_COLOR) {
                ++s.ccu_clean_color_cnt;
            } else if (e.opcode == CP_WAIT_FOR_IDLE) {
                ++s.wfi_cnt;
            }
        }
    }
    return s;
}

void verify_exact_contiguous_coverage(const char *label,
                                      const std::vector<std::pair<uint64_t, uint64_t>> &spans,
                                      uint64_t expected_start, uint64_t expected_size) {
    auto sorted = spans;
    std::sort(sorted.begin(), sorted.end());
    uint64_t cursor = expected_start;
    for (const auto &sp : sorted) {
        CHECK(sp.first == cursor, "%s gap/overlap: got [0x%llx..0x%llx) expected cursor=0x%llx",
              label, static_cast<unsigned long long>(sp.first),
              static_cast<unsigned long long>(sp.second),
              static_cast<unsigned long long>(cursor));
        cursor = sp.second;
    }
    CHECK(cursor == expected_start + expected_size,
          "%s total end mismatch: got 0x%llx want 0x%llx",
          label, static_cast<unsigned long long>(cursor),
          static_cast<unsigned long long>(expected_start + expected_size));
}

void test_0038_unaligned_r2d_buffer_copy() {
    run_forked("0038_gen8_unaligned_r2d_exact_coverage", {}, [&]() {
        const auto cfg = live_cfg(kA840);
        struct Case {
            const char *name;
            uint64_t src_off;
            uint64_t dst_off;
            uint64_t size;
            bool expect_r2d;
        };
        const Case cases[] = {
            {"unaligned_4_to_12_16MiB", 4, 12, 16ULL * 1024ULL * 1024ULL, true},
            {"unaligned_60_to_0_64B", 60, 0, 64, true},
            {"row_boundary_16380", 4, 8, 16380, true},
            {"row_boundary_16384", 4, 8, 16384, true},
            {"multi_chunk_20MiB", 0, 0, 20ULL * 1024ULL * 1024ULL, true},
            {"unaligned_odd_tail_4108", 12, 20, 4108, true},
            {"tiny_32B_fallback", 4, 8, 32, false},
        };
        for (const auto &c : cases) {
            const uint64_t sva = kSrcBufVa + c.src_off;
            const uint64_t dva = kDstBufVa + c.dst_off;
            const auto batch = make_copy_batch({{sva, dva, c.size}}, false);
            const auto out = emit_batch_for(kA840, batch, cfg);
            CHECK(out.st == NM_EMIT_OK, "%s emit failed st=%d", c.name, static_cast<int>(out.st));
            const auto sim = simulate_r2d_stream(out.words);
            if (c.expect_r2d) {
                CHECK(sim.cp_blit_cnt > 0u, "%s expected CP_BLIT", c.name);
                CHECK(sim.cp_memcpy_cnt == 0u && sim.cp_m2m_cnt == 0u,
                      "%s expected zero CP_MEMCPY/CP_MEM_TO_MEM (got %u/%u)",
                      c.name, sim.cp_memcpy_cnt, sim.cp_m2m_cnt);
                CHECK(sim.all_fmt32_uint, "%s expected uniform FMT6_32_UINT", c.name);
                if ((c.src_off & 63u) != 0u) {
                    CHECK(sim.saw_unaligned_src_img_buf,
                          "%s expected A6XX_TEX_IMG_BUFFER on unaligned src", c.name);
                }
                CHECK(sim.total_bytes_copied == c.size,
                      "%s bytes mismatch got=%llu want=%llu",
                      c.name, static_cast<unsigned long long>(sim.total_bytes_copied),
                      static_cast<unsigned long long>(c.size));
                verify_exact_contiguous_coverage(c.name, sim.dst_spans, dva, c.size);
                verify_exact_contiguous_coverage(c.name, sim.src_spans, sva, c.size);
            } else {
                CHECK(sim.cp_blit_cnt == 0u && (sim.cp_memcpy_cnt > 0u || sim.cp_m2m_cnt > 0u),
                      "%s expected CP fallback for <64B", c.name);
            }
        }
        // Overlapping same-buffer copy MUST fall back safely (never R2D!)
        const auto ov_batch = make_copy_batch({{kSrcBufVa + 64, kSrcBufVa + 128, 4096}}, false);
        const auto ov_out = emit_batch_for(kA840, ov_batch, cfg);
        CHECK(ov_out.st == NM_EMIT_OK, "overlap copy emit failed");
        const auto ov_sim = simulate_r2d_stream(ov_out.words);
        CHECK(ov_sim.cp_blit_cnt == 0u && (ov_sim.cp_memcpy_cnt > 0u || ov_sim.cp_m2m_cnt > 0u),
              "overlapping same-buffer copy must not use R2D");
    });

    run_forked("0038_copy_run_false_barrier_elision_and_hazards", {}, [&]() {
        const auto cfg = live_cfg(kA840);
        // 4 disjoint copies into same dst buffer separated by BLIT->BLIT hints=0 barriers
        const std::vector<CopyRange> disjoint = {
            {kSrcBufVa + 0x0000, kDstBufVa + 0x0000, 4096},
            {kSrcBufVa + 0x2000, kDstBufVa + 0x2000, 4096},
            {kSrcBufVa + 0x4000, kDstBufVa + 0x4000, 4096},
            {kSrcBufVa + 0x6000, kDstBufVa + 0x6000, 4096},
        };
        const auto b_dis = make_copy_batch(disjoint, true, NM_STAGE_BLIT, 0u);
        const auto o_dis = emit_batch_for(kA840, b_dis, cfg);
        CHECK(o_dis.st == NM_EMIT_OK, "disjoint copy run emit failed");
        const auto sim_dis = simulate_r2d_stream(o_dis.words);
        CHECK(sim_dis.cp_blit_cnt == 4u, "expected 4 CP_BLITs got %u", sim_dis.cp_blit_cnt);
        // Only 1 leading CCU_CLEAN_COLOR (or segment close) — NOT 4+ intermediate ones!
        // Compare against overlapping RAW chain (copy 1 reads what copy 0 wrote):
        const std::vector<CopyRange> raw_chain = {
            {kSrcBufVa + 0x0000, kDstBufVa + 0x0000, 4096},
            {kDstBufVa + 0x0000, kDstBufVa + 0x2000, 4096},
            {kDstBufVa + 0x2000, kDstBufVa + 0x4000, 4096},
            {kDstBufVa + 0x4000, kDstBufVa + 0x6000, 4096},
        };
        const auto b_raw = make_copy_batch(raw_chain, true, NM_STAGE_BLIT, 0u);
        const auto o_raw = emit_batch_for(kA840, b_raw, cfg);
        CHECK(o_raw.st == NM_EMIT_OK, "RAW copy chain emit failed");
        const auto sim_raw = simulate_r2d_stream(o_raw.words);
        CHECK(sim_raw.cp_blit_cnt == 4u, "RAW chain expected 4 CP_BLITs");
        CHECK(sim_dis.wfi_cnt + 3u <= sim_raw.wfi_cnt,
              "disjoint run must elide 3 false BLIT->BLIT barriers (dis wfi=%u vs raw wfi=%u)",
              sim_dis.wfi_cnt, sim_raw.wfi_cnt);
        CHECK(sim_dis.ccu_clean_color_cnt + 3u <= sim_raw.ccu_clean_color_cnt,
              "disjoint run must elide 3 CCU_CLEAN_COLORs (dis=%u vs raw=%u)",
              sim_dis.ccu_clean_color_cnt, sim_raw.ccu_clean_color_cnt);

        // Non-BLIT destination barrier (BLIT->COMPUTE) MUST NOT be elided!
        const auto b_cs = make_copy_batch(disjoint, true, NM_STAGE_COMPUTE, 0u);
        const auto o_cs = emit_batch_for(kA840, b_cs, cfg);
        CHECK(o_cs.st == NM_EMIT_OK, "BLIT->COMPUTE barrier batch failed");
        const auto sim_cs = simulate_r2d_stream(o_cs.words);
        CHECK(sim_cs.wfi_cnt >= sim_dis.wfi_cnt + 3u,
              "BLIT->COMPUTE barriers must NOT be elided (cs wfi=%u vs dis wfi=%u)",
              sim_cs.wfi_cnt, sim_dis.wfi_cnt);
    });

    run_forked("0038_opt_out_and_a740_isolation", {{"NM_A840_R2D_UNALIGNED_COPY", "0"}}, [&]() {
        const auto batch = make_copy_batch({{kSrcBufVa + 4, kDstBufVa + 12, 65536}}, false);
        const auto o8 = emit_batch_for(kA840, batch, live_cfg(kA840));
        CHECK(o8.st == NM_EMIT_OK, "opt-out A840 copy emit failed");
        const auto sim8 = simulate_r2d_stream(o8.words);
        CHECK(sim8.cp_blit_cnt == 0u && (sim8.cp_memcpy_cnt > 0u || sim8.cp_m2m_cnt > 0u),
              "NM_A840_R2D_UNALIGNED_COPY=0 must restore legacy CP copy for 4->12");

        const auto o7 = emit_batch_for(kA740, batch, live_cfg(kA740));
        CHECK(o7.st == NM_EMIT_OK, "A740 copy emit failed");
        const auto sim7 = simulate_r2d_stream(o7.words);
        CHECK(sim7.cp_blit_cnt == 0u, "A740 must remain unaffected by Gen8 R2D unaligned copy");
    });
}

// ============================================================================
// Group 3 — Patch 0039: A840 alias_rt, CCU Split, SYSMEM Elision & Buffer CS
// ============================================================================

void test_0039_alias_rt_and_ccu_barrier_split() {
    // 3A. alias_rt emits SP_PS_OUTPUT_CONST_CNTL (0xaa02) & SP_PS_OUTPUT_CONST_MASK (0xaa03) on A840
    auto check_alias_rt = [](uint32_t alias_word, bool expect_nonzero) {
        const auto batch = make_simple_rp_batch(
            256, 256, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
            false, 0, 0, 1, false, false, false, 1u, alias_word);
        const auto out = emit_batch_for(kA840, batch, live_cfg(kA840));
        CHECK(out.st == NM_EMIT_OK, "alias_rt batch failed");
        const auto evs = decode_stream(out.words.data(), static_cast<uint32_t>(out.words.size()));
        uint32_t last_cntl = 0, last_mask = 0;
        int cntl_writes = 0, mask_writes = 0;
        for (const auto &e : evs) {
            if (!e.is_pkt7) {
                if (e.reg == REG_A7XX_SP_PS_OUTPUT_CONST_CNTL) {
                    last_cntl = e.val;
                    ++cntl_writes;
                } else if (e.reg == REG_A7XX_SP_PS_OUTPUT_CONST_MASK) {
                    last_mask = e.val;
                    ++mask_writes;
                }
            }
        }
        CHECK(cntl_writes >= 2 && mask_writes >= 2,
              "expected static init + pipeline SP_PS_OUTPUT_CONST_CNTL/MASK writes (got %d/%d)",
              cntl_writes, mask_writes);
        if (expect_nonzero) {
            CHECK(last_cntl != 0u && last_mask != 0u,
                  "alias_rt expected non-zero CNTL/MASK got 0x%x/0x%x", last_cntl, last_mask);
        } else {
            CHECK(last_cntl == 0u && last_mask == 0u,
                  "expected zero CNTL/MASK got 0x%x/0x%x", last_cntl, last_mask);
        }
    };

    run_forked("0039_alias_rt_enabled_and_zero", {}, [&]() {
        // Pack alias_rt: bits [7:0] = dst_rt_mask (0x3 = RT0|RT1), bits [31:8] = src map
        check_alias_rt(0x00000103u, true);
        check_alias_rt(0u, false);
    });

    run_forked("0039_alias_rt_opt_out", {{"NM_A840_ALIAS_RT", "0"}}, [&]() {
        check_alias_rt(0x00000103u, false);
    });

    // 3B. Independent CCU_CLEAN_COLOR vs CCU_CLEAN_DEPTH + consecutive SYSMEM elision
    // Run a warm-up SYSMEM pass + ALL->ALL barrier to drain initial segment NM_DIRTY_ALL,
    // then run a second SYSMEM pass (color-only or depth-only) and inspect the trailing
    // post-pass barrier (between the 2nd draw and segment end).
    auto count_events_in_sysmem_pass = [](bool has_color, bool has_depth, uint32_t repeat_passes) {
        std::vector<NmResourceDescriptor> ress;
        ress.push_back(make_res(1, NM_RES_SHADER_BINARY, kVsVa, 4096));
        ress.push_back(make_res(2, NM_RES_SHADER_BINARY, kFsVa, 4096));
        const uint32_t w = 256u, h = 256u;
        const uint32_t stride = 1024u;
        const uint64_t sz = 256ULL * 1024ULL;
        if (has_color) {
            ress.push_back(make_res(10, NM_RES_TEXTURE_2D, kColorVa, sz,
                                    NM_FMT_BGRA8_UNORM, w, h, stride, NM_LAYOUT_LINEAR));
        }
        if (has_depth) {
            ress.push_back(make_res(50, NM_RES_TEXTURE_2D, kDepthVa, sz,
                                    NM_FMT_DEPTH32_FLOAT, w, h, stride, NM_LAYOUT_TILED_6_3));
        }
        std::vector<uint8_t> pay;
        std::vector<NmCommandRecord> cmds;
        auto append_pass = [&](uint32_t pid) {
            NmRenderPassBeginPayload rp{};
            rp.render_width = w;
            rp.render_height = h;
            rp.sample_count = 1u;
            rp.render_mode = NM_RENDER_MODE_SYSMEM;
            rp.color_count = has_color ? 1u : 0u;
            if (has_color) {
                rp.colors[0].va = kColorVa;
                rp.colors[0].size_bytes = sz;
                rp.colors[0].width = w;
                rp.colors[0].height = h;
                rp.colors[0].stride_bytes = stride;
                rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
                rp.colors[0].layout = NM_LAYOUT_LINEAR;
                rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
                rp.colors[0].store_action = NM_STORE_ACTION_STORE;
            }
            if (has_depth) {
                rp.has_depth_stencil = 1u;
                rp.depth_stencil.va = kDepthVa;
                rp.depth_stencil.size_bytes = sz;
                rp.depth_stencil.width = w;
                rp.depth_stencil.height = h;
                rp.depth_stencil.stride_bytes = stride;
                rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
                rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
                rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
                rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
            }
            const uint32_t rp_off = push_pod(pay, &rp, sizeof(rp));
            NmCommandRecord bp{};
            bp.opcode = NM_CMD_BEGIN_PASS;
            bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            bp.inline_args[0] = pid;
            bp.inline_args[1] = 1u;
            bp.resource_start = 2u;
            bp.resource_count = static_cast<uint32_t>(ress.size()) - 2u;
            bp.payload_offset = rp_off;
            bp.payload_bytes = sizeof(rp);
            cmds.push_back(bp);

            PipePayloadBundle pb = make_base_pipe(has_color ? NM_FMT_BGRA8_UNORM : NM_FMT_NONE, false);
            uint32_t p_sz = 0;
            const uint32_t p_off = push_pipe_bundle(pay, pb, p_sz);
            NmCommandRecord bind{};
            bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
            bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            bind.resource_start = 0;
            bind.resource_count = 2;
            bind.payload_offset = p_off;
            bind.payload_bytes = p_sz;
            cmds.push_back(bind);

            NmCommandRecord dr{};
            dr.opcode = NM_CMD_DRAW_PRIMITIVES;
            dr.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            dr.inline_args[0] = NM_PRIM_TRIANGLE_STRIP;
            dr.inline_args[1] = (4ULL << 32u);
            dr.inline_args[2] = 1ULL;
            cmds.push_back(dr);

            NmCommandRecord ep{};
            ep.opcode = NM_CMD_END_PASS;
            ep.inline_args[0] = pid;
            cmds.push_back(ep);
        };

        for (uint32_t p = 0; p < repeat_passes; ++p) {
            if (p > 0u) {
                NmCommandRecord bar{};
                bar.opcode = NM_CMD_BARRIER;
                bar.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
                bar.inline_args[0] = NM_STAGE_ALL_COMMANDS;
                bar.inline_args[1] = NM_STAGE_ALL_COMMANDS;
                cmds.push_back(bar);
            }
            append_pass(p + 1u);
        }
        const auto batch = build_batch(cmds, ress, {}, pay);
        const auto out = emit_batch_for(kA840, batch, live_cfg(kA840));
        CHECK(out.st == NM_EMIT_OK, "sysmem ccu split batch failed");
        struct Counts {
            uint32_t clean_color_after_last_draw = 0;
            uint32_t clean_depth_after_last_draw = 0;
            uint32_t ccu_cntl_writes = 0;
            uint32_t wfi = 0;
        } c{};
        const auto evs = decode_stream(out.words.data(), static_cast<uint32_t>(out.words.size()));
        int last_draw_idx = -1;
        for (size_t i = 0; i < evs.size(); ++i) {
            if (evs[i].is_pkt7 && evs[i].opcode == CP_DRAW_INDX_OFFSET) {
                last_draw_idx = static_cast<int>(i);
            }
            if (!evs[i].is_pkt7 && evs[i].reg == REG_A8XX_RB_CCU_CACHE_CNTL) {
                ++c.ccu_cntl_writes;
            }
            if (evs[i].is_pkt7 && evs[i].opcode == CP_WAIT_FOR_IDLE) {
                ++c.wfi;
            }
        }
        CHECK(last_draw_idx >= 0, "expected CP_DRAW_INDX_OFFSET");
        for (size_t i = static_cast<size_t>(last_draw_idx + 1); i < evs.size(); ++i) {
            if (evs[i].is_pkt7 && evs[i].opcode == CP_EVENT_WRITE7 && !evs[i].payload.empty()) {
                const uint32_t ev = evs[i].payload[0] & 0xFFu;
                if (ev == CCU_CLEAN_COLOR) ++c.clean_color_after_last_draw;
                if (ev == CCU_CLEAN_DEPTH) ++c.clean_depth_after_last_draw;
            }
        }
        return c;
    };

    run_forked("0039_ccu_split_and_consecutive_sysmem_elision", {}, [&]() {
        // 2 passes: pass 1 + ALL->ALL barrier drains initial NM_DIRTY_ALL; pass 2 dirties ONLY its active CCU domain!
        const auto col_only = count_events_in_sysmem_pass(true, false, 2u);
        const auto dep_only = count_events_in_sysmem_pass(false, true, 2u);
        CHECK(col_only.clean_color_after_last_draw >= 1u && col_only.clean_depth_after_last_draw == 0u,
              "color-only SYSMEM pass 2 must emit CCU_CLEAN_COLOR only (got color=%u depth=%u)",
              col_only.clean_color_after_last_draw, col_only.clean_depth_after_last_draw);
        CHECK(dep_only.clean_depth_after_last_draw >= 1u && dep_only.clean_color_after_last_draw == 0u,
              "depth-only SYSMEM pass 2 must emit CCU_CLEAN_DEPTH only (got color=%u depth=%u)",
              dep_only.clean_color_after_last_draw, dep_only.clean_depth_after_last_draw);

        const auto one_pass = count_events_in_sysmem_pass(true, false, 1u);
        const auto two_pass = count_events_in_sysmem_pass(true, false, 2u);
        CHECK(two_pass.ccu_cntl_writes == one_pass.ccu_cntl_writes,
              "consecutive SYSMEM passes must elide redundant RB_CCU_CACHE_CNTL (1p=%u 2p=%u)",
              one_pass.ccu_cntl_writes, two_pass.ccu_cntl_writes);
    });

    run_forked("0039_ccu_split_opt_out", {{"NM_A840_CCU_SPLIT_BARRIER", "0"}}, [&]() {
        const auto col_only = count_events_in_sysmem_pass(true, false, 2u);
        const auto one_pass = count_events_in_sysmem_pass(true, false, 1u);
        const auto two_pass = count_events_in_sysmem_pass(true, false, 2u);
        CHECK(col_only.clean_color_after_last_draw >= 1u && col_only.clean_depth_after_last_draw >= 1u,
              "NM_A840_CCU_SPLIT_BARRIER=0 must restore combined color+depth clean");
        CHECK(two_pass.ccu_cntl_writes > one_pass.ccu_cntl_writes,
              "NM_A840_CCU_SPLIT_BARRIER=0 must re-emit RB_CCU_CACHE_CNTL on pass 2");
    });

    // 3C. Buffer-only CS writes (NM_RES_BUFFER) clear stale Rust heap hints=1u -> light barrier;
    // real NM_RES_TEXTURE_2D image write preserves full CACHE_CLEAN + CACHE_INVALIDATE7.
    run_forked("0039_cs_buffer_only_vs_image_barrier", {}, [&]() {
        auto run_cs_barrier = [&](uint16_t uav_kind, uint16_t uav_layout, uint32_t bar_hints) {
            std::vector<NmResourceDescriptor> ress;
            ress.push_back(make_res(1, NM_RES_SHADER_BINARY, kCsVa, 4096));
            ress.push_back(make_res(2, uav_kind, kDstBufVa, 65536,
                                    uav_kind == NM_RES_TEXTURE_2D ? NM_FMT_RGBA8_UNORM : NM_FMT_NONE,
                                    64, 64, 256, uav_layout));
            std::vector<NmRelocEntry> rels;
            NmRelocEntry rel{};
            rel.command_index = 1u;
            rel.resource_index = 1u;
            rel.expected_va = kDstBufVa;
            rel.access_flags = 2u; // WRITE
            rels.push_back(rel);

            std::vector<NmCommandRecord> cmds;
            NmCommandRecord bind{};
            bind.opcode = NM_CMD_BIND_COMPUTE_PIPELINE;
            bind.inline_args[0] = kCsVa;
            bind.inline_args[1] = 8u;
            bind.inline_args[2] = 8u;
            bind.inline_args[3] = 0u;
            bind.inline_args[4] = 0u;
            bind.resource_start = 0;
            bind.resource_count = 1;
            cmds.push_back(bind);

            NmCommandRecord disp1{};
            disp1.opcode = NM_CMD_DISPATCH_COMPUTE;
            disp1.inline_args[0] = 4u | (1ULL << 32u);
            disp1.inline_args[1] = 1u;
            disp1.inline_args[2] = 64u | (1ULL << 32u);
            disp1.inline_args[3] = 1u;
            disp1.resource_start = 1;
            disp1.resource_count = 1;
            cmds.push_back(disp1);

            NmCommandRecord bar{};
            bar.opcode = NM_CMD_BARRIER;
            bar.flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
            bar.inline_args[0] = NM_STAGE_COMPUTE;
            bar.inline_args[1] = NM_STAGE_COMPUTE;
            bar.inline_args[2] = bar_hints;
            cmds.push_back(bar);

            cmds.push_back(disp1);

            const auto b = build_batch(cmds, ress, rels, {});
            const auto out = emit_batch_for(kA840, b, live_cfg(kA840));
            CHECK(out.st == NM_EMIT_OK, "cs barrier emit failed");
            const auto evs = decode_stream(out.words.data(), static_cast<uint32_t>(out.words.size()));
            // Inspect packets strictly BETWEEN the two CP_EXEC_CS packets
            int first_cs = -1, second_cs = -1;
            for (size_t i = 0; i < evs.size(); ++i) {
                if (evs[i].is_pkt7 && evs[i].opcode == CP_EXEC_CS) {
                    if (first_cs < 0) first_cs = static_cast<int>(i);
                    else { second_cs = static_cast<int>(i); break; }
                }
            }
            CHECK(first_cs >= 0 && second_cs > first_cs, "expected 2 CP_EXEC_CS");
            struct Mid { uint32_t cche = 0, cache_clean = 0, cache_inv = 0; } m{};
            for (int i = first_cs + 1; i < second_cs; ++i) {
                if (!evs[i].is_pkt7) continue;
                if (evs[i].opcode == CP_CCHE_INVALIDATE) ++m.cche;
                if (evs[i].opcode == CP_EVENT_WRITE7 && !evs[i].payload.empty()) {
                    const uint32_t ev = evs[i].payload[0] & 0xFFu;
                    if (ev == CACHE_CLEAN) ++m.cache_clean;
                    if (ev == CACHE_INVALIDATE7) ++m.cache_inv;
                }
            }
            return m;
        };

        const auto buf_mid = run_cs_barrier(NM_RES_BUFFER, NM_LAYOUT_LINEAR, 1u);
        CHECK(buf_mid.cche == 1u && buf_mid.cache_clean == 0u && buf_mid.cache_inv == 0u,
              "tracked NM_RES_BUFFER CS->CS with stale hints=1u must take lightweight CCHE barrier (cche=%u clean=%u inv=%u)",
              buf_mid.cche, buf_mid.cache_clean, buf_mid.cache_inv);

        const auto img_mid = run_cs_barrier(NM_RES_TEXTURE_2D, NM_LAYOUT_UBWC_4, 1u | 2u);
        CHECK(img_mid.cache_clean >= 1u && img_mid.cache_inv >= 1u,
              "UBWC texture CS->CS must keep full CACHE_CLEAN + CACHE_INVALIDATE7 (clean=%u inv=%u)",
              img_mid.cache_clean, img_mid.cache_inv);
    });

    // 3D. A740 linear depth rejection populates nm_pm4_a740_take_last_failure
    run_forked("0039_a740_linear_depth_failure_detail", {}, [&]() {
        const auto batch = make_simple_rp_batch(
            256, 256, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
            true, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
            1u, false, false, false, 1u, 0u, 1u, /*depth_linear=*/true);
        const auto out = emit_batch_for(kA740, batch, live_cfg(kA740));
        CHECK(out.st == NM_EMIT_ERR_UNSUPPORTED_FEATURE,
              "A740 linear depth must return NM_EMIT_ERR_UNSUPPORTED_FEATURE got=%d", static_cast<int>(out.st));
        char site[128]{};
        uint32_t ci = 0, op = 0;
        CHECK(nm_pm4_a740_take_last_failure(site, sizeof(site), &ci, &op) == 1,
              "A740 linear depth must record last_failure site");
    });
}

// ============================================================================
// Group 4 — Patch 0040: A840 D32FS8 UBWC 4.0 & Multi-Layer/Cubemap Hardening
// ============================================================================

void test_0040_ubwc_d32fs8_and_multilayer() {
    run_forked("0040_d32fs8_ubwc_a840_vs_a740_and_multilayer", {}, [&]() {
        // Chip gating
        CHECK(nm_chip_ubwc_d32fs8_allowed(kA840) == 1, "A840 must allow D32FS8 UBWC");
        CHECK(nm_chip_ubwc_d32fs8_allowed(kA830) == 1, "A830 (Gen8) must allow D32FS8 UBWC");
        CHECK(nm_chip_ubwc_d32fs8_allowed(kA740) == 0, "A740 must reject D32FS8 UBWC");
        CHECK(nm_chip_ubwc_d32fs8_allowed(kA750) == 0, "A750 must reject D32FS8 UBWC");

        // Legacy API strictly rejects D32FS8 (preserves A740 contract)
        NmA740Ubwc4Layout leg{};
        CHECK(nm_a740_compute_ubwc4_layout(1024, 768, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1, 1, 1, &leg) != NM_EMIT_OK,
              "legacy chip-agnostic compute_ubwc4_layout must reject D32FS8");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA740, 1024, 768, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1, 1, 1, &leg) != NM_EMIT_OK,
              "A740 compute_ubwc4_layout_for_chip must reject D32FS8");

        // Gen8 D32FS8 UBWC4 layout matches D32F plane + forces all levels tiled (never linear fallback)
        NmA740Ubwc4Layout d32f{}, d32s8{};
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 1024, 768, NM_FMT_DEPTH32_FLOAT, 1, 4, 1, &d32f) == NM_EMIT_OK,
              "A840 D32F UBWC failed");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 1024, 768, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1, 4, 1, &d32s8) == NM_EMIT_OK,
              "A840 D32FS8 UBWC failed");
        CHECK(d32s8.cpp == 4u && d32s8.mip_levels == 4u,
              "A840 D32FS8 UBWC must have cpp=4 mip_levels=4 (got cpp=%u mips=%u)", d32s8.cpp, d32s8.mip_levels);
        for (uint32_t m = 0; m < d32s8.mip_levels; ++m) {
            CHECK(d32s8.level_linear[m] == 0u, "D32FS8 UBWC mip %u must remain tiled (tile_all)", m);
        }
        CHECK(d32s8.pixel_pitch == d32f.pixel_pitch &&
              d32s8.flag_pitch == d32f.flag_pitch &&
              d32s8.pixel_offset == d32f.pixel_offset &&
              d32s8.total_bo_bytes > d32f.total_bo_bytes,
              "A840 D32FS8 UBWC D32F plane must match D32F UBWC layout and append S8 plane");

        // Separate TILE6_3 S8 plane appended after UBWC4 D32F across layers 1, 6, 12, 64, 2048
        const uint32_t layer_cases[] = {1u, 6u, 12u, 64u, 2048u};
        for (uint32_t layers : layer_cases) {
            const uint32_t w = (layers > 64u) ? 128u : 512u;
            const uint32_t h = (layers > 64u) ? 128u : 512u;
            NmA740Ubwc4Layout dlay{}, d32_only{};
            NmA740Tiled63Layout slay{};
            uint64_t s_off = 0;
            CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, w, h, NM_FMT_DEPTH32_FLOAT,
                                                        1u, 1u, layers, &d32_only) == NM_EMIT_OK,
                  "D32F UBWC4 layers=%u failed", layers);
            CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, w, h, NM_FMT_DEPTH32_FLOAT_STENCIL8,
                                                        1u, 1u, layers, &dlay) == NM_EMIT_OK,
                  "D32FS8 UBWC4 layers=%u failed", layers);
            const NmEmitStatus st = nm_a740_compute_d32s8_stencil_plane_ubwc(
                w, h, 1u, layers, &s_off, &slay);
            CHECK(st == NM_EMIT_OK, "D32FS8 split stencil layers=%u failed st=%d", layers, static_cast<int>(st));
            CHECK(s_off >= d32_only.total_bo_bytes && (s_off & 4095ULL) == 0ULL,
                  "stencil plane must be 4KiB-aligned after D32F UBWC (s_off=%llu d32=%llu)",
                  static_cast<unsigned long long>(s_off), static_cast<unsigned long long>(d32_only.total_bo_bytes));
            CHECK(dlay.total_bo_bytes == s_off + slay.total_bo_bytes,
                  "D32FS8 total_bo_bytes must equal s_off + S8 total (%llu vs %llu)",
                  static_cast<unsigned long long>(dlay.total_bo_bytes),
                  static_cast<unsigned long long>(s_off + slay.total_bo_bytes));
            CHECK(nm_a740_validate_ubwc4_surface_for_chip(
                      kA840, kDepthVa, dlay.total_bo_bytes, 1u, w, h, dlay.pixel_pitch,
                      NM_FMT_DEPTH32_FLOAT_STENCIL8, 1u, 1u, layers, &dlay) == NM_EMIT_OK,
                  "validate_ubwc4_surface_for_chip D32FS8 layers=%u failed", layers);
        }

        // Multi-layer / cubemap / 2D-array + mipmap cross-check via nm_a740_ubwc4_slice_offsets
        for (uint16_t fmt : {static_cast<uint16_t>(NM_FMT_RGBA8_UNORM),
                             static_cast<uint16_t>(NM_FMT_RGBA16_FLOAT),
                             static_cast<uint16_t>(NM_FMT_DEPTH32_FLOAT_STENCIL8)}) {
            NmA740Ubwc4Layout lay{};
            const uint32_t layers = 6u;
            const uint32_t mips = 5u;
            CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 256, 256, fmt, 1u, mips, layers, &lay) == NM_EMIT_OK,
                  "cubemap+mips fmt=%u failed", fmt);
            uint64_t prev_pix_end = 0;
            for (uint32_t l = 0; l < layers; ++l) {
                for (uint32_t m = 0; m < mips; ++m) {
                    uint64_t f_off = 0, p_off = 0;
                    uint32_t p_pitch = 0, f_pitch = 0;
                    CHECK(nm_a740_ubwc4_slice_offsets(&lay, l, layers, m, &f_off, &p_off, &p_pitch, &f_pitch) == NM_EMIT_OK,
                          "slice_offsets l=%u m=%u failed", l, m);
                    // Mesa fd6_layout.c layer_first=true exact formula check:
                    const uint64_t exp_f = static_cast<uint64_t>(l) * lay.flag_layer_size + lay.level_flag_offset[m];
                    const uint64_t exp_p = lay.pixel_offset + static_cast<uint64_t>(l) * lay.pixel_layer_size + lay.level_pixel_offset[m];
                    CHECK(f_off == exp_f && p_off == exp_p, "slice offset formula mismatch fmt=%u l=%u m=%u", fmt, l, m);
                    CHECK(p_pitch == lay.level_pitch[m] && f_pitch == lay.level_flag_pitch[m],
                          "slice pitch mismatch fmt=%u l=%u m=%u", fmt, l, m);
                    CHECK(p_off >= prev_pix_end && p_off + lay.level_pixel_size[m] <= lay.total_bo_bytes,
                          "pixel slice overlap/OOB fmt=%u l=%u m=%u", fmt, l, m);
                    prev_pix_end = p_off + lay.level_pixel_size[m];
                }
            }
            // Out-of-range layer/mip rejected cleanly
            uint64_t fo = 0, po = 0;
            CHECK(nm_a740_ubwc4_slice_offsets(&lay, layers, layers, 0, &fo, &po, nullptr, nullptr) != NM_EMIT_OK,
                  "OOB layer must fail");
            CHECK(nm_a740_ubwc4_slice_offsets(&lay, 0, layers, mips, &fo, &po, nullptr, nullptr) != NM_EMIT_OK,
                  "OOB mip must fail");
        }

        // Hardened invalid / overflow bounds (must return clean error, NEVER assert-abort!)
        NmA740Ubwc4Layout bad{};
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 64, 64, NM_FMT_RGBA8_UNORM, 4, 2, 1, &bad) != NM_EMIT_OK,
              "mips>1 && samples>1 must be rejected");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 16, 16, NM_FMT_RGBA8_UNORM, 1, 10, 1, &bad) != NM_EMIT_OK,
              "impossible mip count > log2(16)+1 must be rejected");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 64, 64, NM_FMT_RGBA8_UNORM, 1, 1, 0, &bad) == NM_EMIT_OK,
              "layers==0 normalizes to 1 per CABI contract");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 64, 64, NM_FMT_RGBA8_UNORM, 1, 1, 2049, &bad) != NM_EMIT_OK,
              "layers>2048 must be rejected");
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 16384, 16384, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1, 1, 1, &bad) != NM_EMIT_OK ||
              bad.flag_pitch <= 65536u,
              "oversized depth surface must either reject cleanly or fit hardware bitfields without assert");
    });

    run_forked("0040_d32fs8_ubwc_opt_out", {{"NM_A840_UBWC_D32FS8", "0"}}, [&]() {
        CHECK(nm_chip_ubwc_d32fs8_allowed(kA840) == 0, "NM_A840_UBWC_D32FS8=0 must disable D32FS8 UBWC on A840");
        NmA740Ubwc4Layout lay{};
        CHECK(nm_a740_compute_ubwc4_layout_for_chip(kA840, 1024, 768, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1, 1, 1, &lay) != NM_EMIT_OK,
              "NM_A840_UBWC_D32FS8=0 must reject D32FS8 UBWC layout");
    });
}

// ============================================================================
// Group 5 — Patch 0041: Opt-In A840 Concurrent Binning & Early Preamble
// ============================================================================

struct CbScan {
    uint32_t set_br_offset_cnt = 0;
    uint32_t br_offset_val = 0;
    uint32_t thr_both = 0;
    uint32_t thr_bv = 0;
    uint32_t thr_br_cb = 0;
    uint32_t thr_br_dis = 0;
    uint32_t bv_wait_br = 0;
    uint32_t br_wait_bv = 0;
    uint32_t inc_bv = 0;
    uint32_t inc_br = 0;
    uint32_t rm7_vis_end = 0;
    uint32_t lrz_clear = 0;
    uint32_t lrz_cache_inv = 0;
    uint32_t disable_all_ds = 0;
    uint32_t last_thread_ctrl = 0;
    std::vector<uint64_t> vsc_draw_bases;
};

CbScan scan_cb_stream(const std::vector<uint32_t> &words) {
    CbScan s{};
    const auto evs = decode_stream(words.data(), static_cast<uint32_t>(words.size()));
    for (const auto &e : evs) {
        if (!e.is_pkt7) continue;
        if (e.opcode == CP_THREAD_CONTROL && !e.payload.empty()) {
            const uint32_t w = e.payload[0];
            s.last_thread_ctrl = w;
            const uint32_t thr = w & 0x3u;
            const bool dis = (w & CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE) != 0u;
            if (thr == CP_SET_THREAD_BOTH) ++s.thr_both;
            else if (thr == CP_SET_THREAD_BV) ++s.thr_bv;
            else if (thr == CP_SET_THREAD_BR && !dis) ++s.thr_br_cb;
            else if (thr == CP_SET_THREAD_BR && dis) ++s.thr_br_dis;
        } else if (e.opcode == CP_BV_BR_COUNT_OPS && !e.payload.empty()) {
            const uint32_t op = e.payload[0] & 0xFu;
            if (op == PIPE_SET_BR_OFFSET && e.payload.size() >= 2u) {
                ++s.set_br_offset_cnt;
                s.br_offset_val = e.payload[1];
            } else if (op == PIPE_BV_WAIT_FOR_BR) {
                ++s.bv_wait_br;
            } else if (op == PIPE_BR_WAIT_FOR_BV) {
                ++s.br_wait_bv;
            }
        } else if (e.opcode == CP_EVENT_WRITE7 && !e.payload.empty()) {
            const uint32_t w = e.payload[0];
            const uint32_t ev = w & 0xFFu;
            if (w & CP_EVENT_WRITE7_0_INC_BV_COUNT) ++s.inc_bv;
            if (w & CP_EVENT_WRITE7_0_INC_BR_COUNT) ++s.inc_br;
            if (ev == LRZ_CLEAR) ++s.lrz_clear;
            if (ev == LRZ_CACHE_INVALIDATE) ++s.lrz_cache_inv;
        } else if (e.opcode == CP_SET_MARKER && !e.payload.empty()) {
            const uint32_t mode = e.payload[0] & 0x7Fu;
            if (mode == RM7_BIN_VISIBILITY_END) ++s.rm7_vis_end;
        } else if (e.opcode == CP_SET_DRAW_STATE && !e.payload.empty()) {
            // CP_SET_DRAW_STATE__0.disable_all_groups is bit 18 (adreno-pm4-pack.xml.h:2063).
            if ((e.payload[0] & (1u << 18u)) != 0u) ++s.disable_all_ds;
        } else if (e.opcode == CP_SET_PSEUDO_REG && e.payload.size() >= 3u) {
            if ((e.payload[0] & 0xFFu) == VSC_PIPE_DATA_DRAW_BASE) {
                const uint64_t va = static_cast<uint64_t>(e.payload[1]) |
                                    (static_cast<uint64_t>(e.payload[2]) << 32u);
                s.vsc_draw_bases.push_back(va);
            }
        }
    }
    return s;
}

void test_0041_concurrent_binning_and_early_preamble() {
    // 5A-1. Default OFF (unset) vs explicit NM_A840_CONCURRENT_BIN=0: 100% byte-identical!
    // Use 3392x2400 BGRA8+D32F (65.1 MiB -> multi-tile on 18 MiB A840) with 6 draws so HW VSC runs!
    const auto vsc_batch_1p = make_simple_rp_batch(
        3392, 2400, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
        true, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_DONT_CARE,
        6u, false, true, true, 1u, 0u, 1u);

    std::vector<uint32_t> default_words;
    {
        int fds[2];
        CHECK(::pipe(fds) == 0, "pipe failed");
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::close(fds[0]);
            ::unsetenv("NM_A840_CONCURRENT_BIN");
            auto cfg = live_cfg(kA840, 8u * 1024u * 1024u);
            const auto out = emit_batch_for(kA840, vsc_batch_1p, cfg);
            uint32_t n = static_cast<uint32_t>(out.words.size());
            const ssize_t w1 = ::write(fds[1], &n, sizeof(n));
            ssize_t w2 = 0;
            if (n > 0) w2 = ::write(fds[1], out.words.data(), n * sizeof(uint32_t));
            ::close(fds[1]);
            ::_exit((out.st == NM_EMIT_OK && w1 == static_cast<ssize_t>(sizeof(n)) &&
                     w2 == static_cast<ssize_t>(n * sizeof(uint32_t))) ? 0 : 1);
        }
        ::close(fds[1]);
        uint32_t n = 0;
        CHECK(::read(fds[0], &n, sizeof(n)) == sizeof(n) && n > 0u, "read default word count failed");
        default_words.resize(n);
        size_t got = 0;
        while (got < n * sizeof(uint32_t)) {
            ssize_t r = ::read(fds[0], reinterpret_cast<uint8_t *>(default_words.data()) + got,
                               n * sizeof(uint32_t) - got);
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        ::close(fds[0]);
        int st = 0;
        (void)::waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "default CB-off child failed");
    }

    run_forked("0041_concurrent_bin_default_off_byte_identical",
               {{"NM_A840_CONCURRENT_BIN", "0"}}, [&]() {
        const auto cfg = live_cfg(kA840, 8u * 1024u * 1024u);
        const auto out = emit_batch_for(kA840, vsc_batch_1p, cfg);
        CHECK(out.st == NM_EMIT_OK, "CB=0 emit failed");
        CHECK(out.words == default_words, "default unset vs NM_A840_CONCURRENT_BIN=0 must be 100%% byte-identical");
        const auto s = scan_cb_stream(out.words);
        CHECK(s.set_br_offset_cnt == 0u && s.thr_bv == 0u && s.bv_wait_br == 0u &&
              s.br_wait_bv == 0u && s.inc_bv == 0u && s.inc_br == 0u && s.rm7_vis_end == 0u,
              "CB=0 must emit zero concurrent-binning packets");
        CHECK(s.thr_br_dis >= 1u && s.thr_br_cb == 0u,
              "CB=0 must stay in BR|CONCURRENT_BIN_DISABLE");
    });

    // 5A-2. Opt-in NM_A840_CONCURRENT_BIN=1 single-slot (8 MiB VSC BO) + LRZ active
    run_forked("0041_concurrent_bin_optin_single_slot_and_lrz",
               {{"NM_A840_CONCURRENT_BIN", "1"}}, [&]() {
        NmPm4LrzTracker tracker{};
        tracker.slot_bytes = 2u * 1024u * 1024u;
        for (uint32_t i = 0; i < NM_PM4_LRZ_MAX_SLOTS; ++i) {
            tracker.slots[i].lrz_buf_va = kLrzVa + static_cast<uint64_t>(i) * tracker.slot_bytes;
        }
        auto cfg = live_cfg(kA840, 8u * 1024u * 1024u);
        cfg.lrz_tracker = &tracker;
        const auto out = emit_batch_for(kA840, vsc_batch_1p, cfg);
        CHECK(out.st == NM_EMIT_OK, "CB=1 single-slot+LRZ emit failed st=%d", static_cast<int>(out.st));
        const auto s = scan_cb_stream(out.words);
        CHECK(s.set_br_offset_cnt == 1u && s.br_offset_val == 1u,
              "8 MiB VSC BO must set PIPE_SET_BR_OFFSET=1 (cnt=%u val=%u)", s.set_br_offset_cnt, s.br_offset_val);
        CHECK(s.thr_bv >= 1u && s.bv_wait_br >= 1u && s.br_wait_bv >= 1u,
              "CB=1 must emit BV thread + BV_WAIT_FOR_BR + BR_WAIT_FOR_BV");
        CHECK(s.inc_bv == 1u && s.inc_br == 1u && s.rm7_vis_end == 1u,
              "CB=1 must emit INC_BV_COUNT + RM7_BIN_VISIBILITY_END + INC_BR_COUNT (got %u/%u/%u)",
              s.inc_bv, s.rm7_vis_end, s.inc_br);
        CHECK(s.lrz_clear == 1u && s.lrz_cache_inv >= 1u,
              "CB=1 + LRZ must emit 1 BV-only LRZ_CLEAR and >=1 BR LRZ_CACHE_INVALIDATE (got %u/%u)",
              s.lrz_clear, s.lrz_cache_inv);
        CHECK(s.disable_all_ds >= 1u, "CB=1 must emit CP_SET_DRAW_STATE disable_all_groups isolation");
        // Final CP_THREAD_CONTROL at segment close MUST restore BR | CONCURRENT_BIN_DISABLE!
        CHECK(s.last_thread_ctrl == (CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) |
                                     CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE),
              "CB=1 segment close must restore BR|CONCURRENT_BIN_DISABLE (got 0x%x)", s.last_thread_ctrl);
        // Both BV and BR programmed VSC_PIPE_DATA_DRAW_BASE (slot 0)
        CHECK(s.vsc_draw_bases.size() == 2u &&
              s.vsc_draw_bases[0] == kVscVa + NM_A740_VSC_DRAW_OFFSET &&
              s.vsc_draw_bases[1] == kVscVa + NM_A740_VSC_DRAW_OFFSET,
              "CB=1 single-slot must program BV and BR VSC draw base to slot 0");
    });

    // 5A-3. Opt-in NM_A840_CONCURRENT_BIN=1 double-buffered (16 MiB VSC BO) across 2 passes -> ping-pong!
    run_forked("0041_concurrent_bin_optin_double_slot_pingpong_and_chip_isolation",
               {{"NM_A840_CONCURRENT_BIN", "1"}}, [&]() {
        const auto vsc_batch_2p = make_simple_rp_batch(
            3392, 2400, NM_FMT_BGRA8_UNORM, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_STORE,
            true, NM_LOAD_ACTION_CLEAR, NM_STORE_ACTION_DONT_CARE,
            6u, false, true, true, 1u, 0u, 2u);
        const auto cfg16 = live_cfg(kA840, 16u * 1024u * 1024u);
        const auto out = emit_batch_for(kA840, vsc_batch_2p, cfg16);
        CHECK(out.st == NM_EMIT_OK, "CB=1 2-pass emit failed");
        const auto s = scan_cb_stream(out.words);
        CHECK(s.set_br_offset_cnt == 1u && s.br_offset_val == 2u,
              "16 MiB VSC BO must set PIPE_SET_BR_OFFSET=2 (got %u)", s.br_offset_val);
        CHECK(s.inc_bv == 2u && s.inc_br == 2u && s.rm7_vis_end == 2u,
              "2-pass CB=1 must emit 2x INC_BV + RM7_VIS_END + INC_BR");
        const uint64_t slot0 = kVscVa + NM_A740_VSC_DRAW_OFFSET;
        const uint64_t slot1 = kVscVa + NM_A740_VSC_MIN_BO_BYTES + NM_A740_VSC_DRAW_OFFSET;
        CHECK(s.vsc_draw_bases.size() == 4u &&
              s.vsc_draw_bases[0] == slot0 && s.vsc_draw_bases[1] == slot0 &&
              s.vsc_draw_bases[2] == slot1 && s.vsc_draw_bases[3] == slot1,
              "2-pass double-slot must ping-pong slot 0 -> slot 1 across BV & BR");

        // A830 & A740 MUST NEVER activate A840 concurrent binning even with env=1!
        const auto out830 = emit_batch_for(kA830, vsc_batch_1p, live_cfg(kA830, 16u * 1024u * 1024u));
        CHECK(out830.st == NM_EMIT_OK, "A830 emit failed");
        const auto s830 = scan_cb_stream(out830.words);
        CHECK(s830.thr_bv == 0u && s830.set_br_offset_cnt == 0u, "A830 must not enable A840 CB");

        const auto out740 = emit_batch_for(kA740, vsc_batch_1p, live_cfg(kA740, 16u * 1024u * 1024u));
        CHECK(out740.st == NM_EMIT_OK, "A740 emit failed");
        const auto s740 = scan_cb_stream(out740.words);
        CHECK(s740.thr_bv == 0u && s740.set_br_offset_cnt == 0u, "A740 must not enable A840 CB");
    });

    // 5B. Hardened compute early_preamble emission (NM_A840_CS_EARLY_PREAMBLE)
    auto emit_cs_get_cntl0 = [](uint32_t chip, uint32_t refl_flags, uint32_t refl_instrlen) -> uint32_t {
        std::vector<NmResourceDescriptor> ress;
        ress.push_back(make_res(1, NM_RES_SHADER_BINARY, kCsVa, 4096));
        nm::pm4::NmComputePipelineReflection refl{};
        refl.instrlen = refl_instrlen;
        refl.shared_size_bytes = 2048;
        refl.threadsize_mode = 1;
        refl.flags = refl_flags;
        refl.local_id_regid = 0xFCu;
        refl.linear_local_id_regid = 0xFCu;
        refl.wgid_constid = 0xFCu;
        refl.wgsize_constid = 0xFCu;
        refl.wgoffset_constid = 0xFCu;
        refl.wg_tile_width = 4;
        refl.wg_tile_height = 4;

        std::vector<uint8_t> pay;
        const uint32_t off = push_pod(pay, &refl, sizeof(refl));
        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_COMPUTE_PIPELINE;
        bind.inline_args[0] = kCsVa;
        bind.inline_args[1] = 16u;
        bind.inline_args[2] = 8u;
        bind.inline_args[3] = 0u;
        bind.inline_args[4] = 0u;
        bind.resource_start = 0;
        bind.resource_count = 1;
        bind.payload_offset = off;
        bind.payload_bytes = sizeof(refl);
        const auto b = build_batch({bind}, ress, {}, pay);
        const auto out = emit_batch_for(chip, b, live_cfg(chip));
        CHECK(out.st == NM_EMIT_OK, "compute pipeline emit failed st=%d", static_cast<int>(out.st));
        const auto evs = decode_stream(out.words.data(), static_cast<uint32_t>(out.words.size()));
        uint32_t cntl0 = 0u;
        bool found = false;
        for (const auto &e : evs) {
            if (!e.is_pkt7 && e.reg == REG_A6XX_SP_CS_CNTL_0) {
                cntl0 = e.val;
                found = true;
            }
        }
        CHECK(found, "SP_CS_CNTL_0 not emitted");
        return cntl0;
    };

    run_forked("0041_cs_early_preamble_default_and_hardening", {}, [&]() {
        // Track F enabled: flag set + valid instrlen -> EARLYPREAMBLE=1
        const uint32_t c_on = emit_cs_get_cntl0(kA840, nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE, 4u);
        CHECK((c_on & A6XX_SP_CS_CNTL_0_EARLYPREAMBLE) != 0u,
              "A840 default with reflection EARLY_PREAMBLE + instrlen=4 must set EARLYPREAMBLE");
        // Track F disabled: flag clear -> EARLYPREAMBLE=0
        const uint32_t c_off = emit_cs_get_cntl0(kA840, 0u, 4u);
        CHECK((c_off & A6XX_SP_CS_CNTL_0_EARLYPREAMBLE) == 0u,
              "A840 without reflection EARLY_PREAMBLE must keep EARLYPREAMBLE=0");
        // Hardened guard: flag set but instrlen == 0 -> EARLYPREAMBLE forced 0!
        const uint32_t c_bad = emit_cs_get_cntl0(kA840, nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE, 0u);
        CHECK((c_bad & A6XX_SP_CS_CNTL_0_EARLYPREAMBLE) == 0u,
              "A840 malformed reflection (instrlen==0) must clear EARLYPREAMBLE");
    });

    run_forked("0041_cs_early_preamble_opt_out_and_a740_isolation",
               {{"NM_A840_CS_EARLY_PREAMBLE", "0"}}, [&]() {
        const uint32_t c_a840 = emit_cs_get_cntl0(kA840, nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE, 4u);
        CHECK((c_a840 & A6XX_SP_CS_CNTL_0_EARLYPREAMBLE) == 0u,
              "NM_A840_CS_EARLY_PREAMBLE=0 must force EARLYPREAMBLE=0 on A840");
        // A740 unaffected by A840 opt-out
        const uint32_t c_a740 = emit_cs_get_cntl0(kA740, nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE, 4u);
        CHECK((c_a740 & A6XX_SP_CS_CNTL_0_EARLYPREAMBLE) != 0u,
              "NM_A840_CS_EARLY_PREAMBLE=0 must not affect A740");
    });
}

} // namespace

int main() {
    test_0037_gmem_fs_state_and_single_tile();
    test_0038_unaligned_r2d_buffer_copy();
    test_0039_alias_rt_and_ccu_barrier_split();
    test_0040_ubwc_d32fs8_and_multilayer();
    test_0041_concurrent_binning_and_early_preamble();

    if (g_fail != 0) {
        std::fprintf(stderr, "TRACK_D_PM4_HOST_TEST FAILED (%d failures)\n", g_fail);
        return 1;
    }
    std::printf("ALL TRACK_D_PM4_HOST_TESTS PASSED (0 failures)\n");
    return 0;
}
