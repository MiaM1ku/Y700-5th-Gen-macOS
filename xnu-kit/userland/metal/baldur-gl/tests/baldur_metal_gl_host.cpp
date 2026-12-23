// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurMetalGLHelpers.h (ASan+UBSan, C++20).
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include "BaldurMetalGLHelpers.h"

using namespace baldur_metal_gl;

static void testBitcodeAndGlirValidation() {
    // Raw LLVM bitcode
    const uint8_t rawBc[16] = { 'B', 'C', 0xC0, 0xDE, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    assert(validateLlvmBitcode(rawBc, sizeof(rawBc)));
    assert(!validateLlvmBitcode(rawBc, 3u));

    // Valid Darwin LLVM wrapper (magic 0x0B17C0DE, offset=20, size=8)
    uint8_t wrapped[28] = { 0xDE, 0xC0, 0x17, 0x0B, 0, 0, 0, 0, 20, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0,
                            'B', 'C', 0xC0, 0xDE, 0xAA, 0xBB, 0xCC, 0xDD };
    assert(validateLlvmBitcode(wrapped, sizeof(wrapped)));

    // Truncated wrapper rejected
    uint8_t badWrap[20] = { 0xDE, 0xC0, 0x17, 0x0B, 0, 0, 0, 0, 20, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0 };
    assert(!validateLlvmBitcode(badWrap, sizeof(badWrap)));

    // GLIR kind=3 header validation
    const uint32_t validKind3[7] = { 3u, 1u, 1u, 1u, 1u, 0u, 0u };
    assert(validateGlirHeader(reinterpret_cast<const uint8_t *>(validKind3), sizeof(validKind3)));

    const uint32_t badKind[7] = { 99u, 1u, 1u, 1u, 1u, 0u, 0u };
    assert(!validateGlirHeader(reinterpret_cast<const uint8_t *>(badKind), sizeof(badKind)));

    const uint32_t zeroCounts[7] = { 3u, 0u, 0u, 1u, 1u, 0u, 0u };
    assert(!validateGlirHeader(reinterpret_cast<const uint8_t *>(zeroCounts), sizeof(zeroCounts)));

    // Per-stage pluginData size thresholds
    assert(minGlCorePluginDataSize(kFnVertex) == 0x7cu);
    assert(minGlCorePluginDataSize(kFnFragment) == 0x6cu);
    assert(minGlCorePluginDataSize(kFnKernel) == 0x18u);
    assert(minGlCorePluginDataSize(99u) == 0u);
}

static void testMtlbWrapperLayout() {
    const uint8_t fakeBc[16] = { 'B', 'C', 0xC0, 0xDE, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    uint8_t fakeSha[32];
    for (uint8_t i = 0; i < 32; ++i) fakeSha[i] = static_cast<uint8_t>(0xA0u + i);

    std::vector<uint8_t> mtlb;
    assert(wrapAirBitcodeAsMtlb(fakeBc, sizeof(fakeBc), "__main", kFnFragment, fakeSha, mtlb));
    assert(mtlb.size() >= 88u + 4u + sizeof(fakeBc));
    assert(memcmp(mtlb.data(), "MTLB", 4u) == 0);
    assert(isMtlbOrFat(mtlb.data(), mtlb.size()));

    uint64_t declaredSz = 0, fnOff = 0, fnLen = 0, pubOff = 0, pubLen = 0, privOff = 0, privLen = 0, bcOff = 0, bcLen = 0;
    memcpy(&declaredSz, mtlb.data() + 16u, 8u);
    memcpy(&fnOff, mtlb.data() + 24u, 8u);
    memcpy(&fnLen, mtlb.data() + 32u, 8u);
    memcpy(&pubOff, mtlb.data() + 40u, 8u);
    memcpy(&pubLen, mtlb.data() + 48u, 8u);
    memcpy(&privOff, mtlb.data() + 56u, 8u);
    memcpy(&privLen, mtlb.data() + 64u, 8u);
    memcpy(&bcOff, mtlb.data() + 72u, 8u);
    memcpy(&bcLen, mtlb.data() + 80u, 8u);
    assert(declaredSz == mtlb.size());
    // metal2vulkan MTLB bounds: all four section offsets >= 88 and in-range.
    assert(fnOff == 88ULL);
    assert(pubOff == fnOff + 4ULL + fnLen + 4ULL && pubOff >= 88ULL && pubLen == 8ULL);
    assert(privOff == pubOff + pubLen && privOff >= 88ULL && privLen == 8ULL);
    assert(bcOff == privOff + privLen && bcOff >= 88ULL && bcLen == sizeof(fakeBc));
    assert(bcOff + bcLen == declaredSz);

    // Library-level tag list terminator right after fnOff + 4 + fnLen.
    assert(memcmp(mtlb.data() + fnOff + 4u + fnLen, "ENDT", 4u) == 0);
    // Empty public & private metadata records (\x08\x00\x00\x00ENDT), matching macOS MTLB v2.7.
    const uint8_t emptyMeta[8] = { 8u, 0u, 0u, 0u, 'E', 'N', 'D', 'T' };
    assert(memcmp(mtlb.data() + pubOff, emptyMeta, 8u) == 0);
    assert(memcmp(mtlb.data() + privOff, emptyMeta, 8u) == 0);

    uint32_t fnCount = 0;
    memcpy(&fnCount, mtlb.data() + fnOff, 4u);
    assert(fnCount == 1u);
    assert(memcmp(mtlb.data() + bcOff, fakeBc, sizeof(fakeBc)) == 0);

    // Locate HASH tag inside function record and verify exact 32-byte digest.
    bool foundHash = false;
    for (size_t i = static_cast<size_t>(fnOff + 4u); i + 38u <= static_cast<size_t>(fnOff + 4u + fnLen); ++i) {
        if (memcmp(mtlb.data() + i, "HASH", 4u) == 0) {
            uint16_t hlen = 0;
            memcpy(&hlen, mtlb.data() + i + 4u, 2u);
            assert(hlen == 32u);
            assert(memcmp(mtlb.data() + i + 6u, fakeSha, 32u) == 0);
            foundHash = true;
            break;
        }
    }
    assert(foundHash);

    // Reject bogus bitcode & unknown function type
    const uint8_t bogus[8] = { 3, 0, 0, 0, 0x58, 0, 0, 0 };
    assert(!wrapAirBitcodeAsMtlb(bogus, sizeof(bogus), "__main", kFnVertex, fakeSha, mtlb));
    assert(!wrapAirBitcodeAsMtlb(fakeBc, sizeof(fakeBc), "__main", 99u, fakeSha, mtlb));
}

static void testDrawableLayout() {
    DrawableLayout d{};
    assert(computeDrawableLayout(300u, 200u, 0x0au, d));
    assert(d.width == 300u && d.height == 200u);
    assert(d.pixelFormat == 0x42475241u && d.bytesPerElement == 4u);
    assert((d.bytesPerRow % 256u) == 0u && d.bytesPerRow == 1280u);
    assert(d.allocSize == 1280u * 200u);

    // 16-bit float 'RGhA' + 4-row padding
    assert(computeDrawableLayout(513u, 257u, 0x0bu, d));
    assert(d.pixelFormat == 0x52476841u && d.bytesPerElement == 8u);
    assert((d.bytesPerRow % 256u) == 0u && d.bytesPerRow == 4352u);
    assert(d.allocSize == 4352u * 260u);

    // Clamp > 16384 and 0 -> 1
    assert(computeDrawableLayout(16385u, 0u, 0x0au, d));
    assert(d.width == 16384u && d.height == 1u);
    assert(d.allocSize == (16384u * 4u) * 4u);
}

static void testViewportAndSelectors() {
    // OpenGL Y-flip viewport preserved, out-of-range znear/zfar clamped to [0, 1]
    double vp[6] = { 0.0, 64.0, 64.0, -64.0, -0.5, 1.5 };
    sanitizeViewport(vp);
    assert(vp[0] == 0.0 && vp[1] == 64.0 && vp[2] == 64.0 && vp[3] == -64.0);
    assert(vp[4] == 0.0 && vp[5] == 1.0);

    // NaN/Inf sanitized
    double bad[6] = { std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                      -10.0, std::numeric_limits<double>::quiet_NaN(),
                      std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() };
    sanitizeViewport(bad);
    assert(bad[0] == 0.0 && bad[1] == 0.0 && bad[2] == 0.0 && bad[3] == 0.0 && bad[4] == 0.0 && bad[5] == 1.0);

    // Forbidden yInvert & mipmap selectors
    assert(isForbiddenRenderEncoderSelector("setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:"));
    assert(isForbiddenRenderEncoderSelector("setDepthResolveTexture:slice:depthPlane:level:yInvert:"));
    assert(isForbiddenRenderEncoderSelector("setStencilResolveTexture:slice:depthPlane:level:yInvert:"));
    assert(!isForbiddenRenderEncoderSelector("setColorResolveTexture:slice:depthPlane:level:atIndex:"));
    assert(isForbiddenMipmapSelector("generateMipmapLevel:slice:"));
    assert(!isForbiddenMipmapSelector("generateMipmapsForTexture:"));

    // MTLTextureSPI swizzleKey packing (Red=2, Green=3, Blue=4, Alpha=5 -> 0x05040302)
    assert(packTextureSwizzleKey(2u, 3u, 4u, 5u) == kDefaultIdentitySwizzleKey);
    assert(packTextureSwizzleKey(2u, 3u, 4u, 1u) == 0x01040302u);
}

int main() {
    testBitcodeAndGlirValidation();
    testMtlbWrapperLayout();
    testDrawableLayout();
    testViewportAndSelectors();
    std::printf("PASS: baldur_metal_gl_host (MTLB v2.7, GLIR framing, drawable 256B/4row, Y-flip viewport, yInvert gate)\n");
    return 0;
}
