// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gts8Camera: a CoreMediaIO camera extension for the Galaxy Tab S8's rear camera. It runs the way macOS's own UVCAssistant does: a
// launchd daemon (org.unixnu.gts8.camera.plist) that com.apple.cmio.registerassistantservice starts through its matching event, signed
// with com.apple.private.cmio.extension.configuration (its hash is in the owner trust bundle). Frames come from the kernel's
// Gts8Camera service (package/Gts8TouchProbe.cpp, gts8-cam=5): 1000x748 RAW10 (MIPI packed, GRBG) in a shared buffer under a sequence
// counter. Each frame is demosaicked per 2x2 cell, white balanced (gray world, smoothed), gamma corrected and cropped to 960x720 BGRA.
#import <Foundation/Foundation.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#import <os/log.h>
#include <math.h>

enum { kOutW = 960, kOutH = 720, kFps = 30, kCropX = 20, kCropY = 14 };
static os_log_t gLog;

// ---- The kernel service ----
@interface Gts8Kernel : NSObject
- (BOOL)open;
- (BOOL)start:(uint32_t)camera;
- (void)stop:(uint32_t)camera;
// Copies the newest complete frame into raw (stride * height bytes); returns NO when none is newer than *seq.
- (BOOL)copyFrame:(uint8_t *)raw sequence:(uint64_t *)seq;
@property (readonly) uint32_t width, height, stride;
- (uint32_t)running;
@end

@implementation Gts8Kernel {
  io_connect_t _c;
  const uint8_t *_mem;
  mach_vm_size_t _size;
}
- (BOOL)open {
  if (_c) return YES;
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("Gts8Camera"));
  if (!s) { os_log_error(gLog, "no Gts8Camera service"); return NO; }
  kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &_c);
  IOObjectRelease(s);
  if (kr) { os_log_error(gLog, "IOServiceOpen 0x%x", kr); _c = 0; return NO; }
  mach_vm_address_t a = 0;
  kr = IOConnectMapMemory64(_c, 0, mach_task_self(), &a, &_size, kIOMapAnywhere | kIOMapReadOnly);
  if (kr) { os_log_error(gLog, "map 0x%x", kr); IOServiceClose(_c); _c = 0; return NO; }
  _mem = (const uint8_t *)a;
  uint64_t out[6] = {0}; uint32_t n = 6;
  if (IOConnectCallScalarMethod(_c, 2, NULL, 0, out, &n) == KERN_SUCCESS) { _width = (uint32_t)out[1]; _height = (uint32_t)out[2]; _stride = (uint32_t)out[3]; }
  return _width && _height && (uint64_t)_stride * _height <= _size;
}
- (BOOL)start:(uint32_t)camera { if (![self open]) return NO; uint64_t in = camera; return IOConnectCallScalarMethod(_c, 0, &in, 1, NULL, NULL) == KERN_SUCCESS; }
- (void)stop:(uint32_t)camera { uint64_t in = camera; if (_c) IOConnectCallScalarMethod(_c, 1, &in, 1, NULL, NULL); }
- (uint32_t)running { uint64_t out[7] = {0}; uint32_t n = 7; return IOConnectCallScalarMethod(_c, 2, NULL, 0, out, &n) == KERN_SUCCESS && n >= 7 ? (uint32_t)out[6] : 0xff; }
- (uint64_t)sequence { uint64_t out[6] = {0}; uint32_t n = 6; return IOConnectCallScalarMethod(_c, 2, NULL, 0, out, &n) == KERN_SUCCESS ? out[0] : 1; }
- (BOOL)copyFrame:(uint8_t *)raw sequence:(uint64_t *)seq {
  if (!_c) return NO;
  for (int tries = 0; tries < 4; ++tries) {
    uint64_t a = [self sequence];
    if ((a & 1) || a == *seq) return NO;
    memcpy(raw, _mem, (size_t)_stride * _height);
    if ([self sequence] == a) { *seq = a; return YES; }
  }
  return NO;
}
@end

// ---- Stream ----
@class DeviceSource;
@interface StreamSource : NSObject <CMIOExtensionStreamSource>
@property (readonly) CMIOExtensionStream *stream;
@property (weak) DeviceSource *owner;
- (instancetype)initWithFormat:(CMIOExtensionStreamFormat *)format device:(CMIOExtensionDevice *)device;
@end

@interface DeviceSource : NSObject <CMIOExtensionDeviceSource>
@property (readonly) CMIOExtensionDevice *device;
- (instancetype)initWithCamera:(uint32_t)camera kernel:(Gts8Kernel *)kernel;
- (void)startStreaming;
- (void)stopStreaming;
@end

