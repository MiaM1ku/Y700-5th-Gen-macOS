#pragma once
#import <IOKit/hid/IOHIDManager.h>

// Mac virtual key codes to USB keyboard usages, including US punctuation.
static uint8_t systemUsage(uint16_t code) {
    static const uint8_t usages[128] = {
        4,22,7,9,11,10,29,27,6,25,0,5,20,26,8,21,
        28,23,30,31,32,33,35,34,46,38,36,45,37,39,48,18,
        24,47,12,19,40,15,13,52,14,51,49,54,56,17,16,55,
        43,44,53,42,[0x35]=41,[0x7b]=80,[0x7c]=79,[0x7d]=81,[0x7e]=82
    };
    return code < sizeof usages ? usages[code] : 0;
}

static uint8_t systemModifiers(unsigned mods) {
    return ((mods >> OskControl & 1) | (mods >> OskShift & 1) << 1 |
            (mods >> OskOption & 1) << 2 | (mods >> OskCommand & 1) << 3);
}

// Only the Baldur keyboard controller understands feature report 7.
// Main thread only. Keep the key-up timer independent of the panel's lifetime.
static IOHIDDeviceRef systemDevice;
static NSUInteger systemSequence;
static bool systemDown;
static void systemRemoved(void *ctx, IOReturn status, void *sender) {
    (void)ctx; (void)status;
    if (sender != systemDevice) return;
    ++systemSequence;
    systemDown = false;
    CFRelease(systemDevice);
    systemDevice = NULL;
}
static void openSystemKeyboard(void) {
    static CFAbsoluteTime retry;
    if (systemDevice || CFAbsoluteTimeGetCurrent() < retry) return;
    retry = CFAbsoluteTimeGetCurrent() + 5;
    IOHIDManagerRef manager = IOHIDManagerCreate(NULL, kIOHIDOptionsTypeNone);
    if (!manager) return;
    IOHIDManagerSetDeviceMatching(manager, (__bridge CFDictionaryRef)@{
        @kIOHIDVendorIDKey:@0x1af4, @kIOHIDProductIDKey:@0x4b42,
        @kIOHIDPrimaryUsagePageKey:@0xff00, @kIOHIDPrimaryUsageKey:@1
    });
    NSSet *devices = CFBridgingRelease(IOHIDManagerCopyDevices(manager));
    IOHIDDeviceRef device = (__bridge IOHIDDeviceRef)devices.anyObject;
    if (devices.count == 1 && IOHIDDeviceOpen(device, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
        systemDevice = (IOHIDDeviceRef)CFRetain(device);
        IOHIDDeviceRegisterRemovalCallback(device, systemRemoved, NULL);
        IOHIDDeviceScheduleWithRunLoop(device, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    }
    CFRelease(manager);
}
static bool systemReport(uint8_t mods, uint8_t usage) {
    uint8_t packet[8] = {7,mods,usage};
    return IOHIDDeviceSetReport(systemDevice,kIOHIDReportTypeFeature,7,packet,8)==kIOReturnSuccess ||
           IOHIDDeviceSetReport(systemDevice,kIOHIDReportTypeFeature,7,packet+1,7)==kIOReturnSuccess;
}
static void releaseSystemKeyRetry(int remaining) {
    if (!systemDown) return;
    if (systemReport(0,0)) systemDown = false;
    else if (remaining > 0) {
        NSUInteger seq = systemSequence;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50*NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            if (seq == systemSequence) releaseSystemKeyRetry(remaining-1);
        });
    }
}
static void releaseSystemKey(void) {
    releaseSystemKeyRetry(3);
}
static bool systemTap(uint16_t code, unsigned mods) {
    uint8_t usage = systemUsage(code);
    if (!usage) return false;
    openSystemKeyboard();
    if (!systemDevice) return false;
    ++systemSequence;
    releaseSystemKey();
    if (systemDown || !systemReport(systemModifiers(mods),usage)) return false;
    systemDown = true;
    NSUInteger seq = systemSequence;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20*NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (seq == systemSequence) releaseSystemKey();
    });
    return true;
}
