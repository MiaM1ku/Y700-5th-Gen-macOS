/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 Linux/macOS host unit tests for tools/baldur-vt-verify/baldur_vt_verify.m:
 * validates Annex-B <-> AVCC/HVCC NAL framing, avcC/hvcC configuration record encoding/parsing,
 * Sm8750Video IOReg baldur-video-stats parsing, delta accounting, and JSON verdict formatting.
 */
#define BALDUR_VT_VERIFY_CORE_ONLY 1
#include "../baldur_vt_verify.m"

static unsigned g_checks = 0;
#define CHECK(expr)                                                                               \
    do {                                                                                          \
        if (!(expr)) {                                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                       \
            exit(1);                                                                              \
        }                                                                                         \
        ++g_checks;                                                                               \
    } while (0)

static void test_ioreg_stats_parser_and_delta(void)
{
    /* Real live TB-323FU ioreg.txt line */
    const char *before_str =
        "dec=21/0 frames=6399 enc=4/0 enc-frames=1971 zc-hits=0 "
        "last[sid=5636001e rc=0 c=1 640x368 N=10 dec=9 etype=00000000]";
    const char *after_str =
        "dec=24/0 frames=6447 enc=6/0 enc-frames=2003 zc-hits=42 "
        "last[sid=56360022 rc=0 c=2 1280x720 N=8 dec=16 etype=00000000]";

    baldur_vt_stats_t b, a;
    baldur_vt_delta_t d;
    CHECK(baldur_vt_parse_ioreg_stats(before_str, &b) == 1);
    CHECK(b.valid == 1 && b.dec_ok == 21 && b.dec_err == 0 && b.dec_frames == 6399);
    CHECK(b.enc_ok == 4 && b.enc_err == 0 && b.enc_frames == 1971 && b.zc_hits == 0);

    CHECK(baldur_vt_parse_ioreg_stats(after_str, &a) == 1);
    CHECK(a.valid == 1 && a.dec_ok == 24 && a.dec_err == 0 && a.dec_frames == 6447);
    CHECK(a.enc_ok == 6 && a.enc_err == 0 && a.enc_frames == 2003 && a.zc_hits == 42);

    baldur_vt_stats_delta(&b, &a, &d);
    CHECK(d.monotonic_ok == 1);
    CHECK(d.dec_ok == 3 && d.dec_err == 0 && d.dec_frames == 48);
    CHECK(d.enc_ok == 2 && d.enc_err == 0 && d.enc_frames == 32 && d.zc_hits == 42);

    /* Non-monotonic regression must flag monotonic_ok=0 */
    baldur_vt_stats_t reg = a;
    reg.dec_frames = b.dec_frames - 1;
    baldur_vt_stats_delta(&b, &reg, &d);
    CHECK(d.monotonic_ok == 0 && d.dec_frames == -1);

    /* Malformed strings must fail cleanly */
    baldur_vt_stats_t bad;
    CHECK(baldur_vt_parse_ioreg_stats("", &bad) == 0);
    CHECK(baldur_vt_parse_ioreg_stats("dec=21 frames=10 enc=1/0 enc-frames=1 zc-hits=0", &bad) == 0);
    CHECK(baldur_vt_parse_ioreg_stats("dec=21/0 frames=abc enc=1/0 enc-frames=1 zc-hits=0", &bad) == 0);
    CHECK(baldur_vt_parse_ioreg_stats("dec=21/0 frames=10 enc=1/0 enc-frames=1", &bad) == 0);
    CHECK(baldur_vt_parse_ioreg_stats("xdec=21/0 frames=10 enc=1/0 enc-frames=1 zc-hits=0", &bad) == 0);
}

