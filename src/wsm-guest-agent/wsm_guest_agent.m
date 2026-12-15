// WSM Guest Integration Agent (macOS x86_64 / arm64)
// Connects to Windows host wsmd.exe over virtio-net/vsock TCP bridge (port 4445).
// Discovers genuine macOS application windows via CoreGraphics / AppKit,
// streams per-window surfaces to WSM DirectComposition compositor,
// injects host keyboard/mouse/scroll events via CGEventPost,
// syncs NSPasteboard <-> Windows Clipboard, and launches .app bundles
// (routing ARM64-only binaries through rebar/maclator when on x86_64 guest).
//
// Line-channel subcommands (wsm_bridge.c, docs/guest-host-protocol.md):
//   wsm-guest-agent pump | bridge | drain | cmd <COMMAND> [ARG]
// relay the guest helpers' events (Mac notifications `N`, URLs for Windows `U`) to the host and run
// host commands (NOTIFY_ACK, OPENURL). Link routing (link_router/, docs/link-router.md):
//   wsm-guest-agent route [--dry-run] <url> | emit-url <url>
// WSM Companion / Finder "Open on Windows" (docs/companion.md):
//   wsm-guest-agent open-on-windows <path> | launch-on-windows app|file|folder|url <target>
// Any other first argument keeps the original behaviour below (a port number, default 4445).

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include "wsm_bridge.h"
#include "link_router/wsm_link_open.h"

typedef CGImageRef (*CGWindowListCreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

static CGImageRef capture_window_image(CGWindowID wid) {
    static CGWindowListCreateImageFn fn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = (CGWindowListCreateImageFn)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"); });
    if (!fn) return NULL;
    return fn(CGRectNull, kCGWindowListOptionIncludingWindow, wid,
              kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution);
}

#define WSM_MAGIC 0x57534D31u
#define WSM_PROTO_VERSION 1u

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t channel;
    uint16_t type;
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_size;
} WsmFrameHeader;

typedef struct {
    uint64_t window_id;
    uint64_t parent_window_id;
    uint32_t pid;
    uint32_t style_flags;
    int32_t x, y, width, height;
    float scale_factor;
    uint8_t visible;
    uint8_t focused;
    uint16_t title_len;
} WsmWindowDescriptor;

typedef struct {
    uint64_t window_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixel_format; // 0 = BGRA8888
    uint32_t dirty_x, dirty_y, dirty_w, dirty_h;
    uint64_t iosurface_id;
    uint64_t timestamp_us;
} WsmWindowFrameHeader;

typedef struct {
    uint64_t window_id;
    uint32_t vk_code;
    uint32_t mac_keycode;
    uint32_t modifiers;
    uint8_t pressed;
    uint8_t repeat;
    uint16_t reserved;
} WsmInputKeyEvent;

typedef struct {
    uint64_t window_id;
    int32_t x, y;
    uint32_t modifiers;
} WsmInputMouseMoveEvent;

typedef struct {
    uint64_t window_id;
    int32_t x, y;
    uint8_t button;
    uint8_t pressed;
    uint16_t clicks;
    uint32_t modifiers;
} WsmInputMouseButtonEvent;
#pragma pack(pop)

static uint32_t g_seq = 1;

static BOOL send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return NO;
        p += n;
        len -= (size_t)n;
    }
    return YES;
}

static BOOL send_frame(int fd, uint16_t channel, uint16_t type, const void *payload, uint32_t size) {
    WsmFrameHeader hdr = {
        .magic = WSM_MAGIC,
        .version = WSM_PROTO_VERSION,
        .channel = channel,
        .type = type,
        .flags = 0,
        .seq = g_seq++,
        .payload_size = size
    };
    if (!send_all(fd, &hdr, sizeof(hdr))) return NO;
    if (size > 0 && payload) {
        return send_all(fd, payload, size);
    }
    return YES;
}

