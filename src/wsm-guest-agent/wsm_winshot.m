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
//   Capture backend for `serve` (default: WSM_CAPTURE, else auto). WSM_CAPTURE=auto|sckstream|sck|legacy (cg):
//     auto (default) = one persistent SCStream per window (event-driven, damage-driven, latest frame wins, read in
//         place from the IOSurface, idle windows sampled at 5 Hz), with a per-window fallback to the legacy path;
//     legacy = CGWindowListCreateImage polled per window. On macOS 26 it is a ScreenCaptureKit round trip plus a
//         ~40 ms CGDataProviderCopyData per 2190x1049 frame, for EVERY subscribed window on every pass: 2-4 fps.
//     WSM_WINSHOT_DEBUG=1 prints per-second stream / pump counters on stderr; WSM_CAPTURE_HINTS=1 trusts dirty rows.
//   --cg  CGWindowListCreateImage, resolved with dlsym (obsoleted in the macOS 15 SDK); forces the legacy backend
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
//   Canvas display (docs/canvas-display.md, common/wsm_canvas.h). HELLO says "canvas=1" when these exist:
//   WARP <x> <y>             move the cursor to a global point (another display): "WARPED <x> <y>" (where it is now)
//   DISPLAYS                 "DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;..."; after the first DISPLAYS the line is
//                            also sent by itself whenever the arrangement changes (checked every second)
//   WINSTATE <wid>           "WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1" (Accessibility)
//   FULLSCREEN <wid> <0|1>   set AXFullScreen, wait for it (<= 2 s): "FULLSCREEN <wid> <0|1>" (the state then)
//   errors: "ERR warp|winstate|fullscreen [<wid>] <reason>". WINSTATE and FULLSCREEN run on the PLACE queue.
//   Traffic lights (docs/window-mode-path.md Q3, common/wsm_chrome.h). HELLO says "winbtn=1" when these exist:
//   WINBTN <wid> close|min|zoom|restore  AXPress on the window's AXCloseButton/AXMinimizeButton/AXZoomButton ("restore":
//                            AXMinimized=false): "WINBTN <wid> <what> OK" | "ERR winbtn <wid> <what> <reason>"
//   CHROME <wid>             "CHROME <wid> active=0|1 close=x,y,w,h min=.. zoom=.." (points, relative to the window's
//                            corner; "-" = no such button) | "ERR chrome <wid> <reason>". Both run on the PLACE queue.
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
#include <fcntl.h>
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
#include "common/wsm_canvas.h"
#include "common/wsm_chrome.h"

