/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Standalone VideoToolbox HW Decode/Encode/Scaling Verification Harness for Baldur (SM8850 Iris VPU 4.0).
 *
 * macOS arm64e build:
 *   clang -fobjc-arc -O2 -Wall -Wextra -Werror \
 *     -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
 *     -framework Foundation -framework IOKit \
 *     baldur_vt_verify.m -o baldur-vt-verify
 *
 * Host pure-C unit tests define BALDUR_VT_VERIFY_CORE_ONLY=1 to test Annex-B/avcC/hvcC
 * NAL framing, IOReg baldur-video-stats parsing, delta accounting, and JSON verdict output.
 */

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Portable C11 Core: Sm8750Video IOReg stats parser, Annex-B/avcC/hvcC framing
 * ============================================================================ */

typedef struct {
    uint32_t dec_ok;
    uint32_t dec_err;
    uint64_t dec_frames;
    uint32_t enc_ok;
    uint32_t enc_err;
    uint64_t enc_frames;
    uint64_t zc_hits;
    int valid;
} baldur_vt_stats_t;

typedef struct {
    int64_t dec_ok;
    int64_t dec_err;
    int64_t dec_frames;
    int64_t enc_ok;
    int64_t enc_err;
    int64_t enc_frames;
    int64_t zc_hits;
    int monotonic_ok;
} baldur_vt_delta_t;

typedef struct {
    int passed;
    int skipped;
    int32_t status;
    uint32_t frames_in;
    uint32_t frames_out;
    uint64_t bytes_out;
    double elapsed_ms;
    char detail[96];
} baldur_vt_stage_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t frames;
    int require_zc;
    int ioreg_available;
    baldur_vt_stats_t before;
    baldur_vt_stats_t after;
    baldur_vt_delta_t delta;
    baldur_vt_stage_t enc_avc;
    baldur_vt_stage_t dec_avc;
    baldur_vt_stage_t enc_hevc8;
    baldur_vt_stage_t dec_hevc8;
    baldur_vt_stage_t enc_hevc10;
    baldur_vt_stage_t dec_hevc10;
    baldur_vt_stage_t transfer;
} baldur_vt_report_t;

static int baldur_vt_parse_u64_field(const char *s, const char *key, uint64_t *out)
{
    const char *p;
    size_t klen;
    uint64_t v = 0;
    int digits = 0;
    if (!s || !key || !out) return 0;
    klen = strlen(key);
    p = s;
    while ((p = strstr(p, key)) != NULL) {
        if (p == s || isspace((unsigned char)p[-1])) {
            const char *q = p + klen;
            if (!isdigit((unsigned char)*q)) return 0;
            while (isdigit((unsigned char)*q)) {
                unsigned d = (unsigned)(*q - '0');
                if (v > (UINT64_MAX - d) / 10ULL) return 0;
                v = v * 10ULL + d;
                ++digits;
                ++q;
            }
            if (*q != '\0' && !isspace((unsigned char)*q) && *q != '/' && *q != ']') return 0;
            *out = v;
            return digits > 0;
        }
        p += klen;
    }
    return 0;
}

static int baldur_vt_parse_pair_u32(const char *s, const char *key, uint32_t *a_out, uint32_t *b_out)
{
    const char *p;
    size_t klen;
    uint64_t a = 0, b = 0;
    if (!s || !key || !a_out || !b_out) return 0;
    klen = strlen(key);
    p = s;
    while ((p = strstr(p, key)) != NULL) {
        if (p == s || isspace((unsigned char)p[-1])) {
            const char *q = p + klen;
            if (!isdigit((unsigned char)*q)) return 0;
            while (isdigit((unsigned char)*q)) {
                unsigned d = (unsigned)(*q - '0');
                if (a > (UINT32_MAX - d) / 10ULL) return 0;
                a = a * 10ULL + d;
                ++q;
            }
            if (*q != '/') return 0;
            ++q;
            if (!isdigit((unsigned char)*q)) return 0;
            while (isdigit((unsigned char)*q)) {
                unsigned d = (unsigned)(*q - '0');
                if (b > (UINT32_MAX - d) / 10ULL) return 0;
                b = b * 10ULL + d;
                ++q;
            }
            if (*q != '\0' && !isspace((unsigned char)*q)) return 0;
            *a_out = (uint32_t)a;
            *b_out = (uint32_t)b;
            return 1;
        }
        p += klen;
    }
    return 0;
}

/* Parse Sm8750Video IOReg property "baldur-video-stats":
 *   "dec=21/0 frames=6399 enc=4/0 enc-frames=1971 zc-hits=0 last[...]"
 */
static int baldur_vt_parse_ioreg_stats(const char *stats_str, baldur_vt_stats_t *out)
{
    baldur_vt_stats_t tmp;
    if (!stats_str || !out) return 0;
    memset(&tmp, 0, sizeof(tmp));
    if (!baldur_vt_parse_pair_u32(stats_str, "dec=", &tmp.dec_ok, &tmp.dec_err)) return 0;
    if (!baldur_vt_parse_u64_field(stats_str, "frames=", &tmp.dec_frames)) return 0;
    if (!baldur_vt_parse_pair_u32(stats_str, "enc=", &tmp.enc_ok, &tmp.enc_err)) return 0;
    if (!baldur_vt_parse_u64_field(stats_str, "enc-frames=", &tmp.enc_frames)) return 0;
    if (!baldur_vt_parse_u64_field(stats_str, "zc-hits=", &tmp.zc_hits)) return 0;
    tmp.valid = 1;
    *out = tmp;
    return 1;
}