static void inject_key_event(const WsmInputKeyEvent *ev) {
    if (ev->mac_keycode == 0xFF) return;
    CGEventRef keyEv = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)ev->mac_keycode, ev->pressed != 0);
    if (!keyEv) return;
    CGEventFlags flags = 0;
    if (ev->modifiers & (1u << 0)) flags |= kCGEventFlagMaskShift;
    if (ev->modifiers & (1u << 1)) flags |= kCGEventFlagMaskControl;
    if (ev->modifiers & (1u << 2)) flags |= kCGEventFlagMaskAlternate;
    if (ev->modifiers & (1u << 3)) flags |= kCGEventFlagMaskCommand;
    CGEventSetFlags(keyEv, flags);
    CGEventPost(kCGHIDEventTap, keyEv);
    CFRelease(keyEv);
}

static void inject_mouse_button(const WsmInputMouseButtonEvent *ev) {
    CGPoint pt = CGPointMake(ev->x, ev->y);
    CGEventType type = kCGEventLeftMouseDown;
    CGMouseButton btn = kCGMouseButtonLeft;
    if (ev->button == 0) {
        type = ev->pressed ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
        btn = kCGMouseButtonLeft;
    } else if (ev->button == 1) {
        type = ev->pressed ? kCGEventRightMouseDown : kCGEventRightMouseUp;
        btn = kCGMouseButtonRight;
    } else {
        type = ev->pressed ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        btn = kCGMouseButtonCenter;
    }
    CGEventRef mEv = CGEventCreateMouseEvent(NULL, type, pt, btn);
    if (mEv) {
        CGEventPost(kCGHIDEventTap, mEv);
        CFRelease(mEv);
    }
}

static void sync_visible_windows(int fd) {
    CFArrayRef list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID
    );
    if (!list) return;

    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
        NSNumber *layer = info[(id)kCGWindowLayer];
        if (layer && layer.intValue != 0) continue; // Only normal application windows

        NSString *owner = info[(id)kCGWindowOwnerName] ?: @"";
        if ([owner isEqualToString:@"Window Server"] || [owner isEqualToString:@"Dock"]) continue;

        uint64_t wid = [info[(id)kCGWindowNumber] unsignedLongLongValue];
        uint32_t pid = [info[(id)kCGWindowOwnerPID] unsignedIntValue];
        NSString *name = info[(id)kCGWindowName] ?: owner;
        NSDictionary *boundsDict = info[(id)kCGWindowBounds];
        CGRect rect = CGRectZero;
        if (boundsDict) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &rect);
        if (rect.size.width < 16 || rect.size.height < 16) continue;

        const char *titleUtf8 = name.UTF8String ?: "";
        uint16_t titleLen = (uint16_t)strnlen(titleUtf8, 512);

        WsmWindowDescriptor desc = {0};
        desc.window_id = wid;
        desc.pid = pid;
        desc.style_flags = 0x7; // resizable, closable, minimizable
        desc.x = (int32_t)rect.origin.x;
        desc.y = (int32_t)rect.origin.y;
        desc.width = (int32_t)rect.size.width;
        desc.height = (int32_t)rect.size.height;
        desc.scale_factor = 1.0f;
        desc.visible = 1;
        desc.title_len = titleLen;

        NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(desc) + titleLen];
        [buf appendBytes:&desc length:sizeof(desc)];
        if (titleLen > 0) [buf appendBytes:titleUtf8 length:titleLen];
        send_frame(fd, 2 /* Window */, 0x0102 /* WindowUpdated */, buf.bytes, (uint32_t)buf.length);

        // Capture per-window image as BGRA32 (zero-desktop-chrome, rootless).
        // CGWindowListCreateImage is obsoleted in the macOS 15 SDK; resolve it with dlsym.
        CGImageRef img = capture_window_image((CGWindowID)wid);
        if (img) {
            uint32_t w = (uint32_t)CGImageGetWidth(img);
            uint32_t h = (uint32_t)CGImageGetHeight(img);
            uint32_t stride = w * 4;
            if (w > 0 && h > 0 && (size_t)stride * h <= 32 * 1024 * 1024) {
                NSMutableData *frameData = [NSMutableData dataWithLength:sizeof(WsmWindowFrameHeader) + (size_t)stride * h];
                WsmWindowFrameHeader *fh = (WsmWindowFrameHeader *)frameData.mutableBytes;
                fh->window_id = wid;
                fh->width = w;
                fh->height = h;
                fh->stride = stride;
                fh->pixel_format = 0; // BGRA8888
                fh->dirty_w = w;
                fh->dirty_h = h;

                uint8_t *pixels = (uint8_t *)frameData.mutableBytes + sizeof(WsmWindowFrameHeader);
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CGContextRef ctx = CGBitmapContextCreate(
                    pixels, w, h, 8, stride, cs,
                    kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst
                );
                if (ctx) {
                    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
                    CGContextRelease(ctx);
                    send_frame(fd, 2, 0x0103 /* WindowFrame */, frameData.bytes, (uint32_t)frameData.length);
                }
                CGColorSpaceRelease(cs);
            }
            CGImageRelease(img);
        }
    }
    CFRelease(list);
}

