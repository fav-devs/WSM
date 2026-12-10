// wsm_winshot: capture ONE macOS window by id, free of any overlapping windows.
//
// Build (in the guest, Command Line Tools only, no Xcode):
//   clang -O2 -Wall -fobjc-arc wsm_winshot.m -o wsm_winshot \
//     -framework Foundation -framework AppKit -framework CoreGraphics \
//     -framework ImageIO -framework UniformTypeIdentifiers -framework ScreenCaptureKit \
//     -framework ApplicationServices -framework CoreMedia -framework CoreVideo -lcompression
//
// Usage:
//   wsm_winshot check [--request]            print Screen Recording + Accessibility status; exit 0 if
//                                            Screen Recording is granted (--request shows the prompts)
//   wsm_winshot list                         one line per on-screen layer-0 window:
//                                            wid|pid|x|y|w|h|owner|title
//   wsm_winshot png <wid> <out.png> [--sck|--cg]
//   wsm_winshot stream <wid>[,<wid>...] [--sck|--cg] [--interval <ms>] [--once]
//        raw frames on stdout, only when a window's pixels changed (see header below)
//   wsm_winshot serve [--port 4445] [--bind-any] [--interval 100] [--cg|--sck]
//        long-lived server for a LaunchAgent (Screen Recording is only honoured in the Aqua session,
//        so ssh-launched processes are denied). Text commands in, binary frames out, see below.
//   wsm_winshot bench <wid> [--cg|--sck] [--count 30]   in-process timings (capture, pixel access, diff, total)
//   --draw  always redraw into DeviceRGB (default: read the captured BGRA backing store directly,
//           no copy or colour conversion; falls back to drawing when the image is another format)
//   --cg  (default) CGWindowListCreateImage, resolved with dlsym (obsoleted in the macOS 15 SDK)
//   --sck ScreenCaptureKit SCScreenshotManager (macOS 14+)
//   --sckstream  prototype: one persistent SCStream per subscribed window (desktop-independent window
//         filter). The system pushes a frame only when the window's content changed, so nothing is
//         polled and no capture object is created per frame (the polling backends make replayd gain
//         ~30 Mach ports a second). `bench <wid> --sckstream [--seconds N]` reports frames/s and CPU.
//
// Stream frame = 32-byte little-endian header followed by `payload` bytes of BGRA8888
// (premultiplied first, byte order B,G,R,A), rows `stride` bytes apart:
//   u32 magic 'WSHT' (0x54485357)  u32 window_id  u32 width  u32 height
//   u32 stride  u32 format (0 = BGRA8888)  u32 seq (per window, from 1)  u32 payload
// A window that cannot be captured (closed, off-screen, no permission) yields a 32-byte
// header with width = height = stride = payload = 0, sent once until it works again.
// serve protocol. Client -> server, one command per line (\n):
//   SUB <wid,wid,...> [interval_ms]   replace the subscription (10..2000 ms, default --interval)
//   UNSUB | FULL (resend every window, whole frames) | BACKEND cg|sck | PING
//   PROTO 2   opt in to partial frames; the server answers with a "HELLO v2 ..." control frame
//   PROTO 3   also LZ4 (raw block, Compression.framework) frames when that is smaller: format 3 = whole frame,
//             payload u32 raw size + block; format 4 = partial, payload u32 x, y, w, h, u32 raw size + block.
//             HELLO then says "v3 ... lz4". UI pixels shrink 5-20x; the ssh tunnel carried them raw before
//             (8 MB per 1080p frame; tens of MB/s through encryption while a window is resized).
//   STATS 1|0 after each frame, a control frame "STAT <wid> <seq> <capture_us> <encode_us>" (host statistics)
//   DISPLAY <w> <h> | DISPLAY RESTORE | MODES   switch the guest display mode (Desktop mode); replies
//        "DISPLAY set WxH" / "DISPLAY restored" / "MODES ..." / "ERR display ..." (session-only change)
//   TYPE <base64 utf8>   type text into the frontmost app (CGEventKeyboardSetUnicodeString); needs the
//        Accessibility permission, else the reply is the control frame "ERR accessibility: ..."
//   PLACE <wid> <x> <y> <w> <h>   set a window's frame (screen points, top-left origin) through
//        Accessibility; replies "PLACED <wid> <x> <y> <w> <h>" (the frame it really has) or
//        "ERR place <wid> <reason>" (common/wsm_place.h). Runs on its own queue (frames keep flowing while an
//        app takes its time to re-layout), with the window's AX element cached between calls (a resize sends
//        many PLACEs for one window; enumerating the app's windows each time was the slow part).
// Server -> client: the frames above, plus control frames (window_id 0, format 1, payload = text):
// Change detection is a per-row memcmp against the last frame sent for that window, so only the
// changed row band is copied/sent in v2. Protocol v1 (default, and `stream`): whole frames only.
// v2 adds format 2 (partial) frames: 32-byte header (format 2, width/height = whole window,
// stride = row bytes, payload = 16 + rect bytes), then u32 x, y, w, h of the changed rectangle
// (full-width row bands today), then the rect's rows tightly packed. The first frame of a window,
// any size change, and anything after FULL is a whole format-0 frame, so a client always has a base.
//   "HELLO v<1|2> perm=granted|denied backend=cg|sck|sckstream ax=granted|denied" on connect and whenever permission changes or
//   BACKEND is used, "PONG", "ERR ...". Binds 127.0.0.1 (use ssh -L); --bind-any for QEMU hostfwd.
// Diagnostics go to stderr only; stdout carries nothing but frames in stream mode.
// Exit codes: 0 ok, 2 usage, 3 Screen Recording permission missing, 4 capture failed.

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <compression.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/resource.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include "common/wsm_place.h"

typedef CGImageRef (*CGWindowListCreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

typedef struct {
    uint32_t magic, window_id, width, height, stride, format, seq, payload;
} WinshotHeader;
#define WINSHOT_MAGIC 0x54485357u

static BOOL g_use_sck = NO;
static BOOL g_use_stream = NO;          // --sckstream (persistent SCStream per window)
static unsigned long g_pump_sent = 0;     // frames sent so far (serve loop backs off while this stays flat)
static int g_stream_interval_ms = 33;   // minimum frame interval for streams (from SUB / --interval)
static const char *backend_name(void) { return g_use_stream ? "sckstream" : g_use_sck ? "sck" : "cg"; }

// ---------------------------------------------------------------- capture backends

static CGImageRef capture_cg(CGWindowID wid) {
    static CGWindowListCreateImageFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (CGWindowListCreateImageFn)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"); });
    if (!fn) { fprintf(stderr, "CGWindowListCreateImage not found\n"); return NULL; }
    // CGRectNull = the window's own bounds. Ignore framing = no shadow. The result contains
    // only this window, whatever is stacked above it.
    return fn(CGRectNull, kCGWindowListOptionIncludingWindow, wid,
              kCGWindowImageBoundsIgnoreFraming | kCGWindowImageBestResolution);
}

static SCShareableContent *g_content;
static NSDate *g_content_time;

static SCWindow *find_sck_window(CGWindowID wid, BOOL refresh) {
    if (refresh || !g_content || [[NSDate date] timeIntervalSinceDate:g_content_time] > 2.0) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block SCShareableContent *got = nil;
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                                   onScreenWindowsOnly:YES
                                                     completionHandler:^(SCShareableContent *c, NSError *e) {
            if (e) fprintf(stderr, "SCShareableContent: %s\n", e.localizedDescription.UTF8String);
            got = c;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) return nil;
        g_content = got;
        g_content_time = [NSDate date];
    }
    for (SCWindow *w in g_content.windows)
        if (w.windowID == wid) return w;
    return nil;
}