typedef CGImageRef (*CGWindowListCreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

typedef struct {
    uint32_t magic, window_id, width, height, stride, format, seq, payload;
} WinshotHeader;
#define WINSHOT_MAGIC 0x54485357u

static uint64_t g_dbg_patched, g_dbg_taken, g_dbg_changed, g_dbg_hinted, g_dbg_r2;
static uint64_t g_dbg_us_get, g_dbg_us_diff, g_dbg_us_lz4, g_dbg_us_write, g_dbg_nsent;   // WSM_WINSHOT_DEBUG: where a frame's time goes
static BOOL g_debug = NO; static uint64_t g_debug_ns, g_pump_calls, g_pump_ns, g_pump_max;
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
typedef struct {
    CFDataRef data; const uint8_t *p; size_t stride; uint32_t w, h;
    CVPixelBufferRef pb;                 // sckstream: the locked IOSurface-backed frame (pixels are read in place)
    BOOL hint; uint32_t hy0, hy1;        // sckstream: rows the system said changed (inclusive); only valid when hint
    BOOL patch; uint32_t patch_x, patch_y, patch_w, patch_h;   // sckstream: rectangle (the sharing chip) replaced by patch_px
    uint8_t patch_px[96 * 32 * 4];
} Pix;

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

static void pix_release(Pix *o) {
    if (o->data) { CFRelease(o->data); o->data = NULL; }
    if (o->pb) { CVPixelBufferUnlockBaseAddress(o->pb, kCVPixelBufferLock_ReadOnly); CVPixelBufferRelease(o->pb); o->pb = NULL; }
}

// Per-window copy of the last frame sent (tight rows). Change detection is a memcmp against it.
@interface WinState : NSObject {
@public
    NSMutableData *prev;
    uint32_t w, h, seq;
    uint64_t full_scan_ns;               // last time the whole frame was compared (damage hints are trusted in between)
}
@end
@implementation WinState
@end

// Compares `px` with the stored previous frame. Returns NO when identical. Otherwise returns the
// first and last changed row (inclusive) and updates the stored frame for those rows. A new window
// or a size change counts as fully changed (rows 0..h-1).
// Row r of the frame, with the sharing-chip rectangle replaced by clean pixels (in `tmp`) when the frame has a patch.
static const uint8_t *px_row(const Pix *px, uint32_t r, uint8_t *tmp) {
    const uint8_t *p = px->p + (size_t)r * px->stride;
    if (!px->patch || r < px->patch_y || r >= px->patch_y + px->patch_h) return p;
    memcpy(tmp, p, (size_t)px->w * 4);
    memcpy(tmp + (size_t)px->patch_x * 4, px->patch_px + (size_t)(r - px->patch_y) * px->patch_w * 4, (size_t)px->patch_w * 4);
    return tmp;
}

static BOOL diff_update(WinState *ws, const Pix *px, uint32_t *y0, uint32_t *y1) {
    const size_t rb = (size_t)px->w * 4;
    uint8_t *tmp = px->patch ? malloc(rb) : NULL;
    BOOL result = YES;
    if (ws->prev.length != rb * px->h || ws->w != px->w || ws->h != px->h || ws->seq == 0) {
        ws->prev.length = rb * px->h;
        uint8_t *dst = ws->prev.mutableBytes;
        for (uint32_t r = 0; r < px->h; r++) memcpy(dst + r * rb, px_row(px, r, tmp), rb);
        ws->w = px->w; ws->h = px->h;
        *y0 = 0; *y1 = px->h - 1;
        free(tmp);
        return YES;
    }
    uint8_t *pv = ws->prev.mutableBytes;
    uint32_t a = 0, b = px->h - 1, lim = px->h;      // lim: one past the last row that may differ
    if (px->hint) {                                  // damage rects from the system: compare only that band
        a = MIN(px->hy0, px->h - 1); lim = MIN(px->hy1 + 1, px->h);
        if (lim <= a) { free(tmp); return NO; }
        b = lim - 1;
    }
    while (a < lim && memcmp(px_row(px, a, tmp), pv + a * rb, rb) == 0) a++;
    if (a == lim) result = NO;
    else {
        while (b > a && memcmp(px_row(px, b, tmp), pv + b * rb, rb) == 0) b--;
        for (uint32_t r = a; r <= b; r++) memcpy(pv + r * rb, px_row(px, r, tmp), rb);
        *y0 = a; *y1 = b;
    }
    free(tmp);
    return result;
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

// One persistent SCStream for one window. The system pushes a frame only when the window changed, on a private
// queue; the newest complete frame is kept as the retained IOSurface-backed pixel buffer (no copy: the pump
// diffs it in place), together with the rows the system says changed (SCStreamFrameInfoDirtyRects). Older
// unconsumed frames are dropped (latest wins), their damage merged. Every frame pokes the serve loop awake
// through a pipe, so nothing is polled.
// Output size of a window's stream: the window plus headroom, so that resizing it needs no reconfiguration (the window is
// cropped out of the top-left of the output; the stream is reconfigured only when the window outgrows it).
static BOOL g_sck_scale = NO;     // WSM_SCK_SCALE=1: the old behaviour, output = window size, scaled to fit while resizing
static CGSize stream_headroom(CGSize s) {
    if (g_sck_scale) return s;
    return CGSizeMake(MIN(4096.0, MAX(128.0, ceil(s.width * 1.5 / 64) * 64)), MIN(4096.0, MAX(128.0, ceil(s.height * 1.5 / 64) * 64)));
}
@interface StreamCap : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    CGWindowID wid;
    SCStream *stream;
    dispatch_queue_t queue;
    NSLock *lock;
    CVPixelBufferRef pending;          // newest frame not yet taken by the pump (retained)
    CVPixelBufferRef lastpb;           // the frame the pump took last (retained): a base for FULL / new subscriptions
    BOOL pend_hint; uint32_t hy0, hy1; // rows changed since the pump last took a frame (valid when pend_hint)
    uint64_t seq;                      // frames stored
    uint64_t callbacks, complete;      // statistics: sample callbacks, complete frames
    BOOL started, dead, cfg_inflight;
    BOOL use_display; CGRect src_rect; int dumped;
    // The system draws a 66x20 sharing chip into the pixels of every window with a persistent stream (not into one-shot
    // captures). Its place relative to the window is found once; the pixels under it come from a one-shot capture.
    SCContentFilter *filter;
    pid_t owner_pid; CGPoint win_origin; CGSize win_size0;
    BOOL chip_known, chip_busy, pre_valid, repatch;
    BOOL pre_busy, in_zone;                      // hover refresh of pre_px (below)
    uint64_t pre_ns, org_ns; CGPoint org_pt;     // when pre_px was last refreshed; the window's current origin (points) and when it was read
    int chip_x, chip_y, chip_w, chip_h;       // pixels, relative to the window
    uint64_t chip_search_ns;
    uint8_t pre_px[96 * 48 * 4];                // top-left 96x32 pixels of the window, captured before the stream (and its chip) existed
    BOOL idle_mode; int still, burst, retries;         // idle throttle: a window that stops changing is sampled at 4 Hz until it changes again
    uint32_t pend_cw, pend_ch, last_cw, last_ch;   // the window's size inside the frames (crop from the top-left)
    double want_w, want_h;             // the window's size in pixels as the frames report it (content rect / content scale)
    size_t cfg_w, cfg_h;
    CGFloat scale;
    uint64_t last_size_check_ns, created_ns;
}
@end

static uint64_t mono_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// Wake-up pipe: the stream callbacks poke it, the serve loop selects on it.
static int g_wake[2] = {-1, -1};
static void wake_init(void) {
    if (g_wake[0] >= 0) return;
    if (pipe(g_wake) != 0) { g_wake[0] = g_wake[1] = -1; return; }
    for (int i = 0; i < 2; i++) { fcntl(g_wake[i], F_SETFL, O_NONBLOCK); fcntl(g_wake[i], F_SETFD, FD_CLOEXEC); }
}
static void wake_poke(void) { if (g_wake[1] >= 0) { char c = 1; (void)!write(g_wake[1], &c, 1); } }
static void wake_drain(void) { char b[256]; if (g_wake[0] >= 0) while (read(g_wake[0], b, sizeof b) > 0) {} }

@implementation StreamCap
- (instancetype)initWithWindow:(SCWindow *)win intervalMs:(int)ms {
    if (!(self = [super init])) return nil;
    wid = win.windowID;
    created_ns = mono_ns();
    lock = [[NSLock alloc] init];
    queue = dispatch_queue_create("com.wsm.winshot.stream", DISPATCH_QUEUE_SERIAL);
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    if (getenv("WSM_SCK_FILTER") && g_content.displays.count) {
        use_display = YES;
        filter = [[SCContentFilter alloc] initWithDisplay:g_content.displays.firstObject includingWindows:@[win]];
        src_rect = win.frame;
    }
    scale = filter.pointPixelScale > 0 ? filter.pointPixelScale : 1.0;
    self->filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    owner_pid = win.owningApplication.processID;
    win_origin = win.frame.origin; win_size0 = win.frame.size;
    SCStreamConfiguration *cfg = [self configForPointSize:stream_headroom(win.frame.size) intervalMs:ms];
    stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:self];
    NSError *err = nil;
    if (![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&err]) {
        fprintf(stderr, "stream %u: addStreamOutput: %s\n", wid, err.localizedDescription.UTF8String);
        dead = YES;
        return self;
    }
    // The system draws a sharing chip into every window it streams, over the traffic lights. A one-shot capture before the
    // stream starts has none: keep the window's top-left corner as the reference for covering the chip later.
    SCStreamConfiguration *sc = [[SCStreamConfiguration alloc] init];
    sc.width = (size_t)(win.frame.size.width * scale + 0.5); sc.height = (size_t)(win.frame.size.height * scale + 0.5); sc.pixelFormat = kCVPixelFormatType_32BGRA; sc.showsCursor = NO;
    const size_t cw = (size_t)(win.frame.size.width * scale + 0.5), ch = (size_t)(win.frame.size.height * scale + 0.5);
    [SCScreenshotManager captureSampleBufferWithFilter:self->filter configuration:sc completionHandler:^(CMSampleBufferRef sb, NSError *e) {
        CVPixelBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
        if (pb && CVPixelBufferGetWidth(pb) == cw && CVPixelBufferGetHeight(pb) == ch && cw >= 96 && ch >= 48) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
            const size_t bpr = CVPixelBufferGetBytesPerRow(pb);
            [self->lock lock];
            for (int r = 0; r < 48; r++) memcpy(self->pre_px + (size_t)r * 96 * 4, base + (size_t)r * bpr, 96 * 4);
            self->pre_valid = YES;
            if (getenv("WSM_DUMP_DIR")) {
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CGContextRef cx = CGBitmapContextCreate((void *)base, 96, 48, 8, bpr, cs, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
                CGImageRef im = cx ? CGBitmapContextCreateImage(cx) : NULL;
                if (im) {
                    CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/pre_%u.png", getenv("WSM_DUMP_DIR"), self->wid]], (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
                    if (d) { CGImageDestinationAddImage(d, im, NULL); CGImageDestinationFinalize(d); CFRelease(d); }
                    CGImageRelease(im);
                }
                if (cx) CGContextRelease(cx);
                CGColorSpaceRelease(cs);
            }
            [self->lock unlock];
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        if (self->dead) return;
        [self->stream startCaptureWithCompletionHandler:^(NSError *e2) {
            if (e2) { fprintf(stderr, "stream %u: start: %s\n", self->wid, e2.localizedDescription.UTF8String); self->dead = YES; }
            else self->started = YES;
        }];
    }];
    return self;
}
- (void)dealloc {
    if (pending) CVPixelBufferRelease(pending);
    if (lastpb) CVPixelBufferRelease(lastpb);
}
- (SCStreamConfiguration *)configForPointSize:(CGSize)sz intervalMs:(int)ms {
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg_w = (size_t)MAX(1.0, sz.width * scale);
    cfg_h = (size_t)MAX(1.0, sz.height * scale);
    cfg.width = cfg_w; cfg.height = cfg_h;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    cfg.showsCursor = NO;
    if (!g_sck_scale) cfg.scalesToFit = NO;                     // the window is drawn 1:1 at the top-left of the (larger) output: a resize needs no reconfiguration
    if (!getenv("WSM_SCK_CHILDREN")) cfg.includeChildWindows = NO;      // the sharing-indicator chip is composed in as a child window
    if (use_display) cfg.sourceRect = CGRectMake(src_rect.origin.x, src_rect.origin.y, sz.width, sz.height);
    cfg.queueDepth = 5;                                          // the pump may hold up to two buffers (pending + last)
    // miniv 0 = as fast as the system produces frames (any non-zero interval roughly halved the rate here)
    static int miniv = -2, qd = 0;
    if (miniv == -2) { miniv = getenv("WSM_SCK_MINIV") ? atoi(getenv("WSM_SCK_MINIV")) : 0; qd = getenv("WSM_SCK_QD") ? atoi(getenv("WSM_SCK_QD")) : 5; }
    cfg.queueDepth = qd;
    cfg.minimumFrameInterval = idle_mode ? CMTimeMake(200, 1000) : miniv == 0 ? kCMTimeZero : CMTimeMake(miniv > 0 ? miniv : MAX(8, ms * 9 / 10), 1000);   // a little under the host's interval: never the limiting factor
    return cfg;
}
// The window was resized: SCK scales content to the configured size, so the configuration follows the window. The
// size comes from the frames themselves (content rect / content scale: no WindowServer round trip, which takes
// hundreds of ms when the server is busy), one update in flight, the next pass catches up (latest wins).
- (void)followWindowSize {
    if (!started || dead || cfg_inflight) return;
    [lock lock];
    const double ww = want_w, wh = want_h;
    [lock unlock];
    if (ww < 1 || wh < 1) return;
    size_t nw = (size_t)(ww + 0.5), nh = (size_t)(wh + 0.5);
    if (g_sck_scale) { if (nw == cfg_w && nh == cfg_h) return; }
    else {                                   // reconfigure only when the window outgrew the output, or is far smaller than it
        const BOOL grew = nw > cfg_w || nh > cfg_h, tiny = cfg_w > nw * 3 + 256 || cfg_h > nh * 3 + 256;
        if (!grew && !tiny) return;
        const CGSize hr = stream_headroom(CGSizeMake(nw / scale, nh / scale));
        nw = (size_t)(hr.width * scale); nh = (size_t)(hr.height * scale);
        if (nw == cfg_w && nh == cfg_h) return;
    }
    if (nw > 8192 || nh > 8192) return;
    SCStreamConfiguration *cfg = [self configForPointSize:CGSizeMake(nw / scale, nh / scale) intervalMs:g_stream_interval_ms];
    CGWindowID w_id = wid;
    cfg_inflight = YES;
    const uint64_t t_upd = mono_ns();
    [stream updateConfiguration:cfg completionHandler:^(NSError *e) {
        cfg_inflight = NO;
        if (g_debug) fprintf(stderr, "dbg update %u: %zux%zu took %.0f ms\n", w_id, nw, nh, (mono_ns() - t_upd) / 1e6);
        if (e) fprintf(stderr, "stream %u: update: %s\n", w_id, e.localizedDescription.UTF8String);
        wake_poke();
    }];
}
// Called on the stream queue for every complete frame (damaged or not). Idle windows cost WindowServer time on every
// frame the system delivers, so a window with no damage for a while is sampled at 5 Hz; the first damaged frame
// brings the full rate back.
- (void)noteDamage:(BOOL)damaged {
    // Hysteresis: static windows still change a pixel now and then (a caret, a clock); two changes in a row end the
    // idle state, a lone one only delays it. Each switch is a WindowServer round trip, so it must not flap.
    BOOL want_idle;
    if (!idle_mode) { still = damaged ? 0 : MIN(still + 1, 1000); want_idle = still >= 20; }
    else { burst = damaged ? MIN(burst + 1, 100) : 0; want_idle = burst < 2; }
    if (want_idle == idle_mode || cfg_inflight || !started || dead) return;
    idle_mode = want_idle;
    SCStreamConfiguration *cfg = [self configForPointSize:CGSizeMake(cfg_w / scale, cfg_h / scale) intervalMs:g_stream_interval_ms];
    cfg_inflight = YES;
    [stream updateConfiguration:cfg completionHandler:^(NSError *e) { (void)e; cfg_inflight = NO; wake_poke(); }];
}
// Keeps the sharing-chip patch up to date (called from the pump; everything slow runs on other queues).
- (void)maintainChip {
    if (!started || dead || getenv("WSM_NO_CHIP_PATCH")) return;
    const uint64_t now = mono_ns();
    [self refreshHoverPatch:now];
    if (!chip_known && !chip_busy && now - chip_search_ns > 1000000000ull) {
        chip_busy = YES; chip_search_ns = now;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            CFArrayRef l = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
            CGRect me = CGRectNull; CGRect chip = CGRectNull;
            for (NSDictionary *d in (__bridge NSArray *)l) {
                CGRect r; CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r);
                if ([d[(id)kCGWindowNumber] unsignedIntValue] == self->wid) me = r;
            }
            for (NSDictionary *d in (__bridge NSArray *)l) {
                CGRect r; CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r);
                                if (r.size.width > 80 || r.size.height > 24 || r.size.width < 40 || [d[(id)kCGWindowLayer] intValue] != 0) continue;
                if (!CGRectIsNull(me) && CGRectContainsRect(CGRectInset(me, -2, -2), r) && r.origin.x - me.origin.x < 48 && r.origin.y - me.origin.y < 48 &&
                    (CGRectIsNull(chip) || r.origin.x + r.origin.y < chip.origin.x + chip.origin.y)) chip = r;
            }
            if (g_debug) { int small = 0; for (NSDictionary *d in (__bridge NSArray *)l) { CGRect r; CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r); if (r.size.width <= 80 && r.size.height <= 24) { small++; if (small < 4) fprintf(stderr, "dbg small %.0f,%.0f %.0fx%.0f layer %d\n", r.origin.x, r.origin.y, r.size.width, r.size.height, [d[(id)kCGWindowLayer] intValue]); } } fprintf(stderr, "dbg total %ld small %d\n", l ? CFArrayGetCount(l) : -1, small); }
            if (g_debug) fprintf(stderr, "dbg chip search %u: window %.0f,%.0f %.0fx%.0f chip %.0f,%.0f started %d\n", self->wid, me.origin.x, me.origin.y, me.size.width, me.size.height, CGRectIsNull(chip) ? -1.0 : chip.origin.x, CGRectIsNull(chip) ? -1.0 : chip.origin.y, (int)self->started);
            if (l) CFRelease(l);
            [self->lock lock];
            if (!CGRectIsNull(chip) && !CGRectIsNull(me)) {
                self->chip_x = (int)((chip.origin.x - me.origin.x) * self->scale); self->chip_y = (int)((chip.origin.y - me.origin.y) * self->scale);
                self->chip_w = MIN(96, (int)(chip.size.width * self->scale + 0.5)); self->chip_h = MIN(32, (int)(chip.size.height * self->scale + 0.5));
                self->chip_known = YES; self->repatch = YES;
                if (g_debug) fprintf(stderr, "dbg chip %u: at %d,%d size %dx%d (window %.0f,%.0f)\n", self->wid, self->chip_x, self->chip_y, self->chip_w, self->chip_h, me.origin.x, me.origin.y);
            }
            self->chip_busy = NO;
            [self->lock unlock];
        });
    }
}
// The chip covers the traffic lights with pixels from before the stream started, so their hover glyphs (x - +) would never
// show. While the guest's pointer is over the window's top-left corner (and once more after it leaves), the reference is
// re-taken from a small one-shot capture (it has no chip) at about 14 Hz, and the next frame is sent again with it.
- (void)refreshHoverPatch:(uint64_t)now {
    if (!chip_known || !pre_valid || pre_busy || getenv("WSM_NO_HOVER_PATCH")) return;
    if (now - org_ns > 200000000ull) {
        org_ns = now;
        CFArrayRef one = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, wid);
        if (one && CFArrayGetCount(one) > 0) {
            NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(one, 0);
            CGRect r;
            if (CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &r)) org_pt = r.origin;
        }
        if (one) CFRelease(one);
    }
    CGEventRef ev = CGEventCreate(NULL);
    const CGPoint pt = ev ? CGEventGetLocation(ev) : CGPointZero;
    if (ev) CFRelease(ev);
    const BOOL zone = pt.x >= org_pt.x - 4 && pt.x < org_pt.x + 112 && pt.y >= org_pt.y - 4 && pt.y < org_pt.y + 56;
    if (!zone && !in_zone) return;
    if (now - pre_ns < 70000000ull) return;
    in_zone = zone;                                   // leaving the zone still gets one last refresh
    pre_ns = now; pre_busy = YES;
    SCStreamConfiguration *sc = [[SCStreamConfiguration alloc] init];
    sc.sourceRect = CGRectMake(0, 0, 96 / scale, 48 / scale);
    sc.width = 96; sc.height = 48; sc.pixelFormat = kCVPixelFormatType_32BGRA; sc.showsCursor = NO;
    [SCScreenshotManager captureSampleBufferWithFilter:self->filter configuration:sc completionHandler:^(CMSampleBufferRef sb, NSError *e) {
        CVPixelBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
        if (pb && CVPixelBufferGetWidth(pb) == 96 && CVPixelBufferGetHeight(pb) == 48) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
            const size_t bpr = CVPixelBufferGetBytesPerRow(pb);
            [self->lock lock];
            for (int r = 0; r < 48; r++) memcpy(self->pre_px + (size_t)r * 96 * 4, base + (size_t)r * bpr, 96 * 4);
            self->repatch = YES;
            [self->lock unlock];
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            wake_poke();
        }
        self->pre_busy = NO;
    }];
}
// Fills the patch of a frame of the given size (NO when there is no usable reference).
- (BOOL)fillPatch:(Pix *)px {
    BOOL ok = NO;
    [lock lock];
    if (chip_known && pre_valid && px->w >= 96 && px->h >= 48 && chip_x >= 0 && chip_y >= 0 && chip_x + chip_w <= 96 && chip_y + chip_h <= 48) {
        px->patch = YES; px->patch_x = (uint32_t)chip_x; px->patch_y = (uint32_t)chip_y; px->patch_w = (uint32_t)chip_w; px->patch_h = (uint32_t)chip_h;
        for (int r = 0; r < chip_h; r++)
            memcpy(px->patch_px + (size_t)r * chip_w * 4, pre_px + ((size_t)(chip_y + r) * 96 + chip_x) * 4, (size_t)chip_w * 4);
        ok = YES;
    }
    [lock unlock];
    return ok;
}
- (void)stop { dead = YES; [stream stopCaptureWithCompletionHandler:^(NSError *e) { (void)e; }]; }
- (void)stream:(SCStream *)s didStopWithError:(NSError *)error {
    fprintf(stderr, "stream %u stopped: %s\n", wid, error.localizedDescription.UTF8String);
    dead = YES;
    wake_poke();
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
    // Damage: the union of the dirty rects as a row band. No rects at all means "unknown" (compare everything).
    BOOL hint = NO; uint32_t y0 = UINT32_MAX, y1 = 0;
    id dr = a[SCStreamFrameInfoDirtyRects];
    BOOL empty_rects = YES;
    if ([dr isKindOfClass:NSArray.class]) {
        for (id d in (NSArray *)dr) {
            CGRect r;
            if (![d isKindOfClass:NSDictionary.class] || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d, &r)) { y0 = UINT32_MAX; empty_rects = NO; break; }
            if (r.size.width <= 0 || r.size.height <= 0) continue;                       // an empty rect: no damage
            empty_rects = NO;
            y0 = MIN(y0, (uint32_t)MAX(0.0, floor(r.origin.y)));
            y1 = MAX(y1, (uint32_t)MAX(0.0, ceil(CGRectGetMaxY(r))));
        }
        hint = y0 != UINT32_MAX && y1 >= y0;
    }
    double cw = 0, ch = 0; uint32_t crop_w = 0, crop_h = 0;
    {
        id cr = a[SCStreamFrameInfoContentRect];
        NSNumber *cs = a[SCStreamFrameInfoContentScale];
        CGRect r;
        if ([cr isKindOfClass:NSDictionary.class] && CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)cr, &r) && cs.doubleValue > 0.001) {
            cw = r.size.width / cs.doubleValue; ch = r.size.height / cs.doubleValue;
            if (fabs(cs.doubleValue - 1.0) < 0.01) { crop_w = (uint32_t)(r.size.width + 0.5); crop_h = (uint32_t)(r.size.height + 0.5); }
        }
    }
    const BOOL no_damage = [dr isKindOfClass:NSArray.class] && !hint && y0 == UINT32_MAX && [(NSArray *)dr count] > 0 && empty_rects;
    CVPixelBufferRetain(pb);
    [lock lock];
    if (cw > 0) { want_w = cw; want_h = ch; }
    if (no_damage && (seq > 0 || pending)) { [lock unlock]; CVPixelBufferRelease(pb); [self noteDamage:NO]; return; }      // complete frame, nothing changed
    if (pending) {                                                   // the pump has not taken the previous frame: drop it, merge its damage
        CVPixelBufferRelease(pending);
        if (pend_hint && hint) { hy0 = MIN(hy0, y0); hy1 = MAX(hy1, y1); } else pend_hint = NO;
    } else { pend_hint = hint; hy0 = y0; hy1 = y1; }
    pending = pb; pend_cw = crop_w; pend_ch = crop_h;
    seq++;
    [lock unlock];
    wake_poke();
}
@end

