// SPDX-License-Identifier: BSD-2-Clause-Patent
// System-wide CoreMediaIO camera extension for the Lenovo Legion Tab Y700 5th Gen (baldur).
// Bridges Sm8750CameraUserClient ABI 2 live RAW10 frames directly into
// IOSurface-backed BT.709 420v / BGRA CMSampleBuffers for macOS apps.

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach_time.h>
#import <os/log.h>
#import <stdatomic.h>
#include <errno.h>
#include <unistd.h>

#include "BaldurCameraIsp.h"
#include "CameraOrientation.h"
#include "Sm8750CameraABI.h"

static os_log_t gLog;

enum {
  kBaldurFormat720p420v = 0,
  kBaldurFormat960p420v = 1,
  kBaldurFormatVga420v = 2,
  kBaldurFormatVgaBgra = 3,
  kBaldurFormatCount = 4,
};

// Both sensors stream at a fixed 30 fps (drivers/soc/camera/CameraHw.h).
enum {
  kBaldurFps = 30,
  kBaldurPoolBuffers = 24,
  kBaldurTransportBuiltIn = 'bltn', // kIOAudioDeviceTransportTypeBuiltIn
};

typedef struct {
  uint32_t width;
  uint32_t height;
  OSType pixelFormat;
  int is420v;
} BaldurFormatSpec;

static const BaldurFormatSpec kFormats[kBaldurFormatCount] = {
    {1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {1280, 960, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {640, 480, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1},
    {640, 480, kCVPixelFormatType_32BGRA, 0},
};

static NSString *baldurSystemCountryCode(void)
{
  // Running under _cmiodalassistants: read system-wide /Library/Preferences/.GlobalPreferences before daemon locale.
  CFPropertyListRef country = CFPreferencesCopyValue(CFSTR("Country"), kCFPreferencesAnyApplication,
                                                     kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (country) {
    NSString *cc = (CFGetTypeID(country) == CFStringGetTypeID()) ? [(__bridge NSString *)country copy] : nil;
    CFRelease(country);
    if (cc.length == 2) return cc;
  }
  CFPropertyListRef localeId = CFPreferencesCopyValue(CFSTR("AppleLocale"), kCFPreferencesAnyApplication,
                                                      kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (localeId) {
    NSString *ident = (CFGetTypeID(localeId) == CFStringGetTypeID()) ? [(__bridge NSString *)localeId copy] : nil;
    CFRelease(localeId);
    if (ident.length) {
      NSString *cc = [[NSLocale localeWithLocaleIdentifier:ident] objectForKey:NSLocaleCountryCode];
      if (cc.length == 2) return cc;
    }
  }
  return [[NSLocale autoupdatingCurrentLocale] objectForKey:NSLocaleCountryCode];
}

static uint32_t baldurPreferredAntiBandingHz(void)
{
  // Explicit system-wide override: /Library/Preferences/org.baldur.camera.extension.plist (AntiBandingHz: 0, 50, or 60).
  CFPropertyListRef pref = CFPreferencesCopyValue(CFSTR("AntiBandingHz"), CFSTR("org.baldur.camera.extension"),
                                                  kCFPreferencesAnyUser, kCFPreferencesAnyHost);
  if (pref) {
    int64_t v = -1;
    if (CFGetTypeID(pref) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pref, kCFNumberSInt64Type, &v);
    CFRelease(pref);
    if (v == 0 || v == 50 || v == 60) return (uint32_t)v;
  }
  NSString *cc = baldurSystemCountryCode();
  if (cc) {
    // Regions on 60 Hz AC mains (IEC World Plugs reference); default 50 Hz elsewhere.
    static NSSet<NSString *> *hz60 = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      hz60 = [NSSet setWithObjects:
          @"US", @"CA", @"MX", @"TW", @"KR", @"PH", @"BR", @"CO", @"PE", @"VE", @"SA",
          @"PA", @"CR", @"DO", @"EC", @"GT", @"HN", @"NI", @"PR", @"SV", @"TT", @"JM",
          @"BS", @"BB", @"BM", @"BZ", @"GY", @"SR", @"GU", @"VI", @"AS", @"MP", @"FM",
          @"MH", @"PW", nil];
    });
    if ([hz60 containsObject:cc.uppercaseString]) return 60u;
  }
  return 50u;
}

static uint64_t baldurTicksToNs(uint64_t ticks)
{
  static mach_timebase_info_data_t tb = {0, 0};
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    mach_timebase_info(&tb);
  });
  if (!tb.denom) return ticks;
  return (uint64_t)(((__uint128_t)ticks * tb.numer) / tb.denom);
}