static CGImageRef capture_sck(CGWindowID wid) {
    SCWindow *win = find_sck_window(wid, NO);
    if (!win) win = find_sck_window(wid, YES);
    if (!win) return NULL;
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    CGFloat scale = filter.pointPixelScale > 0 ? filter.pointPixelScale : 1.0;
    cfg.width = (size_t)(win.frame.size.width * scale);
    cfg.height = (size_t)(win.frame.size.height * scale);
    cfg.showsCursor = NO;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block CGImageRef out = NULL;
    [SCScreenshotManager captureImageWithFilter:filter
                                  configuration:cfg
                              completionHandler:^(CGImageRef img, NSError *e) {
        if (e) fprintf(stderr, "SCScreenshotManager(%u): %s\n", wid, e.localizedDescription.UTF8String);
        if (img) out = CGImageRetain(img);
        dispatch_semaphore_signal(sem);
    }];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) return NULL;
    return out;    // caller releases
}

static CGImageRef capture(CGWindowID wid) { return g_use_sck ? capture_sck(wid) : capture_cg(wid); }

// ---------------------------------------------------------------- pixels

static BOOL g_force_draw = NO;   // --draw: always redraw into DeviceRGB (colour-converting) instead of reading raw

// Read access to a captured image as 32-bit BGRA rows. Fast path: when the image already is
// 8-bit BGRA/BGRX (little-endian, alpha first) its backing store is used directly (no redraw, no
// colour conversion, rows `stride` apart). Otherwise it is drawn into `scratch` (DeviceRGB, tight).
typedef struct { CFDataRef data; const uint8_t *p; size_t stride; uint32_t w, h; } Pix;

static BOOL pix_get(CGImageRef img, NSMutableData *scratch, Pix *o) {
    size_t iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
    if (iw == 0 || ih == 0 || iw * 4 * ih > 64u * 1024 * 1024) return NO;
    o->data = NULL; o->w = (uint32_t)iw; o->h = (uint32_t)ih;
    CGBitmapInfo bi = CGImageGetBitmapInfo(img);
    CGImageAlphaInfo ai = (CGImageAlphaInfo)(bi & kCGBitmapAlphaInfoMask);
    if (!g_force_draw && CGImageGetBitsPerPixel(img) == 32 && CGImageGetBitsPerComponent(img) == 8 &&
        (bi & kCGBitmapByteOrderMask) == kCGBitmapByteOrder32Little && !(bi & kCGBitmapFloatComponents) &&
        (ai == kCGImageAlphaPremultipliedFirst || ai == kCGImageAlphaNoneSkipFirst)) {
        CFDataRef d = CGDataProviderCopyData(CGImageGetDataProvider(img));
        size_t bpr = CGImageGetBytesPerRow(img);
        if (d && bpr >= iw * 4 && (size_t)CFDataGetLength(d) >= bpr * (ih - 1) + iw * 4) {
            o->data = d; o->p = CFDataGetBytePtr(d); o->stride = bpr;
            return YES;
        }
        if (d) CFRelease(d);
    }
    if (scratch.length != iw * 4 * ih) scratch.length = iw * 4 * ih;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(scratch.mutableBytes, iw, ih, 8, iw * 4, cs,
                                             kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    if (!ctx) return NO;
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);     // overwrite: no clear pass needed
    CGContextDrawImage(ctx, CGRectMake(0, 0, iw, ih), img);
    CGContextRelease(ctx);
    o->p = scratch.bytes; o->stride = iw * 4;
    return YES;
}

static void pix_release(Pix *o) { if (o->data) { CFRelease(o->data); o->data = NULL; } }

// Per-window copy of the last frame sent (tight rows). Change detection is a memcmp against it.
@interface WinState : NSObject {
@public
    NSMutableData *prev;
    uint32_t w, h, seq;
}
@end
@implementation WinState
@end

// Compares `px` with the stored previous frame. Returns NO when identical. Otherwise returns the
// first and last changed row (inclusive) and updates the stored frame for those rows. A new window
// or a size change counts as fully changed (rows 0..h-1).
static BOOL diff_update(WinState *ws, const Pix *px, uint32_t *y0, uint32_t *y1) {
    const size_t rb = (size_t)px->w * 4;
    if (ws->prev.length != rb * px->h || ws->w != px->w || ws->h != px->h || ws->seq == 0) {
        ws->prev.length = rb * px->h;
        uint8_t *dst = ws->prev.mutableBytes;
        for (uint32_t r = 0; r < px->h; r++) memcpy(dst + r * rb, px->p + r * px->stride, rb);
        ws->w = px->w; ws->h = px->h;
        *y0 = 0; *y1 = px->h - 1;
        return YES;
    }
    uint8_t *pv = ws->prev.mutableBytes;
    uint32_t a = 0, b = px->h - 1;
    while (a < px->h && memcmp(px->p + a * px->stride, pv + a * rb, rb) == 0) a++;
    if (a == px->h) return NO;
    while (b > a && memcmp(px->p + b * px->stride, pv + b * rb, rb) == 0) b--;
    for (uint32_t r = a; r <= b; r++) memcpy(pv + r * rb, px->p + r * px->stride, rb);
    *y0 = a; *y1 = b;
    return YES;
}

// Frames (pump thread) and PLACE replies (place queue) share the socket: whole messages under one lock.
static pthread_mutex_t g_write_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_conn_fd = -1;           // the client the place queue may answer (-1: gone), under g_write_mu

static BOOL write_all(int fd, const void *b, size_t n) {
    const uint8_t *p = b;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) return NO;   // host closed the pipe: stop
        p += r; n -= (size_t)r;
    }
    return YES;
}

// ---------------------------------------------------------------- commands

static int cmd_check(BOOL request) {
    BOOL ok = CGPreflightScreenCaptureAccess();
    if (!ok && request) ok = CGRequestScreenCaptureAccess();   // shows the system prompt once
    printf("screen_recording=%s\n", ok ? "granted" : "denied");
    BOOL ax = AXIsProcessTrusted();
    if (!ax && request) {                                      // shows the system prompt once
        NSDictionary *o = @{(__bridge NSString *)kAXTrustedCheckOptionPrompt: @YES};
        ax = AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)o);
    }
    printf("accessibility=%s\n", ax ? "granted" : "denied");
    return ok ? 0 : 3;
}