@implementation StreamSource {
  CMIOExtensionStreamFormat *_format;
}
- (instancetype)initWithFormat:(CMIOExtensionStreamFormat *)format device:(CMIOExtensionDevice *)device {
  if ((self = [super init])) {
    _format = format;
    _stream = [[CMIOExtensionStream alloc] initWithLocalizedName:@"Galaxy Tab S8 Camera.Video" streamID:[NSUUID UUID]
                                                       direction:CMIOExtensionStreamDirectionSource clockType:CMIOExtensionStreamClockTypeHostTime source:self];
  }
  return self;
}
- (NSArray<CMIOExtensionStreamFormat *> *)formats { return @[_format]; }
- (NSSet<CMIOExtensionProperty> *)availableProperties { return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration, nil]; }
- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) p.activeFormatIndex = @0;
  if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
    CMTime d = CMTimeMake(1, kFps);
    p.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(d, kCFAllocatorDefault));
  }
  return p;
}
- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)error { return YES; }
- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client { return YES; }
- (BOOL)startStreamAndReturnError:(NSError **)error { [self.owner startStreaming]; return YES; }
- (BOOL)stopStreamAndReturnError:(NSError **)error { [self.owner stopStreaming]; return YES; }
@end

@implementation DeviceSource {
  StreamSource *_streamSource;
  CMFormatDescriptionRef _desc;
  CVPixelBufferPoolRef _pool;
  dispatch_queue_t _queue;
  dispatch_source_t _timer;
  Gts8Kernel *_kernel;
  uint8_t *_raw;
  uint64_t _seq;
  BOOL _haveFrame;
  float _kr, _kb;
  uint8_t _lut[3][256];
  uint32_t _camera;
  uint64_t _generation;   // bumped by every start and stop: a delayed kernel start or stop only runs if nothing came after it
  BOOL _kernelOn;
}
- (instancetype)initWithCamera:(uint32_t)camera kernel:(Gts8Kernel *)kernel {
  if ((self = [super init])) {
    _camera = camera;
    _device = [[CMIOExtensionDevice alloc] initWithLocalizedName:camera ? @"Galaxy Tab S8 Front Camera" : @"Galaxy Tab S8 Rear Camera"
                                                       deviceID:[[NSUUID alloc] initWithUUIDString:camera ? @"6B1D2E3A-5C47-4E8F-9A10-2B3C4D5E6F71" : @"6B1D2E3A-5C47-4E8F-9A10-2B3C4D5E6F70"]
                                                 legacyDeviceID:nil source:self];
    CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCVPixelFormatType_32BGRA, kOutW, kOutH, NULL, &_desc);
    NSDictionary *attrs = @{(id)kCVPixelBufferWidthKey: @(kOutW), (id)kCVPixelBufferHeightKey: @(kOutH),
                            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs, &_pool);
    CMTime d = CMTimeMake(1, kFps);
    CMIOExtensionStreamFormat *format = [[CMIOExtensionStreamFormat alloc] initWithFormatDescription:_desc maxFrameDuration:d minFrameDuration:d validFrameDurations:nil];
    _streamSource = [[StreamSource alloc] initWithFormat:format device:_device];
    _streamSource.owner = self;
    NSError *e = nil;
    if (![_device addStream:_streamSource.stream error:&e]) os_log_error(gLog, "addStream: %{public}@", e);
    _queue = dispatch_queue_create("org.unixnu.gts8.camera", DISPATCH_QUEUE_SERIAL);
    _kernel = kernel;
    _kr = 1.3f; _kb = 1.3f;
  }
  return self;
}
- (NSSet<CMIOExtensionProperty> *)availableProperties { return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType, CMIOExtensionPropertyDeviceModel, nil]; }
- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
  CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) p.transportType = @(0x626c746e);   // 'bltn': built in
  if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"SK hynix Hi-1337";
  return p;
}
- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)error { return YES; }

