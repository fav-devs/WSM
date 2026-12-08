// wsm_winshot: capture ONE macOS window by id, free of any overlapping windows.
//
// Build (in the guest, Command Line Tools only, no Xcode):
//   clang -O2 -Wall -fobjc-arc wsm_winshot.m -o wsm_winshot \
//     -framework Foundation -framework AppKit -framework CoreGraphics \
//     -framework ImageIO -framework UniformTypeIdentifiers -framework ScreenCaptureKit
//
// Usage:
//   wsm_winshot check [--request]            print Screen Recording status; exit 0 if granted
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
// Server -> client: the frames above, plus control frames (window_id 0, format 1, payload = text):
// Change detection is a per-row memcmp against the last frame sent for that window, so only the
// changed row band is copied/sent in v2. Protocol v1 (default, and `stream`): whole frames only.
// v2 adds format 2 (partial) frames: 32-byte header (format 2, width/height = whole window,
// stride = row bytes, payload = 16 + rect bytes), then u32 x, y, w, h of the changed rectangle
// (full-width row bands today), then the rect's rows tightly packed. The first frame of a window,
// any size change, and anything after FULL is a whole format-0 frame, so a client always has a base.
//   "HELLO v<1|2> perm=granted|denied backend=cg|sck" on connect and whenever permission changes or
//   BACKEND is used, "PONG", "ERR ...". Binds 127.0.0.1 (use ssh -L); --bind-any for QEMU hostfwd.
// Diagnostics go to stderr only; stdout carries nothing but frames in stream mode.
// Exit codes: 0 ok, 2 usage, 3 Screen Recording permission missing, 4 capture failed.

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <dlfcn.h>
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

typedef CGImageRef (*CGWindowListCreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

typedef struct {
    uint32_t magic, window_id, width, height, stride, format, seq, payload;
} WinshotHeader;
#define WINSHOT_MAGIC 0x54485357u

static BOOL g_use_sck = NO;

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

// One pass over the subscribed windows: send a frame for each window whose pixels changed.
// State lives across passes. Returns NO when the peer is gone.
@interface PumpState : NSObject {
@public
    NSMutableDictionary<NSNumber *, WinState *> *wins;
    NSMutableSet<NSNumber *> *dead;
    NSMutableData *scratch;
    int proto;                       // 1: whole frames only, 2: partial (changed-rows) frames allowed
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
            CGImageRef img = capture(wid);
            Pix px = {0};
            if (!img || !pix_get(img, st->scratch, &px)) {
                if (img) CGImageRelease(img);
                if (![st->dead containsObject:n]) {          // tell the host once
                    [st->dead addObject:n];
                    [st->wins removeObjectForKey:n];
                    WinshotHeader z = {WINSHOT_MAGIC, wid, 0, 0, 0, 0, 0, 0};
                    if (!write_all(fd, &z, sizeof z)) return NO;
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
            CGImageRelease(img);
            if (!changed) continue;                           // unchanged: send nothing
            ws->seq++;
            const size_t rb = (size_t)w * 4;
            const uint8_t *base = ws->prev.bytes;
            BOOL ok;
            if (st->proto >= 2 && (y0 != 0 || y1 != h - 1)) {
                const uint32_t rows = y1 - y0 + 1;
                WinshotPartial pp = {{WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 2, ws->seq, 16 + (uint32_t)(rb * rows)},
                                     0, y0, w, rows};
                ok = write_all(fd, &pp, sizeof pp) && write_all(fd, base + (size_t)y0 * rb, rb * rows);
            } else {
                WinshotHeader hd = {WINSHOT_MAGIC, wid, w, h, (uint32_t)rb, 0, ws->seq, (uint32_t)(rb * h)};
                ok = write_all(fd, &hd, sizeof hd) && write_all(fd, base, rb * h);
            }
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
    return write_all(fd, &h, sizeof h) && write_all(fd, u, h.payload);
}

static NSString *hello_text(int proto) {
    return [NSString stringWithFormat:@"HELLO v%d perm=%s backend=%s", proto,
            CGPreflightScreenCaptureAccess() ? "granted" : "denied", g_use_sck ? "sck" : "cg"];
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
        if (tok.count >= 3) *interval = MAX(10, MIN(2000, tok[2].intValue));
        return YES;
    }
    if ([c isEqualToString:@"UNSUB"]) { [wids removeAllObjects]; [st->wins removeAllObjects]; return YES; }
    if ([c isEqualToString:@"FULL"]) { [st->wins removeAllObjects]; return YES; }   // resend everything, whole frames
    if ([c isEqualToString:@"PROTO"] && tok.count >= 2) {      // PROTO 2: allow partial (changed rows) frames
        st->proto = tok[1].intValue >= 2 ? 2 : 1;
        return send_control(fd, hello_text(st->proto));
    }
    if ([c isEqualToString:@"BACKEND"] && tok.count >= 2) { g_use_sck = [tok[1].lowercaseString isEqualToString:@"sck"]; return send_control(fd, hello_text(st->proto)); }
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
    fprintf(stderr, "wsm_winshot: serving on %s:%d (%s)\n", any_addr ? "0.0.0.0" : "127.0.0.1", port, g_use_sck ? "sck" : "cg");
    for (;;) {                                  // one client at a time; a new host connection replaces the old
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        PumpState *st = pump_new();
        NSMutableArray<NSNumber *> *wids = [NSMutableArray array];
        NSMutableData *in = [NSMutableData data];
        int interval = default_interval;
        BOOL perm = CGPreflightScreenCaptureAccess();
        time_t perm_check = time(NULL);
        BOOL alive = send_control(fd, hello_text(st->proto));
        while (alive) {
            struct timeval tv = {interval / 1000, (interval % 1000) * 1000};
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
            if (wids.count && !pump_once(fd, wids, st)) break;
        }
        close(fd);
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

static int cmd_bench(CGWindowID wid, int count) {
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
    printf("window %u  %ux%u  backend %s  pixels %s  %d/%d captures ok\n", wid, w, h, g_use_sck ? "sck" : "cg",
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
            if (!strcmp(argv[i], "--sck")) g_use_sck = YES;
            else if (!strcmp(argv[i], "--cg")) g_use_sck = NO;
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