static int cmd_list(void) {
    CFArrayRef list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return 4;
    for (NSDictionary *d in (__bridge NSArray *)list) {
        if ([d[(id)kCGWindowLayer] intValue] != 0) continue;
        CGRect r = CGRectZero;
        CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r);
        if (r.size.width < 16 || r.size.height < 16) continue;
        NSString *owner = d[(id)kCGWindowOwnerName] ?: @"";
        NSString *title = [(d[(id)kCGWindowName] ?: @"") stringByReplacingOccurrencesOfString:@"|" withString:@"/"];
        printf("%u|%d|%d|%d|%d|%d|%s|%s\n", [d[(id)kCGWindowNumber] unsignedIntValue],
               [d[(id)kCGWindowOwnerPID] intValue], (int)r.origin.x, (int)r.origin.y,
               (int)r.size.width, (int)r.size.height, owner.UTF8String, title.UTF8String);
    }
    CFRelease(list);
    return 0;
}

static int cmd_png(CGWindowID wid, const char *path) {
    CGImageRef img = capture(wid);
    if (!img) {
        fprintf(stderr, "capture failed for window %u (permission %s)\n", wid,
                CGPreflightScreenCaptureAccess() ? "granted" : "DENIED");
        return CGPreflightScreenCaptureAccess() ? 4 : 3;
    }
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
        (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    int rc = 4;
    if (dst) {
        CGImageDestinationAddImage(dst, img, NULL);
        if (CGImageDestinationFinalize(dst)) {
            printf("%u %zux%zu %s\n", wid, CGImageGetWidth(img), CGImageGetHeight(img), path);
            rc = 0;
        }
        CFRelease(dst);
    }
    CGImageRelease(img);
    return rc;
}

// ---------------------------------------------------------------- --sckstream backend

// One persistent SCStream for one window. Frames arrive on a private queue only when the content
// changed; the newest complete frame is kept (tight BGRA) for the pump to diff and send.
@interface StreamCap : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    CGWindowID wid;
    SCStream *stream;
    dispatch_queue_t queue;
    NSLock *lock;
    NSMutableData *latest;
    uint32_t w, h;
    uint64_t seq, consumed;            // frames stored / frames the pump has taken
    uint64_t callbacks, complete;      // statistics: sample callbacks, complete frames
    BOOL started, dead;
    size_t cfg_w, cfg_h;
    CGFloat scale;
    uint64_t last_size_check_ns;
}
@end

static uint64_t mono_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

@implementation StreamCap
- (instancetype)initWithWindow:(SCWindow *)win intervalMs:(int)ms {
    if (!(self = [super init])) return nil;
    wid = win.windowID;
    lock = [[NSLock alloc] init];
    latest = [NSMutableData data];
    queue = dispatch_queue_create("com.wsm.winshot.stream", DISPATCH_QUEUE_SERIAL);
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    scale = filter.pointPixelScale > 0 ? filter.pointPixelScale : 1.0;
    SCStreamConfiguration *cfg = [self configForPointSize:win.frame.size intervalMs:ms];
    stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:self];
    NSError *err = nil;
    if (![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&err]) {
        fprintf(stderr, "stream %u: addStreamOutput: %s\n", wid, err.localizedDescription.UTF8String);
        dead = YES;
        return self;
    }
    __weak StreamCap *weak = self;                               // the stream holds this block: no retain cycle
    [stream startCaptureWithCompletionHandler:^(NSError *e) {
        StreamCap *me = weak;
        if (!me) return;
        if (e) { fprintf(stderr, "stream %u: start: %s\n", me->wid, e.localizedDescription.UTF8String); me->dead = YES; }
        else me->started = YES;
    }];
    return self;
}
- (SCStreamConfiguration *)configForPointSize:(CGSize)sz intervalMs:(int)ms {
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg_w = (size_t)MAX(1.0, sz.width * scale);
    cfg_h = (size_t)MAX(1.0, sz.height * scale);
    cfg.width = cfg_w; cfg.height = cfg_h;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    cfg.showsCursor = NO;
    cfg.queueDepth = 3;
    cfg.minimumFrameInterval = CMTimeMake(ms, 1000);
    return cfg;
}
// The window was resized: SCK scales content to the configured size, so the configuration follows
// the window (polled at 4 Hz from the window list; cheap, and no attachment semantics to rely on).
- (void)followWindowSize {
    uint64_t now = mono_ns();
    if (now - last_size_check_ns < 250000000ull || !started || dead) return;
    last_size_check_ns = now;
    CFArrayRef l = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, wid);
    if (!l) return;
    if (CFArrayGetCount(l) > 0) {
        NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(l, 0);
        CGRect r = CGRectZero;
        CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r);
        size_t nw = (size_t)MAX(1.0, r.size.width * scale), nh = (size_t)MAX(1.0, r.size.height * scale);
        if (r.size.width >= 1 && (nw != cfg_w || nh != cfg_h)) {
            SCStreamConfiguration *cfg = [self configForPointSize:r.size intervalMs:g_stream_interval_ms];
            CGWindowID w_id = wid;
            [stream updateConfiguration:cfg completionHandler:^(NSError *e) {
                if (e) fprintf(stderr, "stream %u: update: %s\n", w_id, e.localizedDescription.UTF8String);
            }];
        }
    }
    CFRelease(l);
}
- (void)stop { dead = YES; [stream stopCaptureWithCompletionHandler:^(NSError *e) { (void)e; }]; }
- (void)stream:(SCStream *)s didStopWithError:(NSError *)error {
    fprintf(stderr, "stream %u stopped: %s\n", wid, error.localizedDescription.UTF8String);
    dead = YES;
}
- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    callbacks++;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) == 0) return;
    NSDictionary *a = (__bridge NSDictionary *)CFArrayGetValueAtIndex(atts, 0);
    NSNumber *status = a[SCStreamFrameInfoStatus];
    if (!status || status.integerValue != SCFrameStatusComplete) return;     // idle / blank / suspended
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    complete++;
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const size_t pw = CVPixelBufferGetWidth(pb), ph = CVPixelBufferGetHeight(pb), bpr = CVPixelBufferGetBytesPerRow(pb);
    const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    if (base && pw > 0 && ph > 0 && pw * 4 * ph <= 64u * 1024 * 1024) {
        [lock lock];
        if (latest.length != pw * 4 * ph) latest.length = pw * 4 * ph;
        uint8_t *dst = latest.mutableBytes;
        for (size_t r = 0; r < ph; r++) memcpy(dst + r * pw * 4, base + r * bpr, pw * 4);
        w = (uint32_t)pw; h = (uint32_t)ph;
        seq++;
        [lock unlock];
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}
@end

static NSMutableDictionary<NSNumber *, StreamCap *> *g_streams;

static StreamCap *stream_cap(CGWindowID wid) {
    if (!g_streams) g_streams = [NSMutableDictionary dictionary];
    StreamCap *c = g_streams[@(wid)];
    if (c && c->dead) { [c stop]; [g_streams removeObjectForKey:@(wid)]; c = nil; }
    if (c) return c;
    SCWindow *win = find_sck_window(wid, NO) ?: find_sck_window(wid, YES);
    if (!win) return nil;
    c = [[StreamCap alloc] initWithWindow:win intervalMs:g_stream_interval_ms];
    if (c) g_streams[@(wid)] = c;
    return c;
}

// Stop streams for windows nobody subscribes to any more (all of them when `keep` is nil).
static void stream_prune(NSArray<NSNumber *> *keep) {
    for (NSNumber *k in [g_streams allKeys])
        if (!keep || ![keep containsObject:k]) { [g_streams[k] stop]; [g_streams removeObjectForKey:k]; }
}
static void stream_resend_all(void) { for (StreamCap *c in g_streams.allValues) c->consumed = 0; }

