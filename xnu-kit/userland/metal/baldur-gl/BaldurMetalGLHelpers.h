// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable C++17 helpers for BaldurMetalGL (OpenGL-over-Metal AppleMetalOpenGLRenderer
// compatibility shim for NativeAdrenoMetal on Lenovo Legion Tab Y700 5th Gen / SM8850).
// Kept free of Apple-only headers so every framing, MTLB-wrapping, drawable-geometry,
// viewport-sanitization, and selector-filter rule is host-testable under ASan+UBSan.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace baldur_metal_gl {

static constexpr size_t kMaxAirBitcodeBytes = 64u << 20;
static constexpr uint32_t kMaxDrawableDim = 16384u;

// Matches Metal's MTLFunctionType enum values.
enum FunctionType : uint32_t {
    kFnVertex = 1u,
    kFnFragment = 2u,
    kFnKernel = 3u,
};

inline bool isMtlbOrFat(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u) return false;
    if (memcmp(bytes, "MTLB", 4u) == 0) return true;
    // Universal / Mach-O fat magic (big-endian 0xCAFEBABE / 0xBEBAFECA / 0xCAFEBABF).
    uint32_t magic = 0u;
    memcpy(&magic, bytes, 4u);
    return magic == 0xBEBAFECAu || magic == 0xCAFEBABEu ||
           magic == 0xBFBAFECAu || magic == 0xCAFEBABFu;
}

inline bool validateLlvmBitcode(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u || len > kMaxAirBitcodeBytes) return false;
    // Raw LLVM bitcode: 'B', 'C', 0xC0, 0xDE.
    if (bytes[0] == 'B' && bytes[1] == 'C' && bytes[2] == 0xC0u && bytes[3] == 0xDEu) {
        return true;
    }
    // Darwin LLVM bitcode wrapper: magic 0x0B17C0DE (little-endian: DE C0 17 0B), 20-byte header.
    uint32_t magic = 0u;
    memcpy(&magic, bytes, 4u);
    if (magic == 0x0B17C0DEu) {
        if (len < 20u) return false;
        uint32_t innerOff = 0u, innerLen = 0u;
        memcpy(&innerOff, bytes + 8u, 4u);
        memcpy(&innerLen, bytes + 12u, 4u);
        if (innerOff < 20u || innerLen < 4u) return false;
        if (innerOff > len || innerLen > len - innerOff) return false;
        const uint8_t *inner = bytes + innerOff;
        return inner[0] == 'B' && inner[1] == 'C' && inner[2] == 0xC0u && inner[3] == 0xDEu;
    }
    return false;
}

inline bool mtlbFunctionType(uint32_t fnType, uint8_t *outType) {
    if (!outType) return false;
    switch (fnType) {
        case kFnVertex:   *outType = 0u; return true;
        case kFnFragment: *outType = 1u; return true;
        case kFnKernel:   *outType = 2u; return true;
        default:          return false;
    }
}

// Minimum GLCoreIR (bitcodeType == 1) pluginData lengths matching Apple's libGLDPlugin
// GLDVertexShader / GLDFragmentShader / GLDComputeShader constructors (real sizes are
// 128B/132B VS, 116B FS, 32B Compute).
inline size_t minGlCorePluginDataSize(uint32_t fnType) {
    switch (fnType) {
        case kFnVertex:   return 0x7cu;
        case kFnFragment: return 0x6cu;
        case kFnKernel:   return 0x18u;
        default:          return 0u;
    }
}

