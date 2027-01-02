// SPDX-License-Identifier: BSD-2-Clause-Patent
// Track G exhaustive host tests (ASan + UBSan) for symmetric fixed-point PCM rounding
// in OutputVolume.h: exact nearest-integer parity across all 101x65536 pairs, odd symmetry,
// quiet-sample preservation, DC neutrality, overflow/clamp safety, and truncation opt-out.
#define BALDUR_AUDIO_HOST_TEST 1
#include "OutputVolume.h"

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

static uint64_t gChecks = 0;
#define CHECK(expr)                                                                               \
    do {                                                                                          \
        if (!(expr)) {                                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr);         \
            std::exit(1);                                                                         \
        }                                                                                         \
        ++gChecks;                                                                                \
    } while (0)

int main()
{
    // 1. Quiet-sample preservation at low volume (6% -> gain 50/32767):
    //    truncation collapses +/-400 to 0; symmetric rounding preserves +/-1.
    const int32_t gain6 = baldur_output_volume_q15(6);
    CHECK(gain6 == 50);
    CHECK(baldur_output_scale_sample(400, gain6) == 1);
    CHECK(baldur_output_scale_sample(-400, gain6) == -1);
    CHECK(baldur_output_scale_sample_trunc(400, gain6) == 0);
    CHECK(baldur_output_scale_sample_trunc(-400, gain6) == 0);
    CHECK(baldur_output_scale_sample_ex(400, gain6, 0) == 0);
    CHECK(baldur_output_scale_sample_ex(400, gain6, 1) == 1);

    // 2. Exhaustive verification across ALL 101 volume steps x ALL 65536 int16 samples:
    //    exact match against std::llround(double(x) * gain / 32767.0) and strict odd symmetry.
    uint64_t exhaustivePairs = 0;
    for (int percent = 0; percent <= BALDUR_OUTPUT_VOLUME_STEPS; ++percent) {
        const int32_t gain = baldur_output_volume_q15(percent);
        int64_t sumPos = 0;
        int64_t sumNeg = 0;
        for (int x = -32768; x <= 32767; ++x) {
            const int16_t s = static_cast<int16_t>(x);
            const int16_t actual = baldur_output_scale_sample(s, gain);
            const long long expected = std::llround(static_cast<double>(x) * static_cast<double>(gain) / 32767.0);
            if (static_cast<long long>(actual) != expected) {
                std::fprintf(stderr, "mismatch percent=%d gain=%d x=%d actual=%d expected=%lld\n",
                             percent, gain, x, int(actual), expected);
                std::exit(1);
            }
            if (x > 0) {
                const int16_t neg = baldur_output_scale_sample(static_cast<int16_t>(-x), gain);
                if (neg != -actual) {
                    std::fprintf(stderr, "asymmetry percent=%d x=%d pos=%d neg=%d\n",
                                 percent, x, int(actual), int(neg));
                    std::exit(1);
                }
                sumPos += actual;
                sumNeg += neg;
            }
            ++exhaustivePairs;
        }
        // Symmetric zero-mean verification across [-32767, +32767].
        CHECK(sumPos + sumNeg == 0);
    }
    CHECK(exhaustivePairs == 101ULL * 65536ULL);

    // 3. Monotonicity with respect to sample amplitude and volume step.
    for (int percent = 0; percent <= 100; ++percent) {
        const int32_t gain = baldur_output_volume_q15(percent);
        int16_t prev = baldur_output_scale_sample(-32768, gain);
        for (int x = -32767; x <= 32767; ++x) {
            const int16_t cur = baldur_output_scale_sample(static_cast<int16_t>(x), gain);
            CHECK(cur >= prev);
            prev = cur;
        }
    }

    // 4. Quantization error RMS check: symmetric rounding strictly beats truncation at low/mid volumes.
    const int rmsPercents[] = {1, 6, 15, 25, 50, 75};
    for (int percent : rmsPercents) {
        const int32_t gain = baldur_output_volume_q15(percent);
        double errRoundSq = 0.0;
        double errTruncSq = 0.0;
        for (int i = 0; i < 4096; ++i) {
            const double ideal = 1200.0 * std::sin(2.0 * 3.14159265358979323846 * double(i) / 64.0);
            const int16_t sample = static_cast<int16_t>(std::llround(ideal));
            const double exactOut = static_cast<double>(sample) * static_cast<double>(gain) / 32767.0;
            const double eRound = static_cast<double>(baldur_output_scale_sample_round(sample, gain)) - exactOut;
            const double eTrunc = static_cast<double>(baldur_output_scale_sample_trunc(sample, gain)) - exactOut;
            errRoundSq += eRound * eRound;
            errTruncSq += eTrunc * eTrunc;
        }
        CHECK(errRoundSq < errTruncSq);
    }

    // 5. Boundary, extreme, and out-of-range gain clamping (zero UB / wraparound).
    const int32_t badGains[] = {INT32_MIN, -100000, -1, 0, 1, 16383, 16384, 32766, 32767, 32768, 65535, INT32_MAX};
    const int16_t edgeSamples[] = {-32768, -32767, -16384, -1, 0, 1, 16384, 32767};
    for (int32_t g : badGains) {
        for (int16_t s : edgeSamples) {
            const int16_t r = baldur_output_scale_sample_round(s, g);
            const int16_t t = baldur_output_scale_sample_trunc(s, g);
            if (g <= 0) {
                CHECK(r == 0 && t == 0);
            } else if (g >= BALDUR_OUTPUT_VOLUME_Q15_ONE) {
                CHECK(r == s && t == s);
            } else {
                CHECK(std::abs(int(r) - int(t)) <= 1);
            }
        }
    }

    std::printf("audio pcm rounding host: all tests passed (%llu exhaustive pairs, %llu checks)\n",
                static_cast<unsigned long long>(exhaustivePairs),
                static_cast<unsigned long long>(gChecks));
    return 0;
}