// 0 = cannot capture (gone), 1 = new frame copied into `scratch` and described by `px`, 2 = nothing new yet.
static int stream_get(CGWindowID wid, NSMutableData *scratch, Pix *px) {
    StreamCap *c = stream_cap(wid);
    if (!c) return 0;
    [c followWindowSize];
    [c->lock lock];
    int r = 2;
    if (c->seq != c->consumed && c->w > 0) {
        if (scratch.length != c->latest.length) scratch.length = c->latest.length;
        memcpy(scratch.mutableBytes, c->latest.bytes, c->latest.length);
        px->data = NULL; px->p = scratch.bytes; px->stride = (size_t)c->w * 4; px->w = c->w; px->h = c->h;
        c->consumed = c->seq;
        r = 1;
    }
    [c->lock unlock];
    return r;
}

// One pass over the subscribed windows: send a frame for each window whose pixels changed.
// State lives across passes. Returns NO when the peer is gone.
@interface PumpState : NSObject {
@public
    NSMutableDictionary<NSNumber *, WinState *> *wins;
    NSMutableSet<NSNumber *> *dead;
    NSMutableData *scratch;
    int proto;                       // 1: whole frames only, 2: partial (changed-rows) frames allowed, 3: + LZ4
    BOOL stats;                      // STATS 1: STAT control frames after each frame
    NSMutableData *zbuf, *zscratch;  // LZ4 output and the encoder's scratch space
}
@end
@implementation PumpState
@end

static PumpState *pump_new(void) {
    PumpState *st = [PumpState new];
    st->wins = [NSMutableDictionary dictionary];
    st->dead = [NSMutableSet set];
    st->scratch = [NSMutableData data];
    st->proto = 1;
    st->zbuf = [NSMutableData data];
    st->zscratch = [NSMutableData dataWithLength:compression_encode_scratch_buffer_size(COMPRESSION_LZ4_RAW)];
    return st;
}

// Format 2 (partial): header (format = 2, width/height = whole window, stride = rect row bytes,
// payload = 16 + rect bytes), then {u32 x, y, w, h} of the changed rectangle (currently always
// full-width row bands), then the rect's rows, tightly packed.
typedef struct { WinshotHeader h; uint32_t x, y, w, hh; } WinshotPartial;

static BOOL pump_once(int fd, NSArray<NSNumber *> *wids, PumpState *st) {
    @autoreleasepool {
        for (NSNumber *n in wids) {
            CGWindowID wid = n.unsignedIntValue;
            const uint64_t t_cap = mono_ns();
            CGImageRef img = NULL;
            Pix px = {0};
            BOOL got = NO;
            if (g_use_stream) {
                int r = stream_get(wid, st->scratch, &px);
                if (r == 2) continue;                          // no new frame from the stream
                got = (r == 1);
            } else {
                img = capture(wid);
                got = img && pix_get(img, st->scratch, &px);
            }
            if (!got) {
                if (img) CGImageRelease(img);
                if (![st->dead containsObject:n]) {          // tell the host once
                    [st->dead addObject:n];
                    [st->wins removeObjectForKey:n];
                    WinshotHeader z = {WINSHOT_MAGIC, wid, 0, 0, 0, 0, 0, 0};
                    pthread_mutex_lock(&g_write_mu);
                    const BOOL zok = write_all(fd, &z, sizeof z);
                    pthread_mutex_unlock(&g_write_mu);
                    if (!zok) return NO;
                }
                continue;
            }
            [st->dead removeObject:n];
            WinState *ws = st->wins[n];
            if (!ws) { ws = [WinState new]; ws->prev = [NSMutableData data]; st->wins[n] = ws; }
            uint32_t y0 = 0, y1 = 0;
            BOOL changed = diff_update(ws, &px, &y0, &y1);
            const uint32_t w = px.w, h = px.h;
            pix_release(&px);
            if (img) CGImageRelease(img);
            if (!changed) continue;                           // unchanged: send nothing
            ws->seq++;
            g_pump_sent++;
            const uint64_t t_enc = mono_ns();
            const size_t rb = (size_t)w * 4;
            const uint8_t *base = ws->prev.bytes;
            const BOOL partial = st->proto >= 2 && (y0 != 0 || y1 != h - 1);
            const uint32_t rows = partial ? y1 - y0 + 1 : h;
            const uint8_t *band = base + (partial ? (size_t)y0 * rb : 0);
            const size_t raw = rb * rows;
            // PROTO 3: LZ4 when it saves at least a tenth (flat UI pixels: 5-20x; photos and video: sent raw).
            size_t zlen = 0;
            if (st->proto >= 3 && raw >= 4096) {
                if (st->zbuf.length < raw) st->zbuf.length = raw;
                zlen = compression_encode_buffer(st->zbuf.mutableBytes, raw - raw / 10, band, raw, st->zscratch.mutableBytes, COMPRESSION_LZ4_RAW);
            }
            const uint64_t t_sent = mono_ns();
            BOOL ok;
            pthread_mutex_lock(&g_write_mu);
            if (zlen > 0) {
                const uint32_t raw32 = (uint32_t)raw;
                if (partial) {
                    WinshotPartial pp = {{WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 4, ws->seq, 20 + (uint32_t)zlen}, 0, y0, w, rows};
                    ok = write_all(fd, &pp, sizeof pp) && write_all(fd, &raw32, 4) && write_all(fd, st->zbuf.bytes, zlen);
                } else {
                    WinshotHeader hd = {WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 3, ws->seq, 4 + (uint32_t)zlen};
                    ok = write_all(fd, &hd, sizeof hd) && write_all(fd, &raw32, 4) && write_all(fd, st->zbuf.bytes, zlen);
                }
            } else if (partial) {
                WinshotPartial pp = {{WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 2, ws->seq, 16 + (uint32_t)raw}, 0, y0, w, rows};
                ok = write_all(fd, &pp, sizeof pp) && write_all(fd, band, raw);
            } else {
                WinshotHeader hd = {WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 0, ws->seq, (uint32_t)raw};
                ok = write_all(fd, &hd, sizeof hd) && write_all(fd, base, raw);
            }
            if (ok && st->stats) {
                char line[96];
                const int n2 = snprintf(line, sizeof line, "STAT %u %u %llu %llu", wid, ws->seq,
                                        (unsigned long long)((t_enc - t_cap) / 1000), (unsigned long long)(zlen ? (t_sent - t_enc) / 1000 : 0));
                WinshotHeader ch = {WINSHOT_MAGIC, 0, 0, 0, 0, 1, 0, (uint32_t)n2};
                ok = write_all(fd, &ch, sizeof ch) && write_all(fd, line, (size_t)n2);
            }
            pthread_mutex_unlock(&g_write_mu);
            if (!ok) return NO;
        }
    }
    return YES;
}

static int cmd_stream(NSArray<NSNumber *> *wids, int interval_ms, BOOL once) {
    PumpState *st = pump_new();
    for (;;) {
        if (!pump_once(1, wids, st)) return 0;
        if (once) return 0;
        usleep((useconds_t)interval_ms * 1000);
    }
}

