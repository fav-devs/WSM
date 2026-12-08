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
//   --cg  (default) CGWindowListCreateImage, resolved with dlsym (obsoleted in the macOS 15 SDK)
//   --sck ScreenCaptureKit SCScreenshotManager (macOS 14+)
//
// Stream frame = 32-byte little-endian header followed by `payload` bytes of BGRA8888
// (premultiplied first, byte order B,G,R,A), rows `stride` bytes apart:
//   u32 magic 'WSHT' (0x54485357)  u32 window_id  u32 width  u32 height
//   u32 stride  u32 format (0 = BGRA8888)  u32 seq (per window, from 1)  u32 payload
// A window that cannot be captured (closed, off-screen, no permission) yields a 32-byte
// header with width = height = stride = payload = 0, sent once until it works again.
// Diagnostics go to stderr only; stdout carries nothing but frames in stream mode.
// Exit codes: 0 ok, 2 usage, 3 Screen Recording permission missing, 4 capture failed.

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <dlfcn.h>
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

// Draw `img` into tightly packed BGRA (premultiplied first, little endian). Returns NO on failure.
static BOOL to_bgra(CGImageRef img, NSMutableData *buf, uint32_t *w, uint32_t *h, uint32_t *stride) {
    size_t iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
    if (iw == 0 || ih == 0 || iw * 4 * ih > 64u * 1024 * 1024) return NO;
    buf.length = iw * 4 * ih;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(buf.mutableBytes, iw, ih, 8, iw * 4, cs,
                                             kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    if (!ctx) return NO;
    CGContextClearRect(ctx, CGRectMake(0, 0, iw, ih));
    CGContextDrawImage(ctx, CGRectMake(0, 0, iw, ih), img);
    CGContextRelease(ctx);
    *w = (uint32_t)iw; *h = (uint32_t)ih; *stride = (uint32_t)(iw * 4);
    return YES;
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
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

static int cmd_stream(NSArray<NSNumber *> *wids, int interval_ms, BOOL once) {
    NSMutableDictionary<NSNumber *, NSNumber *> *hash = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSNumber *, NSNumber *> *seq = [NSMutableDictionary dictionary];
    NSMutableSet<NSNumber *> *dead = [NSMutableSet set];
    NSMutableData *buf = [NSMutableData data];
    for (;;) {
        @autoreleasepool {
            for (NSNumber *n in wids) {
                CGWindowID wid = n.unsignedIntValue;
                CGImageRef img = capture(wid);
                uint32_t w = 0, h = 0, stride = 0;
                if (!img || !to_bgra(img, buf, &w, &h, &stride)) {
                    if (img) CGImageRelease(img);
                    if (![dead containsObject:n]) {          // tell the host once
                        [dead addObject:n];
                        [hash removeObjectForKey:n];
                        WinshotHeader z = {WINSHOT_MAGIC, wid, 0, 0, 0, 0, 0, 0};
                        if (!write_all(1, &z, sizeof z)) return 0;
                    }
                    continue;
                }
                CGImageRelease(img);
                [dead removeObject:n];
                uint64_t hv = fnv1a(buf.bytes, buf.length);
                NSNumber *old = hash[n];
                if (old && old.unsignedLongLongValue == hv) continue;   // unchanged: send nothing
                hash[n] = @(hv);
                uint32_t s = seq[n].unsignedIntValue + 1;
                seq[n] = @(s);
                WinshotHeader hd = {WINSHOT_MAGIC, wid, w, h, stride, 0, s, (uint32_t)buf.length};
                if (!write_all(1, &hd, sizeof hd) || !write_all(1, buf.bytes, buf.length)) return 0;
            }
        }
        if (once) return 0;
        usleep((useconds_t)interval_ms * 1000);
    }
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) goto usage;
        // Gives the process a WindowServer connection (needed by ScreenCaptureKit).
        [NSApplication sharedApplication];
        BOOL request = NO, once = NO; int interval = 100;
        NSMutableArray<NSString *> *pos = [NSMutableArray array];
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--sck")) g_use_sck = YES;
            else if (!strcmp(argv[i], "--cg")) g_use_sck = NO;
            else if (!strcmp(argv[i], "--request")) request = YES;
            else if (!strcmp(argv[i], "--once")) once = YES;
            else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
            else [pos addObject:@(argv[i])];
        }
        if (interval < 10) interval = 10;
        const char *cmd = argv[1];
        if (!strcmp(cmd, "check")) return cmd_check(request);
        if (!strcmp(cmd, "list")) return cmd_list();
        if (!strcmp(cmd, "png") && pos.count == 2) return cmd_png((CGWindowID)pos[0].longLongValue, pos[1].UTF8String);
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
