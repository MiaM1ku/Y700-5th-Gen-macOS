// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurSoftMetal: minimal software-compositor Metal plugin for Lenovo Legion Tab Y700 5th Gen (TB-323FU).
// Registers a minimal _MTLDevice subclass with acceleratorPort == 0 so macOS 27.3 WindowServer (SkyLight)
// passes MTLCopyAllDevicesWithObserver() instead of aborting after 30 s, and falls back to CompositorSW
// directly onto NativeGopDisplay (IOMobileFramebuffer) while Adreno 840 hardware GPU bring-up is pending.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>

@interface IOGPUMetalDevice : NSObject
@end

@interface NativeAdrenoMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

static uint64_t gRegistryID = 0;
static id gAcceleratorService = nil;
static __weak id gDeviceWrapper = nil;

static uint64_t stubZero(id, SEL) { return 0; }
static BOOL answerNo(id, SEL) { return NO; }
static BOOL answerYes(id, SEL) { return YES; }
static uint32_t answerOne(id, SEL) { return 1; }
static NSUInteger answerCores(id, SEL) { return 8; }
static uint64_t answerRegistryID(id, SEL) { return gRegistryID; }
static io_service_t answerAcceleratorPort(id, SEL) { return 0; } // 0 -> SkyLight activates CompositorSW!
static NSString *answerName(id, SEL) { return @"Baldur Software GPU"; }
static uint64_t answerWorkingSet(id, SEL) { return NSProcessInfo.processInfo.physicalMemory / 3 * 2; }
static NSUInteger answerMaxBufferLength(id, SEL) { return 256ULL * 1024 * 1024; }
static void answerNothing(id, SEL) {}
static void setAcceleratorService(id, SEL, id svc) { gAcceleratorService = svc; }
static void setDeviceWrapper(id, SEL, id w) { gDeviceWrapper = w; }
static id getDeviceWrapper(id self, SEL) { id w = gDeviceWrapper; return w ? w : self; }
static BOOL respondsToSel(id self, SEL _cmd, SEL sel) {
    if (sel == sel_registerName("targetDeviceInfo")) return NO;
    struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&sup, _cmd, sel);
}

static BOOL resolveStub(id cls, SEL, SEL selector)
{
    Class ref = objc_getClass("IOGPUMetalDevice");
    Method m = ref ? class_getInstanceMethod(ref, selector) : nullptr;
    if (!m) return NO;
    fprintf(stderr, "BaldurSoftMetal: %s: stubbed %s\n", getprogname(), sel_getName(selector));
    return class_addMethod((Class)cls, selector, (IMP)stubZero, method_getTypeEncoding(m));
}

static id makeSoftDevice(io_service_t port)
{
    static id sharedDevice = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        uint64_t regID = 0;
        if (port) (void)IORegistryEntryGetRegistryEntryID(port, &regID);
        gRegistryID = regID ? regID : 0x100000840ULL;

        Class base = objc_getClass("_MTLDevice");
        if (!base) base = [NSObject class];
        Class cls = objc_allocateClassPair(base, "BaldurSoftMetalObj", 0);
        if (!cls) {
            fprintf(stderr, "BaldurSoftMetal: %s: objc_allocateClassPair failed\n", getprogname());
            return;
        }
#define ADD_M(NAME, FN, TYPES) class_addMethod(cls, sel_registerName(NAME), (IMP)(FN), (TYPES))
        ADD_M("name", answerName, "@16@0:8");
        ADD_M("registryID", answerRegistryID, "Q16@0:8");
        ADD_M("acceleratorPort", answerAcceleratorPort, "I16@0:8");
        ADD_M("_setAcceleratorService:", setAcceleratorService, "v24@0:8@16");
        ADD_M("_setDeviceWrapper:", setDeviceWrapper, "v24@0:8@16");
        ADD_M("_deviceWrapper", getDeviceWrapper, "@16@0:8");
        ADD_M("isLowPower", answerYes, "B16@0:8");
        ADD_M("isHeadless", answerNo, "B16@0:8");
        ADD_M("isRemovable", answerNo, "B16@0:8");
        ADD_M("isBuiltIn", answerYes, "B16@0:8");
        ADD_M("hasUnifiedMemory", answerYes, "B16@0:8");
        ADD_M("isDepth24Stencil8PixelFormatSupported", answerNo, "B16@0:8");
        ADD_M("supportsFamily:", answerNo, "B24@0:8q16");
        ADD_M("supportsFeatureSet:", answerNo, "B24@0:8Q16");
        ADD_M("maxBufferLength", answerMaxBufferLength, "Q16@0:8");
        ADD_M("recommendedMaxWorkingSetSize", answerWorkingSet, "Q16@0:8");
        ADD_M("gpuCoreCount", answerCores, "Q16@0:8");
        ADD_M("sharedMemorySize", answerWorkingSet, "Q16@0:8");
        ADD_M("dedicatedMemorySize", stubZero, "Q16@0:8");
        ADD_M("numComponents", answerOne, "I16@0:8");
        ADD_M("newCommandQueue", stubZero, "@16@0:8");
        ADD_M("newCommandQueueWithMaxCommandBufferCount:", stubZero, "@24@0:8Q16");
        ADD_M("newCommandQueueWithDescriptor:", stubZero, "@24@0:8@16");
        ADD_M("respondsToSelector:", respondsToSel, "B24@0:8:16");
        ADD_M("dealloc", answerNothing, "v16@0:8");
#undef ADD_M
        class_addMethod(object_getClass((id)cls), @selector(resolveInstanceMethod:), (IMP)resolveStub, "B24@0:8:16");
        class_addProtocol(cls, @protocol(MTLDevice));
        if (Protocol *spi = objc_getProtocol("MTLDeviceSPI")) class_addProtocol(cls, spi);
        objc_registerClassPair(cls);

        // Allocate via NSObject init (avoid _MTLDevice init expecting IOGPU ivars)
        id obj = [cls alloc];
        struct objc_super sup = { obj, [NSObject class] };
        obj = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
        sharedDevice = obj;
        fprintf(stderr, "BaldurSoftMetal: %s: registered soft MTLDevice (regID=0x%llx, acceleratorPort=0 -> CompositorSW)\n",
                getprogname(), (unsigned long long)gRegistryID);
    });
    return sharedDevice;
}

@implementation NativeAdrenoMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port
{
    // Retain self to avoid -[IOGPUMetalDevice dealloc] tearing down an uninitialized queue.
    static NSMutableArray *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSMutableArray array]; });
    @synchronized(kept) {
        [kept addObject:self];
    }
    return makeSoftDevice(port);
}
@end