- (void)buildLuts {
  // (value - black 16) * channel gain, scaled so that 239 is white, then gamma 1/2.2.
  float gains[3] = {_kb, 1.0f, _kr};   // B, G, R
  for (int c = 0; c < 3; ++c)
    for (int v = 0; v < 256; ++v) {
      float x = (v - 16) * gains[c] / 223.0f;
      if (x < 0) x = 0; if (x > 1) x = 1;
      _lut[c][v] = (uint8_t)lrintf(255.0f * powf(x, 1 / 2.2f));
    }
}
- (void)startStreaming {
  dispatch_async(_queue, ^{
    const uint64_t gen = ++self->_generation;
    if (!self->_raw && [self->_kernel open] && self->_kernel.stride) self->_raw = malloc((size_t)self->_kernel.stride * self->_kernel.height);
    [self buildLuts];
    if (!self->_timer) {
      self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_queue);
      dispatch_source_set_timer(self->_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / kFps, NSEC_PER_MSEC);
      __weak DeviceSource *weakSelf = self;
      dispatch_source_set_event_handler(self->_timer, ^{ [weakSelf tick]; });
      dispatch_resume(self->_timer);
    }
    // The camera itself only after the stream has stayed on for 0.4 s: apps that open every device to look at it (Logic Pro at
    // start-up) start and stop streams quickly, and each power-up of the sensor takes over a second.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), self->_queue, ^{
      if (self->_generation != gen || self->_kernelOn) return;
      self->_kernelOn = [self->_kernel start:self->_camera];
      if (!self->_kernelOn) os_log_error(gLog, "camera %u did not start", self->_camera);
    });
  });
}
- (void)stopStreaming {
  dispatch_async(_queue, ^{
    const uint64_t gen = ++self->_generation;
    if (self->_timer) { dispatch_source_cancel(self->_timer); self->_timer = nil; }
    // Power down a second later, unless the stream came back (an app switching formats or restarting its preview).
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), self->_queue, ^{
      if (self->_generation != gen || !self->_kernelOn) return;
      [self->_kernel stop:self->_camera];
      self->_kernelOn = NO;
    });
  });
}
- (void)tick {
  if (_raw && [_kernel running] == _camera && [_kernel copyFrame:_raw sequence:&_seq]) {
    _haveFrame = YES;
    // Gray-world white balance on a sparse grid, smoothed over frames.
    const uint32_t S = _kernel.stride;
    double sr = 0, sg = 0, sb = 0;
    for (uint32_t y = 0; y + 1 < _kernel.height; y += 16)
      for (uint32_t x = 0; x + 1 < _kernel.width; x += 16) {
        const uint8_t *l0 = _raw + (size_t)y * S, *l1 = l0 + S;
#define PX(l, xx) ((int)(l)[((xx) / 4) * 5 + (xx) % 4])
        sg += (PX(l0, x) + PX(l1, x + 1)) / 2.0 - 16; sr += PX(l0, x + 1) - 16; sb += PX(l1, x) - 16;
      }
    if (sr > 1 && sb > 1) {
      _kr = 0.9f * _kr + 0.1f * (float)(sg / sr);
      _kb = 0.9f * _kb + 0.1f * (float)(sg / sb);
      [self buildLuts];
    }
  }
  CVPixelBufferRef pb = NULL;
  if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &pb) != kCVReturnSuccess) return;
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t *dst = CVPixelBufferGetBaseAddress(pb);
  const size_t bpr = CVPixelBufferGetBytesPerRow(pb);
  if (_haveFrame) {
    const uint32_t S = _kernel.stride;
    for (int y = 0; y < kOutH; ++y) {
      const int Y = (y + kCropY) & ~1;
      const uint8_t *l0 = _raw + (size_t)Y * S, *l1 = l0 + S;
      uint8_t *o = dst + (size_t)y * bpr;
      for (int x = 0; x < kOutW; x += 2) {
        const int X = (x + kCropX) & ~1;
        const int g = (PX(l0, X) + PX(l1, X + 1) + 1) >> 1, r = PX(l0, X + 1), b = PX(l1, X);
        const uint8_t B = _lut[0][b], G = _lut[1][g], R = _lut[2][r];
        o[0] = B; o[1] = G; o[2] = R; o[3] = 255;
        o[4] = B; o[5] = G; o[6] = R; o[7] = 255;
        o += 8;
      }
    }
  } else {
    for (int y = 0; y < kOutH; ++y) memset(dst + (size_t)y * bpr, 0x40, (size_t)kOutW * 4);
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  CMSampleTimingInfo timing = {.duration = CMTimeMake(1, kFps), .presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock()), .decodeTimeStamp = kCMTimeInvalid};
  CMSampleBufferRef sb = NULL;
  OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL, _desc, &timing, &sb);
  CVPixelBufferRelease(pb);
  if (st || !sb) return;
  [_streamSource.stream sendSampleBuffer:sb discontinuity:CMIOExtensionStreamDiscontinuityFlagNone
                    hostTimeInNanoseconds:(uint64_t)(CMTimeGetSeconds(timing.presentationTimeStamp) * NSEC_PER_SEC)];
  CFRelease(sb);
}
@end

// ---- Provider ----
@interface ProviderSource : NSObject <CMIOExtensionProviderSource>
@property (readonly) CMIOExtensionProvider *provider;
@end
@implementation ProviderSource {
  DeviceSource *_rear, *_front;
}
- (instancetype)init {
  if ((self = [super init])) {
    _provider = [[CMIOExtensionProvider alloc] initWithSource:self clientQueue:nil];
    Gts8Kernel *kernel = [Gts8Kernel new];
    _rear = [[DeviceSource alloc] initWithCamera:0 kernel:kernel];
    _front = [[DeviceSource alloc] initWithCamera:1 kernel:kernel];
    NSError *e = nil;
    if (![_provider addDevice:_rear.device error:&e]) os_log_error(gLog, "addDevice rear: %{public}@", e);
    if (![_provider addDevice:_front.device error:&e]) os_log_error(gLog, "addDevice front: %{public}@", e);
  }
  return self;
}
- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)error { return YES; }
- (void)disconnectClient:(CMIOExtensionClient *)client {}
- (NSSet<CMIOExtensionProperty> *)availableProperties { return [NSSet setWithObject:CMIOExtensionPropertyProviderManufacturer]; }
- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
  CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"UniXNU";
  return p;
}
- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)error { return YES; }
@end

int main(void) {
  @autoreleasepool {
    gLog = os_log_create("org.unixnu.gts8.camera", "camera");
    os_log(gLog, "Gts8Camera extension starting");
    ProviderSource *source = [ProviderSource new];
    [CMIOExtensionProvider startServiceWithProvider:source.provider];
    CFRunLoopRun();
  }
  return 0;
}