// ---------------------------------------------------------------- serve (LaunchAgent)

// Control frame: normal header with window_id 0, format 1, payload = UTF-8 text.
static BOOL send_control(int fd, NSString *text) {
    const char *u = text.UTF8String;
    WinshotHeader h = {WINSHOT_MAGIC, 0, 0, 0, 0, 1, 0, (uint32_t)strlen(u)};
    pthread_mutex_lock(&g_write_mu);
    const BOOL ok = write_all(fd, &h, sizeof h) && write_all(fd, u, h.payload);
    pthread_mutex_unlock(&g_write_mu);
    return ok;
}

static NSString *hello_text(int proto) {
    return [NSString stringWithFormat:@"HELLO v%d perm=%s backend=%s ax=%s%s", proto,
            CGPreflightScreenCaptureAccess() ? "granted" : "denied", backend_name(),
            AXIsProcessTrusted() ? "granted" : "denied", proto >= 3 ? " lz4" : ""];
}

// Types UTF-8 text into the frontmost app: Unicode key events (any character, any layout), at most
// 20 UTF-16 units per event pair. Needs the Accessibility permission (AXIsProcessTrusted).
static BOOL type_text(NSString *text) {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    NSUInteger n = text.length;
    for (NSUInteger i = 0; i < n;) {
        NSUInteger len = MIN((NSUInteger)20, n - i);
        if (len < n - i && CFStringIsSurrogateHighCharacter([text characterAtIndex:i + len - 1])) len--;   // keep pairs whole
        UniChar buf[20];
        [text getCharacters:buf range:NSMakeRange(i, len)];
        for (int down = 1; down >= 0; down--) {
            CGEventRef e = CGEventCreateKeyboardEvent(src, 0, down ? true : false);
            if (!e) continue;
            CGEventSetFlags(e, 0);                              // do not inherit held modifiers
            CGEventKeyboardSetUnicodeString(e, (UniCharCount)len, buf);
            CGEventPost(kCGHIDEventTap, e);
            CFRelease(e);
        }
        usleep(2000);
        i += len;
    }
    if (src) CFRelease(src);
    return YES;
}

// ---------------------------------------------------------------- display modes (Desktop mode)

// Desktop mode can ask the guest to switch to the Windows monitor's resolution. Whether the virtual GPU
// offers other modes at all is untested; DISPLAY then answers "ERR display ..." and nothing changes.
static CGDisplayModeRef g_saved_mode;          // the mode before the first DISPLAY, for DISPLAY RESTORE

static BOOL set_display_mode(CGDisplayModeRef mode) {
    CGDisplayConfigRef cfg;
    if (CGBeginDisplayConfiguration(&cfg) != kCGErrorSuccess) return NO;
    CGConfigureDisplayWithDisplayMode(cfg, CGMainDisplayID(), mode, NULL);
    // For the session only: a reboot or logout brings the previous mode back.
    return CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession) == kCGErrorSuccess;
}

// "DISPLAY <w> <h>": the mode with that size in points, else the largest mode of the same aspect ratio that
// is not bigger. "DISPLAY RESTORE": back to the mode before the first DISPLAY. "MODES": list them.
static NSString *display_command(NSArray<NSString *> *tok) {
    CGDirectDisplayID d = CGMainDisplayID();
    if (tok.count >= 2 && [tok[1].uppercaseString isEqualToString:@"RESTORE"]) {
        if (!g_saved_mode) return @"DISPLAY nothing to restore";
        BOOL ok = set_display_mode(g_saved_mode);
        CGDisplayModeRelease(g_saved_mode); g_saved_mode = NULL;
        return ok ? @"DISPLAY restored" : @"ERR display restore failed";
    }
    NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
    CFArrayRef all = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!all) return @"ERR display no modes";
    if (tok.count < 3) {                                                          // MODES (any other form): list them
        NSMutableString *s = [NSMutableString stringWithString:@"MODES"];
        for (CFIndex i = 0; i < CFArrayGetCount(all); i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(all, i);
            [s appendFormat:@" %zux%zu@%zux%zu", CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m), CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m)];
        }
        CFRelease(all);
        return s;
    }
    long w = tok[1].longLongValue, h = tok[2].longLongValue;
    CGDisplayModeRef best = NULL;
    double want = h > 0 ? (double)w / h : 0, best_area = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(all); i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(all, i);
        if (!CGDisplayModeIsUsableForDesktopGUI(m)) continue;
        long mw = (long)CGDisplayModeGetWidth(m), mh = (long)CGDisplayModeGetHeight(m);
        if (mw == w && mh == h) { best = m; best_area = 1e18; break; }
        double a = mh > 0 ? (double)mw / mh : 0, area = (double)mw * mh;
        if (fabs(a - want) < 0.02 && mw <= w && mh <= h && area > best_area) { best = m; best_area = area; }
    }
    NSString *reply;
    if (!best) reply = [NSString stringWithFormat:@"ERR display no mode for %ldx%ld", w, h];
    else {
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        if (CGDisplayModeGetWidth(cur) == CGDisplayModeGetWidth(best) && CGDisplayModeGetHeight(cur) == CGDisplayModeGetHeight(best)) {
            CGDisplayModeRelease(cur);
            reply = [NSString stringWithFormat:@"DISPLAY already %zux%zu", CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best)];
        } else {
            if (!g_saved_mode) g_saved_mode = cur; else CGDisplayModeRelease(cur);
            reply = set_display_mode(best) ? [NSString stringWithFormat:@"DISPLAY set %zux%zu", CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best)]
                                           : @"ERR display change failed";
        }
    }
    CFRelease(all);
    return reply;
}

// ---------------------------------------------------------------- PLACE (window size and position)

// The host used to resize a Mac window by dragging its edges with the pointer, one edge at a time
// (about half a second each, and inexact when a press was stolen). With the Accessibility permission the
// frame is set directly: Windows Snap and Maximize then reach the Mac window at once and exactly.
typedef AXError (*AXGetWindowFn)(AXUIElementRef, CGWindowID *);

static BOOL ax_frame(AXUIElementRef w, wsm_place_rect *r) {
    CFTypeRef pv = NULL, sv = NULL;
    CGPoint p = CGPointZero;
    CGSize sz = CGSizeZero;
    BOOL ok = AXUIElementCopyAttributeValue(w, kAXPositionAttribute, &pv) == kAXErrorSuccess && pv &&
              AXUIElementCopyAttributeValue(w, kAXSizeAttribute, &sv) == kAXErrorSuccess && sv &&
              AXValueGetValue((AXValueRef)pv, kAXValueCGPointType, &p) && AXValueGetValue((AXValueRef)sv, kAXValueCGSizeType, &sz);
    if (pv) CFRelease(pv);
    if (sv) CFRelease(sv);
    if (ok) { r->x = p.x; r->y = p.y; r->w = sz.width; r->h = sz.height; }
    return ok;
}

static AXError ax_set_size(AXUIElementRef w, double width, double height) {
    CGSize sz = CGSizeMake(width, height);
    AXValueRef v = AXValueCreate(kAXValueCGSizeType, &sz);
    if (!v) return kAXErrorFailure;
    AXError e = AXUIElementSetAttributeValue(w, kAXSizeAttribute, v);
    CFRelease(v);
    return e;
}