static NSMutableDictionary<NSNumber *, StreamCap *> *g_streams;
static NSMutableDictionary<NSNumber *, NSNumber *> *g_fallback;   // wid -> mono_ns until which the legacy path serves it
static BOOL g_auto = NO;                                          // default backend: stream, with per-window fallback to CG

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

// 0 = cannot capture (gone / no frames), 1 = new frame described by `px` (locked pixel buffer, release with
// pix_release), 2 = nothing new yet. `need_base`: the caller has no previous frame (new window, FULL): the last
// frame is handed out again when no newer one exists.
static int stream_get(CGWindowID wid, BOOL need_base, Pix *px) {
    // ScreenCaptureKit puts a 66x20 sharing-indicator chip on every window it streams; streaming those would start
    // a chain of streams of chips. They are not app windows: nothing to send.
    static NSMutableSet<NSNumber *> *tiny;
    if (!tiny) tiny = [NSMutableSet set];
    if ([tiny containsObject:@(wid)]) return 2;
    StreamCap *c = stream_cap(wid);
    if (!c) return 0;
    if (c->started && c->callbacks == 0 && mono_ns() - c->created_ns > 3000000000ull && c->retries < 4) {
        // a stream that started but never delivered (seen right after a window appears): start another one
        const int r = c->retries + 1;
        fprintf(stderr, "wsm_winshot: window %u: stream silent after 3 s, restarting (%d)\n", wid, r);
        [c stop];
        [g_streams removeObjectForKey:@(wid)];
        c = stream_cap(wid);
        if (!c) return 0;
        c->retries = r;
    }
    if (c->win_size0.width <= 80 && c->win_size0.height <= 24 && c->seq == 0 && !c->lastpb) {
        [tiny addObject:@(wid)];
        [c stop];
        [g_streams removeObjectForKey:@(wid)];
        return 2;
    }
    [c followWindowSize];
    [c maintainChip];
    CVPixelBufferRef pb = NULL;
    BOOL hint = NO; uint32_t y0 = 0, y1 = 0, crop_w = 0, crop_h = 0;
    [c->lock lock];
    if (c->pending) {
        pb = c->pending; c->pending = NULL;
        hint = c->pend_hint; y0 = c->hy0; y1 = c->hy1; crop_w = c->pend_cw; crop_h = c->pend_ch;
        if (c->lastpb) CVPixelBufferRelease(c->lastpb);
        c->lastpb = CVPixelBufferRetain(pb);
        c->last_cw = c->pend_cw; c->last_ch = c->pend_ch;
    } else if ((need_base || c->repatch) && c->lastpb) {
        pb = CVPixelBufferRetain(c->lastpb); crop_w = c->last_cw; crop_h = c->last_ch;
    }
    c->repatch = NO;
    [c->lock unlock];
    if (!pb) {
        if (c->seq == 0 && mono_ns() - c->created_ns > 12000000000ull) return 0;   // no frame at all: let the caller fall back
        return 2;
    }
    const size_t pw = CVPixelBufferGetWidth(pb), ph = CVPixelBufferGetHeight(pb);
    if (pw == 0 || ph == 0 || pw * 4 * ph > 64u * 1024 * 1024) { CVPixelBufferRelease(pb); return 2; }
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    if (!base) { CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly); CVPixelBufferRelease(pb); return 2; }
    if (getenv("WSM_DUMP_DIR") && c->dumped < 2 && mono_ns() - c->created_ns > 1500000000ull) {      // debugging: PNG of the stream's pixels
        c->dumped++;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef cx = CGBitmapContextCreate((void *)base, pw, ph, 8, CVPixelBufferGetBytesPerRow(pb), cs, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        CGImageRef im = cx ? CGBitmapContextCreateImage(cx) : NULL;
        if (im) {
            NSString *p = [NSString stringWithFormat:@"%s/sck_%u_%d.png", getenv("WSM_DUMP_DIR"), wid, c->dumped];
            CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:p], (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
            if (d) { CGImageDestinationAddImage(d, im, NULL); CGImageDestinationFinalize(d); CFRelease(d); }
            CGImageRelease(im);
        }
        if (cx) CGContextRelease(cx);
        CGColorSpaceRelease(cs);
    }
    memset(px, 0, sizeof *px);
    px->pb = pb; px->p = base; px->stride = CVPixelBufferGetBytesPerRow(pb); px->w = (uint32_t)pw; px->h = (uint32_t)ph;
    if (crop_w > 0 && crop_h > 0) { px->w = MIN(px->w, crop_w); px->h = MIN(px->h, crop_h); }       // the window inside the larger output
    // The dirty rects are only trusted when they say "nothing changed" (stream callback). As a row band they proved
    // unreliable (animated layers: changes outside the reported rows), so the whole frame is compared (about 5 ms at
    // 2190x1049) unless WSM_CAPTURE_HINTS=1.
    static int use_hints = -1;
    if (use_hints < 0) use_hints = getenv("WSM_CAPTURE_HINTS") != NULL;
    [c fillPatch:px];
    px->hint = use_hints > 0 && hint && !need_base; px->hy0 = y0; px->hy1 = y1;
    return 1;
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
            BOOL legacy = !g_use_stream;
            if (g_use_stream) {
                NSNumber *fb = g_fallback[n];
                if (fb && t_cap < fb.unsignedLongLongValue) {                       // this window is served by CGWindowListCreateImage for now:
                    static NSMutableDictionary<NSNumber *, NSNumber *> *last;       // at most 4 times a second (a polled capture is expensive)
                    if (!last) last = [NSMutableDictionary dictionary];
                    if (t_cap - last[n].unsignedLongLongValue < 250000000ull) continue;
                    last[n] = @(t_cap);
                    legacy = YES;
                }
                else {
                    const uint64_t t_g0 = mono_ns();
                    int r = stream_get(wid, st->wins[n] == nil, &px);
                    if (r == 1) g_dbg_us_get += (mono_ns() - t_g0) / 1000;
                    if (r == 2) { g_dbg_r2++; continue; }      // no new frame from the stream
                    if (r == 1) g_dbg_taken++;
                    if (r == 0 && g_auto) {                    // stream failed or never delivered: CG for this window for a while
                        if (!g_fallback) g_fallback = [NSMutableDictionary dictionary];
                        g_fallback[n] = @(t_cap + 10ull * 1000000000ull);
                        [g_streams[n] stop]; [g_streams removeObjectForKey:n];
                        fprintf(stderr, "wsm_winshot: window %u: stream unavailable, using CGWindowListCreateImage\n", wid);
                        legacy = YES;
                    } else got = (r == 1);
                }
            }
            if (legacy) {
                img = g_use_stream ? capture_cg(wid) : capture(wid);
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
            if (px.hint) {                                    // trust the system's damage rects, but verify everything twice a second
                if (t_cap - ws->full_scan_ns > 500000000ull) { px.hint = NO; ws->full_scan_ns = t_cap; }
            } else ws->full_scan_ns = t_cap;
            const uint64_t t_d0 = mono_ns();
            BOOL changed = diff_update(ws, &px, &y0, &y1);
            g_dbg_us_diff += (mono_ns() - t_d0) / 1000;
            if (g_use_stream && !legacy) [g_streams[n] noteDamage:changed];       // pixels really changed? (the system reports damage for static windows too)
            if (changed) g_dbg_changed++;
            if (px.hint) g_dbg_hinted++;
            if (px.patch) g_dbg_patched++;
            if (px.patch && getenv("WSM_DUMP_DIR") && (ws->seq == 2 || ws->seq == 3)) {
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CGContextRef cx = CGBitmapContextCreate((void *)ws->prev.bytes, 96, 48, 8, (size_t)px.w * 4, cs, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
                CGImageRef im = cx ? CGBitmapContextCreateImage(cx) : NULL;
                if (im) {
                    CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/patched_%u.png", getenv("WSM_DUMP_DIR"), wid]], (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
                    if (d) { CGImageDestinationAddImage(d, im, NULL); CGImageDestinationFinalize(d); CFRelease(d); }
                    CGImageRelease(im);
                }
                if (cx) CGContextRelease(cx);
                CGColorSpaceRelease(cs);
            }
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
            g_dbg_us_lz4 += (t_sent - t_enc) / 1000; g_dbg_nsent++;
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
            g_dbg_us_write += (mono_ns() - t_sent) / 1000;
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
            AXIsProcessTrusted() ? "granted" : "denied", proto >= 3 ? " lz4 canvas=1 winbtn=1" : " canvas=1 winbtn=1"];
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

// ---------------------------------------------------------------- canvas display (docs/canvas-display.md)

// The active displays as one DISPLAYS line (global CG points, top-left origin; scale = pixels per point of the mode).
static NSString *displays_text(void) {
    CGDirectDisplayID ids[WSM_CANVAS_MAX_DISPLAYS];
    uint32_t n = 0;
    if (CGGetActiveDisplayList(WSM_CANVAS_MAX_DISPLAYS, ids, &n) != kCGErrorSuccess) n = 0;
    wsm_canvas_display d[WSM_CANVAS_MAX_DISPLAYS];
    for (uint32_t i = 0; i < n; i++) {
        const CGRect b = CGDisplayBounds(ids[i]);
        double scale = 1;
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(ids[i]);
        if (m) {
            const size_t w = CGDisplayModeGetWidth(m), pw = CGDisplayModeGetPixelWidth(m);
            if (w > 0 && pw > 0) scale = (double)pw / (double)w;
            CGDisplayModeRelease(m);
        }
        d[i].id = ids[i];
        d[i].x = wsm_place_round(b.origin.x); d[i].y = wsm_place_round(b.origin.y);
        d[i].w = wsm_place_round(b.size.width); d[i].h = wsm_place_round(b.size.height);
        d[i].scale = scale;
        d[i].main = CGDisplayIsMain(ids[i]) ? 1 : 0;
    }
    char buf[1024];
    if (wsm_canvas_format_displays(buf, sizeof buf, d, (int)n) < 0) return @"ERR displays cannot list them";
    return [NSString stringWithUTF8String:buf];
}
static BOOL g_displays_watch;                 // the client asked DISPLAYS: tell it about changes (per connection)
static NSString *g_displays_sent;
static time_t g_displays_check;

// The host's absolute pointer events are mapped over the display the cursor is on, and cannot cross displays:
// the cursor is moved here first (CGWarpMouseCursorPosition needs no permission). Re-associating the mouse right
// after ends the short suppression of hardware events that a warp starts (the host's next tablet event must count).
static NSString *warp_cursor(long x, long y) {
    if (CGWarpMouseCursorPosition(CGPointMake((CGFloat)x, (CGFloat)y)) != kCGErrorSuccess) return @"ERR warp failed";
    CGAssociateMouseAndMouseCursorPosition(true);
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = e ? CGEventGetLocation(e) : CGPointMake((CGFloat)x, (CGFloat)y);
    if (e) CFRelease(e);
    return [NSString stringWithFormat:@"WARPED %ld %ld", wsm_place_round(p.x), wsm_place_round(p.y)];
}

static BOOL ax_bool(AXUIElementRef w, CFStringRef attr, BOOL *out) {
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(w, attr, &v) != kAXErrorSuccess || !v) return NO;
    BOOL ok = CFGetTypeID(v) == CFBooleanGetTypeID();
    if (ok) *out = CFBooleanGetValue((CFBooleanRef)v);
    CFRelease(v);
    return ok;
}

// The window's AX element for WINSTATE / FULLSCREEN (retained), or an error text in *err.
static AXUIElementRef canvas_window(CGWindowID wid, const char *what, NSString **err) {
    if (!AXIsProcessTrusted()) { *err = [NSString stringWithFormat:@"ERR %s %u accessibility not granted", what, wid]; return NULL; }
    pid_t pid = 0;
    wsm_place_rect cg;
    if (!cg_window(wid, &pid, &cg)) { *err = [NSString stringWithFormat:@"ERR %s %u no such window", what, wid]; return NULL; }
    AXUIElementRef w = ax_cached(pid, wid, cg);
    if (!w) { *err = [NSString stringWithFormat:@"ERR %s %u not found by accessibility", what, wid]; return NULL; }
    AXUIElementSetMessagingTimeout(w, 0.5f);
    return w;
}

// Which windows may go to the canvas (the host decides; this only reports). Fullscreen windows take over a display's
// whole Space, so the host keeps them off the canvas or brings them back.
static NSString *window_state(CGWindowID wid) {
    NSString *err = nil;
    AXUIElementRef w = canvas_window(wid, "winstate", &err);
    if (!w) return err;
    BOOL fs = NO, mini = NO, modal = NO;
    ax_bool(w, CFSTR("AXFullScreen"), &fs);
    ax_bool(w, kAXMinimizedAttribute, &mini);
    ax_bool(w, kAXModalAttribute, &modal);
    char role[64] = "";
    CFTypeRef sr = NULL;
    if (AXUIElementCopyAttributeValue(w, kAXSubroleAttribute, &sr) == kAXErrorSuccess && sr) {
        if (CFGetTypeID(sr) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)sr, role, sizeof role, kCFStringEncodingUTF8);
        CFRelease(sr);
    }
    CFRelease(w);
    char buf[160];
    if (wsm_canvas_format_winstate(buf, sizeof buf, wid, fs, mini, role, modal) < 0) return [NSString stringWithFormat:@"ERR winstate %u reply too long", wid];
    return [NSString stringWithUTF8String:buf];
}

