// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurMetalGL: lightweight arm64e OpenGL-over-Metal (AppleMetalOpenGLRenderer) compatibility
// shim wrapping NativeAdrenoMetal.bundle on Lenovo Legion Tab Y700 5th Gen (SM8850 / Adreno 840v2).
//
// Keeps the hardware-verified NativeAdrenoMetal (metal2vulkan + Turnip) runtime completely intact
// while adding the AppleMetalOpenGLRenderer SPI surface required by macOS OpenGL clients
// (CorelDRAW 2026 Skia GrGLInterface, Safari/WebKit CGLQueryRendererInfo, NSOpenGLView/CAOpenGLLayer):
//   1. vendorName -> "Qualcomm (NVIDIA-compat)" so GLDDeviceRec::initWithDisplayMask selects
//      the safe 0x140 non-Apple capability table instead of hitting MTLReleaseAssertionFailure.
//   2. GLCoreIR / GLIR / GLESIR -> AIR bitcode compilation via Apple's paired libLLVM +
//      libGLDPlugin<ver>.dylib / libGLVMPlugin<ver>.dylib, wrapped as MTLB v2.7 and loaded
//      directly into NativeAdrenoMetal's newLibraryWithData:error: (-> real NBFunction).
//   3. Pipeline reflection pluginReturnData (vertexPluginReturnData / fragmentPluginReturnData /
//      pluginReturnData / usageFlags) on NBRenderPipelineReflection & NBComputePipelineReflection.
//   4. BaldurGLDrawable (newGLDrawable / setDrawableSurface:... / lookupIOSurfaceAtIndex:) with
//      256B-aligned WriteCombine IOSurfaces created without IOSurfaceIsInUse deadlock.
//   5. Queue & RenderEncoder GL SPIs (setCommandDataCorruptModeSPI:, setQosLevel:, resolve SPIs
//      WITHOUT yInvert variants, sample coverage/mask/positions, depth/stencil write disable,
//      viewport transform enable, alpha test ref, front/back fill mode, and viewport z-clamping).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <CommonCrypto/CommonDigest.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <limits.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "BaldurMetalGLHelpers.h"

@interface IOGPUMetalDevice : NSObject
@end

@interface BaldurMetalGLDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

namespace {

static os_log_t baldurGlLog() {
    static os_log_t sLog = nullptr;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        sLog = os_log_create("org.baldur.BaldurMetalGL", "gl-compat");
    });
    return sLog;
}

static io_service_t gAccelPort = 0;
static os_unfair_lock gBrokerLock = OS_UNFAIR_LOCK_INIT;
static io_connect_t gBrokerConn = 0;
static bool gBrokerTried = false;

static constexpr uint32_t kGlSelBrokerQuery = 20u;
static constexpr uint32_t kGlSelBrokerRegPorts = 21u;
static constexpr uint32_t kGlSelBrokerUnreg = 22u;

using AirLibraryFallbackFn = id (*)(const void *, size_t);
static AirLibraryFallbackFn gAirLibraryFallback = nullptr;

static io_connect_t baldurBrokerConnect() {
    os_unfair_lock_lock(&gBrokerLock);
    if (!gBrokerConn && !gBrokerTried && gAccelPort != 0) {
        gBrokerTried = true;
        io_connect_t conn = 0;
        if (IOServiceOpen(gAccelPort, mach_task_self(), 0u, &conn) == KERN_SUCCESS && conn) {
            gBrokerConn = conn;
        }
    }
    io_connect_t out = gBrokerConn;
    os_unfair_lock_unlock(&gBrokerLock);
    return out;
}

static mach_port_t createIOSurfaceMachPortNoUseCount(IOSurfaceRef surf) {
    if (!surf) return MACH_PORT_NULL;
    using CreatePortWithOptsFn = mach_port_t (*)(IOSurfaceRef, uint64_t);
    static CreatePortWithOptsFn sFn = nullptr;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        sFn = reinterpret_cast<CreatePortWithOptsFn>(
            dlsym(RTLD_DEFAULT, "IOSurfaceCreateMachPortWithOptions"));
    });
    if (sFn) return sFn(surf, 2ULL);
    return IOSurfaceCreateMachPort(surf);
}

static NSData *extractContiguousData(id obj) {
    if (!obj) return nil;
    if ([obj isKindOfClass:[NSData class]]) {
        NSData *d = static_cast<NSData *>(obj);
        if (d.length == 0u) return d;
        return [NSData dataWithBytes:d.bytes length:d.length];
    }
    // dispatch_data_t bridges to OS_dispatch_data.
    const void *buf = nullptr;
    size_t len = 0u;
    dispatch_data_t mapped = dispatch_data_create_map(static_cast<dispatch_data_t>(obj), &buf, &len);
    if (!mapped) return nil;
    if (!buf || len == 0u) return [NSData data];
    return [NSData dataWithBytes:buf length:len];
}

// ============================================================================
// GLIR / GLCoreIR -> AIR LLVM bitcode codegen via paired Apple libLLVM + libGLDPlugin
// ============================================================================
struct GlirCodegenAPI {
    void *(*llvmCtxCreate)(void);
    void *(*llvmWriteBC)(void *mod);
    const char *(*llvmBufStart)(void *mb);
    size_t (*llvmBufSize)(void *mb);
    void (*llvmDispMB)(void *mb);
    void (*llvmDispMod)(void *mod);
    void (*llvmDispCtx)(void *ctx);
    void *(*llvmGetFirstFn)(void *mod);
    void *(*llvmGetNextFn)(void *fn);
    int (*llvmIsDecl)(void *fn);
    const char *(*llvmGetName)(void *val);
    void *(*gldGenPR)(void *ctx, const void *glir, size_t glirLen,
                      const void *plugin, size_t pluginLen,
                      void **outRet, size_t *outRetLen);
    void *(*glesGen)(void *ctx, const void *glir, size_t glirLen);
    bool llvmReady;
};

static void *glirStackTrampoline(void *arg) {
    @autoreleasepool {
        ((__bridge void (^)(void))arg)();
    }
    return nullptr;
}

static void runOnLargeStack(void (^body)(void)) {
    pthread_attr_t attr;
    pthread_t th;
    if (pthread_attr_init(&attr) != 0) {
        body();
        return;
    }
    const bool made = (pthread_attr_setstacksize(&attr, 16u << 20) == 0) &&
                      (pthread_create(&th, &attr, glirStackTrampoline, (__bridge void *)body) == 0);
    pthread_attr_destroy(&attr);
    if (made) {
        pthread_join(th, nullptr);
    } else {
        body();
    }
}