static NSDictionary *baldurTimeDict(CMTime t)
{
  return CFBridgingRelease(CMTimeCopyAsDictionary(t, kCFAllocatorDefault));
}

static BOOL baldurMakeFormatDescription(const BaldurFormatSpec *spec, CMFormatDescriptionRef *outDesc)
{
  NSDictionary *ext = nil;
  if (spec->is420v) {
    ext = @{
      (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
          (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
          (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix :
          (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
    };
  }
  OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, spec->pixelFormat,
                                               (int32_t)spec->width, (int32_t)spec->height,
                                               (__bridge CFDictionaryRef)ext, outDesc);
  return st == noErr && *outDesc != NULL;
}

static BOOL baldurMakePool(const BaldurFormatSpec *spec, CVPixelBufferPoolRef *outPool)
{
  NSDictionary *poolAttrs = @{
    (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(kBaldurPoolBuffers),
  };
  NSDictionary *pbAttrs = @{
    (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(spec->pixelFormat),
    (__bridge NSString *)kCVPixelBufferWidthKey : @(spec->width),
    (__bridge NSString *)kCVPixelBufferHeightKey : @(spec->height),
    (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
  };
  CVReturn cvr = CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                         (__bridge CFDictionaryRef)pbAttrs, outPool);
  return cvr == kCVReturnSuccess && *outPool != NULL;
}

static void baldurAttachColorSpace(CVPixelBufferRef pb, int is420v)
{
  if (!is420v) return;
  CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
}

// ----------------------------------------------------------------------------- Stream Source

@interface BaldurCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
@property(nonatomic, readonly) uint32_t sensor;
- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor;
@end

@implementation BaldurCameraStreamSource {
  uint32_t _sensor;
  NSArray<CMIOExtensionStreamFormat *> *_formats;
  CMFormatDescriptionRef _descs[kBaldurFormatCount];
  CVPixelBufferPoolRef _pools[kBaldurFormatCount];

  NSObject *_stateLock;
  NSUInteger _activeFormatIndex;
  CMTime _frameDuration;
  CMTime _maxFrameDuration;

  NSObject *_lifecycleLock;
  uint64_t _nextGen;
  _Atomic(uint64_t) _activeGen;
  dispatch_queue_t _captureQueue;
  dispatch_group_t _captureGroup;
}

@synthesize stream = _stream;
@synthesize sensor = _sensor;

- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
{
  self = [super init];
  if (!self) return nil;
  _sensor = sensor;
  _stateLock = [NSObject new];
  _lifecycleLock = [NSObject new];
  _activeFormatIndex = kBaldurFormat720p420v;
  _frameDuration = CMTimeMake(1, kBaldurFps);
  _maxFrameDuration = CMTimeMake(1, kBaldurFps);
  _nextGen = 0;
  atomic_init(&_activeGen, 0);

  dispatch_queue_attr_t qattr =
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
  _captureQueue = dispatch_queue_create("org.baldur.camera.capture", qattr);
  _captureGroup = dispatch_group_create();

  NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray arrayWithCapacity:kBaldurFormatCount];
  for (NSUInteger i = 0; i < kBaldurFormatCount; ++i) {
    if (!baldurMakeFormatDescription(&kFormats[i], &_descs[i]) || !baldurMakePool(&kFormats[i], &_pools[i])) {
      os_log_error(gLog, "failed to create format/pool %lu", (unsigned long)i);
      return nil;
    }
    CMIOExtensionStreamFormat *fmt =
        [CMIOExtensionStreamFormat streamFormatWithFormatDescription:_descs[i]
                                                    maxFrameDuration:CMTimeMake(1, kBaldurFps)
                                                    minFrameDuration:CMTimeMake(1, kBaldurFps)
                                                 validFrameDurations:nil];
    [fmts addObject:fmt];
  }
  _formats = [fmts copy];
  _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                streamID:streamID
                                               direction:CMIOExtensionStreamDirectionSource
                                               clockType:CMIOExtensionStreamClockTypeHostTime
                                                  source:self];
  return self;
}

- (void)dealloc
{
  [self stopStreamAndReturnError:NULL];
  for (NSUInteger i = 0; i < kBaldurFormatCount; ++i) {
    if (_descs[i]) CFRelease(_descs[i]);
    if (_pools[i]) CVPixelBufferPoolRelease(_pools[i]);
  }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats
{
  return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyStreamActiveFormatIndex,
      CMIOExtensionPropertyStreamFrameDuration,
      CMIOExtensionPropertyStreamMaxFrameDuration,
      nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  @synchronized(_stateLock) {
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex])
      p.activeFormatIndex = @(_activeFormatIndex);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration])
      p.frameDuration = baldurTimeDict(_frameDuration);
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration])
      p.maxFrameDuration = baldurTimeDict(_maxFrameDuration);
  }
  return p;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)outError
{
  // Validate all requested properties before mutating any state so rejected calls stay atomic.
  BOOL setFmt = NO;
  NSUInteger nextFmt = 0;
  if (streamProperties.activeFormatIndex) {
    NSInteger idx = streamProperties.activeFormatIndex.integerValue;
    if (idx < 0 || idx >= kBaldurFormatCount) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setFmt = YES;
    nextFmt = (NSUInteger)idx;
  }
  BOOL setDur = NO;
  if (streamProperties.frameDuration) {
    CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.frameDuration);
    if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setDur = YES;
  }
  BOOL setMaxDur = NO;
  if (streamProperties.maxFrameDuration) {
    CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.maxFrameDuration);
    if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
      if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
      }
      return NO;
    }
    setMaxDur = YES;
  }

  NSMutableDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *changed = [NSMutableDictionary dictionary];
  const CMTime fixedDur = CMTimeMake(1, kBaldurFps);
  @synchronized(_stateLock) {
    if (setFmt) {
      _activeFormatIndex = nextFmt;
      changed[CMIOExtensionPropertyStreamActiveFormatIndex] =
          [CMIOExtensionPropertyState propertyStateWithValue:@(_activeFormatIndex)];
    }
    if (setDur) {
      // Sensor live mode is fixed at 30 fps; clamp accepted requests to the supported hardware duration.
      _frameDuration = fixedDur;
      changed[CMIOExtensionPropertyStreamFrameDuration] =
          [CMIOExtensionPropertyState propertyStateWithValue:baldurTimeDict(_frameDuration)];
    }
    if (setMaxDur) {
      _maxFrameDuration = fixedDur;
      changed[CMIOExtensionPropertyStreamMaxFrameDuration] =
          [CMIOExtensionPropertyState propertyStateWithValue:baldurTimeDict(_maxFrameDuration)];
    }
  }
  if (changed.count) [self.stream notifyPropertiesChanged:changed];
  return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
  (void)client;
  return YES;
}