static void test_annexb_avcc_roundtrip(void)
{
    /* Mixed 4-byte and 3-byte Annex-B start codes: SPS + PPS + IDR slice */
    const uint8_t annexb[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9,
        0x00, 0x00, 0x01,       0x68, 0xEE, 0x3C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x33, 0xFF,
    };
    uint8_t avcc[128];
    uint8_t back[128];
    size_t avcc_len = 0, back_len = 0;
    uint32_t nals1 = 0, nals2 = 0;

    CHECK(baldur_vt_annexb_to_avcc(annexb, sizeof(annexb), avcc, sizeof(avcc), &avcc_len, &nals1) == 1);
    CHECK(nals1 == 3u);
    CHECK(avcc_len == (4 + 6) + (4 + 4) + (4 + 6));
    CHECK(baldur_vt_read_be32(avcc) == 6u && avcc[4] == 0x67u);
    CHECK(baldur_vt_read_be32(avcc + 10) == 4u && avcc[14] == 0x68u);
    CHECK(baldur_vt_read_be32(avcc + 18) == 6u && avcc[22] == 0x65u);

    CHECK(baldur_vt_avcc_to_annexb(avcc, avcc_len, back, sizeof(back), &back_len, &nals2) == 1);
    CHECK(nals2 == 3u);
    CHECK(back_len == (4 + 6) + (4 + 4) + (4 + 6));
    CHECK(back[0] == 0 && back[1] == 0 && back[2] == 0 && back[3] == 1 && back[4] == 0x67u);
    CHECK(back[10] == 0 && back[11] == 0 && back[12] == 0 && back[13] == 1 && back[14] == 0x68u);
    CHECK(back[18] == 0 && back[19] == 0 && back[20] == 0 && back[21] == 1 && back[22] == 0x65u);

    /* Reject malformed / truncated / buffer-too-small inputs */
    const uint8_t no_sc[] = {0x67, 0x64, 0x00, 0x1F};
    CHECK(baldur_vt_annexb_to_avcc(no_sc, sizeof(no_sc), avcc, sizeof(avcc), &avcc_len, &nals1) == 0);
    CHECK(baldur_vt_annexb_to_avcc(annexb, sizeof(annexb), avcc, 8, &avcc_len, &nals1) == 0);
    CHECK(baldur_vt_avcc_to_annexb(avcc, avcc_len - 1, back, sizeof(back), &back_len, &nals2) == 0);
    const uint8_t zero_nal[] = {0x00, 0x00, 0x00, 0x00};
    CHECK(baldur_vt_avcc_to_annexb(zero_nal, sizeof(zero_nal), back, sizeof(back), &back_len, &nals2) == 0);
}

static void test_avcc_and_hvcc_records(void)
{
    /* avcC record build & parse */
    const uint8_t avc_sps[] = {0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9, 0x40};
    const uint8_t avc_pps[] = {0x68, 0xEE, 0x3C, 0x80};
    uint8_t avcc_rec[64];
    size_t avcc_len = 0, sps_len = 0, pps_len = 0;
    uint8_t profile = 0, level = 0, nal_len_bytes = 0;

    CHECK(baldur_vt_build_avcc_record(avc_sps, sizeof(avc_sps), avc_pps, sizeof(avc_pps),
                                      avcc_rec, sizeof(avcc_rec), &avcc_len) == 1);
    CHECK(baldur_vt_parse_avcc_record(avcc_rec, avcc_len, &profile, &level, &nal_len_bytes,
                                      &sps_len, &pps_len) == 1);
    CHECK(profile == 0x64u && level == 0x28u && nal_len_bytes == 4u);
    CHECK(sps_len == sizeof(avc_sps) && pps_len == sizeof(avc_pps));

    /* Reject wrong NAL types or truncated record */
    CHECK(baldur_vt_build_avcc_record(avc_pps, sizeof(avc_pps), avc_pps, sizeof(avc_pps),
                                      avcc_rec, sizeof(avcc_rec), &avcc_len) == 0);
    CHECK(baldur_vt_parse_avcc_record(avcc_rec, avcc_len - 1, &profile, &level, &nal_len_bytes,
                                      &sps_len, &pps_len) == 0);

    /* hvcC record build & parse (8-bit Main and 10-bit Main10) */
    const uint8_t hevc_vps[] = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF}; /* NAL type 32 */
    const uint8_t hevc_sps[] = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03}; /* NAL type 33 */
    const uint8_t hevc_pps[] = {0x44, 0x01, 0xC1, 0x73, 0xD1, 0x89}; /* NAL type 34 */
    uint8_t hvcc_rec[128];
    size_t hvcc_len = 0, vlen = 0, slen = 0, plen = 0;
    uint8_t arrays = 0, depth = 0;

    for (uint8_t d = 8u; d <= 10u; d += 2u) {
        CHECK(baldur_vt_build_hvcc_record(hevc_vps, sizeof(hevc_vps), hevc_sps, sizeof(hevc_sps),
                                          hevc_pps, sizeof(hevc_pps), d, hvcc_rec, sizeof(hvcc_rec), &hvcc_len) == 1);
        CHECK(baldur_vt_parse_hvcc_record(hvcc_rec, hvcc_len, &nal_len_bytes, &arrays, &depth,
                                          &vlen, &slen, &plen) == 1);
        CHECK(nal_len_bytes == 4u && arrays == 3u && depth == d);
        CHECK(vlen == sizeof(hevc_vps) && slen == sizeof(hevc_sps) && plen == sizeof(hevc_pps));
    }

    /* Reject invalid bit depth & swapped NAL types */
    CHECK(baldur_vt_build_hvcc_record(hevc_vps, sizeof(hevc_vps), hevc_sps, sizeof(hevc_sps),
                                      hevc_pps, sizeof(hevc_pps), 12u, hvcc_rec, sizeof(hvcc_rec), &hvcc_len) == 0);
    CHECK(baldur_vt_build_hvcc_record(hevc_sps, sizeof(hevc_sps), hevc_sps, sizeof(hevc_sps),
                                      hevc_pps, sizeof(hevc_pps), 8u, hvcc_rec, sizeof(hvcc_rec), &hvcc_len) == 0);
    CHECK(baldur_vt_parse_hvcc_record(hvcc_rec, hvcc_len - 2, &nal_len_bytes, &arrays, &depth,
                                      &vlen, &slen, &plen) == 0);
}