// A button's rect relative to the window's corner, in points.
static BOOL ax_button_rect(AXUIElementRef w, CFStringRef attr, CGPoint origin, wsm_chrome_rect *out) {
    out->present = 0;
    CFTypeRef b = NULL;
    if (AXUIElementCopyAttributeValue(w, attr, &b) != kAXErrorSuccess || !b) return NO;
    if (CFGetTypeID(b) != AXUIElementGetTypeID()) { CFRelease(b); return NO; }
    CGPoint p = CGPointZero;
    CGSize s = CGSizeZero;
    CFTypeRef pv = NULL, sv = NULL;
    BOOL ok = AXUIElementCopyAttributeValue((AXUIElementRef)b, kAXPositionAttribute, &pv) == kAXErrorSuccess && pv &&
              AXValueGetValue((AXValueRef)pv, kAXValueTypeCGPoint, &p) &&
              AXUIElementCopyAttributeValue((AXUIElementRef)b, kAXSizeAttribute, &sv) == kAXErrorSuccess && sv &&
              AXValueGetValue((AXValueRef)sv, kAXValueTypeCGSize, &s);
    if (pv) CFRelease(pv);
    if (sv) CFRelease(sv);
    CFRelease(b);
    if (!ok || s.width < 1 || s.height < 1) return NO;
    out->present = 1;
    out->x = wsm_place_round(p.x - origin.x); out->y = wsm_place_round(p.y - origin.y);
    out->w = wsm_place_round(s.width); out->h = wsm_place_round(s.height);
    return YES;
}