static AXError ax_set_position(AXUIElementRef w, double x, double y) {
    CGPoint p = CGPointMake(x, y);
    AXValueRef v = AXValueCreate(kAXValueCGPointType, &p);
    if (!v) return kAXErrorFailure;
    AXError e = AXUIElementSetAttributeValue(w, kAXPositionAttribute, v);
    CFRelease(v);
    return e;
}

// The window's owner and current bounds from the window server. NO when it is gone.
static BOOL cg_window(CGWindowID wid, pid_t *pid, wsm_place_rect *r) {
    CFArrayRef info = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, wid);
    BOOL ok = NO;
    if (info && CFArrayGetCount(info) > 0) {
        NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(info, 0);
        NSNumber *n = d[(__bridge NSString *)kCGWindowNumber], *owner = d[(__bridge NSString *)kCGWindowOwnerPID];
        CGRect b;
        if (n.unsignedIntValue == wid && owner &&
            CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(__bridge NSString *)kCGWindowBounds], &b)) {
            *pid = owner.intValue;
            r->x = b.origin.x; r->y = b.origin.y; r->w = b.size.width; r->h = b.size.height;
            ok = YES;
        }
    }
    if (info) CFRelease(info);
    return ok;
}

// The AX element of the window with that id (retained), or NULL.
static AXUIElementRef ax_window_for(pid_t pid, CGWindowID wid, wsm_place_rect cg) {
    static AXGetWindowFn get_window;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ get_window = (AXGetWindowFn)dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow"); });
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return NULL;
    AXUIElementSetMessagingTimeout(app, 0.5f);   // a hung app must not stall the frame pump for long
    CFArrayRef wins = NULL;
    AXUIElementRef found = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&wins) == kAXErrorSuccess && wins) {
        const CFIndex n = MIN(CFArrayGetCount(wins), (CFIndex)64);
        if (get_window)
            for (CFIndex i = 0; i < n && !found; i++) {
                AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(wins, i);
                CGWindowID id = 0;
                if (get_window(w, &id) == kAXErrorSuccess && id == wid) found = w;
            }
        if (!found) {                                   // no private call (or it failed): match the frame
            wsm_place_rect frames[64];
            int idx[64], m = 0;
            for (CFIndex i = 0; i < n; i++)
                if (ax_frame((AXUIElementRef)CFArrayGetValueAtIndex(wins, i), &frames[m])) idx[m++] = (int)i;
            const int k = wsm_place_match(frames, m, cg);
            if (k >= 0) found = (AXUIElementRef)CFArrayGetValueAtIndex(wins, idx[k]);
        }
        if (found) CFRetain(found);
        CFRelease(wins);
    }
    CFRelease(app);
    return found;
}

// Window id -> its AX element (retained), so the many PLACEs of one resize skip enumerating the app's windows.
// Only touched on the place queue. Checked before use (_AXUIElementGetWindow, or the owner pid): a closed window's
// element fails and is looked up again.
static CFMutableDictionaryRef g_ax_cache;
static AXUIElementRef ax_cached(pid_t pid, CGWindowID wid, wsm_place_rect cg) {
    static AXGetWindowFn get_window;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        get_window = (AXGetWindowFn)dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow");
        g_ax_cache = CFDictionaryCreateMutable(NULL, 0, NULL, &kCFTypeDictionaryValueCallBacks);
    });
    const void *key = (const void *)(uintptr_t)wid;
    AXUIElementRef w = (AXUIElementRef)CFDictionaryGetValue(g_ax_cache, key);
    if (w) {
        CGWindowID id = 0;
        pid_t p = 0;
        const BOOL valid = get_window ? (get_window(w, &id) == kAXErrorSuccess && id == wid)
                                      : (AXUIElementGetPid(w, &p) == kAXErrorSuccess && p == pid);
        if (valid) { CFRetain(w); return w; }
        CFDictionaryRemoveValue(g_ax_cache, key);
    }
    w = ax_window_for(pid, wid, cg);
    if (w) {
        if (CFDictionaryGetCount(g_ax_cache) > 256) CFDictionaryRemoveAllValues(g_ax_cache);
        CFDictionarySetValue(g_ax_cache, key, w);
    }
    return w;
}

static NSString *place_window(wsm_place_req q) {
    const CGWindowID wid = (CGWindowID)q.wid;
    if (!AXIsProcessTrusted()) return [NSString stringWithFormat:@"ERR place %u accessibility not granted", wid];
    pid_t pid = 0;
    wsm_place_rect cg;
    if (!cg_window(wid, &pid, &cg)) return [NSString stringWithFormat:@"ERR place %u no such window", wid];
    AXUIElementRef w = ax_cached(pid, wid, cg);
    if (!w) return [NSString stringWithFormat:@"ERR place %u not found by accessibility", wid];
    AXUIElementSetMessagingTimeout(w, 0.5f);
    // Size first (a window growing at its old place may be held back by the screen's edge), then the
    // place, then the size again for that case. Errors are not fatal: a fixed-size panel refuses the
    // size but still moves; the reply carries whatever frame the window really has.
    const AXError e1 = ax_set_size(w, (double)q.w, (double)q.h);
    const AXError e2 = ax_set_position(w, (double)q.x, (double)q.y);
    wsm_place_rect now;
    if (ax_frame(w, &now) && (wsm_place_round(now.w) != q.w || wsm_place_round(now.h) != q.h) && e1 == kAXErrorSuccess)
        ax_set_size(w, (double)q.w, (double)q.h);
    const BOOL ok = ax_frame(w, &now);
    CFRelease(w);
    if (!ok) return [NSString stringWithFormat:@"ERR place %u cannot read the frame (error %d/%d)", wid, (int)e1, (int)e2];
    return [NSString stringWithFormat:@"PLACED %u %ld %ld %ld %ld", wid, wsm_place_round(now.x), wsm_place_round(now.y),
            wsm_place_round(now.w), wsm_place_round(now.h)];
}