- (BOOL)isActiveGeneration:(uint64_t)gen
{
  return atomic_load(&_activeGen) == gen;
}

- (BOOL)sleepInterruptibleMs:(uint32_t)totalMs generation:(uint64_t)gen
{
  // 50 ms wake slice (1/5 of Sm8750CameraABI.h LiveWait 250 ms timeout in Sm8750Camera.cpp) so stopStream exits promptly.
  const uint32_t stepMs = 50u;
  for (uint32_t elapsed = 0; elapsed < totalMs; elapsed += stepMs) {
    if (![self isActiveGeneration:gen]) return NO;
    // Interruptible 50 ms step matching 1/5 of Sm8750CameraABI.h LiveWait (250 ms).
    usleep(stepMs * 1000u);
  }
  return [self isActiveGeneration:gen];
}

- (void)captureLoopForGeneration:(uint64_t)gen
{
  uint16_t *linBuf = NULL;
  size_t linCap = 0;
  BaldurIspDenoiseBuf denoiseBuf = {0};
  uint64_t totalSent = 0;
  uint64_t lastPtsNs = 0;
  unsigned consecutiveOpenFailures = 0;
  unsigned consecutiveReconnects = 0;
  // Bounded busy/reconnect caps matching Sm8750CameraABI.h / Sm8750Camera.cpp 4000 ms live-stop window (8 x 500 ms).
  const unsigned kMaxOpenRetries = 8u;
  const unsigned kMaxReconnects = 3u;

  while ([self isActiveGeneration:gen]) {
    @autoreleasepool {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Camera"));
    if (!service) {
      os_log_error(gLog, "Sm8750Camera IOService not found");
      break;
    }

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || !conn) {
      os_log_error(gLog, "Sm8750Camera IOServiceOpen failed: 0x%x", kr);
      break;
    }

    const uint32_t antiBandingHz = baldurPreferredAntiBandingHz();
    kern_return_t propKr = IOConnectSetCFProperty(conn, CFSTR("AntiBandingHz"), (__bridge CFNumberRef)@(antiBandingHz));
    if (propKr != KERN_SUCCESS) {
      os_log(gLog, "AntiBandingHz=%u property not applied (0x%x); continuing with kernel default", antiBandingHz, propKr);
    }

    Sm8750CameraLiveStartArgs startArgs = {kSm8750CameraLiveVersion, _sensor};
    kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveStart, &startArgs, sizeof(startArgs), NULL, NULL);
    if (kr != KERN_SUCCESS) {
      IOServiceClose(conn);
      if (kr == kIOReturnBusy && ++consecutiveOpenFailures <= kMaxOpenRetries) {
        if (consecutiveOpenFailures == 1u || consecutiveOpenFailures == kMaxOpenRetries) {
          os_log(gLog, "kSm8750CameraLiveStart(sensor=%u) busy (attempt %u/%u), retrying", _sensor,
                 consecutiveOpenFailures, kMaxOpenRetries);
        }
        if ([self sleepInterruptibleMs:500u generation:gen]) continue;
        break;
      }
      os_log_error(gLog, "kSm8750CameraLiveStart(sensor=%u) failed: 0x%x", _sensor, kr);
      break;
    }

    mach_vm_address_t ringAddr = 0;
    mach_vm_size_t ringLen = 0;
    kr = IOConnectMapMemory64(conn, kSm8750CameraMemoryRing, mach_task_self(), &ringAddr, &ringLen,
                              kIOMapAnywhere | kIOMapReadOnly);
    if (kr != KERN_SUCCESS || !ringAddr) {
      os_log_error(gLog, "IOConnectMapMemory64(ring) failed: 0x%x", kr);
      Sm8750CameraLiveStatus st = {0};
      size_t stSize = sizeof(st);
      IOConnectCallStructMethod(conn, kSm8750CameraLiveStop, NULL, 0, &st, &stSize);
      IOServiceClose(conn);
      break;
    }

    os_log(gLog, "ABI 2 live stream started sensor=%u ring=%llu bytes", _sensor, (unsigned long long)ringLen);

    BaldurIspAwbState awb = {0};
    int rotate180 = baldurCameraRotate180(0);
    baldurIspDenoiseReset(&denoiseBuf);
    uint64_t sessionSent = 0;
    uint64_t prevSeq = 0;
    BOOL haveSeq = NO;
    BOOL needReconnect = NO;
    BOOL hadDrop = NO;
    NSDictionary *poolAux = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @(kBaldurPoolBuffers)};

    while ([self isActiveGeneration:gen]) {
      @autoreleasepool {
        Sm8750CameraLiveFrame f = {0};
        size_t fSize = sizeof(f);
        kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveWait, NULL, 0, &f, &fSize);
        if (kr == kIOReturnTimeout) continue;
        if (kr != KERN_SUCCESS) {
          if ((kr == kIOReturnNotOpen || kr == kIOReturnAborted) && [self isActiveGeneration:gen]) {
            os_log(gLog, "kSm8750CameraLiveWait interrupted (0x%x); checking stop status before reconnect", kr);
            needReconnect = YES;
          } else {
            os_log_error(gLog, "kSm8750CameraLiveWait failed: 0x%x", kr);
          }
          break;
        }

        const uint64_t offset = (uint64_t)f.slot * kSm8750CameraSlotBytes;
        const BOOL valid = (fSize == sizeof(f) && f.version == kSm8750CameraLiveVersion &&
                            f.slot < kSm8750CameraSlots && f.width >= 8 && f.height >= 8 &&
                            (f.width & 3u) == 0 && (f.height & 1u) == 0 && f.bayer < 4u && f.black < 1023u &&
                            f.stride >= (uint64_t)(f.width / 4u) * 5u &&
                            (uint64_t)f.stride * f.height <= f.bytes &&
                            f.bytes <= kSm8750CameraSlotBytes &&
                            offset <= ringLen && f.bytes <= ringLen - offset);

        if (valid && [self isActiveGeneration:gen]) {
          if (haveSeq && f.sequence > prevSeq + 1u) hadDrop = YES;
          prevSeq = f.sequence;
          haveSeq = YES;
          if (f.sequence % kBaldurFps == 0) {
            const int turned = baldurCameraRotate180(rotate180);
            if (turned != rotate180) baldurIspDenoiseReset(&denoiseBuf);
            rotate180 = turned;
          }
          const size_t need = (size_t)f.width * f.height;
          if (need > linCap) {
            uint16_t *nextBuf = (uint16_t *)realloc(linBuf, need * sizeof(uint16_t));
            if (nextBuf) {
              linBuf = nextBuf;
              linCap = need;
            }
          }

          NSUInteger fmtIdx = kBaldurFormat720p420v;
          CMTime frameDur = CMTimeMake(1, kBaldurFps);
          @synchronized(_stateLock) {
            fmtIdx = _activeFormatIndex;
            frameDur = _frameDuration;
          }
          const BaldurFormatSpec *spec = &kFormats[fmtIdx];

          CVPixelBufferRef pb = NULL;
          CVReturn cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
              kCFAllocatorDefault, _pools[fmtIdx], (__bridge CFDictionaryRef)poolAux, &pb);

          if (cvr == kCVReturnSuccess && pb && linBuf && linCap >= need) {
            baldurAttachColorSpace(pb, spec->is420v);
            if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
              uint8_t *p0 = NULL;
              uint8_t *p1 = NULL;
              size_t s0 = 0, s1 = 0;
              if (spec->is420v) {
                p0 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                p1 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                s0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                s1 = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
              } else {
                p0 = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                s0 = CVPixelBufferGetBytesPerRow(pb);
              }

              const uint8_t *rawPtr = (const uint8_t *)(uintptr_t)(ringAddr + offset);
              const float sensorGain = (float)f.gain / (float)(f.gainUnit ? f.gainUnit : 1024u);
              int ispRc = baldurIspRenderEx(rawPtr, f.bytes, f.width, f.height, f.stride, f.bayer, f.black,
                                           rotate180, linBuf, linCap, &awb, sensorGain, &denoiseBuf,
                                           spec->is420v, p0, s0, p1, s1, spec->width, spec->height);
              CVPixelBufferUnlockBaseAddress(pb, 0);

              if (ispRc == 0) {
                uint64_t hostNs = f.sofTicks ? baldurTicksToNs(f.sofTicks) : baldurTicksToNs(mach_absolute_time());
                if (hostNs <= lastPtsNs) hostNs = lastPtsNs + 1000ULL;
                lastPtsNs = hostNs;

                CMSampleTimingInfo timing = {
                    .duration = frameDur,
                    .presentationTimeStamp = CMTimeMake((int64_t)hostNs, 1000000000),
                    .decodeTimeStamp = kCMTimeInvalid,
                };
                CMSampleBufferRef sb = NULL;
                OSStatus st = CMSampleBufferCreateForImageBuffer(
                    kCFAllocatorDefault, pb, true, NULL, NULL, _descs[fmtIdx], &timing, &sb);
                if (st == noErr && sb) {
                  CMIOExtensionStreamDiscontinuityFlags disc = CMIOExtensionStreamDiscontinuityFlagNone;
                  if (sessionSent == 0) disc |= CMIOExtensionStreamDiscontinuityFlagTime;
                  if (hadDrop) {
                    disc |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
                    hadDrop = NO;
                  }
                  [self.stream sendSampleBuffer:sb discontinuity:disc hostTimeInNanoseconds:hostNs];
                  CFRelease(sb);
                  ++sessionSent;
                  ++totalSent;
                  consecutiveOpenFailures = 0;
                  consecutiveReconnects = 0;
                  if (sessionSent == 1 || (sessionSent % 150) == 0) {
                    const double gainX = (double)f.gain / (double)(f.gainUnit ? f.gainUnit : 1024u);
                    os_log_debug(gLog,
                                 "delivered frames=%llu sensor=%u src=%ux%u dst=%ux%u fmt=%lu exp=%u gain=%u(%.2fx) "
                                 "awb=%.2f/%.2f dig=%.2f",
                                 (unsigned long long)totalSent, _sensor, f.width, f.height, spec->width, spec->height,
                                 (unsigned long)fmtIdx, f.exposure, f.gain, gainX, awb.gainR, awb.gainB, awb.digital);
                  }
                } else {
                  hadDrop = YES;
                }
              } else {
                hadDrop = YES;
              }
            } else {
              hadDrop = YES;
            }
            CVPixelBufferRelease(pb);
          } else {
            hadDrop = YES;
            if (pb) CVPixelBufferRelease(pb);
          }
        } else if ([self isActiveGeneration:gen]) {
          hadDrop = YES;
        }

        Sm8750CameraLiveReleaseArgs rel = {kSm8750CameraLiveVersion, f.slot, f.sequence};
        kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveRelease, &rel, sizeof(rel), NULL, NULL);
        if (kr != KERN_SUCCESS) {
          if (kr == kIOReturnNotOpen && [self isActiveGeneration:gen]) {
            needReconnect = YES;
          } else {
            os_log_error(gLog, "kSm8750CameraLiveRelease failed: 0x%x", kr);
          }
          break;
        }
      }
    }

    Sm8750CameraLiveStatus st = {0};
    size_t stSize = sizeof(st);
    kr = IOConnectCallStructMethod(conn, kSm8750CameraLiveStop, NULL, 0, &st, &stSize);
    IOConnectUnmapMemory64(conn, kSm8750CameraMemoryRing, mach_task_self(), ringAddr);
    IOServiceClose(conn);
    os_log(gLog, "ABI 2 live stream stopped sensor=%u sent=%llu stopRc=0x%x state=%u step=%u cleanOff=%u produced=%llu dropped=%llu",
           _sensor, (unsigned long long)sessionSent, kr, st.state, st.failedStep, st.cleanOff,
           (unsigned long long)st.produced, (unsigned long long)st.dropped);

    // Fail closed: stop immediately on unconfirmed teardown, hardware/SMMU/guard fault, or failed sensor stream.
    const BOOL stopOk = (kr == KERN_SUCCESS && stSize == sizeof(st));
    const BOOL hwUnsafe = (!stopOk || !st.cleanOff || st.guardFault || st.smmuFault);
    const BOOL streamFailed = (stopOk && (st.state == kSm8750CameraFailed || st.failedStep != 0));
    if (needReconnect && !hwUnsafe && !streamFailed &&
        ++consecutiveReconnects <= kMaxReconnects && [self isActiveGeneration:gen]) {
      if ([self sleepInterruptibleMs:350u generation:gen]) continue;
    }
    break;
    }
  }

  free(linBuf);
  baldurIspDenoiseFree(&denoiseBuf);
  // Lock-free CAS avoids acquiring _lifecycleLock while stopStream waits on _captureGroup.
  uint64_t expected = gen;
  atomic_compare_exchange_strong(&_activeGen, &expected, 0);
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
  (void)outError;
  @synchronized(_lifecycleLock) {
    if (atomic_load(&_activeGen) != 0) return YES;
    const uint64_t gen = ++_nextGen;
    os_log(gLog, "startStream sensor=%u gen=%llu", _sensor, (unsigned long long)gen);
    atomic_store(&_activeGen, gen);
    dispatch_group_async(_captureGroup, _captureQueue, ^{
      [self captureLoopForGeneration:gen];
    });
  }
  return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
  // Cover worst-case Sm8750CameraABI.h / Sm8750Camera.cpp teardown (LiveWait 250 ms + LiveStop 4000 ms + clientClose 4000 ms).
  const int64_t stopWaitNs = 9LL * NSEC_PER_SEC;
  @synchronized(_lifecycleLock) {
    if (atomic_exchange(&_activeGen, 0) != 0) {
      os_log(gLog, "stopStream sensor=%u", _sensor);
    }
    if (dispatch_group_wait(_captureGroup, dispatch_time(DISPATCH_TIME_NOW, stopWaitNs)) != 0) {
      os_log_error(gLog, "stopStream sensor=%u timed out waiting for capture teardown", _sensor);
      if (outError) {
        *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:ETIMEDOUT userInfo:nil];
      }
      return NO;
    }
  }
  return YES;
}