static void baldur_vt_stats_delta(const baldur_vt_stats_t *before, const baldur_vt_stats_t *after,
                                  baldur_vt_delta_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!before || !after || !before->valid || !after->valid) return;
    out->dec_ok = (int64_t)after->dec_ok - (int64_t)before->dec_ok;
    out->dec_err = (int64_t)after->dec_err - (int64_t)before->dec_err;
    out->dec_frames = (int64_t)after->dec_frames - (int64_t)before->dec_frames;
    out->enc_ok = (int64_t)after->enc_ok - (int64_t)before->enc_ok;
    out->enc_err = (int64_t)after->enc_err - (int64_t)before->enc_err;
    out->enc_frames = (int64_t)after->enc_frames - (int64_t)before->enc_frames;
    out->zc_hits = (int64_t)after->zc_hits - (int64_t)before->zc_hits;
    out->monotonic_ok = (after->dec_ok >= before->dec_ok &&
                         after->dec_err >= before->dec_err &&
                         after->dec_frames >= before->dec_frames &&
                         after->enc_ok >= before->enc_ok &&
                         after->enc_err >= before->enc_err &&
                         after->enc_frames >= before->enc_frames &&
                         after->zc_hits >= before->zc_hits)
                            ? 1
                            : 0;
}

static void baldur_vt_write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void baldur_vt_write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint16_t baldur_vt_read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t baldur_vt_read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int baldur_vt_find_start_code(const uint8_t *buf, size_t len, size_t pos,
                                     size_t *sc_pos, size_t *sc_len)
{
    size_t i;
    for (i = pos; i + 2 < len; ++i) {
        if (buf[i] == 0x00u && buf[i + 1] == 0x00u) {
            if (buf[i + 2] == 0x01u) {
                *sc_pos = i;
                *sc_len = 3;
                return 1;
            }
            if (i + 3 < len && buf[i + 2] == 0x00u && buf[i + 3] == 0x01u) {
                *sc_pos = i;
                *sc_len = 4;
                return 1;
            }
        }
    }
    return 0;
}

/* Convert Annex-B NAL stream (3- or 4-byte start codes) into 4-byte BE length-prefixed AVCC/HVCC. */
static int baldur_vt_annexb_to_avcc(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap,
                                    size_t *out_len, uint32_t *out_nal_count)
{
    size_t pos = 0, sc_pos = 0, sc_len = 0, written = 0;
    uint32_t nals = 0;
    if (!src || !src_len || !dst || !out_len) return 0;
    if (!baldur_vt_find_start_code(src, src_len, 0, &sc_pos, &sc_len)) return 0;
    if (sc_pos != 0) return 0;

    pos = sc_pos + sc_len;
    while (pos < src_len) {
        size_t next_pos = src_len, next_len = 0;
        size_t nal_end = src_len;
        size_t nal_len;
        if (baldur_vt_find_start_code(src, src_len, pos, &next_pos, &next_len)) {
            nal_end = next_pos;
        }
        nal_len = nal_end - pos;
        if (nal_len == 0 || nal_len > UINT32_MAX) return 0;
        if (written > dst_cap || 4 > dst_cap - written || nal_len > dst_cap - written - 4) return 0;
        baldur_vt_write_be32(dst + written, (uint32_t)nal_len);
        memcpy(dst + written + 4, src + pos, nal_len);
        written += 4 + nal_len;
        ++nals;
        if (next_len == 0) break;
        pos = next_pos + next_len;
    }
    if (nals == 0) return 0;
    *out_len = written;
    if (out_nal_count) *out_nal_count = nals;
    return 1;
}

/* Convert 4-byte BE length-prefixed AVCC/HVCC NAL stream back into 4-byte Annex-B start codes. */
static int baldur_vt_avcc_to_annexb(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap,
                                    size_t *out_len, uint32_t *out_nal_count)
{
    size_t pos = 0, written = 0;
    uint32_t nals = 0;
    if (!src || !src_len || !dst || !out_len) return 0;
    while (pos < src_len) {
        uint32_t nal_len;
        if (src_len - pos < 4) return 0;
        nal_len = baldur_vt_read_be32(src + pos);
        pos += 4;
        if (nal_len == 0 || nal_len > src_len - pos) return 0;
        if (written > dst_cap || 4 > dst_cap - written || nal_len > dst_cap - written - 4) return 0;
        dst[written + 0] = 0x00u;
        dst[written + 1] = 0x00u;
        dst[written + 2] = 0x00u;
        dst[written + 3] = 0x01u;
        memcpy(dst + written + 4, src + pos, nal_len);
        written += 4 + nal_len;
        pos += nal_len;
        ++nals;
    }
    if (nals == 0) return 0;
    *out_len = written;
    if (out_nal_count) *out_nal_count = nals;
    return 1;
}

/* Build ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC) from raw SPS and PPS NAL payloads. */
static int baldur_vt_build_avcc_record(const uint8_t *sps, size_t sps_len, const uint8_t *pps,
                                       size_t pps_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t need;
    size_t off = 0;
    if (!sps || !pps || !out || !out_len) return 0;
    if (sps_len < 4 || sps_len > 65535 || pps_len < 1 || pps_len > 65535) return 0;
    if ((sps[0] & 0x1Fu) != 7u || (pps[0] & 0x1Fu) != 8u) return 0;
    need = 6 + 2 + sps_len + 1 + 2 + pps_len;
    if (need > out_cap) return 0;
    out[off++] = 1u;      /* configurationVersion */
    out[off++] = sps[1];  /* AVCProfileIndication */
    out[off++] = sps[2];  /* profile_compatibility */
    out[off++] = sps[3];  /* AVCLevelIndication */
    out[off++] = 0xFFu;   /* reserved(6)=111111 | lengthSizeMinusOne=3 (4-byte NAL lengths) */
    out[off++] = 0xE1u;   /* reserved(3)=111 | numOfSequenceParameterSets=1 */
    baldur_vt_write_be16(out + off, (uint16_t)sps_len);
    off += 2;
    memcpy(out + off, sps, sps_len);
    off += sps_len;
    out[off++] = 1u;      /* numOfPictureParameterSets=1 */
    baldur_vt_write_be16(out + off, (uint16_t)pps_len);
    off += 2;
    memcpy(out + off, pps, pps_len);
    off += pps_len;
    *out_len = off;
    return 1;
}

