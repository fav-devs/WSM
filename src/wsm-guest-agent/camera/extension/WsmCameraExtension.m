// WsmCameraExtension.m - "WSM Camera": a CoreMediaIO camera extension (macOS 12.3+) that shows the Windows webcam chosen
// in the WSM Manager as a native Mac camera, fed by a CAMERA channel of the WSM bus (docs/virtual-devices.md, "Camera").
//
// LOADING CONSTRAINT (read before testing): a CMIO extension is a system extension. macOS activates it only if it is
//   (a) signed by a Developer ID team with the system-extension entitlement and notarized, or
//   (b) the Mac is in system-extension developer mode (`systemextensionsctl developer on`), which requires SIP off.
// The WSM guest keeps SIP on and the WSM Dev Signing identity is self-signed, so this extension does NOT load in the
// default WSM VM. It is kept for (a) a future paid Developer ID and (b) SIP-off dev VMs. The default camera path is
// the QEMU UVC device (packaging/qemu/wsm-uvc/), which needs nothing on the Mac. See docs/virtual-devices.md.
//
// Data path: libwsmbus (WsmBus.kext user client; the sandbox needs the iokit-user-client-class exception in
// WsmCamera.entitlements) -> CAM_FRAME fragments -> wsm_cam_reasm.c -> CVPixelBuffer (NV12 or YUY2, no decoding)
// -> CMSampleBuffer -> CMIOExtensionStream. The Windows camera is opened only while a Mac app streams (CAM_CTRL).
#import <CoreMediaIO/CMIOExtension.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <os/log.h>
#include <pthread.h>
#include <time.h>

#include "wsm_bus_client.h"
#include "wsm_cam_reasm.h"

static os_log_t gLog;