@end

// ----------------------------------------------------------------------------- Device Source

@interface BaldurCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) BaldurCameraStreamSource *streamSource;
- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor;
@end

@implementation BaldurCameraDeviceSource

- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
{
  self = [super init];
  if (!self) return nil;
  _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                deviceID:deviceID
                                          legacyDeviceID:deviceID.UUIDString
                                                  source:self];
  _streamSource = [[BaldurCameraStreamSource alloc] initWithLocalizedName:name
                                                                streamID:streamID
                                                                  sensor:sensor];
  if (!_streamSource) return nil;
  NSError *err = nil;
  if (![_device addStream:_streamSource.stream error:&err]) {
    os_log_error(gLog, "addStream failed: %{public}@", err);
    return nil;
  }
  return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyDeviceModel,
      CMIOExtensionPropertyDeviceTransportType,
      CMIOExtensionPropertyDeviceIsSuspended,
      nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"Legion Tab Y700 5th Gen";
  if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType])
    p.transportType = @((uint32_t)kBaldurTransportBuiltIn);
  if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) p.suspended = @NO;
  return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError
{
  (void)deviceProperties;
  (void)outError;
  return YES;
}

@end

// ----------------------------------------------------------------------------- Provider Source

@interface BaldurCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) BaldurCameraDeviceSource *frontDevice;
@property(nonatomic, strong) BaldurCameraDeviceSource *rearDevice;
- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue;
@end