static int baldur_vt_parse_avcc_record(const uint8_t *rec, size_t rec_len, uint8_t *profile_idc,
                                       uint8_t *level_idc, uint8_t *nal_len_bytes,
                                       size_t *sps_len_out, size_t *pps_len_out)
{
    size_t off = 0;
    uint8_t num_sps, num_pps;
    uint16_t slen, plen;
    if (!rec || rec_len < 11) return 0;
    if (rec[0] != 1u) return 0;
    if (profile_idc) *profile_idc = rec[1];
    if (level_idc) *level_idc = rec[3];
    if (nal_len_bytes) *nal_len_bytes = (uint8_t)((rec[4] & 0x03u) + 1u);
    num_sps = (uint8_t)(rec[5] & 0x1Fu);
    if (num_sps != 1u) return 0;
    off = 6;
    if (rec_len - off < 2) return 0;
    slen = baldur_vt_read_be16(rec + off);
    off += 2;
    if (slen < 4 || slen > rec_len - off || (rec[off] & 0x1Fu) != 7u) return 0;
    off += slen;
    if (rec_len - off < 1) return 0;
    num_pps = rec[off++];
    if (num_pps != 1u || rec_len - off < 2) return 0;
    plen = baldur_vt_read_be16(rec + off);
    off += 2;
    if (plen < 1 || plen > rec_len - off || (rec[off] & 0x1Fu) != 8u) return 0;
    off += plen;
    if (off != rec_len) return 0;
    if (sps_len_out) *sps_len_out = slen;
    if (pps_len_out) *pps_len_out = plen;
    return 1;
}

/* Build ISO/IEC 14496-15 HEVCDecoderConfigurationRecord (hvcC) from raw VPS/SPS/PPS NAL payloads. */
static int baldur_vt_build_hvcc_record(const uint8_t *vps, size_t vps_len,
                                       const uint8_t *sps, size_t sps_len,
                                       const uint8_t *pps, size_t pps_len,
                                       uint8_t bit_depth,
                                       uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t need;
    size_t off = 0;
    uint8_t depth_minus8;
    if (!vps || !sps || !pps || !out || !out_len) return 0;
    if (vps_len < 2 || vps_len > 65535 || sps_len < 2 || sps_len > 65535 ||
        pps_len < 2 || pps_len > 65535) return 0;
    if (((vps[0] >> 1) & 0x3Fu) != 32u || ((sps[0] >> 1) & 0x3Fu) != 33u ||
        ((pps[0] >> 1) & 0x3Fu) != 34u) return 0;
    if (bit_depth != 8u && bit_depth != 10u) return 0;
    depth_minus8 = (uint8_t)(bit_depth - 8u);
    need = 23 + (5 + vps_len) + (5 + sps_len) + (5 + pps_len);
    if (need > out_cap) return 0;
    memset(out, 0, 23);
    out[0] = 1u;                                  /* configurationVersion */
    out[1] = (bit_depth == 10u) ? 2u : 1u;        /* general_profile_idc: Main10=2, Main=1 */
    out[12] = 120u;                               /* general_level_idc: Level 4.0 (120) */
    out[13] = 0xF0u;                              /* min_spatial_segmentation_idc */
    out[15] = 0xFCu;                              /* parallelismType */
    out[16] = 0xFDu;                              /* chromaFormat=1 (4:2:0) */
    out[17] = (uint8_t)(0xF8u | depth_minus8);    /* bitDepthLumaMinus8 */
    out[18] = (uint8_t)(0xF8u | depth_minus8);    /* bitDepthChromaMinus8 */
    out[21] = 0x0Fu;                              /* numTemporalLayers=1, temporalIdNested=1, lenSizeMinusOne=3 */
    out[22] = 3u;                                 /* numOfArrays (VPS, SPS, PPS) */
    off = 23;

    /* Array 0: VPS (NAL unit type 32) */
    out[off++] = (uint8_t)(0x80u | 32u);
    baldur_vt_write_be16(out + off, 1u); off += 2;
    baldur_vt_write_be16(out + off, (uint16_t)vps_len); off += 2;
    memcpy(out + off, vps, vps_len); off += vps_len;

    /* Array 1: SPS (NAL unit type 33) */
    out[off++] = (uint8_t)(0x80u | 33u);
    baldur_vt_write_be16(out + off, 1u); off += 2;
    baldur_vt_write_be16(out + off, (uint16_t)sps_len); off += 2;
    memcpy(out + off, sps, sps_len); off += sps_len;

    /* Array 2: PPS (NAL unit type 34) */
    out[off++] = (uint8_t)(0x80u | 34u);
    baldur_vt_write_be16(out + off, 1u); off += 2;
    baldur_vt_write_be16(out + off, (uint16_t)pps_len); off += 2;
    memcpy(out + off, pps, pps_len); off += pps_len;

    *out_len = off;
    return 1;
}