static OSType pixel_format_of(uint32_t fourcc)
{
    return fourcc == WSMBUS_FMT_YUY2 ? kCVPixelFormatType_422YpCbCr8_yuvs : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

// ===== stream ==========================================================================================================
@interface WsmCamStream : NSObject <CMIOExtensionStreamSource>
- (instancetype)initWithClient:(wsmbus_client *)client device:(struct wsmbus_uc_device)dev formats:(NSArray<NSValue *> *)fmts;
@property(nonatomic, strong) CMIOExtensionStream *stream;
@end

@implementation WsmCamStream {
    wsmbus_client *_client;
    struct wsmbus_uc_device _dev;
    NSArray<NSValue *> *_busFormats;           // struct wsmbus_cam_format, same order as `formats`
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    NSUInteger _active;
    struct wsmbus_channel _ch;
    pthread_t _reader;
    BOOL _running;
    volatile int _quit;
}

- (instancetype)initWithClient:(wsmbus_client *)client device:(struct wsmbus_uc_device)dev formats:(NSArray<NSValue *> *)fmts
{
    if (!(self = [super init])) return nil;
    _client = client;
    _dev = dev;
    _busFormats = fmts;
    NSMutableArray *out = [NSMutableArray array];
    for (NSValue *v in fmts) {
        struct wsmbus_cam_format f;
        [v getValue:&f size:sizeof(f)];
        CMVideoFormatDescriptionRef desc = NULL;
        if (CMVideoFormatDescriptionCreate(kCFAllocatorDefault, pixel_format_of(f.fourcc), f.width, f.height, NULL, &desc) != noErr)
            continue;
        CMTime dur = CMTimeMake((int64_t)f.fps_den, (int32_t)f.fps_num);
        [out addObject:[CMIOExtensionStreamFormat streamFormatWithFormatDescription:desc maxFrameDuration:dur
                                                                   minFrameDuration:dur validFrameDurations:nil]];
        CFRelease(desc);
    }
    _formats = out;
    return self;
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats { return _formats; }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration, nil];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError **)outError
{
    CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) p.activeFormatIndex = @(_active);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration] && _active < _busFormats.count) {
        struct wsmbus_cam_format f;
        [_busFormats[_active] getValue:&f size:sizeof(f)];
        CFDictionaryRef d = CMTimeCopyAsDictionary(CMTimeMake((int64_t)f.fps_den, (int32_t)f.fps_num), kCFAllocatorDefault);
        p.frameDuration = (__bridge_transfer NSDictionary *)d;
    }
    return p;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)outError
{
    if (streamProperties.activeFormatIndex) {
        NSUInteger i = streamProperties.activeFormatIndex.unsignedIntegerValue;
        if (i >= _formats.count || _running) return NO;   // changing format while streaming is not supported
        _active = i;
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
    return YES;   // macOS's own camera permission (TCC) already applies to the client app
}

static void send_ctrl(wsmbus_client *c, struct wsmbus_channel *ch, uint32_t v)
{
    if (wsmbus_ring_write(&ch->tx, WSMBUS_CAM_CTRL, 0, 0, 0, &v, sizeof(v)) == 0) wsmbus_client_notify(c, ch);
}

static void *reader_main(void *arg)
{
    WsmCamStream *s = (__bridge WsmCamStream *)arg;
    return [s readLoop];
}

- (void *)readLoop
{
    struct wsmbus_cam_format f;
    [_busFormats[_active] getValue:&f size:sizeof(f)];
    uint64_t cap = wsmcam_raw_bytes(f.fourcc, f.width, f.height, f.fourcc == WSMBUS_FMT_YUY2 ? 2u * f.width : f.width);
    uint8_t *buf = malloc((size_t)cap);
    struct wsmcam_reasm r;
    CVPixelBufferPoolRef pool = NULL;
    NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(pixel_format_of(f.fourcc)),
        (id)kCVPixelBufferWidthKey : @(f.width),
        (id)kCVPixelBufferHeightKey : @(f.height),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    if (!buf || CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs, &pool) != kCVReturnSuccess) {
        free(buf);
        return NULL;
    }
    wsmcam_reasm_init(&r, buf, (uint32_t)cap, &f);
    while (!_quit) {
        uint64_t got = 0;
        struct wsmbus_frame hdr;
        const uint8_t *p;
        int rc;
        wsmbus_client_wait(_client, 1ull << _ch.chan, 200, &got);
        while ((rc = wsmbus_ring_peek(&_ch.rx, &hdr, &p)) == 1) {
            if (hdr.type == WSMBUS_CAM_STATE && hdr.len >= 4) {
                uint32_t st;
                memcpy(&st, p, 4);
                if (st == 2) os_log(gLog, "WSM Camera: Windows refused the camera (privacy setting, in use, or unplugged)");
            } else if (hdr.type == WSMBUS_CAM_FRAME && wsmcam_reasm_feed(&r, &hdr, p) == 1) {
                [self deliver:&r pool:pool];
            }
            wsmbus_ring_consume(&_ch.rx);
        }
        if (rc < 0) break;   // broken ring: stop; the client sees a stalled stream
    }
    CVPixelBufferPoolRelease(pool);
    free(buf);
    return NULL;
}