static void test_json_verdict_formatting(void)
{
    baldur_vt_report_t r;
    memset(&r, 0, sizeof(r));
    r.width = 1280;
    r.height = 720;
    r.frames = 16;
    r.require_zc = 1;
    r.ioreg_available = 1;
    CHECK(baldur_vt_parse_ioreg_stats("dec=10/0 frames=100 enc=2/0 enc-frames=20 zc-hits=0", &r.before) == 1);
    CHECK(baldur_vt_parse_ioreg_stats("dec=13/0 frames=148 enc=4/0 enc-frames=52 zc-hits=36", &r.after) == 1);
    baldur_vt_stats_delta(&r.before, &r.after, &r.delta);

    r.enc_avc.passed = 1;    snprintf(r.enc_avc.detail, sizeof(r.enc_avc.detail), "ok");
    r.dec_avc.passed = 1;    snprintf(r.dec_avc.detail, sizeof(r.dec_avc.detail), "ok");
    r.enc_hevc8.passed = 1;  snprintf(r.enc_hevc8.detail, sizeof(r.enc_hevc8.detail), "ok");
    r.dec_hevc8.passed = 1;  snprintf(r.dec_hevc8.detail, sizeof(r.dec_hevc8.detail), "ok");
    r.enc_hevc10.passed = 1; snprintf(r.enc_hevc10.detail, sizeof(r.enc_hevc10.detail), "ok");
    r.dec_hevc10.passed = 1; snprintf(r.dec_hevc10.detail, sizeof(r.dec_hevc10.detail), "ok");
    r.transfer.passed = 1;   snprintf(r.transfer.detail, sizeof(r.transfer.detail), "ok");

    char json[4096];
    CHECK(baldur_vt_overall_pass(&r) == 1);
    CHECK(baldur_vt_format_verdict_json(&r, json, sizeof(json)) == 1);
    CHECK(strstr(json, "\"verdict\": \"PASS\"") != NULL);
    CHECK(strstr(json, "\"zc_hits\": 36") != NULL);

    /* If require_zc=1 and delta.zc_hits == 0 -> verdict MUST be FAIL */
    r.delta.zc_hits = 0;
    CHECK(baldur_vt_overall_pass(&r) == 0);
    CHECK(baldur_vt_format_verdict_json(&r, json, sizeof(json)) == 1);
    CHECK(strstr(json, "\"verdict\": \"FAIL\"") != NULL);

    /* If dec_err incremented -> verdict MUST be FAIL even when require_zc=0 */
    r.require_zc = 0;
    r.delta.dec_err = 1;
    CHECK(baldur_vt_overall_pass(&r) == 0);
}

int main(void)
{
    test_ioreg_stats_parser_and_delta();
    test_annexb_avcc_roundtrip();
    test_avcc_and_hvcc_records();
    test_json_verdict_formatting();
    printf("baldur-vt-verify host: all tests passed (%u checks)\n", g_checks);
    return 0;
}