inline bool validateGlirHeader(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u || len > kMaxAirBitcodeBytes) return false;
    uint32_t kind = 0u;
    memcpy(&kind, bytes, 4u);
    if (kind == 0u) {
        return len >= 8u && validateLlvmBitcode(bytes + 4u, len - 4u);
    }
    if (kind == 1u || kind == 2u || kind == 4u) {
        return len >= 16u;
    }
    if (kind == 3u) {
        if (len < 28u) return false;
        int32_t numOps = 0, c1 = 0, c2 = 0, c3 = 0;
        memcpy(&numOps, bytes + 4u, 4u);
        memcpy(&c1, bytes + 8u, 4u);
        memcpy(&c2, bytes + 12u, 4u);
        memcpy(&c3, bytes + 16u, 4u);
        static constexpr int32_t kMaxGlCoreCount = 1 << 20;
        return numOps >= 0 && numOps <= kMaxGlCoreCount &&
               c1 >= 1 && c1 <= kMaxGlCoreCount &&
               c2 >= 1 && c2 <= kMaxGlCoreCount &&
               c3 >= 1 && c3 <= kMaxGlCoreCount;
    }
    if (kind == 0x0B17C0DEu) {
        return validateLlvmBitcode(bytes, len);
    }
    return false;
}

// Wrap validated AIR LLVM bitcode into a standard single-function macOS MTLB v2.7 container
// accepted by NativeAdrenoMetal's newLibraryWithData:error: (metal2vulkan MTLB parser).
inline bool wrapAirBitcodeAsMtlb(const uint8_t *bcBytes,
                                 size_t bcLen,
                                 const char *fnName,
                                 uint32_t fnType,
                                 const uint8_t bcSha256[32],
                                 std::vector<uint8_t> &out) {
    out.clear();
    if (!validateLlvmBitcode(bcBytes, bcLen) || !bcSha256) return false;
    uint8_t mtype = 0u;
    if (!mtlbFunctionType(fnType, &mtype)) return false;
    const char *name = (fnName && fnName[0] != '\0') ? fnName : "__main";
    const size_t nameLen = strnlen(name, 65535u);
    if (nameLen == 0u || nameLen >= 65535u) return false;

    auto pushLe16 = [](std::vector<uint8_t> &v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    };
    auto pushLe32 = [](std::vector<uint8_t> &v, uint32_t x) {
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
    };
    auto pushLe64 = [](std::vector<uint8_t> &v, uint64_t x) {
        for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
    };
    auto pushTag = [&](std::vector<uint8_t> &v, const char tag[4], const void *payload, uint16_t plen) {
        v.insert(v.end(), reinterpret_cast<const uint8_t *>(tag), reinterpret_cast<const uint8_t *>(tag) + 4);
        pushLe16(v, plen);
        if (plen > 0u && payload) {
            const auto *p = static_cast<const uint8_t *>(payload);
            v.insert(v.end(), p, p + plen);
        }
    };

    std::vector<uint8_t> rec;
    rec.reserve(128u + nameLen);
    pushLe32(rec, 0u); // record size placeholder
    {
        std::vector<uint8_t> nameBuf(reinterpret_cast<const uint8_t *>(name),
                                     reinterpret_cast<const uint8_t *>(name) + nameLen);
        nameBuf.push_back(0u);
        pushTag(rec, "NAME", nameBuf.data(), static_cast<uint16_t>(nameBuf.size()));
    }
    pushTag(rec, "TYPE", &mtype, 1u);
    pushTag(rec, "HASH", bcSha256, 32u);
    {
        uint8_t mdsz[8];
        const uint64_t sz64 = static_cast<uint64_t>(bcLen);
        memcpy(mdsz, &sz64, 8u);
        pushTag(rec, "MDSZ", mdsz, 8u);
    }
    {
        uint8_t offt[24] = {};
        pushTag(rec, "OFFT", offt, 24u);
    }
    {
        const uint16_t vers[4] = { 2u, 6u, 3u, 1u };
        pushTag(rec, "VERS", vers, 8u);
    }
    rec.insert(rec.end(), reinterpret_cast<const uint8_t *>("ENDT"),
               reinterpret_cast<const uint8_t *>("ENDT") + 4);
    const uint32_t recSize = static_cast<uint32_t>(rec.size());
    memcpy(rec.data(), &recSize, 4u);

    const uint64_t fnSecOff = 88ULL;
    const uint64_t fnSecLen = static_cast<uint64_t>(recSize);
    // Library-level tag list immediately follows fnSecOff + 4 + fnSecLen (terminated by "ENDT").
    const uint64_t libTagsEnd = fnSecOff + 4ULL + fnSecLen + 4ULL;
    // Empty per-function public & private metadata records (\x08\x00\x00\x00ENDT), matching macOS
    // MTLB v2.7 layout and satisfying metal2vulkan's section bounds checks (all offsets >= 88).
    const uint64_t pubSecOff = libTagsEnd;
    const uint64_t pubSecLen = 8ULL;
    const uint64_t privSecOff = pubSecOff + pubSecLen;
    const uint64_t privSecLen = 8ULL;
    const uint64_t bcSecOff = privSecOff + privSecLen;
    const uint64_t bcSecLen = static_cast<uint64_t>(bcLen);
    if (bcSecOff > std::numeric_limits<uint64_t>::max() - bcSecLen) return false;
    const uint64_t totalSize = bcSecOff + bcSecLen;
    if (totalSize > kMaxAirBitcodeBytes) return false;

    out.reserve(static_cast<size_t>(totalSize));
    out.insert(out.end(), reinterpret_cast<const uint8_t *>("MTLB"),
               reinterpret_cast<const uint8_t *>("MTLB") + 4);
    pushLe16(out, 0x8001u); // macOS platform
    pushLe16(out, 2u);      // version_major
    pushLe16(out, 7u);      // version_minor
    out.push_back(0u);      // file_type
    out.push_back(0x81u);   // os_id
    pushLe16(out, 15u);     // os_major
    pushLe16(out, 0u);      // os_minor
    pushLe64(out, totalSize);
    pushLe64(out, fnSecOff);
    pushLe64(out, fnSecLen);
    pushLe64(out, pubSecOff);
    pushLe64(out, pubSecLen);
    pushLe64(out, privSecOff);
    pushLe64(out, privSecLen);
    pushLe64(out, bcSecOff);
    pushLe64(out, bcSecLen);
    pushLe32(out, 1u); // function count
    out.insert(out.end(), rec.begin(), rec.end());
    // Empty library-level tag list terminator.
    out.insert(out.end(), reinterpret_cast<const uint8_t *>("ENDT"),
               reinterpret_cast<const uint8_t *>("ENDT") + 4);
    // Empty public metadata record (\x08\x00\x00\x00ENDT).
    pushLe32(out, 8u);
    out.insert(out.end(), reinterpret_cast<const uint8_t *>("ENDT"),
               reinterpret_cast<const uint8_t *>("ENDT") + 4);
    // Empty private metadata record (\x08\x00\x00\x00ENDT).
    pushLe32(out, 8u);
    out.insert(out.end(), reinterpret_cast<const uint8_t *>("ENDT"),
               reinterpret_cast<const uint8_t *>("ENDT") + 4);
    out.insert(out.end(), bcBytes, bcBytes + bcLen);
    return true;
}