- (void)deliver:(const struct wsmcam_reasm *)r pool:(CVPixelBufferPoolRef)pool
{
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess) return;
    CVPixelBufferLockBaseAddress(pb, 0);
    const uint32_t h = r->hdr.height, src_stride = r->hdr.stride;
    const size_t planes = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetPlaneCount(pb) : 1;
    const uint8_t *src = r->buf;
    for (size_t pl = 0; pl < planes; pl++) {
        uint8_t *dst = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBaseAddressOfPlane(pb, pl) : CVPixelBufferGetBaseAddress(pb);
        size_t dst_stride = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, pl) : CVPixelBufferGetBytesPerRow(pb);
        uint32_t rows = pl == 0 ? h : h / 2;
        size_t row_bytes = MIN((size_t)src_stride, dst_stride);
        for (uint32_t y = 0; y < rows; y++) memcpy(dst + y * dst_stride, src + (size_t)y * src_stride, row_bytes);
        src += (size_t)src_stride * rows;
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    // Windows capture time (host clock) -> Mac host time, so apps can line the picture up with the WSM Microphone.
    int64_t off = 0;
    uint64_t rtt = 0;
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t t_ns = now_ns;
    if (wsmbus_client_clock(_client, &off, &rtt) == 0 && rtt && r->hdr.capture_ns) {
        uint64_t mapped = r->hdr.capture_ns - (uint64_t)off;
        if (mapped <= now_ns && now_ns - mapped < 1000000000ull) t_ns = mapped;
    }
    CMVideoFormatDescriptionRef fd = NULL;
    CMSampleBufferRef sb = NULL;
    CMSampleTimingInfo timing = { kCMTimeInvalid, CMTimeMake((int64_t)t_ns, 1000000000), kCMTimeInvalid };
    if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fd) == noErr &&
        CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL, fd, &timing, &sb) == noErr) {
        [self.stream sendSampleBuffer:sb discontinuity:CMIOExtensionStreamDiscontinuityFlagNone hostTimeInNanoseconds:t_ns];
    }
    if (sb) CFRelease(sb);
    if (fd) CFRelease(fd);
    CVPixelBufferRelease(pb);
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
    struct wsmbus_cam_open o;
    int32_t status = 0;
    if (_running) return YES;
    memset(&o, 0, sizeof(o));
    [_busFormats[_active] getValue:&o.format size:sizeof(o.format)];
    if (wsmbus_client_open_channel(_client, &_dev, &o, sizeof(o), &_ch, &status) != 0 || status != 0) {
        os_log(gLog, "WSM Camera: Windows refused to open the camera channel (%d)", status);
        if (outError) *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:EIO userInfo:nil];
        return NO;
    }
    wsmbus_ring_set_window(&_ch.rx, 0);
    send_ctrl(_client, &_ch, 1);   // now Windows opens its camera (its light goes on)
    _quit = 0;
    if (pthread_create(&_reader, NULL, reader_main, (__bridge void *)self) != 0) {
        wsmbus_client_close_channel(_client, &_ch);
        return NO;
    }
    _running = YES;
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
    if (!_running) return YES;
    send_ctrl(_client, &_ch, 0);
    _quit = 1;
    pthread_join(_reader, NULL);   // the reader is out of the rings before the mapping goes away
    wsmbus_client_close_channel(_client, &_ch);
    _running = NO;
    return YES;
}
@end

// ===== device ==========================================================================================================
@interface WsmCamDevice : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, copy) NSString *model;
@end

@implementation WsmCamDevice
- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType, CMIOExtensionPropertyDeviceModel, nil];
}
- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError **)outError
{
    CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) p.transportType = @(0x76697274);   // 'virt'
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = self.model ?: @"WSM Camera";
    return p;
}
- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError { return YES; }
@end

// ===== provider: watches the bus for the Windows camera =================================================================
@interface WsmCamProvider : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
- (void)poll;
@end

@implementation WsmCamProvider {
    wsmbus_client *_client;
    CMIOExtensionDevice *_device;
    WsmCamDevice *_deviceSource;
    WsmCamStream *_streamSource;
    uint32_t _chan, _gen;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError { return YES; }
- (void)disconnectClient:(CMIOExtensionClient *)client {}
- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyProviderName, CMIOExtensionPropertyProviderManufacturer, nil];
}
- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError **)outError
{
    CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    p.name = @"WSM Camera";
    p.manufacturer = @"WSM";
    return p;
}
- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError { return YES; }

- (void)removeDevice
{
    if (!_device) return;
    NSError *err = nil;
    [_streamSource stopStreamAndReturnError:&err];
    [self.provider removeDevice:_device error:&err];
    _device = nil;
    _deviceSource = nil;
    _streamSource = nil;
    _chan = _gen = 0;
}