static NSString *window_chrome(CGWindowID wid) {
    NSString *err = nil;
    AXUIElementRef w = canvas_window(wid, "chrome", &err);
    if (!w) return err;
    CGPoint origin = CGPointZero;
    CFTypeRef pv = NULL;
    BOOL got = AXUIElementCopyAttributeValue(w, kAXPositionAttribute, &pv) == kAXErrorSuccess && pv &&
               AXValueGetValue((AXValueRef)pv, kAXValueTypeCGPoint, &origin);
    if (pv) CFRelease(pv);
    if (!got) { CFRelease(w); return [NSString stringWithFormat:@"ERR chrome %u no window position", wid]; }
    wsm_chrome_rect r[3];
    ax_button_rect(w, kAXCloseButtonAttribute, origin, &r[0]);
    ax_button_rect(w, kAXMinimizeButtonAttribute, origin, &r[1]);
    ax_button_rect(w, kAXZoomButtonAttribute, origin, &r[2]);
    BOOL main = NO;
    ax_bool(w, kAXMainAttribute, &main);
    pid_t pid = 0;
    wsm_place_rect cg;
    if (cg_window(wid, &pid, &cg)) {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (!app.active) main = NO;
    }
    CFRelease(w);
    char buf[200];
    if (wsm_chrome_format(buf, sizeof buf, wid, main, r) < 0) return [NSString stringWithFormat:@"ERR chrome %u reply too long", wid];
    return [NSString stringWithUTF8String:buf];
}