struct DrawableLayout {
    uint32_t width = 1u;
    uint32_t height = 1u;
    uint32_t pixelFormat = 0x42475241u; // 'BGRA'
    uint32_t bytesPerElement = 4u;
    size_t bytesPerRow = 256u;
    size_t allocSize = 1024u;
};

inline bool computeDrawableLayout(uint32_t reqWidth,
                                  uint32_t reqHeight,
                                  uint32_t colorDepthMode,
                                  DrawableLayout &out) {
    uint32_t w = reqWidth ? reqWidth : 1u;
    uint32_t h = reqHeight ? reqHeight : 1u;
    if (w > kMaxDrawableDim) w = kMaxDrawableDim;
    if (h > kMaxDrawableDim) h = kMaxDrawableDim;

    uint32_t fmt = 0x42475241u; // 'BGRA'
    uint32_t bpp = 4u;
    if (colorDepthMode == 0x0bu || colorDepthMode == 0x0cu) {
        fmt = 0x52476841u; // 'RGhA' (RGBA16Float)
        bpp = 8u;
    } else if (colorDepthMode == 0x0du) {
        fmt = 0x52476641u; // 'RGfA' (RGBA32Float)
        bpp = 16u;
    } else if (colorDepthMode == 0x0fu) {
        fmt = 0x5231306bu; // 'R10k' (RGB10A2)
        bpp = 4u;
    }

    const size_t rawRow = static_cast<size_t>(w) * static_cast<size_t>(bpp);
    if (rawRow == 0u || rawRow > std::numeric_limits<size_t>::max() - 255u) return false;
    const size_t bpr = (rawRow + 255u) & ~static_cast<size_t>(255u);
    const size_t alignedH = (static_cast<size_t>(h) + 3u) & ~static_cast<size_t>(3u);
    if (alignedH == 0u || bpr > std::numeric_limits<size_t>::max() / alignedH) return false;

    out.width = w;
    out.height = h;
    out.pixelFormat = fmt;
    out.bytesPerElement = bpp;
    out.bytesPerRow = bpr;
    out.allocSize = bpr * alignedH;
    return true;
}