// Every 2 s on the provider queue: add the device when Windows announces a camera, remove it when it goes away.
- (void)poll
{
    struct wsmbus_uc_device d;
    if (!_client && wsmbus_client_open(&_client) != 0) {
        _client = NULL;
        return;
    }
    if (_chan) {
        if (wsmbus_client_device(_client, _chan, &d) != 0 || d.gen != _gen) [self removeDevice];
        return;
    }
    int ch = wsmbus_client_find(_client, WSMBUS_CLASS_CAMERA, NULL, &d);
    if (ch < 0) return;
    struct wsmbus_cam_desc desc;
    uint32_t len = sizeof(desc);
    memset(&desc, 0, sizeof(desc));
    if (wsmbus_client_descriptor(_client, (uint32_t)ch, &desc, &len) != 0 || len < 72 || desc.version != 1) return;
    NSMutableArray<NSValue *> *fmts = [NSMutableArray array];
    for (uint32_t i = 0; i < desc.nformats && i < WSMBUS_CAM_MAX_FORMATS; i++) {
        struct wsmbus_cam_format f = desc.formats[i];
        if ((f.fourcc == WSMBUS_FMT_NV12 || f.fourcc == WSMBUS_FMT_YUY2) && f.fps_num && f.fps_den &&
            wsmcam_raw_bytes(f.fourcc, f.width, f.height, f.fourcc == WSMBUS_FMT_YUY2 ? 2u * f.width : f.width))
            [fmts addObject:[NSValue valueWithBytes:&f objCType:@encode(struct wsmbus_cam_format)]];
    }
    if (!fmts.count) return;
    desc.model[sizeof(desc.model) - 1] = 0;
    _deviceSource = [WsmCamDevice new];
    _deviceSource.model = [NSString stringWithUTF8String:desc.model] ?: @"WSM Camera";
    _streamSource = [[WsmCamStream alloc] initWithClient:_client device:d formats:fmts];
    // stable ids: the same camera keeps its identity in apps' settings across restarts
    NSUUID *devID = [[NSUUID alloc] initWithUUIDString:@"57534D43-414D-4552-4100-000000000001"];
    NSUUID *strID = [[NSUUID alloc] initWithUUIDString:@"57534D43-414D-4552-4100-000000000002"];
    _device = [CMIOExtensionDevice deviceWithLocalizedName:@"WSM Camera" deviceID:devID legacyDeviceID:nil source:_deviceSource];
    CMIOExtensionStream *s = [CMIOExtensionStream streamWithLocalizedName:@"WSM Camera" streamID:strID
                                                               direction:CMIOExtensionStreamDirectionSource
                                                               clockType:CMIOExtensionStreamClockTypeHostTime source:_streamSource];
    _streamSource.stream = s;
    NSError *err = nil;
    if (![_device addStream:s error:&err] || ![self.provider addDevice:_device error:&err]) {
        os_log(gLog, "WSM Camera: cannot publish the device: %{public}@", err);
        _device = nil;
        return;
    }
    _chan = (uint32_t)ch;
    _gen = d.gen;
    os_log(gLog, "WSM Camera: Windows camera '%{public}s' published (%lu formats)", desc.model, (unsigned long)fmts.count);
}
@end

int main(int argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    @autoreleasepool {
        gLog = os_log_create("com.wsm.camera", "extension");
        WsmCamProvider *src = [WsmCamProvider new];
        dispatch_queue_t q = dispatch_queue_create("com.wsm.camera.provider", DISPATCH_QUEUE_SERIAL);
        src.provider = [CMIOExtensionProvider providerWithSource:src clientQueue:q];
        [CMIOExtensionProvider startServiceWithProvider:src.provider];
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 0), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 4);
        dispatch_source_set_event_handler(t, ^{ [src poll]; });
        dispatch_resume(t);
        CFRunLoopRun();
    }
    return 0;
}