static NSString *window_button(CGWindowID wid, int btn) {
    const char *what = wsm_chrome_btn_name(btn);
    NSString *err = nil;
    AXUIElementRef w = NULL;
    if (btn == WSM_BTN_RESTORE && g_ax_cache) {
        // A minimized window has no CGWindow entry any more: the element cached while it was on screen (CHROME, PLACE) still
        // knows it. Checked by its window id (_AXUIElementGetWindow), as ax_cached does.
        AXUIElementRef c = (AXUIElementRef)CFDictionaryGetValue(g_ax_cache, (const void *)(uintptr_t)wid);
        static AXGetWindowFn get_window;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ get_window = (AXGetWindowFn)dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow"); });
        CGWindowID id = 0;
        if (c && get_window && get_window(c, &id) == kAXErrorSuccess && id == wid) { CFRetain(c); w = c; AXUIElementSetMessagingTimeout(w, 0.5f); }
    }
    if (!w && btn == WSM_BTN_RESTORE) {                  // not cached: the owner from the full window list, then by window id
        CFArrayRef all = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
        pid_t pid = 0;
        for (CFIndex i = 0; all && i < CFArrayGetCount(all) && !pid; i++) {
            NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(all, i);
            if ([d[(__bridge NSString *)kCGWindowNumber] unsignedIntValue] == wid) pid = [d[(__bridge NSString *)kCGWindowOwnerPID] intValue];
        }
        if (all) CFRelease(all);
        if (pid) { wsm_place_rect none = {0, 0, 0, 0}; w = ax_window_for(pid, wid, none); }
    }
    if (!w) w = canvas_window(wid, "winbtn", &err);
    if (!w) return [err stringByReplacingOccurrencesOfString:[NSString stringWithFormat:@"ERR winbtn %u ", wid]
                                                  withString:[NSString stringWithFormat:@"ERR winbtn %u %s ", wid, what]];
    NSString *reply = nil;
    if (btn == WSM_BTN_RESTORE) {
        const AXError e = AXUIElementSetAttributeValue(w, kAXMinimizedAttribute, kCFBooleanFalse);
        reply = e == kAXErrorSuccess ? [NSString stringWithFormat:@"WINBTN %u %s OK", wid, what]
                                     : [NSString stringWithFormat:@"ERR winbtn %u %s cannot set AXMinimized (error %d)", wid, what, (int)e];
    } else {
        CFStringRef attr = btn == WSM_BTN_CLOSE ? kAXCloseButtonAttribute : btn == WSM_BTN_MIN ? kAXMinimizeButtonAttribute : kAXZoomButtonAttribute;
        CFTypeRef b = NULL;
        if (AXUIElementCopyAttributeValue(w, attr, &b) != kAXErrorSuccess || !b || CFGetTypeID(b) != AXUIElementGetTypeID()) {
            reply = [NSString stringWithFormat:@"ERR winbtn %u %s window has no such button", wid, what];
        } else {
            const AXError e = AXUIElementPerformAction((AXUIElementRef)b, kAXPressAction);
            reply = e == kAXErrorSuccess ? [NSString stringWithFormat:@"WINBTN %u %s OK", wid, what]
                                         : [NSString stringWithFormat:@"ERR winbtn %u %s AXPress failed (error %d)", wid, what, (int)e];
        }
        if (b) CFRelease(b);
    }
    CFRelease(w);
    return reply;
}

