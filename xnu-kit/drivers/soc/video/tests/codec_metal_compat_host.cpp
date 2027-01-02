// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for VideoToolbox FourCC alias support (Sm8750VideoCaps.h)
// and NativeMetal YCbCr 10-bit full-range + P3 matrix compatibility (YCbCrFormatCompat.h).
#include <cassert>
#include <cmath>
#include <cstdio>

#include "Sm8750VideoCaps.h"
#include "YCbCrFormatCompat.h"

static void testVideoFourccAliases()
{
    using namespace sm8750video::caps;
    const CodecCaps *hvc1 = findByFourcc(0x68766331u); // 'hvc1'
    const CodecCaps *hev1 = findByFourcc(0x68657631u); // 'hev1'
    assert(hvc1 && hev1 && hvc1 == hev1 && hev1->id == CodecId::Hevc);

    const CodecCaps *avc1 = findByFourcc(0x61766331u); // 'avc1'
    const CodecCaps *avc3 = findByFourcc(0x61766333u); // 'avc3'
    assert(avc1 && avc3 && avc1 == avc3 && avc3->id == CodecId::Avc);

    assert(findByFourcc(0x76703039u)->id == CodecId::Vp9);
    assert(findByFourcc(0x61763031u)->id == CodecId::Av1);
    assert(findByFourcc(0x31323334u) == nullptr);
}

static void testNativeMetalYCbCrCompat()
{
    using namespace nativemetal;
    // 8-bit and 10-bit full-range detection
    assert(isFullRangeYCbCrOsType(makeOsType('4', '2', '0', 'f')));
    assert(isFullRangeYCbCrOsType(makeOsType('4', '4', '4', 'f')));
    assert(isFullRangeYCbCrOsType(makeOsType('x', 'f', '2', '0'))); // 10-bit P010 full-range
    assert(isFullRangeYCbCrOsType(makeOsType('x', 'f', '4', '4')));
    // Video-range formats must remain false
    assert(!isFullRangeYCbCrOsType(makeOsType('4', '2', '0', 'v')));
    assert(!isFullRangeYCbCrOsType(makeOsType('x', '4', '2', '0')));

    // Color matrix resolution (including P3_D65 / DCI_P3 -> BT.709 coefficients)
    double kr = 0.0, kb = 0.0;
    resolveYCbCrMatrixCoeffs("P3_D65", kr, kb);
    assert(std::fabs(kr - 0.2126) < 1e-6 && std::fabs(kb - 0.0722) < 1e-6);
    resolveYCbCrMatrixCoeffs("DCI_P3", kr, kb);
    assert(std::fabs(kr - 0.2126) < 1e-6 && std::fabs(kb - 0.0722) < 1e-6);
    resolveYCbCrMatrixCoeffs("ITU_R_2020", kr, kb);
    assert(std::fabs(kr - 0.2627) < 1e-6 && std::fabs(kb - 0.0593) < 1e-6);
    resolveYCbCrMatrixCoeffs(nullptr, kr, kb);
    assert(std::fabs(kr - 0.299) < 1e-6 && std::fabs(kb - 0.114) < 1e-6);
}

int main()
{
    testVideoFourccAliases();
    testNativeMetalYCbCrCompat();
    std::printf("codec_metal_compat_host: all passed\n");
    return 0;
}
