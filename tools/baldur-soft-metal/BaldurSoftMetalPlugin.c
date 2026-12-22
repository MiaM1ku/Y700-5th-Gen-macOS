// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurSoftMetal: pure-C arm64e Metal bundle registering NativeAdrenoMetalDevice (: IOGPUMetalDevice)
// dynamically in a constructor so ld64.lld links arm64e with zero ObjC-data PAC relocations.
// Returns a minimal _MTLDevice subclass with acceleratorPort == 0 so macOS 27.3 WindowServer (SkyLight)
// passes MTLCopyAllDevicesWithObserver() and falls back to CompositorSW on NativeGopDisplay.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static uint64_t gRegistryID = 0;
static id gAcceleratorService = nil;
static id gDeviceWrapper = nil;
static id gSharedDevice = nil;
static id gKeptSelf = nil;
static uint64_t gPhysMem = 4ULL * 1024 * 1024 * 1024;

static uint64_t stubZero(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
static BOOL answerNo(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL answerYes(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static uint32_t answerOne(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
static unsigned long answerCores(id self, SEL _cmd) { (void)self; (void)_cmd; return 8; }
static uint64_t answerRegistryID(id self, SEL _cmd) { (void)self; (void)_cmd; return gRegistryID; }
static io_service_t answerAcceleratorPort(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; } // 0 -> CompositorSW!
static uint64_t answerWorkingSet(id self, SEL _cmd) { (void)self; (void)_cmd; return (gPhysMem / 3) * 2; }
static unsigned long answerMaxBuffer(id self, SEL _cmd) { (void)self; (void)_cmd; return 256UL * 1024 * 1024; }
static void answerNothing(id self, SEL _cmd) { (void)self; (void)_cmd; }
static void setAcceleratorService(id self, SEL _cmd, id svc) { (void)self; (void)_cmd; gAcceleratorService = svc; }
static void setDeviceWrapper(id self, SEL _cmd, id w) { (void)self; (void)_cmd; gDeviceWrapper = w; }
static id getDeviceWrapper(id self, SEL _cmd) { (void)_cmd; return gDeviceWrapper ? gDeviceWrapper : self; }

static id answerName(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    static CFStringRef s = NULL;
    if (!s) s = CFStringCreateWithCString(kCFAllocatorDefault, "Baldur Software GPU", kCFStringEncodingUTF8);
    return (id)s;
}

static BOOL respondsToSel(id self, SEL _cmd, SEL sel) {
    if (sel == sel_registerName("targetDeviceInfo")) return NO;
    struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&sup, _cmd, sel);
}

static BOOL resolveStub(id cls, SEL _cmd, SEL selector) {
    (void)_cmd;
    Class ref = objc_getClass("IOGPUMetalDevice");
    Method m = ref ? class_getInstanceMethod(ref, selector) : NULL;
    if (!m) return NO;
    fprintf(stderr, "BaldurSoftMetal: %s: stubbed %s\n", getprogname(), sel_getName(selector));
    return class_addMethod((Class)cls, selector, (IMP)stubZero, method_getTypeEncoding(m));
}

static id makeSoftDevice(io_service_t port) {
    if (gSharedDevice) return gSharedDevice;

    size_t sz = sizeof(gPhysMem);
    (void)sysctlbyname("hw.memsize", &gPhysMem, &sz, NULL, 0);

    uint64_t regID = 0;
    if (port) (void)IORegistryEntryGetRegistryEntryID(port, &regID);
    gRegistryID = regID ? regID : 0x100000840ULL;

    Class cls = objc_getClass("BaldurSoftMetalObj");
    if (!cls) {
        Class base = objc_getClass("_MTLDevice");
        if (!base) base = objc_getClass("NSObject");
        cls = objc_allocateClassPair(base, "BaldurSoftMetalObj", 0);
        if (!cls) {
            fprintf(stderr, "BaldurSoftMetal: %s: objc_allocateClassPair(BaldurSoftMetalObj) failed\n", getprogname());
            return nil;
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
        ADD_M("maxBufferLength", answerMaxBuffer, "Q16@0:8");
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
        class_addMethod(object_getClass((id)cls), sel_registerName("resolveInstanceMethod:"), (IMP)resolveStub, "B24@0:8:16");
        Protocol *p1 = objc_getProtocol("MTLDevice");
        if (p1) class_addProtocol(cls, p1);
        Protocol *p2 = objc_getProtocol("MTLDeviceSPI");
        if (p2) class_addProtocol(cls, p2);
        objc_registerClassPair(cls);
    }

    id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    struct objc_super sup = { obj, objc_getClass("NSObject") };
    obj = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
    gSharedDevice = obj;
    fprintf(stderr, "BaldurSoftMetal: %s: registered soft MTLDevice (regID=0x%llx, acceleratorPort=0 -> CompositorSW)\n",
            getprogname(), (unsigned long long)gRegistryID);
    return gSharedDevice;
}

static id initWithAcceleratorPort(id self, SEL _cmd, io_service_t port) {
    (void)_cmd;
    gKeptSelf = self; // retain self so -[IOGPUMetalDevice dealloc] never frees uninitialized queue
    return makeSoftDevice(port);
}

__attribute__((constructor))
static void baldur_soft_metal_register_class(void) {
    if (objc_getClass("NativeAdrenoMetalDevice")) return;
    Class base = objc_getClass("IOGPUMetalDevice");
    if (!base) {
        fprintf(stderr, "BaldurSoftMetal: %s: IOGPUMetalDevice class not found\n", getprogname());
        return;
    }
    Class cls = objc_allocateClassPair(base, "NativeAdrenoMetalDevice", 0);
    if (!cls) return;
    class_addMethod(cls, sel_registerName("initWithAcceleratorPort:"), (IMP)initWithAcceleratorPort, "@20@0:8I16");
    objc_registerClassPair(cls);
    fprintf(stderr, "BaldurSoftMetal: %s: registered NativeAdrenoMetalDevice (: IOGPUMetalDevice)\n", getprogname());
}