static int baldur_vt_parse_hvcc_record(const uint8_t *rec, size_t rec_len,
                                       uint8_t *nal_len_bytes, uint8_t *num_arrays_out,
                                       uint8_t *bit_depth_out,
                                       size_t *vps_len_out, size_t *sps_len_out, size_t *pps_len_out)
{
    size_t off = 23;
    uint8_t num_arrays, i;
    size_t vlen = 0, slen = 0, plen = 0;
    if (!rec || rec_len < 23 || rec[0] != 1u) return 0;
    if (nal_len_bytes) *nal_len_bytes = (uint8_t)((rec[21] & 0x03u) + 1u);
    num_arrays = rec[22];
    if (num_arrays_out) *num_arrays_out = num_arrays;
    if (bit_depth_out) *bit_depth_out = (uint8_t)((rec[17] & 0x07u) + 8u);
    for (i = 0; i < num_arrays; ++i) {
        uint8_t ntype;
        uint16_t cnt, j;
        if (rec_len - off < 3) return 0;
        ntype = (uint8_t)(rec[off++] & 0x3Fu);
        cnt = baldur_vt_read_be16(rec + off); off += 2;
        if (cnt == 0) return 0;
        for (j = 0; j < cnt; ++j) {
            uint16_t nlen;
            if (rec_len - off < 2) return 0;
            nlen = baldur_vt_read_be16(rec + off); off += 2;
            if (nlen < 2 || nlen > rec_len - off) return 0;
            if (((rec[off] >> 1) & 0x3Fu) != ntype) return 0;
            if (ntype == 32u) vlen = nlen;
            else if (ntype == 33u) slen = nlen;
            else if (ntype == 34u) plen = nlen;
            off += nlen;
        }
    }
    if (off != rec_len) return 0;
    if (vps_len_out) *vps_len_out = vlen;
    if (sps_len_out) *sps_len_out = slen;
    if (pps_len_out) *pps_len_out = plen;
    return 1;
}

static int baldur_vt_stage_ok(const baldur_vt_stage_t *st)
{
    return st->skipped || st->passed;
}

static int baldur_vt_overall_pass(const baldur_vt_report_t *r)
{
    if (!r) return 0;
    if (!baldur_vt_stage_ok(&r->enc_avc) || !baldur_vt_stage_ok(&r->dec_avc) ||
        !baldur_vt_stage_ok(&r->enc_hevc8) || !baldur_vt_stage_ok(&r->dec_hevc8) ||
        !baldur_vt_stage_ok(&r->enc_hevc10) || !baldur_vt_stage_ok(&r->dec_hevc10) ||
        !baldur_vt_stage_ok(&r->transfer)) {
        return 0;
    }
    if (r->ioreg_available && r->before.valid && r->after.valid) {
        if (!r->delta.monotonic_ok || r->delta.dec_err > 0 || r->delta.enc_err > 0) return 0;
        if (r->require_zc && r->delta.zc_hits <= 0) return 0;
    } else if (r->require_zc) {
        return 0;
    }
    return 1;
}

static int baldur_vt_format_verdict_json(const baldur_vt_report_t *r, char *out, size_t out_cap)
{
    int overall;
    int n;
    if (!r || !out || out_cap < 256) return 0;
    overall = baldur_vt_overall_pass(r);
    n = snprintf(
        out, out_cap,
        "{\n"
        "  \"tool\": \"baldur-vt-verify\",\n"
        "  \"schema_version\": 1,\n"
        "  \"verdict\": \"%s\",\n"
        "  \"config\": {\"width\": %u, \"height\": %u, \"frames\": %u, \"require_zc\": %s},\n"
        "  \"ioreg\": {\n"
        "    \"available\": %s,\n"
        "    \"before\": {\"dec_ok\": %u, \"dec_err\": %u, \"frames\": %" PRIu64 ", \"enc_ok\": %u, \"enc_err\": %u, \"enc_frames\": %" PRIu64 ", \"zc_hits\": %" PRIu64 "},\n"
        "    \"after\": {\"dec_ok\": %u, \"dec_err\": %u, \"frames\": %" PRIu64 ", \"enc_ok\": %u, \"enc_err\": %u, \"enc_frames\": %" PRIu64 ", \"zc_hits\": %" PRIu64 "},\n"
        "    \"delta\": {\"dec_ok\": %" PRId64 ", \"dec_err\": %" PRId64 ", \"frames\": %" PRId64 ", \"enc_ok\": %" PRId64 ", \"enc_err\": %" PRId64 ", \"enc_frames\": %" PRId64 ", \"zc_hits\": %" PRId64 ", \"monotonic_ok\": %s}\n"
        "  },\n"
        "  \"stages\": {\n"
        "    \"enc_avc\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"bytes_out\": %" PRIu64 ", \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"dec_avc\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"enc_hevc8\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"bytes_out\": %" PRIu64 ", \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"dec_hevc8\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"enc_hevc10\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"bytes_out\": %" PRIu64 ", \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"dec_hevc10\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"elapsed_ms\": %.2f, \"detail\": \"%s\"},\n"
        "    \"pixel_transfer\": {\"passed\": %s, \"skipped\": %s, \"status\": %d, \"frames_in\": %u, \"frames_out\": %u, \"elapsed_ms\": %.2f, \"detail\": \"%s\"}\n"
        "  }\n"
        "}\n",
        overall ? "PASS" : "FAIL",
        r->width, r->height, r->frames, r->require_zc ? "true" : "false",
        r->ioreg_available ? "true" : "false",
        r->before.dec_ok, r->before.dec_err, r->before.dec_frames, r->before.enc_ok, r->before.enc_err, r->before.enc_frames, r->before.zc_hits,
        r->after.dec_ok, r->after.dec_err, r->after.dec_frames, r->after.enc_ok, r->after.enc_err, r->after.enc_frames, r->after.zc_hits,
        r->delta.dec_ok, r->delta.dec_err, r->delta.dec_frames, r->delta.enc_ok, r->delta.enc_err, r->delta.enc_frames, r->delta.zc_hits,
        r->delta.monotonic_ok ? "true" : "false",
        r->enc_avc.passed ? "true" : "false", r->enc_avc.skipped ? "true" : "false", r->enc_avc.status, r->enc_avc.frames_in, r->enc_avc.frames_out, r->enc_avc.bytes_out, r->enc_avc.elapsed_ms, r->enc_avc.detail,
        r->dec_avc.passed ? "true" : "false", r->dec_avc.skipped ? "true" : "false", r->dec_avc.status, r->dec_avc.frames_in, r->dec_avc.frames_out, r->dec_avc.elapsed_ms, r->dec_avc.detail,
        r->enc_hevc8.passed ? "true" : "false", r->enc_hevc8.skipped ? "true" : "false", r->enc_hevc8.status, r->enc_hevc8.frames_in, r->enc_hevc8.frames_out, r->enc_hevc8.bytes_out, r->enc_hevc8.elapsed_ms, r->enc_hevc8.detail,
        r->dec_hevc8.passed ? "true" : "false", r->dec_hevc8.skipped ? "true" : "false", r->dec_hevc8.status, r->dec_hevc8.frames_in, r->dec_hevc8.frames_out, r->dec_hevc8.elapsed_ms, r->dec_hevc8.detail,
        r->enc_hevc10.passed ? "true" : "false", r->enc_hevc10.skipped ? "true" : "false", r->enc_hevc10.status, r->enc_hevc10.frames_in, r->enc_hevc10.frames_out, r->enc_hevc10.bytes_out, r->enc_hevc10.elapsed_ms, r->enc_hevc10.detail,
        r->dec_hevc10.passed ? "true" : "false", r->dec_hevc10.skipped ? "true" : "false", r->dec_hevc10.status, r->dec_hevc10.frames_in, r->dec_hevc10.frames_out, r->dec_hevc10.elapsed_ms, r->dec_hevc10.detail,
        r->transfer.passed ? "true" : "false", r->transfer.skipped ? "true" : "false", r->transfer.status, r->transfer.frames_in, r->transfer.frames_out, r->transfer.elapsed_ms, r->transfer.detail);
    return n > 0 && (size_t)n < out_cap;
}