static NSString *set_fullscreen(CGWindowID wid, int on) {
    NSString *err = nil;
    AXUIElementRef w = canvas_window(wid, "fullscreen", &err);
    if (!w) return err;
    const AXError e = AXUIElementSetAttributeValue(w, CFSTR("AXFullScreen"), on ? kCFBooleanTrue : kCFBooleanFalse);
    BOOL now = !on;
    for (int i = 0; i < 20; i++) {                  // macOS animates into / out of the Space (about a second)
        if (ax_bool(w, CFSTR("AXFullScreen"), &now) && (int)now == on) break;
        usleep(100000);
    }
    CFRelease(w);
    if (e != kAXErrorSuccess && (int)now != on) return [NSString stringWithFormat:@"ERR fullscreen %u cannot set (error %d)", wid, (int)e];
    return [NSString stringWithFormat:@"FULLSCREEN %u %d", wid, now ? 1 : 0];
}

// Runs `work` on the PLACE queue (serial, off the pump thread) and sends its reply to this client if it is still connected.
static void queue_reply(int fd, NSString *(^work)(void)) {
    static dispatch_queue_t place_q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ place_q = dispatch_queue_create("com.wsm.winshot.place", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(place_q, ^{
        @autoreleasepool {
            NSString *reply = work();
            const char *u = reply.UTF8String;
            WinshotHeader h = {WINSHOT_MAGIC, 0, 0, 0, 0, 1, 0, (uint32_t)strlen(u)};
            pthread_mutex_lock(&g_write_mu);
            if (g_conn_fd == fd) { if (write_all(fd, &h, sizeof h)) write_all(fd, u, h.payload); }   // still this client
            pthread_mutex_unlock(&g_write_mu);
        }
    });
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
    if ([c isEqualToString:@"FULL"]) { [st->wins removeAllObjects]; return YES; }   // resend everything, whole frames (streams hand out their last frame again)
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
        queue_reply(fd, ^NSString *(void) { return place_window(q); });
        return YES;
    }
    if ([c isEqualToString:@"WARP"]) {                         // WARP <x> <y>: the cursor to another display first
        long x = 0, y = 0;
        const char *argv[2] = {0};
        for (NSUInteger i = 1; i < tok.count && i <= 2; i++) argv[i - 1] = tok[i].UTF8String;
        if (tok.count != 3 || wsm_canvas_parse_warp(argv, 2, &x, &y) != 0) return send_control(fd, @"ERR warp bad arguments");
        return send_control(fd, warp_cursor(x, y));            // immediate: the host waits for it before its next pointer event
    }
    if ([c isEqualToString:@"DISPLAYS"]) {
        NSString *t = displays_text();
        g_displays_watch = YES;
        g_displays_sent = t;
        return send_control(fd, t);
    }
    if ([c isEqualToString:@"WINSTATE"] || [c isEqualToString:@"FULLSCREEN"]) {
        const BOOL fs = [c isEqualToString:@"FULLSCREEN"];
        const char *argv[2] = {0};
        for (NSUInteger i = 1; i < tok.count && i <= 2; i++) argv[i - 1] = tok[i].UTF8String;
        unsigned long wid = 0;
        int on = 0;
        if (fs ? (tok.count != 3 || wsm_canvas_parse_fullscreen(argv, 2, &wid, &on) != 0)
               : (tok.count != 2 || wsm_canvas_parse_wid(argv, 1, &wid) != 0))
            return send_control(fd, fs ? @"ERR fullscreen bad arguments" : @"ERR winstate bad arguments");
        const CGWindowID w = (CGWindowID)wid;
        if (fs) queue_reply(fd, ^NSString *(void) { return set_fullscreen(w, on); });
        else queue_reply(fd, ^NSString *(void) { return window_state(w); });
        return YES;
    }
    if ([c isEqualToString:@"CHROME"]) {                       // CHROME <wid>: the traffic lights' rects and the active state
        const char *argv[1] = {tok.count > 1 ? tok[1].UTF8String : NULL};
        unsigned long wid = 0;
        if (tok.count != 2 || wsm_canvas_parse_wid(argv, 1, &wid) != 0) return send_control(fd, @"ERR chrome bad arguments");
        const CGWindowID w = (CGWindowID)wid;
        queue_reply(fd, ^NSString *(void) { return window_chrome(w); });
        return YES;
    }
    if ([c isEqualToString:@"WINBTN"]) {                       // WINBTN <wid> close|min|zoom|restore
        const char *argv[2] = {tok.count > 1 ? tok[1].UTF8String : NULL, tok.count > 2 ? tok[2].UTF8String : NULL};
        unsigned long wid = 0;
        int btn = 0;
        if (tok.count != 3 || wsm_chrome_parse_winbtn(argv, 2, &wid, &btn) != 0) return send_control(fd, @"ERR winbtn bad arguments");
        const CGWindowID w = (CGWindowID)wid;
        queue_reply(fd, ^NSString *(void) { return window_button(w, btn); });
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
        wake_init();
        g_debug = getenv("WSM_WINSHOT_DEBUG") != NULL;
        PumpState *st = pump_new();
        NSMutableArray<NSNumber *> *wids = [NSMutableArray array];
        NSMutableData *in = [NSMutableData data];
        int interval = default_interval;
        int idle_passes = 0;
        BOOL perm = CGPreflightScreenCaptureAccess();
        time_t perm_check = time(NULL);
        g_displays_watch = NO;                  // per connection: DISPLAYS turns the change reports on
        g_displays_sent = nil;
        BOOL alive = send_control(fd, hello_text(st->proto));
        while (alive) {
            // Adaptive polling: nothing changed for a while -> poll less often (idle windows cost
            // WindowServer/replayd/tccd CPU on every capture). Any change snaps back to the base interval.
            int wait_ms = interval;
            if (idle_passes > 15) wait_ms = MAX(interval, 60);
            if (idle_passes > 60) wait_ms = MAX(interval, 150);
            if (g_use_stream) wait_ms = 100;                 // frames wake the loop through the pipe; this only follows window sizes
            struct timeval tv = {wait_ms / 1000, (wait_ms % 1000) * 1000};
            if (wids.count == 0) { tv.tv_sec = 1; tv.tv_usec = 0; }
            fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
            int nfd = fd;
            if (g_wake[0] >= 0) { FD_SET(g_wake[0], &rf); if (g_wake[0] > nfd) nfd = g_wake[0]; }
            int sr = select(nfd + 1, &rf, NULL, NULL, &tv);
            if (sr > 0 && g_wake[0] >= 0 && FD_ISSET(g_wake[0], &rf)) wake_drain();
            if (sr > 0 && FD_ISSET(fd, &rf)) {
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
            if (g_displays_watch && time(NULL) != g_displays_check) {    // canvas display: arrangement changes, once a second
                g_displays_check = time(NULL);
                NSString *t = displays_text();
                if (![t isEqualToString:g_displays_sent ?: @""]) { g_displays_sent = t; if (!send_control(fd, t)) break; }
            }
            if (g_debug && mono_ns() - g_debug_ns > 1000000000ull) {       // WSM_WINSHOT_DEBUG=1: per-second stream counters on stderr
                g_debug_ns = mono_ns();
                fprintf(stderr, "dbg pump: %llu passes, avg %.1f ms, max %.1f ms\n", g_pump_calls, g_pump_calls ? g_pump_ns / 1e6 / g_pump_calls : 0.0, g_pump_max / 1e6);
                fprintf(stderr, "dbg frames: taken %llu changed %llu hinted %llu patched %llu none %llu\n", g_dbg_taken, g_dbg_changed, g_dbg_hinted, g_dbg_patched, g_dbg_r2);
                if (g_dbg_nsent) fprintf(stderr, "dbg per sent frame (us): get %llu diff %llu lz4 %llu write %llu (n=%llu)\n", g_dbg_us_get / g_dbg_nsent, g_dbg_us_diff / g_dbg_nsent, g_dbg_us_lz4 / g_dbg_nsent, g_dbg_us_write / g_dbg_nsent, g_dbg_nsent);
                g_dbg_us_get = g_dbg_us_diff = g_dbg_us_lz4 = g_dbg_us_write = g_dbg_nsent = 0;
                g_dbg_taken = g_dbg_changed = g_dbg_hinted = g_dbg_r2 = 0;
                g_pump_calls = g_pump_ns = g_pump_max = 0;
                for (StreamCap *sc in g_streams.allValues)
                    fprintf(stderr, "dbg stream %u: callbacks %llu complete %llu stored %llu cfg %zux%zu inflight %d started %d dead %d age %.1fs sent_total %lu\n", sc->wid,
                            sc->callbacks, sc->complete, sc->seq, sc->cfg_w, sc->cfg_h, (int)sc->cfg_inflight, (int)sc->started, (int)sc->dead, (mono_ns() - sc->created_ns) / 1e9, g_pump_sent);
            }
            if (wids.count) {
                unsigned long before = g_pump_sent;
                const uint64_t t_pump = mono_ns();
                if (!pump_once(fd, wids, st)) break;
                if (g_debug) { const uint64_t d = mono_ns() - t_pump; g_pump_calls++; g_pump_ns += d; if (d > g_pump_max) g_pump_max = d; }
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
            int r = stream_get(wid, ws->seq == 0, &px);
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
                pix_release(&px);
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

// wsm_winshot hwprobe <wid> [opts]: times SkyLight's CGSHWCaptureWindowList (hardware path, draws no sharing chip); a probe.
typedef int (*HwMainConn)(void);
typedef CFArrayRef (*HwCapFn)(int cid, uint32_t *wids, uint32_t n, uint32_t opts);
static int cmd_hwprobe(CGWindowID wid, uint32_t opts) {
    void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
    [NSApplication sharedApplication];   // the window server connection needs an application object
    HwMainConn mc = h ? (HwMainConn)dlsym(h, "SLSMainConnectionID") : NULL; if (!mc && h) mc = (HwMainConn)dlsym(h, "CGSMainConnectionID");
    HwCapFn cap = h ? (HwCapFn)dlsym(h, "SLSHWCaptureWindowList") : NULL; if (!cap && h) cap = (HwCapFn)dlsym(h, "CGSHWCaptureWindowList");
    if (!mc || !cap) { printf("symbols missing\n"); return 2; }
    const int cid = mc();
    int ok = 0; const int n = 60; uint64_t t0 = mono_ns(), worst = 0; CGImageRef first = NULL;
    for (int i = 0; i < n; i++) {
        const uint64_t a = mono_ns();
        CFArrayRef r = cap(cid, &wid, 1, opts);
        if (r && CFArrayGetCount(r) > 0) {
            ok++; CGImageRef im = (CGImageRef)CFArrayGetValueAtIndex(r, 0);
            if (!first) { first = CGImageRetain(im); printf("image %zux%zu bpc %zu bpp %zu\n", CGImageGetWidth(im), CGImageGetHeight(im), CGImageGetBitsPerComponent(im), CGImageGetBitsPerPixel(im)); }
            CFDataRef d = CGDataProviderCopyData(CGImageGetDataProvider(im)); if (d) CFRelease(d);
        }
        if (r) CFRelease(r);
        const uint64_t e = mono_ns() - a; if (e > worst) worst = e;
    }
    const double ms = (mono_ns() - t0) / 1e6 / n;
    printf("wid %u opts 0x%x: ok %d/%d avg %.2f ms (%.0f/s) worst %.1f ms\n", wid, opts, ok, n, ms, 1000 / ms, worst / 1e6);
    if (first) {
        CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@"/tmp/hwprobe.png"], (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
        if (d) { CGImageDestinationAddImage(d, first, NULL); CGImageDestinationFinalize(d); CFRelease(d); printf("saved /tmp/hwprobe.png\n"); }
    }
    return ok ? 0 : 4;
}


// wsm_winshot scprobe <wid>: times one-shot ScreenCaptureKit captures (they draw no sharing chip); a probe.
static int cmd_scprobe(CGWindowID wid) { @autoreleasepool {
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block SCShareableContent *content = nil;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES completionHandler:^(SCShareableContent *c, NSError *e) {
        content = c; if (e) printf("content error: %s\n", e.localizedDescription.UTF8String); dispatch_semaphore_signal(sem); }];
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    SCWindow *win = nil;
    for (SCWindow *w in content.windows) if (w.windowID == wid) win = w;
    if (!win) { printf("window %u not found (%lu windows)\n", wid, (unsigned long)content.windows.count); return 2; }
    SCContentFilter *f = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg.width = (size_t)win.frame.size.width; cfg.height = (size_t)win.frame.size.height; cfg.pixelFormat = kCVPixelFormatType_32BGRA; cfg.showsCursor = NO;
    printf("window %u %.0fx%.0f\n", wid, win.frame.size.width, win.frame.size.height);
    __block CGImageRef keep = NULL;
    for (int inflight = 1; inflight <= 3; inflight += 2) {
        const int total = 40; __block int done = 0, ok = 0; __block uint64_t worst = 0;
        dispatch_semaphore_t all = dispatch_semaphore_create(0), slots = dispatch_semaphore_create(inflight);
        const uint64_t t0 = mono_ns();
        for (int i = 0; i < total; i++) {
            dispatch_semaphore_wait(slots, DISPATCH_TIME_FOREVER);
            const uint64_t a = mono_ns();
            [SCScreenshotManager captureImageWithFilter:f configuration:cfg completionHandler:^(CGImageRef im, NSError *e) {
                const uint64_t d = mono_ns() - a; if (d > worst) worst = d;
                if (im) { ok++; if (!keep) keep = CGImageRetain(im); }
                else if (e && ok == 0 && done == 0) printf("error: %s\n", e.localizedDescription.UTF8String);
                if (++done == total) dispatch_semaphore_signal(all);
                dispatch_semaphore_signal(slots);
            }];
        }
        dispatch_semaphore_wait(all, DISPATCH_TIME_FOREVER);
        const double ms = (mono_ns() - t0) / 1e6 / total;
        printf("in flight %d: ok %d/%d avg %.1f ms per frame (%.0f fps) worst %.0f ms\n", inflight, ok, total, ms, 1000 / ms, worst / 1e6);
    }
    if (keep) { CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@"/tmp/scprobe.png"], (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
        CGImageDestinationAddImage(d, keep, NULL); CGImageDestinationFinalize(d); printf("saved /tmp/scprobe.png %zux%zu\n", CGImageGetWidth(keep), CGImageGetHeight(keep)); }
    return 0; } }

int winshot_main(int argc, const char *argv[]) {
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
        g_sck_scale = getenv("WSM_SCK_SCALE") != NULL;
        {   // Default capture backend (no flag given): WSM_CAPTURE=legacy|cg|sck|sckstream|auto (unset = auto).
            // auto = one persistent SCStream per window, damage-driven, with a per-window fallback to CGWindowListCreateImage.
            BOOL flag = NO;
            for (int i = 2; i < argc; i++) if (!strcmp(argv[i], "--cg") || !strcmp(argv[i], "--sck") || !strcmp(argv[i], "--sckstream")) flag = YES;
            const char *e = getenv("WSM_CAPTURE");
            if (!flag) {
                if (e && (!strcmp(e, "legacy") || !strcmp(e, "cg"))) { g_use_sck = NO; g_use_stream = NO; }
                else if (e && !strcmp(e, "sck")) { g_use_sck = YES; g_use_stream = NO; }
                else if (!e || !strcmp(e, "auto") || !strcmp(e, "sckstream") || !strcmp(e, "displaystream")) {
                    g_use_sck = YES; g_use_stream = YES; g_auto = !e || !strcmp(e, "auto");
                }
            }
        }
        const char *cmd = argv[1];
        if (!strcmp(cmd, "check")) return cmd_check(request);
        if (!strcmp(cmd, "list")) return cmd_list();
        if (!strcmp(cmd, "hwprobe") && pos.count >= 1) return cmd_hwprobe((CGWindowID)pos[0].longLongValue, pos.count > 1 ? (uint32_t)strtoul(pos[1].UTF8String, 0, 0) : 0x800);
        if (!strcmp(cmd, "scprobe") && pos.count >= 1) return cmd_scprobe((CGWindowID)pos[0].longLongValue);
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
    fprintf(stderr, "usage: wsm-agent winshot check [--request] | list | png <wid> <out.png> [--sck|--cg]"
                    " | stream <wid>[,<wid>...] [--sck|--cg] [--interval ms] [--once]\n");
    return 2;
}