// Handle one command line from the client. Returns NO to drop the client.
static BOOL serve_command(int fd, NSString *line, NSMutableArray<NSNumber *> *wids, int *interval, PumpState *st) {
    NSArray<NSString *> *tok = [line componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (tok.count == 0) return YES;
    NSString *c = tok[0].uppercaseString;
    if ([c isEqualToString:@"SUB"] && tok.count >= 2) {        // SUB <wid,wid,...> [interval_ms]
        NSMutableArray *ids = [NSMutableArray array];
        for (NSString *s in [tok[1] componentsSeparatedByString:@","])
            if (s.longLongValue > 0) [ids addObject:@(s.longLongValue)];
        [wids setArray:ids];
        for (NSNumber *k in [st->wins allKeys]) if (![ids containsObject:k]) [st->wins removeObjectForKey:k];
        for (NSNumber *k in [st->dead allObjects]) if (![ids containsObject:k]) [st->dead removeObject:k];
        if (tok.count >= 3) { *interval = MAX(10, MIN(2000, tok[2].intValue)); g_stream_interval_ms = *interval; }
        if (g_use_stream) stream_prune(ids);
        return YES;
    }
    if ([c isEqualToString:@"UNSUB"]) { [wids removeAllObjects]; [st->wins removeAllObjects]; stream_prune(nil); return YES; }
    if ([c isEqualToString:@"FULL"]) { [st->wins removeAllObjects]; stream_resend_all(); return YES; }   // resend everything, whole frames
    if ([c isEqualToString:@"PROTO"] && tok.count >= 2) {      // PROTO 2: partial (changed rows) frames; 3: + LZ4
        st->proto = MAX(1, MIN(3, tok[1].intValue));
        [st->wins removeAllObjects];                            // whole frames first, in the new format
        return send_control(fd, hello_text(st->proto));
    }
    if ([c isEqualToString:@"STATS"] && tok.count >= 2) { st->stats = tok[1].intValue != 0; return YES; }
    if ([c isEqualToString:@"TYPE"] && tok.count >= 2) {       // TYPE <base64 utf8>: text into the frontmost app
        NSData *d = [[NSData alloc] initWithBase64EncodedString:tok[1] options:0];
        NSString *txt = d && d.length <= 4096 ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : nil;
        if (!txt) return send_control(fd, @"ERR bad TYPE payload");
        if (!AXIsProcessTrusted()) return send_control(fd, @"ERR accessibility: grant Accessibility to wsm_winshot");
        type_text(txt);
        return YES;
    }
    if ([c isEqualToString:@"DISPLAY"] || [c isEqualToString:@"MODES"]) return send_control(fd, display_command(tok));
    if ([c isEqualToString:@"PLACE"]) {                        // PLACE <wid> <x> <y> <w> <h>: set a window's frame
        wsm_place_req q;
        const char *argv[5] = {0};
        for (NSUInteger i = 1; i < tok.count && i <= 5; i++) argv[i - 1] = tok[i].UTF8String;
        if (tok.count != 6 || wsm_place_parse(argv, 5, &q) != 0) return send_control(fd, @"ERR place bad arguments");
        // Off the pump thread: frames keep flowing while the app re-lays itself out. One at a time, in order.
        static dispatch_queue_t place_q;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ place_q = dispatch_queue_create("com.wsm.winshot.place", DISPATCH_QUEUE_SERIAL); });
        dispatch_async(place_q, ^{
            @autoreleasepool {
                NSString *reply = place_window(q);
                const char *u = reply.UTF8String;
                WinshotHeader h = {WINSHOT_MAGIC, 0, 0, 0, 0, 1, 0, (uint32_t)strlen(u)};
                pthread_mutex_lock(&g_write_mu);
                if (g_conn_fd == fd) { if (write_all(fd, &h, sizeof h)) write_all(fd, u, h.payload); }   // still this client
                pthread_mutex_unlock(&g_write_mu);
            }
        });
        return YES;
    }
    if ([c isEqualToString:@"BACKEND"] && tok.count >= 2) {   // BACKEND cg|sck|sckstream
        NSString *b = tok[1].lowercaseString;
        if (g_use_stream && ![b isEqualToString:@"sckstream"]) stream_prune(nil);
        g_use_stream = [b isEqualToString:@"sckstream"];
        g_use_sck = [b isEqualToString:@"sck"] || g_use_stream;
        [st->wins removeAllObjects];                            // new backend: resend whole frames
        return send_control(fd, hello_text(st->proto));
    }
    if ([c isEqualToString:@"PING"]) return send_control(fd, @"PONG");
    return send_control(fd, [NSString stringWithFormat:@"ERR unknown command: %@", c]);
}

static int cmd_serve(int port, BOOL any_addr, int default_interval) {
    signal(SIGPIPE, SIG_IGN);
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(any_addr ? INADDR_ANY : INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(lfd, 2) != 0) {
        fprintf(stderr, "wsm_winshot: cannot listen on port %d\n", port);
        return 4;
    }
    fprintf(stderr, "wsm_winshot: serving on %s:%d (%s)\n", any_addr ? "0.0.0.0" : "127.0.0.1", port, backend_name());
    for (;;) {                                  // one client at a time; a new host connection replaces the old
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_mutex_lock(&g_write_mu);
        g_conn_fd = fd;
        pthread_mutex_unlock(&g_write_mu);
        PumpState *st = pump_new();
        NSMutableArray<NSNumber *> *wids = [NSMutableArray array];
        NSMutableData *in = [NSMutableData data];
        int interval = default_interval;
        int idle_passes = 0;
        BOOL perm = CGPreflightScreenCaptureAccess();
        time_t perm_check = time(NULL);
        BOOL alive = send_control(fd, hello_text(st->proto));
        while (alive) {
            // Adaptive polling: nothing changed for a while -> poll less often (idle windows cost
            // WindowServer/replayd/tccd CPU on every capture). Any change snaps back to the base interval.
            int wait_ms = interval;
            if (idle_passes > 15) wait_ms = MAX(interval, 60);
            if (idle_passes > 60) wait_ms = MAX(interval, 150);
            struct timeval tv = {wait_ms / 1000, (wait_ms % 1000) * 1000};
            if (wids.count == 0) { tv.tv_sec = 1; tv.tv_usec = 0; }
            fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
            int sr = select(fd + 1, &rf, NULL, NULL, &tv);
            if (sr > 0) {
                char tmp[1024];
                ssize_t n = read(fd, tmp, sizeof tmp);
                if (n <= 0) break;
                [in appendBytes:tmp length:(NSUInteger)n];
                if (in.length > 65536) break;
                for (;;) {
                    const char *b = in.bytes; const char *nl = memchr(b, '\n', in.length);
                    if (!nl) break;
                    NSString *line = [[NSString alloc] initWithBytes:b length:(NSUInteger)(nl - b) encoding:NSUTF8StringEncoding] ?: @"";
                    [in replaceBytesInRange:NSMakeRange(0, (NSUInteger)(nl - b) + 1) withBytes:NULL length:0];
                    if (!serve_command(fd, [line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet], wids, &interval, st)) { alive = NO; break; }
                }
                if (!alive) break;
            } else if (sr < 0 && errno != EINTR) break;
            if (time(NULL) - perm_check >= 2) {          // report grant changes (user toggling the setting)
                perm_check = time(NULL);
                BOOL now = CGPreflightScreenCaptureAccess();
                if (now != perm) { perm = now; if (!send_control(fd, hello_text(st->proto))) break; }
            }
            if (wids.count) {
                unsigned long before = g_pump_sent;
                if (!pump_once(fd, wids, st)) break;
                idle_passes = (g_pump_sent != before) ? 0 : idle_passes + 1;
            }
        }
        pthread_mutex_lock(&g_write_mu);
        g_conn_fd = -1;                         // a PLACE still running answers nobody (the fd number may be reused)
        close(fd);
        pthread_mutex_unlock(&g_write_mu);
        stream_prune(nil);                      // no client: no streams (the helper then costs nothing)
    }
}