/* ============================================================================
 * macOS VideoToolbox + IOKit Silicon Harness (Objective-C ARC)
 * ============================================================================ */

#if !defined(BALDUR_VT_VERIFY_CORE_ONLY)

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#import <mach/mach_time.h>

static double baldur_now_ms(void)
{
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    uint64_t t = mach_absolute_time();
    return ((double)t * (double)tb.numer / (double)tb.denom) / 1e6;
}

static int baldur_read_sm8750_video_stats(baldur_vt_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    CFMutableDictionaryRef matching = IOServiceMatching("Sm8750Video");
    if (!matching) return 0;
#if defined(kIOMainPortDefault)
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
#else
    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, matching);
#endif
    if (!svc) return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("baldur-video-stats"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        NSString *ns = (__bridge NSString *)prop;
        const char *utf8 = [ns UTF8String];
        if (utf8) {
            ok = baldur_vt_parse_ioreg_stats(utf8, out);
        }
    }
    CFRelease(prop);
    return ok;
}

static CVPixelBufferRef baldur_create_test_pixel_buffer(uint32_t width, uint32_t height, OSType fmt, uint32_t frame_idx)
{
    const BOOL tenBit = (fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    const uint32_t bprAlign = tenBit ? 256u : 128u;
    const uint32_t scanlines = (height + 31u) & ~31u;
    const uint32_t extBottom = scanlines > height ? (scanlines - height) : 0u;
    NSMutableDictionary *attrs = [NSMutableDictionary dictionaryWithDictionary:@{
        (NSString *)kCVPixelBufferPixelFormatTypeKey: @(fmt),
        (NSString *)kCVPixelBufferWidthKey: @(width),
        (NSString *)kCVPixelBufferHeightKey: @(height),
        (NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(bprAlign),
        (NSString *)kCVPixelBufferPlaneAlignmentKey: @(4096),
        (NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    }];
    if (extBottom > 0) {
        attrs[(NSString *)kCVPixelBufferExtendedPixelsBottomKey] = @(extBottom);
    }

    CVPixelBufferRef pb = NULL;
    CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, width, height, fmt,
                                      (__bridge CFDictionaryRef)attrs, &pb);
    if (cr != kCVReturnSuccess || !pb) return NULL;

    CVPixelBufferLockBaseAddress(pb, 0);
    if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        uint8_t *y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        uint8_t *uv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (uint32_t r = 0; r < height; ++r) {
            uint8_t *row = y + r * yStride;
            for (uint32_t c = 0; c < width; ++c) {
                row[c] = (uint8_t)(16u + ((c + r + frame_idx * 7u) % 219u));
            }
        }
        for (uint32_t r = 0; r < height / 2u; ++r) {
            uint8_t *row = uv + r * uvStride;
            for (uint32_t c = 0; c < width; c += 2u) {
                row[c] = (uint8_t)(64u + ((c / 2u + frame_idx * 3u) & 0x7Fu));
                row[c + 1u] = (uint8_t)(64u + ((r + frame_idx * 5u) & 0x7Fu));
            }
        }
    } else if (tenBit) {
        uint8_t *y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        uint8_t *uv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (uint32_t r = 0; r < height; ++r) {
            uint16_t *row = (uint16_t *)(void *)(y + r * yStride);
            for (uint32_t c = 0; c < width; ++c) {
                uint16_t v10 = (uint16_t)(64u + ((c + r + frame_idx * 9u) % 876u));
                row[c] = (uint16_t)(v10 << 6);
            }
        }
        for (uint32_t r = 0; r < height / 2u; ++r) {
            uint16_t *row = (uint16_t *)(void *)(uv + r * uvStride);
            for (uint32_t c = 0; c < width; c += 2u) {
                row[c] = (uint16_t)((512u << 6));
                row[c + 1u] = (uint16_t)((512u << 6));
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

@interface BaldurEncodedClip : NSObject
@property (nonatomic, strong) NSMutableArray<NSValue *> *samples;
@property (nonatomic, assign) uint64_t totalBytes;
@property (nonatomic, assign) OSStatus lastError;
@end

@implementation BaldurEncodedClip
- (instancetype)init {
    self = [super init];
    if (self) {
        _samples = [NSMutableArray array];
    }
    return self;
}
- (void)dealloc {
    for (NSValue *val in _samples) {
        CMSampleBufferRef sb = (CMSampleBufferRef)[val pointerValue];
        if (sb) CFRelease(sb);
    }
}
@end

static void baldur_encode_output_cb(void *outputCallbackRefCon, void *sourceFrameRefCon,
                                    OSStatus status, VTEncodeInfoFlags infoFlags,
                                    CMSampleBufferRef sampleBuffer)
{
    (void)sourceFrameRefCon;
    (void)infoFlags;
    BaldurEncodedClip *clip = (__bridge BaldurEncodedClip *)outputCallbackRefCon;
    if (status != noErr) {
        clip.lastError = status;
        return;
    }
    if (!sampleBuffer || !CMSampleBufferDataIsReady(sampleBuffer)) return;
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (bb) {
        clip.totalBytes += (uint64_t)CMBlockBufferGetDataLength(bb);
    }
    CFRetain(sampleBuffer);
    [clip.samples addObject:[NSValue valueWithPointer:sampleBuffer]];
}

static BaldurEncodedClip *baldur_run_encode(CMVideoCodecType codec, OSType srcFmt, CFStringRef profileLevel,
                                            uint32_t width, uint32_t height, uint32_t frames,
                                            BOOL requireHw, baldur_vt_stage_t *st)
{
    double t0 = baldur_now_ms();
    BaldurEncodedClip *clip = [[BaldurEncodedClip alloc] init];
    st->frames_in = frames;

    NSDictionary *encSpec = requireHw
        ? @{(NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES}
        : @{(NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES};
    NSDictionary *srcAttrs = @{
        (NSString *)kCVPixelBufferPixelFormatTypeKey: @(srcFmt),
        (NSString *)kCVPixelBufferWidthKey: @(width),
        (NSString *)kCVPixelBufferHeightKey: @(height),
        (NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };

    VTCompressionSessionRef session = NULL;
    OSStatus rc = VTCompressionSessionCreate(kCFAllocatorDefault, (int32_t)width, (int32_t)height,
                                             codec, (__bridge CFDictionaryRef)encSpec,
                                             (__bridge CFDictionaryRef)srcAttrs, NULL,
                                             baldur_encode_output_cb, (__bridge void *)clip, &session);
    if (rc != noErr || !session) {
        st->status = rc;
        st->elapsed_ms = baldur_now_ms() - t0;
        snprintf(st->detail, sizeof(st->detail), "VTCompressionSessionCreate failed (%d)", (int)rc);
        return nil;
    }

    VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    if (profileLevel) {
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, profileLevel);
    }
    int32_t keyInt = 30;
    CFNumberRef cfKeyInt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &keyInt);
    if (cfKeyInt) {
        VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, cfKeyInt);
        CFRelease(cfKeyInt);
    }
    VTCompressionSessionPrepareToEncodeFrames(session);

    for (uint32_t i = 0; i < frames; ++i) {
        CVPixelBufferRef pb = baldur_create_test_pixel_buffer(width, height, srcFmt, i);
        if (!pb) {
            rc = kCVReturnAllocationFailed;
            break;
        }
        CMTime pts = CMTimeMake((int64_t)i, 30);
        CMTime dur = CMTimeMake(1, 30);
        rc = VTCompressionSessionEncodeFrame(session, pb, pts, dur, NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
        if (rc != noErr) break;
    }
    if (rc == noErr) {
        rc = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    }
    VTCompressionSessionInvalidate(session);
    CFRelease(session);

    st->elapsed_ms = baldur_now_ms() - t0;
    st->frames_out = (uint32_t)clip.samples.count;
    st->bytes_out = clip.totalBytes;
    st->status = (rc != noErr) ? rc : clip.lastError;
    st->passed = (st->status == noErr && st->frames_out == frames && st->bytes_out > 0) ? 1 : 0;
    snprintf(st->detail, sizeof(st->detail), "%s hw=%d out=%u/%u",
             st->passed ? "ok" : "encode-error", requireHw ? 1 : 0, st->frames_out, frames);
    return clip;
}

typedef struct {
    uint32_t decoded;
    uint32_t non_zero_pixels;
    OSStatus last_error;
} baldur_decode_ctx_t;

static void baldur_decode_output_cb(void *decompressionOutputRefCon, void *sourceFrameRefCon,
                                    OSStatus status, VTDecodeInfoFlags infoFlags,
                                    CVImageBufferRef imageBuffer, CMTime presentationTimeStamp,
                                    CMTime presentationDuration)
{
    (void)sourceFrameRefCon;
    (void)infoFlags;
    (void)presentationTimeStamp;
    (void)presentationDuration;
    baldur_decode_ctx_t *ctx = (baldur_decode_ctx_t *)decompressionOutputRefCon;
    if (status != noErr) {
        ctx->last_error = status;
        return;
    }
    if (!imageBuffer) return;
    CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    const uint8_t *y = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
    if (y && (y[0] | y[1] | y[2] | y[3]) != 0) {
        ++ctx->non_zero_pixels;
    }
    CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    ++ctx->decoded;
}

static void baldur_run_decode(BaldurEncodedClip *clip, OSType dstFmt, uint32_t width, uint32_t height,
                              baldur_vt_stage_t *st)
{
    double t0 = baldur_now_ms();
    if (!clip || clip.samples.count == 0) {
        st->status = -1;
        snprintf(st->detail, sizeof(st->detail), "no-encoded-samples");
        return;
    }
    CMSampleBufferRef first = (CMSampleBufferRef)[clip.samples[0] pointerValue];
    CMFormatDescriptionRef fmtDesc = CMSampleBufferGetFormatDescription(first);
    if (!fmtDesc) {
        st->status = -2;
        snprintf(st->detail, sizeof(st->detail), "missing-format-desc");
        return;
    }

    const BOOL tenBit = (dstFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    const uint32_t bprAlign = tenBit ? 256u : 128u;
    const uint32_t scanlines = (height + 31u) & ~31u;
    const uint32_t extBottom = scanlines > height ? (scanlines - height) : 0u;
    NSDictionary *decSpec = @{
        (NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES,
    };
    NSMutableDictionary *dstAttrs = [NSMutableDictionary dictionaryWithDictionary:@{
        (NSString *)kCVPixelBufferPixelFormatTypeKey: @(dstFmt),
        (NSString *)kCVPixelBufferWidthKey: @(width),
        (NSString *)kCVPixelBufferHeightKey: @(height),
        (NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(bprAlign),
        (NSString *)kCVPixelBufferPlaneAlignmentKey: @(4096),
        (NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    }];
    if (extBottom > 0) {
        dstAttrs[(NSString *)kCVPixelBufferExtendedPixelsBottomKey] = @(extBottom);
    }

    baldur_decode_ctx_t ctx = {0, 0, noErr};
    VTDecompressionOutputCallbackRecord cbRec = {baldur_decode_output_cb, &ctx};
    VTDecompressionSessionRef session = NULL;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmtDesc,
                                               (__bridge CFDictionaryRef)decSpec,
                                               (__bridge CFDictionaryRef)dstAttrs,
                                               &cbRec, &session);
    if (rc != noErr || !session) {
        st->status = rc;
        st->elapsed_ms = baldur_now_ms() - t0;
        snprintf(st->detail, sizeof(st->detail), "VTDecompressionSessionCreate failed (%d)", (int)rc);
        return;
    }

    st->frames_in = (uint32_t)clip.samples.count;
    for (NSValue *val in clip.samples) {
        CMSampleBufferRef sb = (CMSampleBufferRef)[val pointerValue];
        VTDecodeInfoFlags flagsOut = 0;
        rc = VTDecompressionSessionDecodeFrame(session, sb, 0, NULL, &flagsOut);
        if (rc != noErr) break;
    }
    if (rc == noErr) {
        rc = VTDecompressionSessionWaitForAsynchronousFrames(session);
    }
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);

    st->elapsed_ms = baldur_now_ms() - t0;
    st->frames_out = ctx.decoded;
    st->status = (rc != noErr) ? rc : ctx.last_error;
    st->passed = (st->status == noErr && ctx.decoded == st->frames_in && ctx.non_zero_pixels > 0) ? 1 : 0;
    snprintf(st->detail, sizeof(st->detail), "%s hw=1 decoded=%u/%u nz=%u",
             st->passed ? "ok" : "decode-error", ctx.decoded, st->frames_in, ctx.non_zero_pixels);
}

static void baldur_run_pixel_transfer(uint32_t width, uint32_t height, uint32_t frames, baldur_vt_stage_t *st)
{
    double t0 = baldur_now_ms();
    st->frames_in = frames;
    VTPixelTransferSessionRef session = NULL;
    OSStatus rc = VTPixelTransferSessionCreate(kCFAllocatorDefault, &session);
    if (rc != noErr || !session) {
        st->status = rc;
        st->elapsed_ms = baldur_now_ms() - t0;
        snprintf(st->detail, sizeof(st->detail), "VTPixelTransferSessionCreate failed (%d)", (int)rc);
        return;
    }

    const uint32_t dstW = (width >= 1280u) ? 1280u : width;
    const uint32_t dstH = (height >= 720u) ? 720u : height;
    CVPixelBufferRef dstPb = NULL;
    NSDictionary *dstAttrs = @{(NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, dstW, dstH, kCVPixelFormatType_32BGRA,
                                      (__bridge CFDictionaryRef)dstAttrs, &dstPb);
    if (cr != kCVReturnSuccess || !dstPb) {
        VTPixelTransferSessionInvalidate(session);
        CFRelease(session);
        st->status = cr;
        st->elapsed_ms = baldur_now_ms() - t0;
        snprintf(st->detail, sizeof(st->detail), "dst CVPixelBufferCreate failed (%d)", (int)cr);
        return;
    }

    uint32_t done = 0;
    for (uint32_t i = 0; i < frames; ++i) {
        CVPixelBufferRef srcPb = baldur_create_test_pixel_buffer(width, height,
                                                                 kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, i);
        if (!srcPb) {
            rc = kCVReturnAllocationFailed;
            break;
        }
        rc = VTPixelTransferSessionTransferImage(session, srcPb, dstPb);
        CVPixelBufferRelease(srcPb);
        if (rc != noErr) break;
        ++done;
    }

    CVPixelBufferRelease(dstPb);
    VTPixelTransferSessionInvalidate(session);
    CFRelease(session);

    st->elapsed_ms = baldur_now_ms() - t0;
    st->frames_out = done;
    st->status = rc;
    st->passed = (rc == noErr && done == frames) ? 1 : 0;
    snprintf(st->detail, sizeof(st->detail), "%s NV12->BGRA %ux%u->%ux%u",
             st->passed ? "ok" : "transfer-error", width, height, dstW, dstH);
}

static void baldur_vt_usage(void)
{
    printf("Usage: baldur-vt-verify [--quick] [--width N] [--height N] [--frames N]\n"
           "                        [--skip-encode] [--skip-decode] [--skip-transfer] [--require-zc] [--json]\n");
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        uint32_t width = 1280u, height = 720u, frames = 16u;
        BOOL skipEncode = NO, skipDecode = NO, skipTransfer = NO, requireZc = NO;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--quick") == 0) {
                width = 640u; height = 368u; frames = 8u;
            } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
                width = (uint32_t)strtoul(argv[++i], NULL, 10);
            } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
                height = (uint32_t)strtoul(argv[++i], NULL, 10);
            } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
                frames = (uint32_t)strtoul(argv[++i], NULL, 10);
            } else if (strcmp(argv[i], "--skip-encode") == 0) {
                skipEncode = YES;
            } else if (strcmp(argv[i], "--skip-decode") == 0) {
                skipDecode = YES;
            } else if (strcmp(argv[i], "--skip-transfer") == 0) {
                skipTransfer = YES;
            } else if (strcmp(argv[i], "--require-zc") == 0) {
                requireZc = YES;
            } else if (strcmp(argv[i], "--json") == 0) {
                /* default output format is JSON */
            } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                baldur_vt_usage();
                return 0;
            } else {
                fprintf(stderr, "baldur-vt-verify: unknown option: %s\n", argv[i]);
                return 2;
            }
        }
        if (width < 64u || height < 64u || (width & 1u) || (height & 1u) || frames == 0u) {
            fprintf(stderr, "baldur-vt-verify: invalid geometry/frames (%ux%u, frames=%u)\n", width, height, frames);
            return 2;
        }

        baldur_vt_report_t rep;
        memset(&rep, 0, sizeof(rep));
        rep.width = width;
        rep.height = height;
        rep.frames = frames;
        rep.require_zc = requireZc ? 1 : 0;
        rep.ioreg_available = baldur_read_sm8750_video_stats(&rep.before);

        BaldurEncodedClip *avcClip = nil;
        BaldurEncodedClip *hevc8Clip = nil;
        BaldurEncodedClip *hevc10Clip = nil;

        if (skipEncode) {
            rep.enc_avc.skipped = rep.enc_hevc8.skipped = rep.enc_hevc10.skipped = 1;
            snprintf(rep.enc_avc.detail, sizeof(rep.enc_avc.detail), "skipped");
            snprintf(rep.enc_hevc8.detail, sizeof(rep.enc_hevc8.detail), "skipped");
            snprintf(rep.enc_hevc10.detail, sizeof(rep.enc_hevc10.detail), "skipped");
        } else {
            avcClip = baldur_run_encode(kCMVideoCodecType_H264, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                        kVTProfileLevel_H264_High_AutoLevel, width, height, frames, YES, &rep.enc_avc);
            hevc8Clip = baldur_run_encode(kCMVideoCodecType_HEVC, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                          kVTProfileLevel_HEVC_Main_AutoLevel, width, height, frames, YES, &rep.enc_hevc8);
            /* Note: Iris VPU 4.0 HW encoder is 8-bit; allow SW fallback for generating Main10 decode test input. */
            hevc10Clip = baldur_run_encode(kCMVideoCodecType_HEVC, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                                           kVTProfileLevel_HEVC_Main10_AutoLevel, width, height, frames, NO, &rep.enc_hevc10);
        }

        if (skipDecode || skipEncode) {
            rep.dec_avc.skipped = rep.dec_hevc8.skipped = rep.dec_hevc10.skipped = 1;
            snprintf(rep.dec_avc.detail, sizeof(rep.dec_avc.detail), "skipped");
            snprintf(rep.dec_hevc8.detail, sizeof(rep.dec_hevc8.detail), "skipped");
            snprintf(rep.dec_hevc10.detail, sizeof(rep.dec_hevc10.detail), "skipped");
        } else {
            baldur_run_decode(avcClip, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, width, height, &rep.dec_avc);
            baldur_run_decode(hevc8Clip, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, width, height, &rep.dec_hevc8);
            baldur_run_decode(hevc10Clip, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, width, height, &rep.dec_hevc10);
        }

        if (skipTransfer) {
            rep.transfer.skipped = 1;
            snprintf(rep.transfer.detail, sizeof(rep.transfer.detail), "skipped");
        } else {
            baldur_run_pixel_transfer(width, height, frames, &rep.transfer);
        }

        if (rep.ioreg_available) {
            (void)baldur_read_sm8750_video_stats(&rep.after);
            baldur_vt_stats_delta(&rep.before, &rep.after, &rep.delta);
        }

        char json[4096];
        if (!baldur_vt_format_verdict_json(&rep, json, sizeof(json))) {
            fprintf(stderr, "baldur-vt-verify: failed to format JSON report\n");
            return 1;
        }
        fputs(json, stdout);
        return baldur_vt_overall_pass(&rep) ? 0 : 1;
    }
}

#endif /* !BALDUR_VT_VERIFY_CORE_ONLY */