// Sanitize a Metal viewport for NativeAdrenoMetal (metal2vulkan):
// - Preserves negative height (OpenGL Y-flip via VK_KHR_maintenance1) and 0x0 unused slots.
// - Clamps znear/zfar into [0.0, 1.0] (metal2vulkan validates 0 <= z <= 1).
// - Replaces NaN/Inf with safe finite defaults.
inline void sanitizeViewport(double vp[6]) {
    if (!vp) return;
    if (!std::isfinite(vp[0])) vp[0] = 0.0;
    if (!std::isfinite(vp[1])) vp[1] = 0.0;
    if (!std::isfinite(vp[2]) || vp[2] < 0.0) vp[2] = 0.0;
    if (!std::isfinite(vp[3])) vp[3] = 0.0;
    if (!std::isfinite(vp[4])) vp[4] = 0.0;
    if (!std::isfinite(vp[5])) vp[5] = 1.0;
    if (vp[4] < 0.0) vp[4] = 0.0;
    if (vp[4] > 1.0) vp[4] = 1.0;
    if (vp[5] < 0.0) vp[5] = 0.0;
    if (vp[5] > 1.0) vp[5] = 1.0;
}

// AppleMetalOpenGLRenderer must NOT see yInvert resolve SPIs on the render encoder so it
// keeps its shader-blit fallback instead of emitting AGX-only hardware Y-invert resolves.
inline bool isForbiddenRenderEncoderSelector(const char *selName) {
    if (!selName) return false;
    return strcmp(selName, "setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:") == 0 ||
           strcmp(selName, "setDepthResolveTexture:slice:depthPlane:level:yInvert:") == 0 ||
           strcmp(selName, "setStencilResolveTexture:slice:depthPlane:level:yInvert:") == 0;
}

// AppleMetalOpenGLRenderer must NOT see generateMipmapLevel:slice: on textures or blit encoders.
inline bool isForbiddenMipmapSelector(const char *selName) {
    if (!selName) return false;
    return strcmp(selName, "generateMipmapLevel:slice:") == 0;
}

// Pack MTLTextureSwizzleChannels (R, G, B, A enum bytes) into Apple's MTLTextureSPI swizzleKey.
// Default identity swizzle {Red=2, Green=3, Blue=4, Alpha=5} packs to 0x05040302.
inline uint32_t packTextureSwizzleKey(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8u) |
           (static_cast<uint32_t>(b) << 16u) |
           (static_cast<uint32_t>(a) << 24u);
}

static constexpr uint32_t kDefaultIdentitySwizzleKey = 0x05040302u;

} // namespace baldur_metal_gl