static const GlirCodegenAPI &glirCodegenAPI() {
    static GlirCodegenAPI sApi{};
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        std::vector<std::string> vers;
        char rp[PATH_MAX] = {};
        if (realpath("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/Current", rp)) {
            const char *slash = strrchr(rp, '/');
            if (slash && slash[1] != '\0') vers.emplace_back(slash + 1);
        }
        for (const char *fb : {"32023", "32024", "32025", "32026", "32027"}) {
            if (std::find(vers.begin(), vers.end(), fb) == vers.end()) vers.emplace_back(fb);
        }
        vers.emplace_back("");

        std::string matchedVer;
        for (const auto &v : vers) {
            std::string llvmPath = v.empty()
                ? "/System/Library/PrivateFrameworks/GPUCompiler.framework/Libraries/libLLVM.dylib"
                : ("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/" + v + "/Libraries/libLLVM.dylib");
            void *candLlvm = dlopen(llvmPath.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!candLlvm) continue;
            auto ctxC = reinterpret_cast<void *(*)(void)>(dlsym(candLlvm, "LLVMContextCreate"));
            auto wBC = reinterpret_cast<void *(*)(void *)>(dlsym(candLlvm, "LLVMWriteBitcodeToMemoryBuffer"));
            auto bStart = reinterpret_cast<const char *(*)(void *)>(dlsym(candLlvm, "LLVMGetBufferStart"));
            auto bSize = reinterpret_cast<size_t (*)(void *)>(dlsym(candLlvm, "LLVMGetBufferSize"));
            auto dMB = reinterpret_cast<void (*)(void *)>(dlsym(candLlvm, "LLVMDisposeMemoryBuffer"));
            auto dMod = reinterpret_cast<void (*)(void *)>(dlsym(candLlvm, "LLVMDisposeModule"));
            auto dCtx = reinterpret_cast<void (*)(void *)>(dlsym(candLlvm, "LLVMContextDispose"));
            if (!ctxC || !wBC || !bStart || !bSize || !dMB || !dMod || !dCtx) continue;

            void *(*genPR)(void *, const void *, size_t, const void *, size_t, void **, size_t *) = nullptr;
            if (!v.empty()) {
                std::string gldPath = "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin" + v + ".dylib";
                if (void *candGld = dlopen(gldPath.c_str(), RTLD_NOW | RTLD_LOCAL)) {
                    auto initFn = reinterpret_cast<void (*)(void)>(dlsym(candGld, "oglCodeGenServiceInitialize"));
                    auto prFn = reinterpret_cast<void *(*)(void *, const void *, size_t, const void *, size_t, void **, size_t *)>(
                        dlsym(candGld, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData"));
                    if (initFn && prFn) {
                        initFn();
                        genPR = prFn;
                    }
                }
            }

            void *(*genGles)(void *, const void *, size_t) = nullptr;
            std::vector<std::string> glesCandidates;
            if (!v.empty()) {
                glesCandidates.push_back("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin" + v + ".dylib");
                glesCandidates.push_back("/System/Library/Frameworks/OpenGL.framework/Libraries/libGLVMPlugin" + v + ".dylib");
            }
            glesCandidates.push_back("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib");
            for (const auto &glesPath : glesCandidates) {
                void *cand = dlopen(glesPath.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (!cand) continue;
                auto initFn = reinterpret_cast<void (*)(void)>(dlsym(cand, "oglCodeGenServiceInitialize"));
                auto gFn = reinterpret_cast<void *(*)(void *, const void *, size_t)>(dlsym(cand, "oglCodeGenServiceGenerateIR"));
                if (initFn && gFn) {
                    initFn();
                    genGles = gFn;
                    break;
                }
            }

            if (genPR || genGles) {
                matchedVer = v;
                sApi.llvmCtxCreate = ctxC;
                sApi.llvmWriteBC = wBC;
                sApi.llvmBufStart = bStart;
                sApi.llvmBufSize = bSize;
                sApi.llvmDispMB = dMB;
                sApi.llvmDispMod = dMod;
                sApi.llvmDispCtx = dCtx;
                sApi.llvmGetFirstFn = reinterpret_cast<void *(*)(void *)>(dlsym(candLlvm, "LLVMGetFirstFunction"));
                sApi.llvmGetNextFn = reinterpret_cast<void *(*)(void *)>(dlsym(candLlvm, "LLVMGetNextFunction"));
                sApi.llvmIsDecl = reinterpret_cast<int (*)(void *)>(dlsym(candLlvm, "LLVMIsDeclaration"));
                sApi.llvmGetName = reinterpret_cast<const char *(*)(void *)>(dlsym(candLlvm, "LLVMGetValueName"));
                sApi.gldGenPR = genPR;
                sApi.glesGen = genGles;
                sApi.llvmReady = true;
                break;
            }
        }
        os_log(baldurGlLog(), "BaldurMetalGL: GLIR codegen ready=%d ver=%{public}s gldPR=%d gles=%d",
               sApi.llvmReady ? 1 : 0, matchedVer.empty() ? "unversioned" : matchedVer.c_str(),
               sApi.gldGenPR ? 1 : 0, sApi.glesGen ? 1 : 0);
    });
    return sApi;
}

// Associated object keys for attaching GL plugin return data & parent library to real NBFunctions
// and pipeline reflection objects.
static char kPluginReturnDataKey;
static char kRetainedLibraryKey;
static char kVertexPluginReturnKey;
static char kFragmentPluginReturnKey;
static char kComputePluginReturnKey;
static char kQueueIsOpenGLKey;
static char kQueueOpenGLModeKey;

static NSData *getPluginReturnData(id obj) {
    if (!obj) return nil;
    return objc_getAssociatedObject(obj, &kPluginReturnDataKey);
}

static void attachPluginReturnData(id fn, NSData *retData, id<MTLLibrary> lib) {
    if (!fn) return;
    if (retData) {
        objc_setAssociatedObject(fn, &kPluginReturnDataKey, retData, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    if (lib) {
        objc_setAssociatedObject(fn, &kRetainedLibraryKey, lib, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
}

static id<MTLFunction> createNbFunctionFromAir(id<MTLDevice> device,
                                               const uint8_t *bcPtr,
                                               size_t bcLen,
                                               NSString *resolvedName,
                                               MTLFunctionType fnType,
                                               NSData *pluginReturnData) {
    if (!device || !bcPtr || bcLen < 4u) return nil;
    uint8_t sha[CC_SHA256_DIGEST_LENGTH] = {};
    CC_SHA256(bcPtr, static_cast<CC_LONG>(bcLen), sha);

    std::vector<uint8_t> mtlbBytes;
    id<MTLLibrary> lib = nil;
    NSError *libErr = nil;
    NSError *rawErr = nil;
    if (baldur_metal_gl::wrapAirBitcodeAsMtlb(bcPtr, bcLen, resolvedName.UTF8String,
                                              static_cast<uint32_t>(fnType), sha, mtlbBytes)) {
        dispatch_data_t dd = dispatch_data_create(mtlbBytes.data(), mtlbBytes.size(),
                                                  nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        lib = [device newLibraryWithData:dd error:&libErr];
    }
    if (!lib) {
        // Fallback: NativeAdrenoMetal's _nmb_library_new -> metal2vulkan also accepts raw AIR bitcode
        // (BC\xC0\xDE or 0x0B17C0DE) directly through [device newLibraryWithData:error:].
        dispatch_data_t rawDd = dispatch_data_create(bcPtr, bcLen,
                                                     nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        lib = [device newLibraryWithData:rawDd error:&rawErr];
    }
    if (!lib && gAirLibraryFallback) {
        lib = gAirLibraryFallback(bcPtr, bcLen);
    }
    if (!lib) {
        static std::atomic<int> sLogCount{0};
        if (sLogCount.fetch_add(1) < 32) {
            uint32_t magic = 0u;
            memcpy(&magic, bcPtr, 4u);
            os_log_error(baldurGlLog(),
                         "BaldurMetalGL: AIR->NBLibrary failed for %{public}@ (bc=%zu magic=0x%08x): mtlb=%{public}@ raw=%{public}@",
                         resolvedName ?: @"?", bcLen, magic,
                         libErr.localizedDescription ?: @"nil",
                         rawErr.localizedDescription ?: @"nil");
        }
        return nil;
    }

    id<MTLFunction> fn = nil;
    if (resolvedName.length > 0) {
        fn = [lib newFunctionWithName:resolvedName];
    }
    if (!fn) {
        NSArray<NSString *> *names = [lib functionNames];
        if (names.count > 0) {
            fn = [lib newFunctionWithName:names[0]];
        }
    }
    if (!fn) {
        static std::atomic<int> sFnLogCount{0};
        if (sFnLogCount.fetch_add(1) < 32) {
            os_log_error(baldurGlLog(), "BaldurMetalGL: newFunctionWithName:%{public}@ returned nil (count=%lu)",
                         resolvedName ?: @"?", (unsigned long)[lib functionNames].count);
        }
        return nil;
    }
    attachPluginReturnData(fn, pluginReturnData, lib);
    return fn;
}

static std::string makeGlirCacheKey(NSData *glirData, NSData *pluginData, uint8_t bitcodeType, MTLFunctionType fnType) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const uint32_t hdr[2] = { static_cast<uint32_t>(bitcodeType), static_cast<uint32_t>(fnType) };
    CC_SHA256_Update(&ctx, hdr, sizeof(hdr));
    const uint64_t glLen = glirData ? static_cast<uint64_t>(glirData.length) : 0ULL;
    const uint64_t plLen = pluginData ? static_cast<uint64_t>(pluginData.length) : 0ULL;
    CC_SHA256_Update(&ctx, &glLen, sizeof(glLen));
    if (glLen > 0ULL) CC_SHA256_Update(&ctx, glirData.bytes, static_cast<CC_LONG>(glLen));
    CC_SHA256_Update(&ctx, &plLen, sizeof(plLen));
    if (plLen > 0ULL) CC_SHA256_Update(&ctx, pluginData.bytes, static_cast<CC_LONG>(plLen));
    uint8_t digest[CC_SHA256_DIGEST_LENGTH] = {};
    CC_SHA256_Final(digest, &ctx);
    return std::string(reinterpret_cast<const char *>(digest), sizeof(digest));
}

struct GlirCacheEntry {
    __strong id<MTLFunction> fn;
};

static id<MTLFunction> compileGlirToNbFunction(id<MTLDevice> device,
                                               NSData *glirData,
                                               NSData *pluginData,
                                               uint8_t bitcodeType,
                                               NSString *fnName,
                                               MTLFunctionType fnType) {
    if (!device || !glirData || glirData.length < 4u || glirData.length > baldur_metal_gl::kMaxAirBitcodeBytes) {
        return nil;
    }
    if (bitcodeType != 1u && bitcodeType != 3u) return nil;
    if (bitcodeType == 1u) {
        const size_t minPlug = baldur_metal_gl::minGlCorePluginDataSize(static_cast<uint32_t>(fnType));
        if (minPlug == 0u || !pluginData || pluginData.length < minPlug) {
            return nil;
        }
    }
    if (!baldur_metal_gl::validateGlirHeader(static_cast<const uint8_t *>(glirData.bytes), glirData.length)) {
        return nil;
    }

    static std::mutex sCacheLock;
    static std::unordered_map<std::string, GlirCacheEntry> sCache;
    static std::deque<std::string> sCacheOrder;
    static constexpr size_t kMaxCacheEntries = 512u;

    const std::string cacheKey = makeGlirCacheKey(glirData, pluginData, bitcodeType, fnType);
    {
        std::lock_guard<std::mutex> lock(sCacheLock);
        auto it = sCache.find(cacheKey);
        if (it != sCache.end() && it->second.fn != nil) {
            return it->second.fn;
        }
    }

    const GlirCodegenAPI &api = glirCodegenAPI();
    if (!api.llvmReady) return nil;
    if (bitcodeType == 1u && !api.gldGenPR) return nil;
    if (bitcodeType == 3u && !api.glesGen) return nil;

    static std::mutex sGlirMutex;
    __block NSData *airBitcode = nil;
    __block NSData *outRet = nil;
    __block NSString *resolvedName = (fnName.length > 0) ? fnName : ((bitcodeType == 3u) ? @"#main" : @"__main");
    {
        std::lock_guard<std::mutex> guard(sGlirMutex);
        runOnLargeStack(^{
            void *ctx = api.llvmCtxCreate();
            if (!ctx) return;
            void *retPtr = nullptr;
            size_t retLen = 0u;
            void *mod = nullptr;
            const void *glirPtr = glirData.bytes;
            const size_t glirLen = glirData.length;
            const void *plugPtr = (pluginData && pluginData.length > 0u) ? pluginData.bytes : nullptr;
            const size_t plugLen = plugPtr ? pluginData.length : 0u;

            if (bitcodeType == 3u) {
                mod = api.glesGen(ctx, glirPtr, glirLen);
            } else {
                mod = api.gldGenPR(ctx, glirPtr, glirLen, plugPtr, plugLen, &retPtr, &retLen);
            }
            if (retPtr) {
                if (retLen > 0u) {
                    outRet = [NSData dataWithBytes:retPtr length:retLen];
                }
                free(retPtr);
            }
            if (!mod) {
                api.llvmDispCtx(ctx);
                return;
            }
            if (api.llvmGetFirstFn && api.llvmGetNextFn && api.llvmIsDecl && api.llvmGetName) {
                NSString *exactMatch = nil;
                NSString *preferred = nil;
                NSString *firstDefined = nil;
                for (void *fn = api.llvmGetFirstFn(mod); fn != nullptr; fn = api.llvmGetNextFn(fn)) {
                    if (api.llvmIsDecl(fn)) continue;
                    const char *raw = api.llvmGetName(fn);
                    if (!raw || raw[0] == '\0') continue;
                    NSString *ns = [NSString stringWithUTF8String:raw];
                    if (!ns) continue;
                    if (!firstDefined) firstDefined = ns;
                    if (fnName.length > 0 && [ns isEqualToString:fnName]) {
                        exactMatch = ns;
                        break;
                    }
                    if (!preferred &&
                        ([ns isEqualToString:@"__main"] || [ns isEqualToString:@"#main"] ||
                         [ns isEqualToString:@"main"])) {
                        preferred = ns;
                    }
                }
                if (exactMatch) resolvedName = exactMatch;
                else if (preferred) resolvedName = preferred;
                else if (firstDefined) resolvedName = firstDefined;
            }
            void *mb = api.llvmWriteBC(mod);
            if (mb) {
                const char *bcStart = api.llvmBufStart(mb);
                const size_t bcSize = api.llvmBufSize(mb);
                if (bcStart && bcSize >= 4u) {
                    airBitcode = [NSData dataWithBytes:bcStart length:bcSize];
                }
                api.llvmDispMB(mb);
            }
            api.llvmDispMod(mod);
            api.llvmDispCtx(ctx);
        });
    }
    if (!airBitcode) {
        static std::atomic<int> sFailCount{0};
        if (sFailCount.fetch_add(1) < 32) {
            os_log_error(baldurGlLog(), "BaldurMetalGL: GLIR->AIR failed (type=%u fn=%lu len=%zu plug=%zu)",
                         (unsigned)bitcodeType, (unsigned long)fnType, (size_t)glirData.length,
                         (size_t)(pluginData ? pluginData.length : 0u));
        }
        return nil;
    }

    id<MTLFunction> nbFn = createNbFunctionFromAir(
        device, static_cast<const uint8_t *>(airBitcode.bytes), airBitcode.length,
        resolvedName, fnType, outRet);
    if (nbFn) {
        std::lock_guard<std::mutex> lock(sCacheLock);
        if (sCache.find(cacheKey) == sCache.end()) {
            if (sCacheOrder.size() >= kMaxCacheEntries) {
                sCache.erase(sCacheOrder.front());
                sCacheOrder.pop_front();
            }
            sCacheOrder.push_back(cacheKey);
            sCache.emplace(cacheKey, GlirCacheEntry{ nbFn });
        }
    }
    return nbFn;
}

} // namespace

// ============================================================================
// BaldurGLDrawable: AppleMetalOpenGLRenderer GL Drawable Bridge
// ============================================================================
@interface BaldurGLDrawable : NSObject {
@public
    os_unfair_lock _lock;
    __weak id _device;
    uint32_t _sid;
    uint64_t _regGen;
    uint32_t _width;
    uint32_t _height;
    uint32_t _surfaceWidth;
    uint32_t _surfaceHeight;
    uint32_t _colorDepthMode;
    uint64_t _windowMode;
    IOSurfaceRef _surfs[2];
    mach_port_t _ports[2];
    int32_t _swapInterval;
    int32_t _swapLimit;
    uint32_t _swapRect[4];
}
- (instancetype)initWithDevice:(id)device;
- (int)clearDrawable;
- (uint32_t)width;
- (uint32_t)height;
- (uint32_t)surfaceWidth;
- (uint32_t)surfaceHeight;
- (uint64_t)windowMode;
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h;
- (int)setSwapInterval:(int32_t)interval limit:(int32_t)limit;
- (int)signalSharedEvent:(id)sharedEvent value:(uint64_t)value operation:(uint64_t)operation;
- (int)setDrawableSurface:(uint32_t)sid
                     mode:(uint64_t)mode
           colorDepthMode:(uint32_t)colorDepthMode
                     face:(uint32_t)face
                    level:(uint32_t)level
                 volatile:(uint32_t)isVolatile
              fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scaleOptions
              scaledWidth:(uint32_t)scaledWidth
             scaledHeight:(uint32_t)scaledHeight;
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index CF_RETURNS_RETAINED;
@end

@implementation BaldurGLDrawable
- (instancetype)initWithDevice:(id)device {
    self = [super init];
    if (!self) return nil;
    _lock = OS_UNFAIR_LOCK_INIT;
    _device = device;
    _swapInterval = 1;
    return self;
}
- (void)_clearLocked {
    if (_sid && _regGen) {
        if (io_connect_t conn = baldurBrokerConnect()) {
            const uint64_t unregIn[2] = { static_cast<uint64_t>(_sid), _regGen };
            (void)IOConnectCallScalarMethod(conn, kGlSelBrokerUnreg, unregIn, 2u, nullptr, nullptr);
        }
    }
    for (unsigned i = 0; i < 2u; ++i) {
        if (_ports[i] != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), _ports[i]);
            _ports[i] = MACH_PORT_NULL;
        }
        if (_surfs[i] != nullptr) {
            CFRelease(_surfs[i]);
            _surfs[i] = nullptr;
        }
    }
    _sid = 0u;
    _regGen = 0ULL;
    _width = 0u;
    _height = 0u;
    _surfaceWidth = 0u;
    _surfaceHeight = 0u;
    _colorDepthMode = 0u;
    _windowMode = 0ULL;
}
- (void)dealloc {
    os_unfair_lock_lock(&_lock);
    [self _clearLocked];
    os_unfair_lock_unlock(&_lock);
}
- (int)clearDrawable {
    os_unfair_lock_lock(&_lock);
    [self _clearLocked];
    os_unfair_lock_unlock(&_lock);
    return 0;
}
- (uint32_t)width {
    os_unfair_lock_lock(&_lock);
    uint32_t v = _width;
    os_unfair_lock_unlock(&_lock);
    return v;
}
- (uint32_t)height {
    os_unfair_lock_lock(&_lock);
    uint32_t v = _height;
    os_unfair_lock_unlock(&_lock);
    return v;
}
- (uint32_t)surfaceWidth {
    os_unfair_lock_lock(&_lock);
    uint32_t v = _surfaceWidth;
    os_unfair_lock_unlock(&_lock);
    return v;
}
- (uint32_t)surfaceHeight {
    os_unfair_lock_lock(&_lock);
    uint32_t v = _surfaceHeight;
    os_unfair_lock_unlock(&_lock);
    return v;
}
- (uint64_t)windowMode {
    os_unfair_lock_lock(&_lock);
    uint64_t v = _windowMode;
    os_unfair_lock_unlock(&_lock);
    return v;
}
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h {
    os_unfair_lock_lock(&_lock);
    _swapRect[0] = x;
    _swapRect[1] = y;
    _swapRect[2] = w;
    _swapRect[3] = h;
    os_unfair_lock_unlock(&_lock);
    return 0;
}
- (int)setSwapInterval:(int32_t)interval limit:(int32_t)limit {
    os_unfair_lock_lock(&_lock);
    _swapInterval = interval;
    _swapLimit = limit;
    os_unfair_lock_unlock(&_lock);
    return 0;
}
- (int)signalSharedEvent:(id)sharedEvent value:(uint64_t)value operation:(uint64_t)operation {
    (void)operation;
    if (sharedEvent && [sharedEvent respondsToSelector:@selector(setSignaledValue:)]) {
        [static_cast<id<MTLSharedEvent>>(sharedEvent) setSignaledValue:value];
    }
    return 0;
}
- (int)setDrawableSurface:(uint32_t)sid
                     mode:(uint64_t)mode
           colorDepthMode:(uint32_t)colorDepthMode
                     face:(uint32_t)face
                    level:(uint32_t)level
                 volatile:(uint32_t)isVolatile
              fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scaleOptions
              scaledWidth:(uint32_t)scaledWidth
             scaledHeight:(uint32_t)scaledHeight {
    (void)face; (void)level; (void)isVolatile; (void)scaleOptions;
    os_unfair_lock_lock(&_lock);
    if (sid == 0u) {
        [self _clearLocked];
        os_unfair_lock_unlock(&_lock);
        return 0;
    }

    uint32_t kw = 0u, kh = 0u;
    uint64_t kmode = 0ULL;
    io_connect_t conn = baldurBrokerConnect();
    if (conn) {
        const uint64_t inSid = static_cast<uint64_t>(sid);
        uint64_t out[4] = {};
        uint32_t outCnt = 4u;
        if (IOConnectCallScalarMethod(conn, kGlSelBrokerQuery, &inSid, 1u, out, &outCnt) == KERN_SUCCESS &&
            outCnt >= 4u && out[0] != 0ULL) {
            kw = static_cast<uint32_t>(out[1]);
            kh = static_cast<uint32_t>(out[2]);
            kmode = out[3];
        }
    }

    const uint32_t reqW = (fixedSource && scaledWidth > 0u) ? scaledWidth : (kw > 0u ? kw : scaledWidth);
    const uint32_t reqH = (fixedSource && scaledHeight > 0u) ? scaledHeight : (kh > 0u ? kh : scaledHeight);
    baldur_metal_gl::DrawableLayout layout{};
    if (!baldur_metal_gl::computeDrawableLayout(reqW, reqH, colorDepthMode, layout)) {
        os_unfair_lock_unlock(&_lock);
        return static_cast<int>(kIOReturnNoMemory);
    }
    const uint32_t surfW = (kw > 0u && kw <= baldur_metal_gl::kMaxDrawableDim) ? kw : layout.width;
    const uint32_t surfH = (kh > 0u && kh <= baldur_metal_gl::kMaxDrawableDim) ? kh : layout.height;
    const uint64_t effMode = mode ? mode : kmode;

    if (_sid == sid && _width == layout.width && _height == layout.height &&
        _colorDepthMode == colorDepthMode && _windowMode == effMode &&
        _surfs[0] != nullptr && _surfs[1] != nullptr && _regGen != 0ULL) {
        _surfaceWidth = surfW;
        _surfaceHeight = surfH;
        os_unfair_lock_unlock(&_lock);
        return 0;
    }

    NSDictionary *baseProps = @{
        (__bridge NSString *)kIOSurfaceWidth: @(layout.width),
        (__bridge NSString *)kIOSurfaceHeight: @(layout.height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(layout.bytesPerElement),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(layout.bytesPerRow),
        (__bridge NSString *)kIOSurfaceAllocSize: @(layout.allocSize),
        (__bridge NSString *)kIOSurfacePixelFormat: @(layout.pixelFormat),
    };
    NSMutableDictionary *wcProps = [baseProps mutableCopy];
    wcProps[(__bridge NSString *)kIOSurfaceCacheMode] = @(kIOMapWriteCombineCache);

    IOSurfaceRef newSurfs[2] = { nullptr, nullptr };
    mach_port_t newPorts[2] = { MACH_PORT_NULL, MACH_PORT_NULL };
    auto dropNew = [&]() {
        for (unsigned i = 0; i < 2u; ++i) {
            if (newPorts[i] != MACH_PORT_NULL) {
                mach_port_deallocate(mach_task_self(), newPorts[i]);
                newPorts[i] = MACH_PORT_NULL;
            }
            if (newSurfs[i] != nullptr) {
                CFRelease(newSurfs[i]);
                newSurfs[i] = nullptr;
            }
        }
    };
    for (unsigned i = 0; i < 2u; ++i) {
        newSurfs[i] = IOSurfaceCreate((__bridge CFDictionaryRef)wcProps);
        if (!newSurfs[i]) {
            newSurfs[i] = IOSurfaceCreate((__bridge CFDictionaryRef)baseProps);
        }
        if (!newSurfs[i]) {
            dropNew();
            os_unfair_lock_unlock(&_lock);
            return static_cast<int>(kIOReturnNoMemory);
        }
        newPorts[i] = createIOSurfaceMachPortNoUseCount(newSurfs[i]);
        if (newPorts[i] == MACH_PORT_NULL) {
            dropNew();
            os_unfair_lock_unlock(&_lock);
            return static_cast<int>(kIOReturnNoMemory);
        }
    }

    uint64_t newGen = _regGen + 1ULL;
    if (conn) {
        const uint64_t regIn[4] = {
            static_cast<uint64_t>(sid),
            static_cast<uint64_t>(newPorts[0]),
            static_cast<uint64_t>(newPorts[1]),
            effMode
        };
        uint64_t outGen = 0ULL;
        uint32_t outCnt = 1u;
        if (IOConnectCallScalarMethod(conn, kGlSelBrokerRegPorts, regIn, 4u, &outGen, &outCnt) == KERN_SUCCESS &&
            outCnt >= 1u && outGen != 0ULL) {
            newGen = outGen;
        }
    }
    if (_sid != 0u && _sid != sid && _regGen != 0ULL && conn) {
        const uint64_t unregIn[2] = { static_cast<uint64_t>(_sid), _regGen };
        (void)IOConnectCallScalarMethod(conn, kGlSelBrokerUnreg, unregIn, 2u, nullptr, nullptr);
    }
    for (unsigned i = 0; i < 2u; ++i) {
        if (_ports[i] != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), _ports[i]);
        if (_surfs[i] != nullptr) CFRelease(_surfs[i]);
        _surfs[i] = newSurfs[i];
        _ports[i] = newPorts[i];
    }
    _sid = sid;
    _regGen = newGen;
    _width = layout.width;
    _height = layout.height;
    _surfaceWidth = surfW;
    _surfaceHeight = surfH;
    _colorDepthMode = colorDepthMode;
    _windowMode = effMode;
    os_unfair_lock_unlock(&_lock);
    return 0;
}
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index CF_RETURNS_RETAINED {
    os_unfair_lock_lock(&_lock);
    IOSurfaceRef out = nullptr;
    const uint64_t slot = (index < 2u) ? index : (index & 1u);
    if (_surfs[slot] != nullptr) {
        CFRetain(_surfs[slot]);
        out = _surfs[slot];
    }
    os_unfair_lock_unlock(&_lock);
    return out;
}
@end

// ============================================================================
// BaldurGLIRFunction: holds unspecialized GLCoreIR until newFunctionWithPluginData:bitcodeType:
// ============================================================================
@interface BaldurGLIRFunction : NSObject <MTLFunction> {
@public
    __weak id<MTLDevice> _device;
    id _appleFunction;
    NSData *_glirData;
    uint8_t _bitcodeType;
    NSString *_name;
    MTLFunctionType _functionType;
    NSString *_label;
    uint8_t _hash[CC_SHA256_DIGEST_LENGTH];
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       appleFn:(id)appleFn
                      glirData:(NSData *)glirData
                   bitcodeType:(uint8_t)bitcodeType
                          name:(NSString *)name
                  functionType:(MTLFunctionType)fnType;
- (id<MTLFunction>)newFunctionWithPluginData:(id)pluginData bitcodeType:(uint8_t)bitcodeType;
@end

@implementation BaldurGLIRFunction
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       appleFn:(id)appleFn
                      glirData:(NSData *)glirData
                   bitcodeType:(uint8_t)bitcodeType
                          name:(NSString *)name
                  functionType:(MTLFunctionType)fnType {
    self = [super init];
    if (!self) return nil;
    _device = device;
    _appleFunction = appleFn;
    _glirData = glirData;
    _bitcodeType = bitcodeType ? bitcodeType : 1u;
    _name = (name.length > 0) ? [name copy] : @"__main";
    _functionType = fnType;
    if (glirData.length > 0) {
        CC_SHA256(glirData.bytes, static_cast<CC_LONG>(glirData.length), _hash);
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return 0; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSString *)name { return _name; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (const void *)bitCodeHash { return _hash; }
- (id)debugInstrumentationData { return nil; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex; return nil;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument *)reflection {
    (void)bufferIndex;
    if (reflection) *reflection = nil;
    return nil;
}
- (id<MTLFunction>)newFunctionWithPluginData:(id)pluginData bitcodeType:(uint8_t)bitcodeType {
    id<MTLDevice> dev = _device;
    if (!dev || !_glirData) return nil;
    NSData *plug = extractContiguousData(pluginData);
    const uint8_t effType = bitcodeType ? bitcodeType : _bitcodeType;
    return compileGlirToNbFunction(dev, _glirData, plug, effType, _name, _functionType);
}
@end

// Fallback reflection wrappers if NativeAdrenoMetal leaves *reflection == nil while
// AppleMetalOpenGLRenderer expects vertexPluginReturnData / fragmentPluginReturnData.
@interface BaldurGLRenderPipelineReflection : MTLRenderPipelineReflection {
@public
    NSData *_vertexPluginReturnData;
    NSData *_fragmentPluginReturnData;
}
@end
@implementation BaldurGLRenderPipelineReflection
- (NSArray *)vertexArguments { return @[]; }
- (NSArray *)fragmentArguments { return @[]; }
- (NSArray *)tileArguments { return @[]; }
- (NSArray *)vertexBindings { return @[]; }
- (NSArray *)fragmentBindings { return @[]; }
- (NSArray *)tileBindings { return @[]; }
- (NSData *)vertexPluginReturnData { return _vertexPluginReturnData; }
- (NSData *)fragmentPluginReturnData { return _fragmentPluginReturnData; }
- (uint64_t)usageFlags { return 0ULL; }
@end

@interface BaldurGLComputePipelineReflection : MTLComputePipelineReflection {
@public
    NSData *_pluginReturnData;
}
@end
@implementation BaldurGLComputePipelineReflection
- (NSArray *)arguments { return @[]; }
- (NSArray *)bindings { return @[]; }
- (NSData *)pluginReturnData { return _pluginReturnData; }
@end

// ============================================================================
// Method IMPs installed onto NativeAdrenoMetal's live ObjC classes
// ============================================================================
namespace {

static NSString *impVendorName(id, SEL) {
    return @"Qualcomm (NVIDIA-compat)";
}
// Every C IMP registered under an ObjC `new*` selector MUST carry NS_RETURNS_RETAINED under ARC;
// otherwise Clang emits objc_autoreleaseReturnValue (+0) while AppleMetalOpenGLRenderer expects +1,
// causing dangling-pointer PAC crashes after the autorelease pool drains.
static id NS_RETURNS_RETAINED impNewGLDrawable(id self, SEL) {
    return [[BaldurGLDrawable alloc] initWithDevice:self];
}
static int impGetSurfaceMode(id, SEL, uint64_t *mode, uint32_t *width, uint32_t *height, uint32_t sid) {
    io_connect_t conn = baldurBrokerConnect();
    if (!conn) return static_cast<int>(kIOReturnNotFound);
    const uint64_t inSid = static_cast<uint64_t>(sid);
    uint64_t out[4] = {};
    uint32_t outCnt = 4u;
    const kern_return_t kr = IOConnectCallScalarMethod(conn, kGlSelBrokerQuery, &inSid, 1u, out, &outCnt);
    if (kr != KERN_SUCCESS) return static_cast<int>(kr);
    if (outCnt < 4u || out[0] == 0ULL) return static_cast<int>(kIOReturnNotFound);
    if (width) *width = static_cast<uint32_t>(out[1]);
    if (height) *height = static_cast<uint32_t>(out[2]);
    if (mode) *mode = out[3];
    return 0;
}
static void impNoopUInt(id, SEL, NSUInteger) {}
static void impNoopBool(id, SEL, BOOL) {}
static void impNoopFloat(id, SEL, float) {}
static void impNoopFloatBool(id, SEL, float, BOOL) {}
static void impNoopSamplePos(id, SEL, const MTLSamplePosition *, NSUInteger) {}
static void impNoopColorResolve(id, SEL, id, NSUInteger, NSUInteger, NSUInteger, NSUInteger) {}
static void impNoopDSResolve(id, SEL, id, NSUInteger, NSUInteger, NSUInteger) {}
static NSUInteger impMaxFramebufferStorageBits(id, SEL) { return 512; }
static BOOL impReturnYes(id, SEL) { return YES; }
static BOOL impReturnNo(id, SEL) { return NO; }
static NSUInteger impReturnZero(id, SEL) { return 0; }
static uint64_t impUsageFlagsZero(id, SEL) { return 0ULL; }

static void impSetTriangleFrontBackFillMode(id self, SEL, MTLTriangleFillMode frontMode, MTLTriangleFillMode backMode) {
    (void)backMode;
    if ([self respondsToSelector:@selector(setTriangleFillMode:)]) {
        [static_cast<id<MTLRenderCommandEncoder>>(self) setTriangleFillMode:frontMode];
    }
}

static BOOL impQueueIsOpenGL(id self, SEL) {
    return [objc_getAssociatedObject(self, &kQueueIsOpenGLKey) boolValue];
}
static void impQueueSetIsOpenGL(id self, SEL, BOOL v) {
    objc_setAssociatedObject(self, &kQueueIsOpenGLKey, @(v), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL impQueueOpenGLMode(id self, SEL) {
    return [objc_getAssociatedObject(self, &kQueueOpenGLModeKey) boolValue];
}
static void impQueueSetOpenGLMode(id self, SEL, BOOL v) {
    objc_setAssociatedObject(self, &kQueueOpenGLModeKey, @(v), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static NSData *impReflVertexPluginReturn(id self, SEL) {
    return objc_getAssociatedObject(self, &kVertexPluginReturnKey);
}
static NSData *impReflFragmentPluginReturn(id self, SEL) {
    return objc_getAssociatedObject(self, &kFragmentPluginReturnKey);
}
static NSData *impReflComputePluginReturn(id self, SEL) {
    return objc_getAssociatedObject(self, &kComputePluginReturnKey);
}

static BOOL gTextureHasSwizzle = NO;
static BOOL gCmdBufHasCommitted = NO;

static uint32_t impTextureSwizzleKey(id self, SEL) {
    if (gTextureHasSwizzle) {
        const MTLTextureSwizzleChannels sw = [static_cast<id<MTLTexture>>(self) swizzle];
        return baldur_metal_gl::packTextureSwizzleKey(
            static_cast<uint8_t>(sw.red), static_cast<uint8_t>(sw.green),
            static_cast<uint8_t>(sw.blue), static_cast<uint8_t>(sw.alpha));
    }
    return baldur_metal_gl::kDefaultIdentitySwizzleKey;
}

static BOOL impCmdBufCommitAndHold(id self, SEL) {
    if (gCmdBufHasCommitted) {
        if (((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("committed"))) {
            return YES;
        }
    }
    [static_cast<id<MTLCommandBuffer>>(self) commit];
    return YES;
}

static id<MTLFunction> NS_RETURNS_RETAINED impNbFunctionWithPluginData(id self, SEL, id pluginData, uint8_t bitcodeType) {
    (void)bitcodeType;
    if (pluginData == nil) return self;
    return nil;
}

static id<MTLFunction> wrapAppleGlirFunction(id<MTLDevice> device,
                                             id appleFn,
                                             MTLFunctionType fnType,
                                             const char *srcName) {
    if (!appleFn) return nil;
    NSData *bcData = nil;
    SEL selBitcode = sel_registerName("bitcodeData");
    if ([appleFn respondsToSelector:selBitcode]) {
        bcData = ((id (*)(id, SEL))objc_msgSend)(appleFn, selBitcode);
    }
    if (![bcData isKindOfClass:[NSData class]] || bcData.length < 4u) {
        SEL selLibData = sel_registerName("libraryData");
        if ([appleFn respondsToSelector:selLibData]) {
            id libData = ((id (*)(id, SEL))objc_msgSend)(appleFn, selLibData);
            SEL selContents = sel_registerName("libraryDataContents");
            if (libData && [libData respondsToSelector:selContents]) {
                bcData = ((id (*)(id, SEL))objc_msgSend)(libData, selContents);
            }
            if ((![bcData isKindOfClass:[NSData class]] || bcData.length < 4u) &&
                libData && [libData respondsToSelector:selBitcode]) {
                bcData = ((id (*)(id, SEL))objc_msgSend)(libData, selBitcode);
            }
        }
    }
    if (![bcData isKindOfClass:[NSData class]] || bcData.length < 4u) {
        SEL selPre = sel_registerName("precompiledOutput");
        if ([appleFn respondsToSelector:selPre]) {
            bcData = ((id (*)(id, SEL))objc_msgSend)(appleFn, selPre);
        }
    }
    NSData *contig = extractContiguousData(bcData);
    if (!contig || contig.length < 4u || contig.length > baldur_metal_gl::kMaxAirBitcodeBytes) {
        return nil;
    }

    NSString *fnName = nil;
    if ([appleFn respondsToSelector:@selector(name)]) {
        fnName = ((id (*)(id, SEL))objc_msgSend)(appleFn, @selector(name));
    }
    MTLFunctionType effType = fnType;
    if (effType == 0 && [appleFn respondsToSelector:@selector(functionType)]) {
        effType = ((MTLFunctionType (*)(id, SEL))objc_msgSend)(appleFn, @selector(functionType));
    }
    uint8_t bcType = 0u;
    SEL selBcType = sel_registerName("bitcodeType");
    if ([appleFn respondsToSelector:selBcType]) {
        bcType = ((uint8_t (*)(id, SEL))objc_msgSend)(appleFn, selBcType);
    }
    if (bcType == 0u && srcName) {
        if (strstr(srcName, "GLESIR") != nullptr) bcType = 3u;
        else if (strstr(srcName, "GLCoreIR") != nullptr || strstr(srcName, "GLIR") != nullptr) bcType = 1u;
    }
    NSData *plugData = nil;
    SEL selPlug = sel_registerName("pluginData");
    if ([appleFn respondsToSelector:selPlug]) {
        plugData = extractContiguousData(((id (*)(id, SEL))objc_msgSend)(appleFn, selPlug));
    }

    const auto *raw = static_cast<const uint8_t *>(contig.bytes);
    const size_t rawLen = contig.length;
    if (baldur_metal_gl::isMtlbOrFat(raw, rawLen)) {
        dispatch_data_t dd = dispatch_data_create(contig.bytes, contig.length,
                                                  nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithData:dd error:&err];
        if (!lib) return nil;
        id<MTLFunction> fn = (fnName.length > 0) ? [lib newFunctionWithName:fnName] : nil;
        if (!fn && [lib functionNames].count > 0) fn = [lib newFunctionWithName:[lib functionNames][0]];
        attachPluginReturnData(fn, nil, lib);
        return fn;
    }
    if (baldur_metal_gl::validateLlvmBitcode(raw, rawLen)) {
        return createNbFunctionFromAir(device, raw, rawLen, fnName.length ? fnName : @"__main", effType, nil);
    }

    const uint8_t effBcType = bcType ? bcType : 1u;
    if (plugData != nil || effBcType == 3u) {
        return compileGlirToNbFunction(device, contig, plugData, effBcType, fnName, effType);
    }
    return [[BaldurGLIRFunction alloc] initWithDevice:device
                                              appleFn:appleFn
                                             glirData:contig
                                          bitcodeType:effBcType
                                                 name:fnName
                                         functionType:effType];
}

static id<MTLFunction> callSuperGlir3(id self, SEL sel, void *ir, id inputsDesc, MTLFunctionType fnType, const char *srcName) {
    Class superCls = objc_getClass("_MTLDevice");
    if (!superCls || !class_respondsToSelector(superCls, sel)) return nil;
    struct objc_super sup = { self, superCls };
    id appleFn = CFBridgingRelease(
        ((void *(*)(struct objc_super *, SEL, void *, id, MTLFunctionType))objc_msgSendSuper)(
            &sup, sel, ir, inputsDesc, fnType));
    return wrapAppleGlirFunction(static_cast<id<MTLDevice>>(self), appleFn, fnType, srcName);
}

static id<MTLFunction> callSuperGlir2(id self, SEL sel, void *ir, MTLFunctionType fnType, const char *srcName) {
    Class superCls = objc_getClass("_MTLDevice");
    if (!superCls || !class_respondsToSelector(superCls, sel)) return nil;
    struct objc_super sup = { self, superCls };
    id appleFn = CFBridgingRelease(
        ((void *(*)(struct objc_super *, SEL, void *, MTLFunctionType))objc_msgSendSuper)(
            &sup, sel, ir, fnType));
    return wrapAppleGlirFunction(static_cast<id<MTLDevice>>(self), appleFn, fnType, srcName);
}

static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLCoreIR3(id self, SEL sel, void *ir, id desc, MTLFunctionType t) {
    return callSuperGlir3(self, sel, ir, desc, t, "newFunctionWithGLCoreIR:inputsDescription:");
}
static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLCoreIR2(id self, SEL sel, void *ir, MTLFunctionType t) {
    return callSuperGlir2(self, sel, ir, t, "newFunctionWithGLCoreIR:");
}
static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLIR3(id self, SEL sel, void *ir, id desc, MTLFunctionType t) {
    return callSuperGlir3(self, sel, ir, desc, t, "newFunctionWithGLIR:inputsDescription:");
}
static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLIR2(id self, SEL sel, void *ir, MTLFunctionType t) {
    return callSuperGlir2(self, sel, ir, t, "newFunctionWithGLIR:");
}
static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLESIR3(id self, SEL sel, void *ir, id desc, MTLFunctionType t) {
    id<MTLFunction> fn = callSuperGlir3(self, sel, ir, desc, t, "newFunctionWithGLESIR:inputsDescription:");
    if (fn || !ir) return fn;
    uint32_t payloadLen = 0u;
    memcpy(&payloadLen, ir, sizeof(payloadLen));
    if (payloadLen < 8u || payloadLen > baldur_metal_gl::kMaxAirBitcodeBytes) return nil;
    NSData *raw = [NSData dataWithBytes:static_cast<const uint8_t *>(ir) + sizeof(payloadLen) length:payloadLen];
    return compileGlirToNbFunction(static_cast<id<MTLDevice>>(self), raw, nil, 3u, @"#main", t);
}
static id<MTLFunction> NS_RETURNS_RETAINED impNewFnGLESIR2(id self, SEL sel, void *ir, MTLFunctionType t) {
    id<MTLFunction> fn = callSuperGlir2(self, sel, ir, t, "newFunctionWithGLESIR:");
    if (fn || !ir) return fn;
    uint32_t payloadLen = 0u;
    memcpy(&payloadLen, ir, sizeof(payloadLen));
    if (payloadLen < 8u || payloadLen > baldur_metal_gl::kMaxAirBitcodeBytes) return nil;
    NSData *raw = [NSData dataWithBytes:static_cast<const uint8_t *>(ir) + sizeof(payloadLen) length:payloadLen];
    return compileGlirToNbFunction(static_cast<id<MTLDevice>>(self), raw, nil, 3u, @"#main", t);
}

// Swizzled pipeline-creation IMPs to attach GL pluginReturnData to reflections.
// Both the original `new*` IMP typedefs and our wrapper IMPs carry NS_RETURNS_RETAINED so ARC
// preserves exact +1 ownership across the swizzle without autorelease or double-retain.
typedef id<MTLRenderPipelineState> (*RenderPsoSyncFn)(
    id, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption,
    MTLRenderPipelineReflection *__autoreleasing *, NSError *__autoreleasing *) NS_RETURNS_RETAINED;
using RenderPsoAsyncFn = void (*)(id, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption, MTLNewRenderPipelineStateWithReflectionCompletionHandler);
typedef id<MTLComputePipelineState> (*ComputePsoFnSyncFn)(
    id, SEL, id<MTLFunction>, MTLPipelineOption,
    MTLComputePipelineReflection *__autoreleasing *, NSError *__autoreleasing *) NS_RETURNS_RETAINED;
typedef id<MTLComputePipelineState> (*ComputePsoDescSyncFn)(
    id, SEL, MTLComputePipelineDescriptor *, MTLPipelineOption,
    MTLComputePipelineReflection *__autoreleasing *, NSError *__autoreleasing *) NS_RETURNS_RETAINED;

static RenderPsoSyncFn gOrigRenderPsoSync = nullptr;
static RenderPsoAsyncFn gOrigRenderPsoAsync = nullptr;
static ComputePsoFnSyncFn gOrigComputePsoFnSync = nullptr;
static ComputePsoDescSyncFn gOrigComputePsoDescSync = nullptr;

static void attachRenderReflectionPluginData(MTLRenderPipelineReflection *__autoreleasing *reflection,
                                             NSData *vsRet,
                                             NSData *fsRet) {
    if (!reflection || (!vsRet && !fsRet)) return;
    if (*reflection) {
        if (vsRet) objc_setAssociatedObject(*reflection, &kVertexPluginReturnKey, vsRet, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (fsRet) objc_setAssociatedObject(*reflection, &kFragmentPluginReturnKey, fsRet, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    } else {
        BaldurGLRenderPipelineReflection *r = [[BaldurGLRenderPipelineReflection alloc] init];
        r->_vertexPluginReturnData = vsRet;
        r->_fragmentPluginReturnData = fsRet;
        *reflection = r;
    }
}

static id<MTLRenderPipelineState> NS_RETURNS_RETAINED impNewRenderPsoSync(id self,
                                                                          SEL sel,
                                                                          MTLRenderPipelineDescriptor *desc,
                                                                          MTLPipelineOption options,
                                                                          MTLRenderPipelineReflection *__autoreleasing *reflection,
                                                                          NSError *__autoreleasing *error) {
    if (!gOrigRenderPsoSync) return nil;
    NSData *vsRet = desc ? getPluginReturnData(desc.vertexFunction) : nil;
    NSData *fsRet = desc ? getPluginReturnData(desc.fragmentFunction) : nil;
    id<MTLRenderPipelineState> pso = gOrigRenderPsoSync(self, sel, desc, options, reflection, error);
    if (pso && reflection) {
        attachRenderReflectionPluginData(reflection, vsRet, fsRet);
    }
    return pso;
}

static void impNewRenderPsoAsync(id self,
                                 SEL sel,
                                 MTLRenderPipelineDescriptor *desc,
                                 MTLPipelineOption options,
                                 MTLNewRenderPipelineStateWithReflectionCompletionHandler handler) {
    if (!gOrigRenderPsoAsync) {
        if (handler) handler(nil, nil, nil);
        return;
    }
    NSData *vsRet = desc ? getPluginReturnData(desc.vertexFunction) : nil;
    NSData *fsRet = desc ? getPluginReturnData(desc.fragmentFunction) : nil;
    if (!handler || (!vsRet && !fsRet)) {
        gOrigRenderPsoAsync(self, sel, desc, options, handler);
        return;
    }
    gOrigRenderPsoAsync(self, sel, desc, options, ^(id<MTLRenderPipelineState> pso, MTLRenderPipelineReflection *refl, NSError *err) {
        MTLRenderPipelineReflection *eff = refl;
        if (pso) {
            attachRenderReflectionPluginData(&eff, vsRet, fsRet);
        }
        handler(pso, eff, err);
    });
}

static void attachComputeReflectionPluginData(MTLComputePipelineReflection *__autoreleasing *reflection, NSData *ret) {
    if (!reflection || !ret) return;
    if (*reflection) {
        objc_setAssociatedObject(*reflection, &kComputePluginReturnKey, ret, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    } else {
        BaldurGLComputePipelineReflection *r = [[BaldurGLComputePipelineReflection alloc] init];
        r->_pluginReturnData = ret;
        *reflection = r;
    }
}

static id<MTLComputePipelineState> NS_RETURNS_RETAINED impNewComputePsoFnSync(id self,
                                                                              SEL sel,
                                                                              id<MTLFunction> fn,
                                                                              MTLPipelineOption options,
                                                                              MTLComputePipelineReflection *__autoreleasing *reflection,
                                                                              NSError *__autoreleasing *error) {
    if (!gOrigComputePsoFnSync) return nil;
    NSData *ret = getPluginReturnData(fn);
    id<MTLComputePipelineState> pso = gOrigComputePsoFnSync(self, sel, fn, options, reflection, error);
    if (pso && reflection) {
        attachComputeReflectionPluginData(reflection, ret);
    }
    return pso;
}

static id<MTLComputePipelineState> NS_RETURNS_RETAINED impNewComputePsoDescSync(id self,
                                                                                SEL sel,
                                                                                MTLComputePipelineDescriptor *desc,
                                                                                MTLPipelineOption options,
                                                                                MTLComputePipelineReflection *__autoreleasing *reflection,
                                                                                NSError *__autoreleasing *error) {
    if (!gOrigComputePsoDescSync) return nil;
    NSData *ret = desc ? getPluginReturnData(desc.computeFunction) : nil;
    id<MTLComputePipelineState> pso = gOrigComputePsoDescSync(self, sel, desc, options, reflection, error);
    if (pso && reflection) {
        attachComputeReflectionPluginData(reflection, ret);
    }
    return pso;
}

// Swizzled NBRenderEncoder viewport sanitization + forbidden yInvert selector filtering.
using SetViewportFn = void (*)(id, SEL, MTLViewport);
using SetViewportsFn = void (*)(id, SEL, const MTLViewport *, NSUInteger);
using RespondsFn = BOOL (*)(id, SEL, SEL);

static SetViewportFn gOrigSetViewport = nullptr;
static SetViewportsFn gOrigSetViewports = nullptr;
static RespondsFn gOrigRenderEncResponds = nullptr;
static RespondsFn gOrigTextureResponds = nullptr;
static RespondsFn gOrigBlitEncResponds = nullptr;
static Class gRenderEncCls = Nil;
static Class gTextureCls = Nil;
static Class gBlitEncCls = Nil;

static void impSetViewport(id self, SEL sel, MTLViewport vp) {
    if (!gOrigSetViewport) return;
    double v[6] = { vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar };
    baldur_metal_gl::sanitizeViewport(v);
    MTLViewport clean = { v[0], v[1], v[2], v[3], v[4], v[5] };
    gOrigSetViewport(self, sel, clean);
}

static void impSetViewports(id self, SEL sel, const MTLViewport *vps, NSUInteger count) {
    if (!gOrigSetViewports) return;
    if (!vps || count == 0 || count > 16) {
        gOrigSetViewports(self, sel, vps, count);
        return;
    }
    MTLViewport clean[16];
    for (NSUInteger i = 0; i < count; ++i) {
        double v[6] = { vps[i].originX, vps[i].originY, vps[i].width, vps[i].height, vps[i].znear, vps[i].zfar };
        baldur_metal_gl::sanitizeViewport(v);
        clean[i] = { v[0], v[1], v[2], v[3], v[4], v[5] };
    }
    gOrigSetViewports(self, sel, clean, count);
}

static BOOL impRenderEncResponds(id self, SEL cmd, SEL query) {
    if (query && baldur_metal_gl::isForbiddenRenderEncoderSelector(sel_getName(query))) {
        return NO;
    }
    if (gOrigRenderEncResponds) return gOrigRenderEncResponds(self, cmd, query);
    struct objc_super sup = { self, class_getSuperclass(gRenderEncCls) };
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&sup, cmd, query);
}

static BOOL impTextureResponds(id self, SEL cmd, SEL query) {
    if (query && baldur_metal_gl::isForbiddenMipmapSelector(sel_getName(query))) {
        return NO;
    }
    if (gOrigTextureResponds) return gOrigTextureResponds(self, cmd, query);
    struct objc_super sup = { self, class_getSuperclass(gTextureCls) };
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&sup, cmd, query);
}

static BOOL impBlitEncResponds(id self, SEL cmd, SEL query) {
    if (query && baldur_metal_gl::isForbiddenMipmapSelector(sel_getName(query))) {
        return NO;
    }
    if (gOrigBlitEncResponds) return gOrigBlitEncResponds(self, cmd, query);
    struct objc_super sup = { self, class_getSuperclass(gBlitEncCls) };
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&sup, cmd, query);
}

// Walk the ObjC class hierarchy via class_copyMethodList WITHOUT calling class_getInstanceMethod.
// Apple's class_getInstanceMethod invokes +resolveInstanceMethod:, which triggers NativeAdrenoMetal's
// NBObject resolveStub (logging "stubbed <Class> <sel>" and installing a dummy return-0 stub before
// we can add our real GL SPI!).
static Method findInstanceMethodNoResolve(Class cls, SEL sel) {
    for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
        unsigned int count = 0u;
        Method *list = class_copyMethodList(c, &count);
        if (!list) continue;
        Method found = nullptr;
        for (unsigned int i = 0u; i < count; ++i) {
            if (method_getName(list[i]) == sel) {
                found = list[i];
                break;
            }
        }
        free(list);
        if (found) return found;
    }
    return nullptr;
}

static void addMethodIfMissing(Class cls, const char *name, IMP imp, const char *types) {
    if (!cls) return;
    SEL sel = sel_registerName(name);
    if (!findInstanceMethodNoResolve(cls, sel)) {
        class_addMethod(cls, sel, imp, types);
    }
}

// Safely override a method ONLY on `cls` (never mutating a superclass like NSObject or _MTLDevice).
// Returns the previous IMP defined directly on `cls`, or nullptr if newly added on `cls`
// (in which case the caller chains via objc_msgSendSuper to class_getSuperclass(cls)).
static IMP addOrReplaceOwnMethod(Class cls, const char *name, IMP imp, const char *types) {
    if (!cls) return nullptr;
    SEL sel = sel_registerName(name);
    if (class_addMethod(cls, sel, imp, types)) {
        return nullptr;
    }
    return class_replaceMethod(cls, sel, imp, types);
}

// Safely swizzle an existing method on `cls`, returning the previous callable IMP (either `cls`'s own
// or the inherited superclass IMP) without mutating any superclass method list or firing resolveStub.
static IMP swizzleMethodOnClass(Class cls, SEL sel, IMP newImp) {
    if (!cls) return nullptr;
    Method m = findInstanceMethodNoResolve(cls, sel);
    if (!m) return nullptr;
    IMP origImp = method_getImplementation(m);
    const char *types = method_getTypeEncoding(m);
    if (class_addMethod(cls, sel, newImp, types)) {
        return origImp;
    }
    return class_replaceMethod(cls, sel, newImp, types);
}

static void installOpenGLCompat(id device, io_service_t port) {
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        if (port) {
            IOObjectRetain(port);
            gAccelPort = port;
        }
        Class devCls = object_getClass(device);
        if (devCls) {
            // 1. vendorName containing "NVIDIA" selects AppleMetalOpenGLRenderer's safe 0x140 cap table.
            class_replaceMethod(devCls, sel_registerName("vendorName"), (IMP)impVendorName, "@16@0:8");
            // 2. Device GL-over-Metal SPIs.
            class_replaceMethod(devCls, sel_registerName("newGLDrawable"), (IMP)impNewGLDrawable, "@16@0:8");
            class_replaceMethod(devCls, sel_registerName("getSurfaceMode:width:height:forId:"), (IMP)impGetSurfaceMode, "i48@0:8^Q16^I24^I32I40");
            addMethodIfMissing(devCls, "setCommandDataCorruptModeSPI:", (IMP)impNoopUInt, "v24@0:8Q16");
            addMethodIfMissing(devCls, "setQosLevel:", (IMP)impNoopUInt, "v24@0:8Q16");
            addMethodIfMissing(devCls, "maxFramebufferStorageBits", (IMP)impMaxFramebufferStorageBits, "Q16@0:8");
            addMethodIfMissing(devCls, "supportsCombinedMSAAStoreAndResolveAction", (IMP)impReturnYes, "B16@0:8");
            addMethodIfMissing(devCls, "supportsMSAADepthResolve", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(devCls, "supportsMSAADepthResolveFilter", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(devCls, "supportsMSAAStencilResolve", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(devCls, "supportsMSAAStencilResolveFilter", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(devCls, "isDepth24Stencil8PixelFormatSupported", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(devCls, "maxCustomSamplePositions", (IMP)impReturnZero, "Q16@0:8");
            // 3. GLCoreIR / GLIR / GLESIR entry points (override _MTLDevice on devCls subclass).
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:"), (IMP)impNewFnGLCoreIR3, "@40@0:8^v16@24Q32");
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLCoreIR:functionType:"), (IMP)impNewFnGLCoreIR2, "@32@0:8^v16Q24");
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLIR:inputsDescription:functionType:"), (IMP)impNewFnGLIR3, "@40@0:8^v16@24Q32");
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLIR:functionType:"), (IMP)impNewFnGLIR2, "@32@0:8^v16Q24");
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLESIR:inputsDescription:functionType:"), (IMP)impNewFnGLESIR3, "@40@0:8^v16@24Q32");
            class_replaceMethod(devCls, sel_registerName("newFunctionWithGLESIR:functionType:"), (IMP)impNewFnGLESIR2, "@32@0:8^v16Q24");
            // 4. Pipeline creation reflection hooks for vertexPluginReturnData / fragmentPluginReturnData.
            gOrigRenderPsoSync = reinterpret_cast<RenderPsoSyncFn>(
                swizzleMethodOnClass(devCls, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), (IMP)impNewRenderPsoSync));
            gOrigRenderPsoAsync = reinterpret_cast<RenderPsoAsyncFn>(
                swizzleMethodOnClass(devCls, @selector(newRenderPipelineStateWithDescriptor:options:completionHandler:), (IMP)impNewRenderPsoAsync));
            gOrigComputePsoFnSync = reinterpret_cast<ComputePsoFnSyncFn>(
                swizzleMethodOnClass(devCls, @selector(newComputePipelineStateWithFunction:options:reflection:error:), (IMP)impNewComputePsoFnSync));
            gOrigComputePsoDescSync = reinterpret_cast<ComputePsoDescSyncFn>(
                swizzleMethodOnClass(devCls, @selector(newComputePipelineStateWithDescriptor:options:reflection:error:), (IMP)impNewComputePsoDescSync));
        }

        // 5. Reflection SPIs on NBRenderPipelineReflection & NBComputePipelineReflection.
        if (Class reflCls = objc_getClass("NBRenderPipelineReflection")) {
            class_replaceMethod(reflCls, sel_registerName("vertexPluginReturnData"), (IMP)impReflVertexPluginReturn, "@16@0:8");
            class_replaceMethod(reflCls, sel_registerName("fragmentPluginReturnData"), (IMP)impReflFragmentPluginReturn, "@16@0:8");
            addMethodIfMissing(reflCls, "usageFlags", (IMP)impUsageFlagsZero, "Q16@0:8");
        }
        if (Class creflCls = objc_getClass("NBComputePipelineReflection")) {
            class_replaceMethod(creflCls, sel_registerName("pluginReturnData"), (IMP)impReflComputePluginReturn, "@16@0:8");
        }

        // 6. NBFunction GL pluginData method (no-op clone when nil).
        if (Class fnCls = objc_getClass("NBFunction")) {
            addMethodIfMissing(fnCls, "newFunctionWithPluginData:bitcodeType:", (IMP)impNbFunctionWithPluginData, "@28@0:8@16C24");
        }

        // 7. NBQueue GL SPIs.
        if (Class qCls = objc_getClass("NBQueue")) {
            addMethodIfMissing(qCls, "isOpenGLQueue", (IMP)impQueueIsOpenGL, "B16@0:8");
            addMethodIfMissing(qCls, "setIsOpenGLQueue:", (IMP)impQueueSetIsOpenGL, "v20@0:8B16");
            addMethodIfMissing(qCls, "openGLModeEnabled", (IMP)impQueueOpenGLMode, "B16@0:8");
            addMethodIfMissing(qCls, "setOpenGLModeEnabled:", (IMP)impQueueSetOpenGLMode, "v20@0:8B16");
            addMethodIfMissing(qCls, "setCommandDataCorruptModeSPI:", (IMP)impNoopUInt, "v24@0:8Q16");
            addMethodIfMissing(qCls, "setQosLevel:", (IMP)impNoopUInt, "v24@0:8Q16");
        }

        // 8. NBRenderEncoder GL SPIs (deliberately omitting yInvert resolve variants!).
        if (Class reCls = objc_getClass("NBRenderEncoder")) {
            gRenderEncCls = reCls;
            addMethodIfMissing(reCls, "setCommandDataCorruptModeSPI:", (IMP)impNoopUInt, "v24@0:8Q16");
            addMethodIfMissing(reCls, "setColorResolveTexture:slice:depthPlane:level:atIndex:", (IMP)impNoopColorResolve, "v56@0:8@16Q24Q32Q40Q48");
            addMethodIfMissing(reCls, "setDepthResolveTexture:slice:depthPlane:level:", (IMP)impNoopDSResolve, "v48@0:8@16Q24Q32Q40");
            addMethodIfMissing(reCls, "setStencilResolveTexture:slice:depthPlane:level:", (IMP)impNoopDSResolve, "v48@0:8@16Q24Q32Q40");
            addMethodIfMissing(reCls, "setSampleCoverage:", (IMP)impNoopFloat, "v20@0:8f16");
            addMethodIfMissing(reCls, "setSampleCoverageInvert:", (IMP)impNoopBool, "v20@0:8B16");
            addMethodIfMissing(reCls, "setSampleCoverage:invert:", (IMP)impNoopFloatBool, "v24@0:8f16B20");
            addMethodIfMissing(reCls, "setSampleMask:", (IMP)impNoopUInt, "v24@0:8Q16");
            addMethodIfMissing(reCls, "setSamplePositions:count:", (IMP)impNoopSamplePos, "v32@0:8r^{?=ff}16Q24");
            addMethodIfMissing(reCls, "setDepthStencilWriteDisabled:", (IMP)impNoopBool, "v20@0:8B16");
            addMethodIfMissing(reCls, "setViewportTransformEnabled:", (IMP)impNoopBool, "v20@0:8B16");
            addMethodIfMissing(reCls, "setAlphaTestReferenceValue:", (IMP)impNoopFloat, "v20@0:8f16");
            addMethodIfMissing(reCls, "setTriangleFrontFillMode:backFillMode:", (IMP)impSetTriangleFrontBackFillMode, "v32@0:8Q16Q24");
            gOrigSetViewport = reinterpret_cast<SetViewportFn>(
                swizzleMethodOnClass(reCls, @selector(setViewport:), (IMP)impSetViewport));
            gOrigSetViewports = reinterpret_cast<SetViewportsFn>(
                swizzleMethodOnClass(reCls, @selector(setViewports:count:), (IMP)impSetViewports));
            // Block yInvert resolve SPIs on NBRenderEncoder so AppleMetalOpenGLRenderer uses shader blit fallback.
            gOrigRenderEncResponds = reinterpret_cast<RespondsFn>(
                addOrReplaceOwnMethod(reCls, "respondsToSelector:", (IMP)impRenderEncResponds, "B24@0:8:16"));
        }

        // 9. NBCommandBuffer, NBTexture, NBBuffer & NBBlitEncoder GL SPIs.
        if (Class cbCls = objc_getClass("NBCommandBuffer")) {
            gCmdBufHasCommitted = (findInstanceMethodNoResolve(cbCls, sel_registerName("committed")) != nullptr);
            addMethodIfMissing(cbCls, "commitAndHold", (IMP)impCmdBufCommitAndHold, "B16@0:8");
        }
        if (Class texCls = objc_getClass("NBTexture")) {
            gTextureCls = texCls;
            gTextureHasSwizzle = (findInstanceMethodNoResolve(texCls, @selector(swizzle)) != nullptr);
            addMethodIfMissing(texCls, "swizzleKey", (IMP)impTextureSwizzleKey, "I16@0:8");
            addMethodIfMissing(texCls, "isComplete", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(texCls, "isWriteComplete", (IMP)impReturnNo, "B16@0:8");
            gOrigTextureResponds = reinterpret_cast<RespondsFn>(
                addOrReplaceOwnMethod(texCls, "respondsToSelector:", (IMP)impTextureResponds, "B24@0:8:16"));
        }
        if (Class bufCls = objc_getClass("NBBuffer")) {
            addMethodIfMissing(bufCls, "isComplete", (IMP)impReturnNo, "B16@0:8");
            addMethodIfMissing(bufCls, "isWriteComplete", (IMP)impReturnNo, "B16@0:8");
        }
        if (Class blitCls = objc_getClass("NBBlitEncoder")) {
            gBlitEncCls = blitCls;
            gOrigBlitEncResponds = reinterpret_cast<RespondsFn>(
                addOrReplaceOwnMethod(blitCls, "respondsToSelector:", (IMP)impBlitEncResponds, "B24@0:8:16"));
        }

        os_log(baldurGlLog(), "BaldurMetalGL: OpenGL-over-Metal shim active for %{public}s (device=%{public}@)",
               getprogname() ?: "?", [device name] ?: @"?");
    });
}

static void *loadNativeAdrenoMetal() {
    static void *sHandle = nullptr;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        std::vector<std::string> candidates;
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void *>(&loadNativeAdrenoMetal), &info) && info.dli_fname) {
            // .../BaldurMetalGL.bundle/Contents/MacOS/BaldurMetalGL -> .../NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal
            std::string selfPath(info.dli_fname);
            const size_t pos = selfPath.rfind("/BaldurMetalGL.bundle/");
            if (pos != std::string::npos) {
                candidates.push_back(selfPath.substr(0, pos) +
                                     "/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal");
            }
        }
        candidates.push_back("/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal");
        candidates.push_back("/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal");

        for (const auto &path : candidates) {
            void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
            if (h) {
                sHandle = h;
                gAirLibraryFallback = reinterpret_cast<AirLibraryFallbackFn>(
                    dlsym(h, "native_bridge_metal_library_with_air"));
                break;
            }
        }
        if (!sHandle) {
            os_log_error(baldurGlLog(), "BaldurMetalGL: failed to dlopen NativeAdrenoMetal: %{public}s",
                         dlerror() ?: "unknown");
        }
    });
    return sHandle;
}

} // namespace

@implementation BaldurMetalGLDevice
- (id)initWithAcceleratorPort:(io_service_t)port {
    // Keep self alive: -[IOGPUMetalDevice dealloc] tears down uninitialized IOGPU state.
    static NSMutableArray *kept = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSMutableArray array]; });
    @synchronized(kept) {
        [kept addObject:self];
    }

    if (!loadNativeAdrenoMetal()) {
        return nil;
    }
    Class innerCls = objc_getClass("NativeAdrenoMetalDevice");
    if (!innerCls) {
        os_log_error(baldurGlLog(), "BaldurMetalGL: NativeAdrenoMetalDevice class missing");
        return nil;
    }
    id dev = [[innerCls alloc] initWithAcceleratorPort:port];
    if (!dev) {
        return nil;
    }
    installOpenGLCompat(dev, port);
    return dev;
}
@end