@implementation BaldurCameraProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue
{
  self = [super init];
  if (!self) return nil;
  _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:clientQueue];

  NSUUID *frontDevId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9001-000000000001"];
  NSUUID *frontStrId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9002-000000000001"];
  _frontDevice = [[BaldurCameraDeviceSource alloc] initWithLocalizedName:@"Front Camera"
                                                               deviceID:frontDevId
                                                               streamID:frontStrId
                                                                 sensor:kSm8750CameraFront];
  NSUUID *rearDevId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9001-000000000002"];
  NSUUID *rearStrId = [[NSUUID alloc] initWithUUIDString:@"E4A10001-5C82-40C5-9002-000000000002"];
  _rearDevice = [[BaldurCameraDeviceSource alloc] initWithLocalizedName:@"Back Camera"
                                                              deviceID:rearDevId
                                                              streamID:rearStrId
                                                                sensor:kSm8750CameraRear];
  if (!_frontDevice || !_rearDevice) return nil;

  NSError *err = nil;
  if (![_provider addDevice:_frontDevice.device error:&err]) {
    os_log_error(gLog, "addDevice(front) failed: %{public}@", err);
    return nil;
  }
  if (![_provider addDevice:_rearDevice.device error:&err]) {
    os_log_error(gLog, "addDevice(rear) failed: %{public}@", err);
    return nil;
  }
  return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
  (void)outError;
  os_log(gLog, "client connected: %{public}@", client.clientID);
  return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
  os_log(gLog, "client disconnected: %{public}@", client.clientID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:
      CMIOExtensionPropertyProviderName,
      CMIOExtensionPropertyProviderManufacturer,
      nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                               error:(NSError **)outError
{
  (void)outError;
  CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyProviderName]) p.name = @"Baldur Camera";
  if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"Lenovo";
  return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError
{
  (void)providerProperties;
  (void)outError;
  return YES;
}

@end

static BaldurCameraProviderSource *gProviderSource;

int main(void)
{
  @autoreleasepool {
    gLog = os_log_create("org.baldur.camera.extension", "provider");
    os_log(gLog, "BaldurCameraExtension starting (uid=%u euid=%u)", (unsigned)getuid(), (unsigned)geteuid());
    // CMIOExtensionProvider.source is weak; retain in a static global so -O3 ARC cannot release it before CFRunLoopRun().
    gProviderSource = [[BaldurCameraProviderSource alloc] initWithClientQueue:nil];
    if (!gProviderSource) {
      os_log_error(gLog, "failed to initialize BaldurCameraProviderSource");
      return 1;
    }
    [CMIOExtensionProvider startServiceWithProvider:gProviderSource.provider];
    CFRunLoopRun();
  }
  return 0;
}