// ---------------------------------------------------------------- bench

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int cmp_dbl(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void report(const char *name, double *v, int n, double bytes) {
    qsort(v, (size_t)n, sizeof(double), cmp_dbl);
    double med = v[n / 2];
    printf("%-14s min %.2f  median %.2f  max %.2f ms   %.1f MB/s (median)\n", name, v[0], med, v[n - 1],
           med > 0 ? bytes / 1048576.0 / (med / 1000.0) : 0.0);
}

static double cpu_seconds(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

// --sckstream: how many frames the system pushes while the window changes, and what it costs.
// Animate the window (scroll, video, a spinning page) while this runs; a static window sends one frame.
static int cmd_bench_stream(CGWindowID wid, int seconds) {
    if (seconds < 1) seconds = 5;
    g_stream_interval_ms = 10;                                   // ask for the maximum rate
    NSMutableData *scratch = [NSMutableData data];
    WinState *ws = [WinState new];
    ws->prev = [NSMutableData data];
    const uint64_t t0 = mono_ns();
    const double cpu0 = cpu_seconds();
    uint64_t frames = 0, changed_frames = 0, bytes = 0, last_ns = 0;
    double gaps[4096]; int ngaps = 0;
    uint32_t w = 0, h = 0;
    while (mono_ns() - t0 < (uint64_t)seconds * 1000000000ull) {
        @autoreleasepool {
            Pix px = {0};
            int r = stream_get(wid, scratch, &px);
            if (r == 0) { fprintf(stderr, "stream for window %u failed (permission %s)\n", wid, CGPreflightScreenCaptureAccess() ? "granted" : "DENIED"); stream_prune(nil); return 4; }
            if (r == 1) {
                uint64_t now = mono_ns();
                if (last_ns && ngaps < 4096) gaps[ngaps++] = (now - last_ns) / 1e6;
                last_ns = now;
                frames++;
                uint32_t y0, y1;
                if (diff_update(ws, &px, &y0, &y1)) { changed_frames++; bytes += (uint64_t)(y1 - y0 + 1) * px.w * 4; }
                ws->seq++;
                w = px.w; h = px.h;
            }
        }
        usleep(1000);
    }
    const double wall = (mono_ns() - t0) / 1e9, cpu = cpu_seconds() - cpu0;
    StreamCap *c = g_streams[@(wid)];
    printf("window %u  %ux%u  backend sckstream  %d s\n", wid, w, h, seconds);
    printf("frames taken %llu (%.1f/s), changed after diff %llu, sample callbacks %llu, complete %llu\n", frames, frames / wall,
           changed_frames, c ? c->callbacks : 0ull, c ? c->complete : 0ull);
    printf("changed rows sent: %.1f MB (%.1f MB/s)\n", bytes / 1048576.0, bytes / 1048576.0 / wall);
    printf("helper CPU: %.1f %% of one core (user+system over %.1f s)\n", 100.0 * cpu / wall, wall);
    if (ngaps > 0) report("frame gap", gaps, ngaps, 0);
    stream_prune(nil);
    return 0;
}

static int cmd_bench(CGWindowID wid, int count) {
    if (g_use_stream) return cmd_bench_stream(wid, count < 1 ? 5 : count);   // --count = seconds here
    if (count < 1) count = 30;
    double *cap = calloc((size_t)count, sizeof(double)), *pixt = calloc((size_t)count, sizeof(double));
    double *dif = calloc((size_t)count, sizeof(double));
    NSMutableData *scratch = [NSMutableData data];
    WinState *ws = [WinState new];
    ws->prev = [NSMutableData data];
    int ok = 0; uint32_t w = 0, h = 0; BOOL raw = NO;
    for (int i = 0; i < count; i++) {
        @autoreleasepool {
            uint64_t t0 = now_ns();
            CGImageRef img = capture(wid);
            uint64_t t1 = now_ns();
            if (!img) continue;
            Pix px = {0};
            if (!pix_get(img, scratch, &px)) { CGImageRelease(img); continue; }
            uint64_t t2 = now_ns();
            uint32_t y0, y1;
            BOOL changed = diff_update(ws, &px, &y0, &y1);
            ws->seq++;
            uint64_t t3 = now_ns();
            (void)changed;
            w = px.w; h = px.h; raw = px.data != NULL;
            pix_release(&px);
            CGImageRelease(img);
            cap[ok] = (t1 - t0) / 1e6; pixt[ok] = (t2 - t1) / 1e6; dif[ok] = (t3 - t2) / 1e6; ok++;
        }
    }
    if (ok == 0) { fprintf(stderr, "all %d captures failed (permission %s)\n", count, CGPreflightScreenCaptureAccess() ? "granted" : "DENIED"); return 4; }
    printf("window %u  %ux%u  backend %s  pixels %s  %d/%d captures ok\n", wid, w, h, backend_name(),
           raw ? "raw" : "drawn", ok, count);
    const double bytes = (double)w * h * 4;
    double *tot = calloc((size_t)ok, sizeof(double));
    for (int i = 0; i < ok; i++) tot[i] = cap[i] + pixt[i] + dif[i];
    report("capture", cap, ok, bytes);
    report("pixel access", pixt, ok, bytes);
    report("diff (memcmp)", dif, ok, bytes);
    report("total", tot, ok, bytes);
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) goto usage;
        // Gives the process a WindowServer connection (needed by ScreenCaptureKit).
        [NSApplication sharedApplication];
        BOOL request = NO, once = NO, any_addr = NO; int interval = 100, port = 4445, count = 30;
        NSMutableArray<NSString *> *pos = [NSMutableArray array];
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--sck")) { g_use_sck = YES; g_use_stream = NO; }
            else if (!strcmp(argv[i], "--sckstream")) { g_use_sck = YES; g_use_stream = YES; }
            else if (!strcmp(argv[i], "--cg")) { g_use_sck = NO; g_use_stream = NO; }
            else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) count = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--request")) request = YES;
            else if (!strcmp(argv[i], "--once")) once = YES;
            else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--count") && i + 1 < argc) count = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--bind-any")) any_addr = YES;
            else if (!strcmp(argv[i], "--draw")) g_force_draw = YES;
            else [pos addObject:@(argv[i])];
        }
        if (interval < 10) interval = 10;
        g_stream_interval_ms = interval;
        const char *cmd = argv[1];
        if (!strcmp(cmd, "check")) return cmd_check(request);
        if (!strcmp(cmd, "list")) return cmd_list();
        if (!strcmp(cmd, "png") && pos.count == 2) return cmd_png((CGWindowID)pos[0].longLongValue, pos[1].UTF8String);
        if (!strcmp(cmd, "serve")) return cmd_serve(port, any_addr, interval);
        if (!strcmp(cmd, "bench") && pos.count == 1) return cmd_bench((CGWindowID)pos[0].longLongValue, count);
        if (!strcmp(cmd, "stream") && pos.count == 1) {
            NSMutableArray *ids = [NSMutableArray array];
            for (NSString *s in [pos[0] componentsSeparatedByString:@","])
                if (s.longLongValue > 0) [ids addObject:@(s.longLongValue)];
            if (ids.count) return cmd_stream(ids, interval, once);
        }
    }
usage:
    fprintf(stderr, "usage: wsm_winshot check [--request] | list | png <wid> <out.png> [--sck|--cg]"
                    " | stream <wid>[,<wid>...] [--sck|--cg] [--interval ms] [--once]\n");
    return 2;
}