int guest_main(int argc, const char *argv[]) {
    if (argc >= 2 && (!strcmp(argv[1], "pump") || !strcmp(argv[1], "bridge") || !strcmp(argv[1], "drain") || !strcmp(argv[1], "cmd") ||
                      !strcmp(argv[1], "open-on-windows") || !strcmp(argv[1], "launch-on-windows"))) {
        wsm_link_install_bridge_hook();
        @autoreleasepool { return wsm_bridge_main(argc, argv); }
    }
    if (argc >= 2 && (!strcmp(argv[1], "route") || !strcmp(argv[1], "emit-url"))) {
        @autoreleasepool { return wsm_link_main(argc, argv); }
    }
    @autoreleasepool {
        int port = 4445;
        if (argc >= 2) port = atoi(argv[1]);

        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons((uint16_t)port);

        if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 4) != 0) {
            NSLog(@"[wsm-guest-agent] Failed to bind port %d", port);
            return 1;
        }
        NSLog(@"[wsm-guest-agent] Listening on port %d for Windows WSM host...", port);

        while (1) {
            int client = accept(listen_fd, NULL, NULL);
            if (client < 0) continue;
            NSLog(@"[wsm-guest-agent] Host connected.");

            NSInteger lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
            while (1) {
                @autoreleasepool {
                    sync_visible_windows(client);

                    // Sync macOS clipboard -> Windows host
                    NSPasteboard *pb = [NSPasteboard generalPasteboard];
                    if (pb.changeCount != lastPasteboardCount) {
                        lastPasteboardCount = pb.changeCount;
                        NSString *str = [pb stringForType:NSPasteboardTypeString];
                        if (str) {
                            const char *utf8 = str.UTF8String;
                            send_frame(client, 3 /* Clipboard */, 0x0201 /* ClipboardData */,
                                       utf8, (uint32_t)strlen(utf8));
                        }
                    }

                    // Non-blocking poll for incoming host input events
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(client, &rfds);
                    struct timeval tv = {0, 16000}; // ~60 Hz pacing
                    if (select(client + 1, &rfds, NULL, NULL, &tv) > 0) {
                        WsmFrameHeader hdr;
                        ssize_t r = recv(client, &hdr, sizeof(hdr), MSG_WAITALL);
                        if (r <= 0) break;
                        if (hdr.magic == WSM_MAGIC && hdr.payload_size <= 65536) {
                            uint8_t *payload = hdr.payload_size ? malloc(hdr.payload_size) : NULL;
                            if (payload && recv(client, payload, hdr.payload_size, MSG_WAITALL) <= 0) {
                                free(payload);
                                break;
                            }
                            if (hdr.type == 0x0120 && hdr.payload_size == sizeof(WsmInputKeyEvent)) {
                                inject_key_event((const WsmInputKeyEvent *)payload);
                            } else if (hdr.type == 0x0122 && hdr.payload_size == sizeof(WsmInputMouseButtonEvent)) {
                                inject_mouse_button((const WsmInputMouseButtonEvent *)payload);
                            } else if (hdr.type == 0x0010 && hdr.payload_size > 0) {
                                // LaunchApp: open genuine macOS .app bundle via NSWorkspace / open
                                NSString *appPath = [[NSString alloc] initWithBytes:payload length:hdr.payload_size encoding:NSUTF8StringEncoding];
                                if (appPath.length > 0) {
                                    NSURL *url = [NSURL fileURLWithPath:appPath];
                                    [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                                                          configuration:[NSWorkspaceOpenConfiguration configuration]
                                                                      completionHandler:nil];
                                }
                            }
                            free(payload);
                        }
                    }
                }
            }
            close(client);
            NSLog(@"[wsm-guest-agent] Host disconnected.");
        }
    }
    return 0;
}
