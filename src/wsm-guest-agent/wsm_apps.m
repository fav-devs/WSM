// wsm_apps: running Mac apps and the frontmost app's menu bar, for Windows (docs/mac-apps-mirroring.md).
//
// UNTESTED ON A MAC: written without one. The pure part (JSON, change detection, command spool, badge
// parsing) is common/wsm_apps.c, unit-tested on Linux (tests/guest/test_apps.c).
//
//   wsm_apps list                  the running apps as the A payload (JSON) on stdout, once
//   wsm_apps menubar [--pid N]     the frontmost app's (or N's) menu bar as the M payload, once
//   wsm_apps watch                 LaunchAgent com.wsm.apps (Aqua session): queues "A <b64>" when the
//                                  list changes and "M <b64>" when the frontmost app or its menus
//                                  change (outbox -> `pump` -> host), runs ACTIVATE/QUIT/HIDE/SYNC
//                                  that `pump` spooled in <support>/apps-cmd/
//   wsm_apps activate|hide|unhide|quit <bundle>   one command, now
//   wsm_apps check                 Accessibility status (menu bar items need it; app names do not)
//   wsm_apps ui tree|click|type|key|screenshot|windows|drag|move|fps ...   the screen, for agents (docs/agents.md) and
//                                  wsm_sim (docs/ios-simulator.md): the request
//                                  goes to `watch` through <support>/ui/, which has the TCC grants
//
// `watch` also carries clipboard images and rich text (docs/clipboard.md): when the pasteboard holds
// more than plain text it writes the formats to ~/Library/Caches/WSM/clip/ and queues "B <b64>"; a
// document the host sent with CLIP (stored by pump as <support>/clip-in.json) is put on the pasteboard.
// Plain text keeps its own path (the host's window reporter). The pure part is common/wsm_clip.c.
// It also reports file drags (docs/drag-out.md): when the drag pasteboard changes while the left button
// is down, the dragged files go out as "D <b64>" so Windows can take the drag over when the pointer
// leaves the Mac window.
// And download progress (docs/taskbar-progress.md): it subscribes to the file progress macOS publishes
// for ~/Downloads and ~/Desktop (NSProgress: Safari and other browsers, Finder copies) and queues
// "P <b64>" with the sum, for the taskbar buttons of that app's windows on Windows.
//
// Build (in the guest): sh build-all.sh --only wsm_apps   (or `make wsm_apps`)
// Which processes are listed: every NSRunningApplication with a bundle id, except XPC services and the
// background-only (prohibited) agents that ship with macOS under /System. Menu-bar-only apps (accessory)
// and user-installed background apps are kept.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#include "common/wsm_apps.h"
#include "common/wsm_clip.h"
#include "common/wsm_motion.h"
#include "common/wsm_outbox.h"
#include "common/wsm_ui.h"
#include "common/wsm_b64.h"
#include "common/wsm_json.h"
#include <bsm/audit.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static NSString *gIconDir;

static NSString *iconFor(NSRunningApplication *app) {
    NSString *b = app.bundleIdentifier, *path = app.bundleURL.path;
    if (!b.length || !path.length || !wsm_bundle_valid(b.UTF8String)) return nil;
    NSString *png = [gIconDir stringByAppendingPathComponent:[b stringByAppendingString:@".png"]];
    if ([[NSFileManager defaultManager] fileExistsAtPath:png]) return png;
    NSImage *img = [[NSWorkspace sharedWorkspace] iconForFile:path];
    if (!img) return nil;
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:64 pixelsHigh:64
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    if (!rep) return nil;
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithBitmapImageRep:rep]];
    [img drawInRect:NSMakeRect(0, 0, 64, 64) fromRect:NSZeroRect operation:NSCompositingOperationCopy fraction:1.0];
    [NSGraphicsContext restoreGraphicsState];
    NSData *data = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    [[NSFileManager defaultManager] createDirectoryAtPath:gIconDir withIntermediateDirectories:YES attributes:nil error:nil];
    return [data writeToFile:png atomically:YES] ? png : nil;
}

// Normal windows per pid (layer 0, not tiny), on any space, minimized ones included.
static NSDictionary<NSNumber *, NSNumber *> *windowCounts(void) {
    NSMutableDictionary *m = [NSMutableDictionary dictionary];
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return m;
    for (NSDictionary *w in (__bridge NSArray *)list) {
        if ([w[(id)kCGWindowLayer] intValue] != 0) continue;
        NSDictionary *b = w[(id)kCGWindowBounds];
        if ([b[@"Width"] doubleValue] < 24 || [b[@"Height"] doubleValue] < 16) continue;
        NSNumber *pid = w[(id)kCGWindowOwnerPID];
        if (pid) m[pid] = @([m[pid] intValue] + 1);
    }
    CFRelease(list);
    return m;
}

static NSString *badgeFor(NSString *name) {   // lsappinfo, the Dock's own record of the badge text
    if (!name.length) return nil;
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/lsappinfo"];
    t.arguments = @[ @"info", @"-only", @"StatusLabel", name ];
    NSPipe *p = [NSPipe pipe];
    t.standardOutput = p;
    t.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![t launchAndReturnError:nil]) return nil;
    NSData *d = [p.fileHandleForReading readDataToEndOfFile];
    [t waitUntilExit];
    NSString *s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    char out[64];
    return s && wsm_parse_badge(s.UTF8String, out, sizeof out) ? @(out) : nil;
}

static NSMutableDictionary<NSString *, NSString *> *gBadges;   // bundle -> badge (refreshed every 10 s)

static BOOL listed(NSRunningApplication *a) {
    if (!a.bundleIdentifier.length || a.processIdentifier <= 0) return NO;
    NSString *path = a.bundleURL.path ?: @"";
    if ([path containsString:@".xpc/"] || [path hasSuffix:@".xpc"]) return NO;
    if (a.activationPolicy == NSApplicationActivationPolicyProhibited &&
        ([path hasPrefix:@"/System/"] || [path hasPrefix:@"/Library/Apple/"] || [path hasPrefix:@"/usr/"])) return NO;
    return YES;
}

static char *appsJSON(BOOL refreshBadges) {
    NSArray<NSRunningApplication *> *apps = [[NSWorkspace sharedWorkspace] runningApplications];
    NSDictionary *wc = windowCounts();
    wsm_app_info *v = calloc(apps.count ? apps.count : 1, sizeof *v);
    if (!v) return NULL;
    // Keeps the UTF-8 strings alive until the JSON is built (precise: ARC may not release it early).
    __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray array];
    size_t n = 0;
    if (!gBadges) gBadges = [NSMutableDictionary dictionary];
    for (NSRunningApplication *a in apps) {
        if (!listed(a)) continue;
        NSString *b = a.bundleIdentifier, *name = a.localizedName ?: b;
        if (refreshBadges && a.activationPolicy == NSApplicationActivationPolicyRegular) {
            NSString *badge = badgeFor(name);
            if (badge) gBadges[b] = badge; else [gBadges removeObjectForKey:b];
        }
        NSString *icon = a.activationPolicy != NSApplicationActivationPolicyProhibited ? iconFor(a) : nil;
        NSString *path = a.bundleURL.path ?: @"";
        NSString *badge = gBadges[b] ?: @"";
        [keep addObjectsFromArray:@[ b, name, icon ?: @"", path, badge ]];
        v[n].bundle = b.UTF8String;
        v[n].name = name.UTF8String;
        v[n].icon = icon.UTF8String;
        v[n].path = path.UTF8String;
        v[n].badge = badge.UTF8String;
        v[n].pid = a.processIdentifier;
        v[n].policy = (int)a.activationPolicy;
        v[n].hidden = a.hidden;
        v[n].active = a.active;
        v[n].windows = [wc[@(a.processIdentifier)] intValue];
        n++;
    }
    char *json = wsm_apps_json(v, n);
    free(v);
    (void)keep;
    return json;
}

// ---------------------------------------------------------------- menu bar (Accessibility)

static NSString *axString(AXUIElementRef e, CFStringRef attr) {
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(e, attr, &v) != kAXErrorSuccess || !v) return nil;
    NSString *s = CFGetTypeID(v) == CFStringGetTypeID() ? [(__bridge NSString *)v copy] : nil;
    CFRelease(v);
    return s;
}
static BOOL axBool(AXUIElementRef e, CFStringRef attr, BOOL def) {
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(e, attr, &v) != kAXErrorSuccess || !v) return def;
    BOOL b = CFGetTypeID(v) == CFBooleanGetTypeID() ? CFBooleanGetValue(v) : def;
    CFRelease(v);
    return b;
}
static int axInt(AXUIElementRef e, CFStringRef attr, int def) {
    CFTypeRef v = NULL;
    int r = def;
    if (AXUIElementCopyAttributeValue(e, attr, &v) != kAXErrorSuccess || !v) return def;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &r);
    CFRelease(v);
    return r;
}
static NSArray *axChildren(AXUIElementRef e) {
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(e, kAXChildrenAttribute, &v) != kAXErrorSuccess || !v) return @[];
    NSArray *a = CFGetTypeID(v) == CFArrayGetTypeID() ? (__bridge_transfer NSArray *)v : nil;
    if (!a) { CFRelease(v); return @[]; }
    return a;
}

// Fills nodes (owned by the caller's pool: strings live in `keep`). depth 0 = menu bar items.
static size_t fillMenu(AXUIElementRef parent, int depth, wsm_menu_node **out, size_t *budget, NSMutableArray *keep,
                       NSMutableArray *blocks) {
    NSArray *kids = axChildren(parent);
    // A menu bar item and a menu item with a submenu have one AXMenu child holding the items.
    if (depth > 0 && kids.count == 1) {
        NSString *role = axString((__bridge AXUIElementRef)kids[0], kAXRoleAttribute);
        if ([role isEqualToString:(__bridge NSString *)kAXMenuRole]) kids = axChildren((__bridge AXUIElementRef)kids[0]);
        else kids = @[];
    }
    if (!kids.count || *budget == 0) { *out = NULL; return 0; }
    NSMutableData *blk = [NSMutableData dataWithLength:kids.count * sizeof(wsm_menu_node)];
    [blocks addObject:blk];
    wsm_menu_node *nodes = blk.mutableBytes;
    size_t n = 0;
    for (id k in kids) {
        if (*budget == 0) break;
        AXUIElementRef e = (__bridge AXUIElementRef)k;
        NSString *title = axString(e, kAXTitleAttribute) ?: @"";
        wsm_menu_node *nd = &nodes[n++];
        (*budget)--;
        [keep addObject:title];
        nd->title = title.UTF8String;
        nd->enabled = axBool(e, kAXEnabledAttribute, YES);
        nd->separator = title.length == 0;
        if (depth > 0) {
            NSString *key = axString(e, kAXMenuItemCmdCharAttribute);
            if (key.length) {
                [keep addObject:key];
                nd->key = key.UTF8String;
                int m = axInt(e, kAXMenuItemCmdModifiersAttribute, 0);
                nd->mods = (m & 8 ? 0 : 1) | (m & 1 ? 2 : 0) | (m & 2 ? 4 : 0) | (m & 4 ? 8 : 0);
            }
        }
        if (depth + 1 < WSM_MENU_MAX_DEPTH && !nd->separator && *budget > 0) {
            wsm_menu_node *sub = NULL;
            nd->nkids = fillMenu(e, depth + 1, &sub, budget, keep, blocks);
            nd->kids = sub;
        }
    }
    *out = nodes;
    return n;
}

static char *menubarJSON(pid_t pid) {
    __attribute__((objc_precise_lifetime)) NSRunningApplication *a = pid > 0 ? [NSRunningApplication runningApplicationWithProcessIdentifier:pid]
                                      : [[NSWorkspace sharedWorkspace] frontmostApplication];
    if (!a) return wsm_menubar_json("", "", 0, 0, NULL, 0, 0);
    const char *bundle = a.bundleIdentifier.UTF8String ?: "", *name = (a.localizedName ?: @"").UTF8String;
    if (!AXIsProcessTrusted()) return wsm_menubar_json(bundle, name, a.processIdentifier, 0, NULL, 0, 0);
    AXUIElementRef app = AXUIElementCreateApplication(a.processIdentifier);
    if (!app) return wsm_menubar_json(bundle, name, a.processIdentifier, 0, NULL, 0, 0);
    AXUIElementSetMessagingTimeout(app, 0.5f);
    CFTypeRef bar = NULL;
    __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray array];
    __attribute__((objc_precise_lifetime)) NSMutableArray *blocks = [NSMutableArray array];
    wsm_menu_node *items = NULL;
    size_t n = 0, budget = WSM_MENU_MAX_NODES;
    if (AXUIElementCopyAttributeValue(app, kAXMenuBarAttribute, &bar) == kAXErrorSuccess && bar) {
        n = fillMenu((AXUIElementRef)bar, 0, &items, &budget, keep, blocks);
        CFRelease(bar);
    }
    CFRelease(app);
    char *json = wsm_menubar_json(bundle, name, a.processIdentifier, 1, items, n, WSM_MENU_MAX_NODES);
    (void)keep; (void)blocks;
    return json;
}

// ---------------------------------------------------------------- commands

static NSArray<NSRunningApplication *> *running(const char *bundle) {
    return [NSRunningApplication runningApplicationsWithBundleIdentifier:@(bundle)];
}

static int runCommand(const char *verb, const char *bundle) {
    if (!strcmp(verb, "SYNC")) return 0;
    if (!wsm_bundle_valid(bundle)) return 2;
    NSArray *apps = running(bundle);
    if (!strcmp(verb, "ACTIVATE")) {
        if (!apps.count) {   // not running: launch it
            NSURL *u = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@(bundle)];
            if (!u) return 3;
            [[NSWorkspace sharedWorkspace] openApplicationAtURL:u configuration:[NSWorkspaceOpenConfiguration configuration]
                                              completionHandler:nil];
            return 0;
        }
        for (NSRunningApplication *a in apps) {
            if (a.hidden) [a unhide];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [a activateWithOptions:NSApplicationActivateAllWindows];
#pragma clang diagnostic pop
        }
        return 0;
    }
    if (!apps.count) return 3;
    if (!strcmp(verb, "HIDE")) { for (NSRunningApplication *a in apps) [a hide]; return 0; }
    if (!strcmp(verb, "UNHIDE")) { for (NSRunningApplication *a in apps) [a unhide]; return 0; }
    if (!strcmp(verb, "QUIT")) {
        if (wsm_bundle_quit_protected(bundle)) return 4;
        for (NSRunningApplication *a in apps) [a terminate];   // a normal quit: the app may ask to save
        return 0;
    }
    return 2;
}

// ---------------------------------------------------------------- watch (LaunchAgent)

// ---------------------------------------------------------------- clipboard (docs/clipboard.md)

static char gSupport[1024];   // <support> (wsm_support_dir), set in main
static NSString *gClipDir, *gClipInDir;
static NSInteger gPbSeen = -1, gPbOwn = -1;   // changeCount last looked at / last written by us
static unsigned gClipSeq;

static BOOL clipWrite(wsm_clip_doc *d, int type, NSData *data) {
    if (!data.length || data.length > wsm_clip_type_max(type) || d->n >= WSM_CLIP_NTYPES) return NO;
    char p[1200];
    if (wsm_clip_path(p, sizeof p, gClipDir.fileSystemRepresentation, d->id, type)) return NO;
    if (![data writeToFile:@(p) atomically:YES]) return NO;
    d->items[d->n].type = type;
    d->items[d->n].bytes = data.length;
    d->n++;
    return YES;
}

// A packed DIB of the image, drawn into a known layout (8-bit RGBA, premultiplied, sRGB). nil when the
// image is larger than WSM_CLIP_MAX_PIXELS (the PNG still goes).
static NSData *clipDIB(CGImageRef cg) {
    size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
    if (!w || !h || (uint64_t)w * h > WSM_CLIP_MAX_PIXELS) return nil;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) return nil;
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
    uint8_t *dib = NULL;
    size_t n = 0;
    int rc = wsm_dib_from_rgba((const uint8_t *)CGBitmapContextGetData(ctx), (uint32_t)w, (uint32_t)h,
                               CGBitmapContextGetBytesPerRow(ctx), 1, &dib, &n);
    CGContextRelease(ctx);
    if (rc) return nil;
    return [NSData dataWithBytesNoCopy:dib length:n freeWhenDone:YES];
}

// The pasteboard changed (not by us): offer it to Windows when it holds an image, HTML or RTF.
static void clipOffer(NSPasteboard *pb, int64_t now) {
    NSArray<NSPasteboardType> *types = pb.types;
    // Finder puts a file's icon on the pasteboard with the file URL: the file is the content, not the icon.
    BOOL files = [types containsObject:NSPasteboardTypeFileURL];
    NSData *html = [pb dataForType:NSPasteboardTypeHTML], *rtf = [pb dataForType:NSPasteboardTypeRTF], *png = nil;
    CGImageRef cg = NULL;
    NSImage *img = nil;
    if (!files && ([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF])) {
        png = [pb dataForType:NSPasteboardTypePNG];
        img = [[NSImage alloc] initWithPasteboard:pb];
        cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
    }
    if (!html.length && !rtf.length && !cg) return;    // plain text only: the reporter's C line carries it
    if (!html.length && rtf.length) {                  // Windows apps paste HTML more often than RTF
        NSAttributedString *as = [[NSAttributedString alloc] initWithRTF:rtf documentAttributes:nil];
        if (as.length)
            html = [as dataFromRange:NSMakeRange(0, as.length)
                  documentAttributes:@{ NSDocumentTypeDocumentAttribute: NSHTMLTextDocumentType,
                                        NSCharacterEncodingDocumentAttribute: @(NSUTF8StringEncoding) } error:nil];
    }
    if (cg && !png.length) png = [[[NSBitmapImageRep alloc] initWithCGImage:cg] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    wsm_clip_doc d;
    memset(&d, 0, sizeof d);
    snprintf(d.id, sizeof d.id, "m%lld-%u", (long long)now, ++gClipSeq);
    [[NSFileManager defaultManager] createDirectoryAtPath:gClipDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *text = [pb stringForType:NSPasteboardTypeString];
    clipWrite(&d, WSM_CLIP_TXT, [text dataUsingEncoding:NSUTF8StringEncoding]);
    clipWrite(&d, WSM_CLIP_HTML, html);
    clipWrite(&d, WSM_CLIP_RTF, rtf);
    if (cg) {
        clipWrite(&d, WSM_CLIP_PNG, png);
        clipWrite(&d, WSM_CLIP_DIB, clipDIB(cg));
    }
    if (d.n == 0 || (d.n == 1 && d.items[0].type == WSM_CLIP_TXT)) { wsm_clip_prune(gClipDir.fileSystemRepresentation, NULL); return; }
    if (wsm_clip_offer(gSupport, gClipDir.fileSystemRepresentation, &d, now))
        fprintf(stderr, "wsm_apps: clipboard offer not queued\n");
}

// A document from Windows (CLIP, stored by pump): onto the pasteboard, every format in one item.
static void clipTake(NSPasteboard *pb, int64_t now) {
    wsm_clip_doc d;
    const char *dir = gClipInDir.fileSystemRepresentation;
    if (wsm_clipin_take(gSupport, dir, now, &d) != 1) return;
    NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
    BOOL any = NO, image = NO;
    for (int i = 0; i < d.n; i++) {
        char p[1200];
        if (wsm_clip_path(p, sizeof p, dir, d.id, d.items[i].type)) continue;
        NSData *data = [NSData dataWithContentsOfFile:@(p)];
        if (data.length != d.items[i].bytes) continue;
        NSBitmapImageRep *rep = nil;
        switch (d.items[i].type) {
            case WSM_CLIP_TXT: {
                NSString *s = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
                if (s && [item setString:s forType:NSPasteboardTypeString]) any = YES;
                break;
            }
            case WSM_CLIP_HTML: if ([item setData:data forType:NSPasteboardTypeHTML]) any = YES; break;
            case WSM_CLIP_RTF: if ([item setData:data forType:NSPasteboardTypeRTF]) any = YES; break;
            case WSM_CLIP_PNG:
                if (image) break;
                rep = [NSBitmapImageRep imageRepWithData:data];
                if (rep && [item setData:data forType:NSPasteboardTypePNG]) any = image = YES;
                break;
            case WSM_CLIP_DIB: {
                uint8_t *bmp = NULL;
                size_t bn = 0;
                if (image || wsm_bmp_from_dib(data.bytes, data.length, &bmp, &bn)) break;
                rep = [NSBitmapImageRep imageRepWithData:[NSData dataWithBytesNoCopy:bmp length:bn freeWhenDone:YES]];
                NSData *pngData = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                if (pngData && [item setData:pngData forType:NSPasteboardTypePNG]) any = image = YES;
                break;
            }
        }
        // Many Mac apps read TIFF only.
        if (rep && image && ![item dataForType:NSPasteboardTypeTIFF]) {
            NSData *tiff = rep.TIFFRepresentation;
            if (tiff) [item setData:tiff forType:NSPasteboardTypeTIFF];
        }
    }
    wsm_clip_prune(dir, NULL);
    if (!any) return;
    [pb clearContents];
    if ([pb writeObjects:@[ item ]]) gPbOwn = gPbSeen = pb.changeCount;
}

static void clipStep(BOOL hostAway, int64_t now) {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    clipTake(pb, now);
    NSInteger cc = pb.changeCount;
    if (cc == gPbSeen) return;
    gPbSeen = cc;
    if (cc != gPbOwn && !hostAway) clipOffer(pb, now);
}

// ---------------------------------------------------------------- drag out (docs/drag-out.md)

static NSInteger gDragSeen = -1;

static void dragStep(BOOL hostAway, int64_t now) {
    NSPasteboard *dpb = [NSPasteboard pasteboardWithName:NSPasteboardNameDrag];
    NSInteger cc = dpb.changeCount;
    if (cc == gDragSeen) return;
    gDragSeen = cc;
    // A drag being made now: its source wrote the drag pasteboard while the button is held.
    if (hostAway || !([NSEvent pressedMouseButtons] & 1)) return;
    NSArray<NSURL *> *urls = [dpb readObjectsForClasses:@[ [NSURL class] ]
                                                options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
    if (!urls.count) return;
    wsm_drag_file files[WSM_DRAG_MAX_FILES];
    NSMutableArray *keep = [NSMutableArray array];   // the C strings live as long as these
    size_t n = 0;
    for (NSURL *u in urls) {
        if (n >= WSM_DRAG_MAX_FILES) break;
        // NFC: Windows does not normalise names (a shared drive's file is in NFC), APFS lookups ignore the form.
        NSString *path = u.path.precomposedStringWithCanonicalMapping;
        if (!path.length) continue;
        [keep addObject:path];
        NSNumber *size = nil, *isDir = nil;
        [u getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
        [u getResourceValue:&isDir forKey:NSURLIsDirectoryKey error:nil];
        files[n].path = path.UTF8String;
        files[n].bytes = size ? size.unsignedLongLongValue : 0;
        files[n].dir = isDir.boolValue ? 1 : 0;
        n++;
    }
    char id[64];
    snprintf(id, sizeof id, "d%lld-%ld", (long long)now, (long)cc);
    if (n && wsm_drag_offer(gSupport, id, files, n, now)) fprintf(stderr, "wsm_apps: drag offer not queued\n");
}

@interface Watcher : NSObject
@property (nonatomic) BOOL dirty, forceNext, hostWasAway;
@property (nonatomic) int tick;
@end

static wsm_emitter gApps, gMenu;

static void onCommand(const char *verb, const char *bundle, void *ctx) {
    Watcher *w = (__bridge Watcher *)ctx;
    if (!strcmp(verb, "SYNC")) { w.forceNext = YES; return; }
    int rc = runCommand(verb, bundle);
    if (rc) fprintf(stderr, "wsm_apps: %s %s failed (%d)\n", verb, bundle, rc);
    w.dirty = YES;
}

// ---------------------------------------------------------------- download progress (docs/taskbar-progress.md)

@interface WSMDownload : NSObject
@property (nonatomic, strong) NSProgress *progress;
@property (nonatomic, copy) NSString *bundle;   // the frontmost app when it appeared: who downloads it
@end
@implementation WSMDownload
@end

#define WSM_PROGRESS_MAX_ITEMS 64
static NSMutableArray<WSMDownload *> *gDownloads;   // main thread only
static NSMutableArray *gProgressSubscribers;
static wsm_progress_emitter gProgress;

static void progressWatch(void) {
    gDownloads = [NSMutableArray array];
    gProgressSubscribers = [NSMutableArray array];
    NSFileManager *fm = [NSFileManager defaultManager];
    for (NSNumber *which in @[ @(NSDownloadsDirectory), @(NSDesktopDirectory) ]) {
        NSURL *dir = [fm URLsForDirectory:(NSSearchPathDirectory)which.unsignedIntegerValue inDomains:NSUserDomainMask].firstObject;
        if (!dir) continue;
        // The handler runs on a queue of Foundation's choosing: the list is changed on the main queue only,
        // and an item is added there before its unpublishing block (which comes later) can remove it.
        id sub = [NSProgress addSubscriberForFileURL:dir withPublishingHandler:^NSProgressUnpublishingHandler(NSProgress *progress) {
            WSMDownload *d = [[WSMDownload alloc] init];
            d.progress = progress;
            dispatch_async(dispatch_get_main_queue(), ^{
                d.bundle = [NSWorkspace sharedWorkspace].frontmostApplication.bundleIdentifier;
                if (gDownloads.count < 256) [gDownloads addObject:d];
            });
            return ^{ dispatch_async(dispatch_get_main_queue(), ^{ [gDownloads removeObjectIdenticalTo:d]; }); };
        }];
        if (sub) [gProgressSubscribers addObject:sub];
    }
}

static void progressStep(BOOL hostAway, int64_t now) {
    if (hostAway || !gDownloads) return;   // a returning host hears the state again within 10 s
    wsm_progress_item items[WSM_PROGRESS_MAX_ITEMS];
    size_t n = 0;
    NSString *bundle = nil;
    for (WSMDownload *d in gDownloads) {
        NSProgress *p = d.progress;
        if (p.finished || p.cancelled) continue;
        if (n >= WSM_PROGRESS_MAX_ITEMS) break;
        items[n].done = p.completedUnitCount;
        items[n].total = p.indeterminate ? 0 : p.totalUnitCount;
        if (!bundle && d.bundle.length) bundle = d.bundle;   // the bar goes on the oldest download's app
        n++;
    }
    int active = 0, permille = -1;
    wsm_progress_sum(items, n, &active, &permille);
    const char *b = bundle.UTF8String;
    if (wsm_progress_due(&gProgress, active, permille, b, now) && wsm_progress_offer(gSupport, active, permille, b, now))
        fprintf(stderr, "wsm_apps: progress not queued\n");
}

// ---------------------------------------------------------------- ui: seeing and using the screen (docs/agents.md)
// Requests come from `wsm_apps ui ...` (over ssh) through <support>/ui/; this process has the Accessibility
// and Screen Recording grants and the window server. Pure part: common/wsm_ui.c.

static NSRunningApplication *uiApp(const char *bundle) {
    if (bundle && *bundle) {
        NSArray<NSRunningApplication *> *a = running(bundle);
        return a.count ? a[0] : nil;
    }
    return [[NSWorkspace sharedWorkspace] frontmostApplication];
}

static BOOL axFrame(AXUIElementRef e, CGRect *r) {
    CFTypeRef p = NULL, s = NULL;
    CGPoint pt;
    CGSize sz;
    BOOL ok = AXUIElementCopyAttributeValue(e, kAXPositionAttribute, &p) == kAXErrorSuccess && p &&
              AXUIElementCopyAttributeValue(e, kAXSizeAttribute, &s) == kAXErrorSuccess && s &&
              AXValueGetValue((AXValueRef)p, kAXValueCGPointType, &pt) && AXValueGetValue((AXValueRef)s, kAXValueCGSizeType, &sz);
    if (p) CFRelease(p);
    if (s) CFRelease(s);
    if (ok) *r = CGRectMake(pt.x, pt.y, sz.width, sz.height);
    return ok;
}

static NSString *axValueText(AXUIElementRef e) {   // AXValue when it is text or a number
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(e, kAXValueAttribute, &v) != kAXErrorSuccess || !v) return nil;
    NSString *s = nil;
    if (CFGetTypeID(v) == CFStringGetTypeID()) s = [(__bridge NSString *)v copy];
    else if (CFGetTypeID(v) == CFNumberGetTypeID()) s = [(__bridge NSNumber *)v stringValue];
    CFRelease(v);
    return s;
}

static const char *keepStr(NSMutableArray *keep, NSString *s) {
    if (!s.length) return NULL;
    [keep addObject:s];
    return s.UTF8String;
}

// The children of parent as nodes (strings kept alive by `keep`, node arrays by `blocks`). A node below the
// depth limit, or past the budget, is counted only (kids NULL), which the JSON shows as "more".
static size_t fillUI(AXUIElementRef parent, int level, int depth, wsm_ui_node **out, int *budget, NSMutableArray *keep,
                     NSMutableArray *blocks) {
    NSArray *kids = axChildren(parent);
    *out = NULL;
    if (!kids.count || *budget <= 0) return 0;
    NSMutableData *blk = [NSMutableData dataWithLength:kids.count * sizeof(wsm_ui_node)];
    [blocks addObject:blk];
    wsm_ui_node *nodes = blk.mutableBytes;
    size_t n = 0;
    for (NSUInteger i = 0; i < kids.count && *budget > 0; i++) {
        AXUIElementRef e = (__bridge AXUIElementRef)kids[i];
        NSString *role = axString(e, kAXRoleAttribute);
        if (level == 0 && [role isEqualToString:(__bridge NSString *)kAXMenuBarRole]) continue;   // menus: `wsmg menubar`
        wsm_ui_node *nd = &nodes[n++];
        (*budget)--;
        nd->index = (int)i;
        nd->role = keepStr(keep, role);
        nd->subrole = keepStr(keep, axString(e, kAXSubroleAttribute));
        nd->title = keepStr(keep, axString(e, kAXTitleAttribute));
        nd->value = keepStr(keep, axValueText(e));
        nd->desc = keepStr(keep, axString(e, kAXDescriptionAttribute));
        nd->ident = keepStr(keep, axString(e, kAXIdentifierAttribute));
        CGRect r;
        if (axFrame(e, &r)) {
            nd->has_frame = 1;
            nd->x = r.origin.x;
            nd->y = r.origin.y;
            nd->w = r.size.width;
            nd->h = r.size.height;
        }
        nd->enabled = axBool(e, kAXEnabledAttribute, YES);
        nd->focused = axBool(e, kAXFocusedAttribute, NO);
        if (level + 1 < depth && *budget > 0) {
            wsm_ui_node *sub = NULL;
            nd->n = fillUI(e, level + 1, depth, &sub, budget, keep, blocks);
            nd->kids = sub;
        }
        if (!nd->kids) {
            CFIndex c = 0;
            if (AXUIElementGetAttributeValueCount(e, kAXChildrenAttribute, &c) == kAXErrorSuccess && c > 0) nd->n = (size_t)c;
        }
    }
    *out = nodes;
    return n;
}

// The element at "0.2.5" (child indexes from the app), retained; NULL when the window changed since.
static AXUIElementRef uiResolve(AXUIElementRef app, const char *target) {
    AXUIElementRef cur = (AXUIElementRef)CFRetain(app);
    const char *p = target;
    while (*p) {
        char *end;
        long idx = strtol(p, &end, 10);
        NSArray *kids = axChildren(cur);
        if (end == p || idx < 0 || (NSUInteger)idx >= kids.count) { CFRelease(cur); return NULL; }
        AXUIElementRef next = (AXUIElementRef)CFRetain((__bridge CFTypeRef)kids[(NSUInteger)idx]);
        CFRelease(cur);
        cur = next;
        p = *end == '.' ? end + 1 : end;
    }
    return cur;
}

static void postClick(CGPoint pt, BOOL right, BOOL dbl) {
    CGMouseButton b = right ? kCGMouseButtonRight : kCGMouseButtonLeft;
    CGEventType down = right ? kCGEventRightMouseDown : kCGEventLeftMouseDown, up = right ? kCGEventRightMouseUp : kCGEventLeftMouseUp;
    CGEventRef mv = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, pt, b);
    if (mv) { CGEventPost(kCGHIDEventTap, mv); CFRelease(mv); }
    usleep(30000);
    for (int i = 1; i <= (dbl ? 2 : 1); i++) {
        CGEventRef d = CGEventCreateMouseEvent(NULL, down, pt, b), u = CGEventCreateMouseEvent(NULL, up, pt, b);
        if (d && u) {
            CGEventSetIntegerValueField(d, kCGMouseEventClickState, i);
            CGEventSetIntegerValueField(u, kCGMouseEventClickState, i);
            CGEventPost(kCGHIDEventTap, d);
            usleep(20000);
            CGEventPost(kCGHIDEventTap, u);
        }
        if (d) CFRelease(d);
        if (u) CFRelease(u);
        usleep(40000);
    }
}

static void postKey(CGKeyCode code, CGEventFlags flags) {
    CGEventRef d = CGEventCreateKeyboardEvent(NULL, code, true), u = CGEventCreateKeyboardEvent(NULL, code, false);
    if (d && u) {
        CGEventSetFlags(d, flags);
        CGEventSetFlags(u, flags);
        CGEventPost(kCGHIDEventTap, d);
        usleep(10000);
        CGEventPost(kCGHIDEventTap, u);
    }
    if (d) CFRelease(d);
    if (u) CFRelease(u);
    usleep(10000);
}

// Text as Unicode key events, 16 UTF-16 units at a time (never splitting a pair); newline and tab as keys.
static void postText(NSString *s) {
    NSUInteger i = 0, len = s.length;
    while (i < len) {
        unichar c = [s characterAtIndex:i];
        if (c == '\n' || c == '\r') { postKey(36, 0); i++; continue; }
        if (c == '\t') { postKey(48, 0); i++; continue; }
        NSUInteger n = 0;
        while (n < 16 && i + n < len) {
            unichar k = [s characterAtIndex:i + n];
            if (k == '\n' || k == '\r' || k == '\t') break;
            n++;
        }
        if (i + n < len && n > 1 && CFStringIsSurrogateHighCharacter([s characterAtIndex:i + n - 1])) n--;
        unichar buf[16];
        [s getCharacters:buf range:NSMakeRange(i, n)];
        CGEventRef d = CGEventCreateKeyboardEvent(NULL, 0, true), u = CGEventCreateKeyboardEvent(NULL, 0, false);
        if (d && u) {
            CGEventKeyboardSetUnicodeString(d, n, buf);
            CGEventKeyboardSetUnicodeString(u, n, buf);
            CGEventPost(kCGHIDEventTap, d);
            CGEventPost(kCGHIDEventTap, u);
        }
        if (d) CFRelease(d);
        if (u) CFRelease(u);
        usleep(15000);
        i += n;
    }
}

// Whether a is the active app, asked of Accessibility now. Not a.active: NSRunningApplication's properties change
// only when this thread's run loop turns, and a ui request is handled in one timer callout (spinning the run loop
// here would run the next request in the middle of this one).
static BOOL isActiveNow(NSRunningApplication *a) {
    if (!a) return NO;
    AXUIElementRef sys = AXUIElementCreateSystemWide();
    if (!sys) return a.active;
    AXUIElementSetMessagingTimeout(sys, 0.5f);
    CFTypeRef app = NULL;
    BOOL yes = a.active;   // the stale answer, when Accessibility can't say
    if (AXUIElementCopyAttributeValue(sys, kAXFocusedApplicationAttribute, &app) == kAXErrorSuccess && app) {
        pid_t pid = 0;
        if (CFGetTypeID(app) == AXUIElementGetTypeID() && AXUIElementGetPid((AXUIElementRef)app, &pid) == kAXErrorSuccess)
            yes = pid == a.processIdentifier;
        CFRelease(app);
    }
    CFRelease(sys);
    return yes;
}

static void bringForward(NSRunningApplication *a) {
    if (!a || isActiveNow(a)) return;
    if (a.hidden) [a unhide];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [a activateWithOptions:NSApplicationActivateIgnoringOtherApps];
#pragma clang diagnostic pop
    for (int i = 0; i < 20 && !isActiveNow(a); i++) usleep(25000);   // up to 0.5 s
}

// A key with its modifiers pressed as keys of their own: apps that read raw key codes (the iOS Simulator
// turns them into the device's hardware keyboard) ignore flags on a lone key event.
static void postKeyChord(CGKeyCode code, CGEventFlags flags) {
    const BOOL shift = (flags & kCGEventFlagMaskShift) != 0;
    if (shift) {
        CGEventRef d = CGEventCreateKeyboardEvent(NULL, 56, true);
        if (d) { CGEventSetFlags(d, kCGEventFlagMaskShift); CGEventPost(kCGHIDEventTap, d); CFRelease(d); }
        usleep(5000);
    }
    postKey(code, flags);
    if (shift) {
        CGEventRef u = CGEventCreateKeyboardEvent(NULL, 56, false);
        if (u) { CGEventSetFlags(u, 0); CGEventPost(kCGHIDEventTap, u); CFRelease(u); }
        usleep(5000);
    }
}

// ASCII as key codes (US ANSI) and everything else as Unicode text, one character at a time.
static void postTextAsKeys(NSString *s) {
    NSUInteger i = 0, len = s.length;
    while (i < len) {
        unichar c = [s characterAtIndex:i];
        uint16_t code;
        uint32_t flags;
        if (c < 0x80 && wsm_char_key(c, &code, &flags) == 0) {
            postKeyChord(code, flags);
            i++;
            continue;
        }
        NSRange r = [s rangeOfComposedCharacterSequenceAtIndex:i];
        postText([s substringWithRange:r]);
        i = NSMaxRange(r);
    }
}

// The bounds of window `wid` when it belongs to pid (screen points, top-left origin).
static BOOL cgWindowBounds(long wid, pid_t pid, CGRect *out) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, (CGWindowID)wid);
    BOOL ok = NO;
    for (NSDictionary *w in (__bridge NSArray *)list) {
        if ([w[(__bridge NSString *)kCGWindowNumber] longValue] != wid || [w[(__bridge NSString *)kCGWindowOwnerPID] intValue] != pid) continue;
        ok = CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(__bridge NSString *)kCGWindowBounds], out);
    }
    if (list) CFRelease(list);
    return ok;
}

static BOOL sameFrame(CGRect a, CGRect b) {
    return fabs(a.origin.x - b.origin.x) <= 2 && fabs(a.origin.y - b.origin.y) <= 2 && fabs(a.size.width - b.size.width) <= 2 &&
           fabs(a.size.height - b.size.height) <= 2;
}

// The accessibility window of app a with the same frame as window `wid` (retained), or NULL. The window server and
// Accessibility number windows differently; the frame is what they share.
static AXUIElementRef axWindowFor(NSRunningApplication *a, long wid) {
    CGRect want;
    if (!a || !cgWindowBounds(wid, a.processIdentifier, &want)) return NULL;
    AXUIElementRef app = AXUIElementCreateApplication(a.processIdentifier);
    if (!app) return NULL;
    AXUIElementSetMessagingTimeout(app, 1.0f);
    CFTypeRef v = NULL;
    AXUIElementRef found = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &v) == kAXErrorSuccess && v && CFGetTypeID(v) == CFArrayGetTypeID()) {
        for (id w in (__bridge NSArray *)v) {
            CGRect f;
            if (axFrame((__bridge AXUIElementRef)w, &f) && sameFrame(f, want)) {
                found = (AXUIElementRef)CFRetain((__bridge CFTypeRef)w);
                break;
            }
        }
    }
    if (v) CFRelease(v);
    CFRelease(app);
    return found;
}

// Brings window `wid` of app a to the front: the app is activated, and its accessibility window with the
// same frame is raised and made main. 0, or a WSM_UI_EXIT_* code with why set.
static int raiseWindow(NSRunningApplication *a, long wid, NSString **why) {
    CGRect want;
    if (!a || !cgWindowBounds(wid, a.processIdentifier, &want)) {
        *why = @"that window is gone (list the windows again)";
        return WSM_UI_EXIT_NOTFOUND;
    }
    bringForward(a);
    AXUIElementRef e = axWindowFor(a, wid);
    if (!e) return 0;
    AXUIElementSetAttributeValue(e, kAXMainAttribute, kCFBooleanTrue);
    AXUIElementPerformAction(e, kAXRaiseAction);
    CFRelease(e);
    usleep(80000);   // the window server reorders asynchronously
    return 0;
}

// Whether window `wid` is the app's key (focused) window, according to Accessibility.
static BOOL isFocusedWindow(NSRunningApplication *a, CGRect want) {
    AXUIElementRef app = AXUIElementCreateApplication(a.processIdentifier);
    if (!app) return NO;
    AXUIElementSetMessagingTimeout(app, 0.5f);
    CFTypeRef w = NULL;
    BOOL ok = NO;
    if (AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, &w) == kAXErrorSuccess && w) {
        CGRect f;
        ok = axFrame((AXUIElementRef)w, &f) && sameFrame(f, want);
    }
    if (w) CFRelease(w);
    CFRelease(app);
    return ok;
}

// Puts window `wid` at `to` (its top-left, screen points) through Accessibility. 0 and *now = where it is then,
// or a WSM_UI_EXIT_* code with why set.
static int moveWindow(NSRunningApplication *a, long wid, CGPoint to, CGRect *now, NSString **why) {
    AXUIElementRef w = axWindowFor(a, wid);
    if (!w) {
        *why = @"that window was not found through Accessibility (it is gone, or list the windows again)";
        return WSM_UI_EXIT_NOTFOUND;
    }
    AXValueRef v = AXValueCreate(kAXValueCGPointType, &to);
    AXError e = v ? AXUIElementSetAttributeValue(w, kAXPositionAttribute, v) : -1;
    if (v) CFRelease(v);
    CFRelease(w);
    if (e != kAXErrorSuccess) {
        *why = [NSString stringWithFormat:@"the window did not move (accessibility error %d)", (int)e];
        return WSM_UI_EXIT_FAIL;
    }
    for (int i = 0; i < 10; i++) {   // the window server takes a moment
        usleep(50000);
        if (cgWindowBounds(wid, a.processIdentifier, now) && fabs(now->origin.x - to.x) < 2 && fabs(now->origin.y - to.y) < 2) return 0;
    }
    if (!cgWindowBounds(wid, a.processIdentifier, now)) { *why = @"the window is gone"; return WSM_UI_EXIT_NOTFOUND; }
    return 0;   // the app put it somewhere close (macOS keeps a window's title bar below the menu bar): *now says where
}

// The frontmost visible window under p: its number and owner (only to tell the client its gesture may land
// on something else; a see-through overlay must not block input, so this never refuses).
static long windowAt(CGPoint p, NSString **owner) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    long found = -1;
    for (NSDictionary *w in (__bridge NSArray *)list) {   // front to back
        CGRect b;
        if ([w[(__bridge NSString *)kCGWindowAlpha] doubleValue] < 0.05) continue;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(__bridge NSString *)kCGWindowBounds], &b) || !CGRectContainsPoint(b, p)) continue;
        found = [w[(__bridge NSString *)kCGWindowNumber] longValue];
        *owner = w[(__bridge NSString *)kCGWindowOwnerName] ?: @"";
        break;
    }
    if (list) CFRelease(list);
    return found;
}

static void postMouse(CGEventType type, CGPoint p, int clickState) {
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, kCGMouseButtonLeft);
    if (!e) return;
    if (clickState) CGEventSetIntegerValueField(e, kCGMouseEventClickState, clickState);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

// ---------------------------------------------------------------- gestures on a clock

static void uiOk(const char *id, wsm_buf *extra);

static uint64_t monoNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// Sleeps until t (monoNs) on an absolute deadline (mach_wait_until): a late wake-up does not push the next one back.
static void sleepUntilNs(uint64_t t) {
    static mach_timebase_info_data_t tb;   // read on the gesture thread and the fps queue at once: set up once
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&tb); });
    const uint64_t now = monoNs();
    if (t <= now) return;
    mach_wait_until(mach_absolute_time() + (t - now) * tb.denom / tb.numer);
}

// The refresh rate of the display under p (0 when macOS does not say, as on many VM displays).
static double displayHzAt(CGPoint p) {
    CGDirectDisplayID ids[16];
    uint32_t n = 0;
    if (CGGetDisplaysWithPoint(p, 16, ids, &n) != kCGErrorSuccess || n == 0) ids[0] = CGMainDisplayID();
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(ids[0]);
    const double hz = m ? CGDisplayModeGetRefreshRate(m) : 0;
    if (m) CGDisplayModeRelease(m);
    return hz;
}

static void *urgentMain(void *p) {
    void (^b)(void) = (__bridge_transfer id)p;
    @autoreleasepool { b(); }
    return NULL;
}

// Runs b on a user-interactive thread and waits for it, with macOS told that latency matters. `apps watch` is a
// background LaunchAgent: there, App Nap and timer coalescing stretch an 8 ms sleep to 30-60 ms, which is a
// 120 Hz drag arriving at 15-25 events a second.
static void runUrgent(void (^b)(void)) {
    id act = [[NSProcessInfo processInfo] beginActivityWithOptions:(NSActivityUserInitiated | NSActivityLatencyCritical)
                                                            reason:@"wsm ui gesture"];
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_t th;
    void *arg = (__bridge_retained void *)[b copy];
    if (pthread_create(&th, &at, urgentMain, arg) == 0) {
        pthread_join(th, NULL);
    } else {
        (void)(__bridge_transfer id)arg;
        b();
    }
    pthread_attr_destroy(&at);
    [[NSProcessInfo processInfo] endActivity:act];
}

#define WSM_DWELL_NS (30ull * 1000000ull)   // the pointer rests on the first point before the press

typedef struct {
    int hz, events;
    double late_ms;   // the latest an event went out after its tick
    double took_ms;   // press to release (with for_ms: the first press to the last release)
    int strokes;      // with for_ms: strokes made
} GestureInfo;

// A touch for the Simulator (or a drag anywhere): move the pointer to the first point and rest there, press, follow
// the waypoints over ms (one point: hold for ms), release at the last. The moves go out on a fixed clock of hz ticks a
// second (common/wsm_motion.h), each at the position for the time it is when it goes out, along the ease curve.
// for_ms: the stroke again (bounce: every other one backwards), pause_ms apart, until for_ms has passed: one
// request for many flings, so the content is never left standing while a request goes back and forth.
static void postGesture(const wsm_ui_req *r, int hz, GestureInfo *gi) {
    memset(gi, 0, sizeof *gi);
    gi->hz = hz;
    __block wsm_ui_req q = *r;   // the block gets its own copy (no text: a drag has none)
    q.text = NULL;
    runUrgent(^{
        const int n = q.npath;
        double back[WSM_UI_MAX_PATH][2];
        for (int i = 0; i < n; i++) { back[i][0] = q.path[n - 1 - i][0]; back[i][1] = q.path[n - 1 - i][1]; }
        CGPoint first = CGPointMake(q.path[0][0], q.path[0][1]);
        postMouse(kCGEventMouseMoved, first, 0);
        sleepUntilNs(monoNs() + WSM_DWELL_NS);
        const uint64_t dur = (uint64_t)(n == 1 && q.ms == 0 ? 50 : q.ms) * 1000000ull;
        const uint64_t t0 = monoNs(), until = q.for_ms > 0 ? t0 + (uint64_t)q.for_ms * 1000000ull : 0;
        const uint64_t period = wsm_motion_period_ns(hz);
        const int ease = q.ease >= 0 ? q.ease : WSM_EASE_LINEAR;
        double x = first.x, y = first.y;
        for (int s = 0;; s++) {
            const double (*pts)[2] = q.bounce && s % 2 ? (const double (*)[2])back : (const double (*)[2])q.path;
            if (s) {
                if (q.pause_ms) sleepUntilNs(monoNs() + (uint64_t)q.pause_ms * 1000000ull);
                if (monoNs() >= until) break;
                const CGPoint p0 = CGPointMake(pts[0][0], pts[0][1]);
                if (p0.x != x || p0.y != y) {   // not where the last stroke ended: go there first, as a lifted finger
                    postMouse(kCGEventMouseMoved, p0, 0);
                    sleepUntilNs(monoNs() + 8000000ull);
                }
                x = p0.x;
                y = p0.y;
            }
            postMouse(kCGEventLeftMouseDown, CGPointMake(x, y), 1);
            const uint64_t start = monoNs();
            if (n == 1) {
                sleepUntilNs(start + dur);
            } else {
                uint64_t now = start;
                for (;;) {
                    const uint64_t due = wsm_motion_deadline(start, period, dur, now);
                    sleepUntilNs(due);
                    now = monoNs();
                    if (now > due && (double)(now - due) / 1e6 > gi->late_ms) gi->late_ms = (double)(now - due) / 1e6;
                    const int done = wsm_motion_point(pts, n, ease, now - start, dur, &x, &y);
                    postMouse(kCGEventLeftMouseDragged, CGPointMake(x, y), 1);   // stamped by CG as it is made: now
                    gi->events++;
                    if (done) break;
                }
            }
            postMouse(kCGEventLeftMouseUp, CGPointMake(x, y), 1);
            gi->strokes++;
            if (!until) break;
        }
        gi->took_ms = (double)(monoNs() - t0) / 1e6;
    });
    usleep(20000);
}

// Makes sure the gesture's first event lands in window `wid`: the app is active, the window is its key window, and
// it is the frontmost window under p0. A click on a window that is not key only makes it key (the app never sees it),
// which is why a first tap used to do nothing. Raises it again up to 5 times. YES when all three hold.
static BOOL ensureFront(NSRunningApplication *a, long wid, CGPoint p0) {
    for (int i = 0; i < 6; i++) {
        CGRect want;
        if (!cgWindowBounds(wid, a.processIdentifier, &want)) return NO;
        NSString *owner = nil;
        if (isActiveNow(a) && windowAt(p0, &owner) == wid && isFocusedWindow(a, want)) return YES;
        if (i) {
            NSString *why = nil;
            raiseWindow(a, wid, &why);
        }
        usleep(50000);
    }
    return NO;
}

// ---------------------------------------------------------------- frames of one window (ScreenCaptureKit)

// "<description> (<domain> <code>)": the code is what Apple's documentation and the logs go by.
static NSString *errText(NSError *e) {
    if (!e) return @"no error given";
    return [NSString stringWithFormat:@"%@ (%@ %ld)", e.localizedDescription ?: @"?", e.domain ?: @"?", (long)e.code];
}

// CGDisplayStream and CGWindowListCreateImage are deprecated (macOS 14) or marked obsolete (macOS 15 SDK) in favour
// of ScreenCaptureKit, but still work and are what is left when ScreenCaptureKit won't start. They are looked up at
// run time, as wsm_winshot.m does, so the build does not depend on the SDK still declaring them.
typedef void (^WsmDSHandler)(int32_t status, uint64_t displayTime, void *surface, const void *update);
typedef void *(*WsmDSCreateFn)(uint32_t display, size_t w, size_t h, int32_t pixelFormat, CFDictionaryRef props, dispatch_queue_t q,
                               WsmDSHandler handler);
typedef int32_t (*WsmDSStartStopFn)(void *stream);
typedef const CGRect *(*WsmDSRectsFn)(const void *update, int32_t rectType, size_t *count);
typedef CGImageRef (*WsmWinImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);
// SkyLight (private, what the window server itself offers): a window's picture without replayd in between.
typedef int (*WsmCGSMainFn)(void);
typedef CFArrayRef (*WsmCGSCaptureFn)(int cid, uint32_t *windows, int count, uint32_t options);
enum { kWsmCGSNominalResolution = 1 << 9, kWsmCGSIgnoreGlobalClip = 1 << 11 };
static WsmCGSMainFn gCGSMain;
static WsmCGSCaptureFn gCGSCapture;
static BOOL loadCGS(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = RTLD_DEFAULT;
        if (!dlsym(h, "CGSHWCaptureWindowList")) h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (!h) return;
        gCGSMain = (WsmCGSMainFn)dlsym(h, "CGSMainConnectionID");
        gCGSCapture = (WsmCGSCaptureFn)dlsym(h, "CGSHWCaptureWindowList");
    });
    return gCGSMain && gCGSCapture;
}
// The window's picture from the window server (retained), or NULL.
static CGImageRef serverPicture(CGWindowID wid) {
    uint32_t w = wid;
    CFArrayRef a = gCGSCapture(gCGSMain(), &w, 1, kWsmCGSNominalResolution | kWsmCGSIgnoreGlobalClip);
    if (!a) return NULL;
    CGImageRef img = CFArrayGetCount(a) > 0 ? (CGImageRef)CFRetain(CFArrayGetValueAtIndex(a, 0)) : NULL;
    CFRelease(a);
    return img;
}
enum { kWsmDSFrameComplete = 0, kWsmDSStopped = 3, kWsmDSDirtyRects = 2 };

// The display that shows most of rect (screen points, top-left origin), or 0.
static CGDirectDisplayID displayOf(CGRect rect, CGRect *bounds) {
    CGDirectDisplayID ids[16];
    uint32_t n = 0, best = 0;
    double most = 0;
    if (CGGetActiveDisplayList(16, ids, &n) != 0) return 0;
    for (uint32_t i = 0; i < n; i++) {
        const CGRect b = CGDisplayBounds(ids[i]), x = CGRectIntersection(b, rect);
        const double area = CGRectIsNull(x) ? 0 : x.size.width * x.size.height;
        if (area > most) { most = area; best = ids[i]; *bounds = b; }
    }
    return best;
}

// Counts the frames a window shows, three ways (wsm_capture):
//  - screencapturekit: an SCStream of the window delivers a "complete" frame only when the window's content
//    changed, so their times are the window's own frame times (at most at the display's rate). macOS 12.3.
//  - display-stream: a CGDisplayStream of the window's display; a frame counts when its dirty rectangles touch the
//    window. Other windows' updates there do not count; a window covering it would.
//  - window-server: the window's picture from the window server (CGSHWCaptureWindowList, SkyLight) as fast as it
//    goes (up to 240 a second); a frame counts when the picture differs from the previous one. It does not go
//    through replayd, which ScreenCaptureKit (and on recent macOS the two below) wait on. A lower bound: it can't
//    count more frames than it took pictures.
//  - window-poll: the same with CGWindowListCreateImage.
// All need Screen Recording. Small frames: only their timing matters.
@interface WsmFrames : NSObject
@property(copy) NSString *error;
@property(copy) NSString *method;      // the wsm_capture name in use
@property(atomic) BOOL abandoned;      // a start timed out: stop the stream if it starts after all
@property(atomic) int polls;           // window-poll: pictures taken
@property(atomic) int callbacks;       // display-stream: calls of its handler (a sign of life)
@property(atomic) BOOL stopping;       // stop was called: a stream that stops is not news
@property double startMs;              // how long ScreenCaptureKit took to start
- (BOOL)startWindow:(CGWindowID)wid timeoutMs:(int)ms API_AVAILABLE(macos(12.3));   // ScreenCaptureKit; blocks until it runs
- (BOOL)waitFirstFrameMs:(int)ms;      // ScreenCaptureKit sends the whole window first: NO when even that never came
- (BOOL)startDisplayStreamForWindow:(CGRect)bounds;
- (BOOL)startPollWindow:(CGWindowID)wid server:(BOOL)server;   // window-server (SkyLight) or window-poll
- (void)stop;                          // blocks until it stopped (up to 2 s)
- (void)addFrameAt:(uint64_t)t;
- (int)copyTimes:(uint64_t *)out max:(int)max;
- (int)countFrom:(uint64_t)t;          // frames at or after t
@end

API_AVAILABLE(macos(12.3))
@interface WsmSCKOutput : NSObject <SCStreamOutput, SCStreamDelegate>
@property(weak) WsmFrames *frames;
@end
@implementation WsmSCKOutput
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen) return;
    const uint64_t now = monoNs();
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) < 1) return;
    NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(atts, 0);
    NSNumber *st = d[SCStreamFrameInfoStatus];
    if (!st || st.integerValue != SCFrameStatusComplete) return;   // idle: nothing changed
    [self.frames addFrameAt:now];
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    self.frames.error = [@"ScreenCaptureKit stopped: " stringByAppendingString:errText(error)];
}
@end

@implementation WsmFrames {
    id _stream;              // SCStream
    id _output;              // WsmSCKOutput (the stream holds its output weakly)
    void *_ds;               // CGDisplayStreamRef
    WsmDSStartStopFn _dsStop;
    dispatch_semaphore_t _dsStopped;
    pthread_t _poller;
    BOOL _polling;
    volatile int _stopPoll;
    CGWindowID _pollWid;
    BOOL _pollServer;
    dispatch_queue_t _q;
    NSLock *_lock;
    uint64_t *_t;
    int _n, _cap;
}
- (instancetype)init {
    if ((self = [super init])) {
        _lock = [[NSLock alloc] init];
        _q = dispatch_queue_create("com.wsm.apps.frames", DISPATCH_QUEUE_SERIAL);
    }
    return self;
}
- (void)dealloc { free(_t); }
- (void)addFrameAt:(uint64_t)now {
    [_lock lock];
    if (_n == _cap) {
        int cap = _cap ? _cap * 2 : 1024;
        uint64_t *t = realloc(_t, sizeof(uint64_t) * (size_t)cap);
        if (t) { _t = t; _cap = cap; }
    }
    if (_n < _cap) _t[_n++] = now;
    [_lock unlock];
}

// ---- ScreenCaptureKit
- (BOOL)startWindow:(CGWindowID)wid timeoutMs:(int)ms {
    self.method = @"screencapturekit";
    __block SCWindow *found = nil;
    __block NSString *e = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    const uint64_t t0 = monoNs(), deadline = t0 + (uint64_t)ms * 1000000ull;   // one limit for listing and starting
    dispatch_time_t (^left)(void) = ^dispatch_time_t {
        const uint64_t now = monoNs();
        return dispatch_time(DISPATCH_TIME_NOW, now < deadline ? (int64_t)(deadline - now) : 0);
    };
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
                                                 completionHandler:^(SCShareableContent *c, NSError *err) {
        if (err) e = errText(err);
        for (SCWindow *w in c.windows) if (w.windowID == wid) { found = w; break; }
        dispatch_semaphore_signal(sem);
    }];
    if (dispatch_semaphore_wait(sem, left())) {
        self.error = [NSString stringWithFormat:@"ScreenCaptureKit did not list the windows within %d s", ms / 1000];
        return NO;
    }
    if (!found) { self.error = e ? [@"ScreenCaptureKit: " stringByAppendingString:e] : @"ScreenCaptureKit does not see that window"; return NO; }
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:found];
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg.width = (size_t)MAX(64.0, found.frame.size.width / 2);
    cfg.height = (size_t)MAX(64.0, found.frame.size.height / 2);
    cfg.minimumFrameInterval = kCMTimeZero;   // as fast as the window changes (the default 1/60 would cap the count at 60)
    cfg.queueDepth = 6;
    cfg.showsCursor = NO;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    WsmSCKOutput *out = [[WsmSCKOutput alloc] init];
    out.frames = self;
    _output = out;
    SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:out];
    _stream = stream;
    NSError *err = nil;
    if (![stream addStreamOutput:out type:SCStreamOutputTypeScreen sampleHandlerQueue:_q error:&err]) {
        self.error = [@"ScreenCaptureKit: " stringByAppendingString:errText(err)];
        _stream = nil;
        return NO;
    }
    __block NSError *se = nil;
    __weak WsmFrames *weakSelf = self;
    [stream startCaptureWithCompletionHandler:^(NSError *e2) {
        se = e2;
        if (!e2 && (weakSelf == nil || weakSelf.abandoned)) [stream stopCaptureWithCompletionHandler:^(NSError *e3) { (void)e3; }];
        dispatch_semaphore_signal(sem);
    }];
    if (dispatch_semaphore_wait(sem, left())) {
        // It may still start: the handler above stops it then; stopping now covers a start that just finished.
        self.abandoned = YES;
        [stream stopCaptureWithCompletionHandler:^(NSError *e3) { (void)e3; }];
        _stream = nil;
        self.error = [NSString stringWithFormat:@"ScreenCaptureKit did not start within %d s (no answer from replayd; is a "
                                                @"permission prompt open on one of the displays?)", ms / 1000];
        return NO;
    }
    if (se) { self.error = [@"ScreenCaptureKit did not start: " stringByAppendingString:errText(se)]; _stream = nil; return NO; }
    self.startMs = (double)(monoNs() - t0) / 1e6;
    return YES;
}
- (BOOL)waitFirstFrameMs:(int)ms {
    const uint64_t end = monoNs() + (uint64_t)ms * 1000000ull;
    while (monoNs() < end) {
        [_lock lock];
        const int n = _n;
        [_lock unlock];
        if (n) return YES;
        usleep(20000);
    }
    return NO;
}

// ---- CGDisplayStream
- (BOOL)startDisplayStreamForWindow:(CGRect)win {
    self.method = @"display-stream";
    static WsmDSCreateFn create;
    static WsmDSStartStopFn start, stop;
    static WsmDSRectsFn rects;
    static CFStringRef *showCursor, *minFrame;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        create = (WsmDSCreateFn)dlsym(RTLD_DEFAULT, "CGDisplayStreamCreateWithDispatchQueue");
        start = (WsmDSStartStopFn)dlsym(RTLD_DEFAULT, "CGDisplayStreamStart");
        stop = (WsmDSStartStopFn)dlsym(RTLD_DEFAULT, "CGDisplayStreamStop");
        rects = (WsmDSRectsFn)dlsym(RTLD_DEFAULT, "CGDisplayStreamUpdateGetRects");
        showCursor = (CFStringRef *)dlsym(RTLD_DEFAULT, "kCGDisplayStreamShowCursor");
        minFrame = (CFStringRef *)dlsym(RTLD_DEFAULT, "kCGDisplayStreamMinimumFrameTime");
    });
    if (!create || !start || !stop || !rects) { self.error = @"CGDisplayStream is not in this macOS"; return NO; }
    CGRect db = CGRectZero;
    const CGDirectDisplayID did = displayOf(win, &db);
    if (!did) { self.error = @"the window is on no display"; return NO; }
    // The stream is made at the display's pixel size, and the window is put in the same pixels, so the dirty
    // rectangles and the window are compared in one coordinate space whatever the display's scale.
    size_t ow = (size_t)db.size.width, oh = (size_t)db.size.height;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    if (mode) {
        if (CGDisplayModeGetPixelWidth(mode) > 0 && CGDisplayModeGetPixelHeight(mode) > 0) {
            ow = CGDisplayModeGetPixelWidth(mode);
            oh = CGDisplayModeGetPixelHeight(mode);
        }
        CGDisplayModeRelease(mode);
    }
    const double sx = db.size.width > 0 ? ow / db.size.width : 1, sy = db.size.height > 0 ? oh / db.size.height : 1;
    const CGRect local = CGRectMake((win.origin.x - db.origin.x) * sx, (win.origin.y - db.origin.y) * sy, win.size.width * sx,
                                    win.size.height * sy);
    NSMutableDictionary *props = [NSMutableDictionary dictionary];
    if (showCursor) props[(__bridge NSString *)*showCursor] = @NO;
    if (minFrame) props[(__bridge NSString *)*minFrame] = @0.0;
    __weak WsmFrames *weakSelf = self;
    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
    WsmDSRectsFn getRects = rects;
    WsmDSHandler handler = ^(int32_t status, uint64_t displayTime, void *surface, const void *update) {
        (void)displayTime;
        (void)surface;
        WsmFrames *me = weakSelf;
        if (status == kWsmDSStopped) {
            if (me && !me.stopping) me.error = @"CGDisplayStream stopped by itself during the count";
            dispatch_semaphore_signal(stopped);
            return;
        }
        me.callbacks = me.callbacks + 1;   // any sign of life, idle frames too
        if (status != kWsmDSFrameComplete || !update) return;
        const uint64_t now = monoNs();
        size_t n = 0;
        const CGRect *r = getRects(update, kWsmDSDirtyRects, &n);
        for (size_t i = 0; i < n; i++)
            if (CGRectIntersectsRect(r[i], local)) { [me addFrameAt:now]; break; }
    };
    // Creating and starting a display stream are synchronous calls with no time limit of their own: they run on
    // another queue, given 5 s. A stream that turns up later is stopped and let go there.
    __block void *made = NULL;
    __block int32_t startErr = -1;
    __block BOOL ready = NO, gaveUp = NO;
    NSObject *gate = [[NSObject alloc] init];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_queue_t q = _q;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        void *s2 = create(did, ow, oh, (int32_t)'BGRA', (__bridge CFDictionaryRef)props, q, handler);
        const int32_t e = s2 ? start(s2) : -1;
        BOOL drop;
        @synchronized(gate) {
            drop = gaveUp;
            if (!drop) { made = s2; startErr = e; ready = YES; }
        }
        if (drop && s2) {
            if (!e) stop(s2);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                CFRelease((CFTypeRef)s2);
            });
        }
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    @synchronized(gate) {
        if (!ready) gaveUp = YES;
    }
    if (!ready) { self.error = @"CGDisplayStream did not start within 5 s"; return NO; }
    if (!made) { self.error = @"CGDisplayStream could not be created"; return NO; }
    if (startErr != 0) {
        CFRelease((CFTypeRef)made);
        self.error = [NSString stringWithFormat:@"CGDisplayStream did not start (CGError %d)", startErr];
        return NO;
    }
    _ds = made;
    _dsStop = stop;
    _dsStopped = stopped;
    // A display stream sends the whole display first: nothing within 2 s means it is not running.
    for (int i = 0; i < 100 && self.callbacks == 0; i++) usleep(20000);
    if (self.callbacks == 0) {
        [self stop];
        self.error = @"CGDisplayStream started but sent nothing in 2 s";
        return NO;
    }
    return YES;
}

// ---- polled CGWindowListCreateImage
static uint64_t imageHash(CGImageRef img) {
    CFDataRef d = img ? CGDataProviderCopyData(CGImageGetDataProvider(img)) : NULL;
    if (!d) return 0;
    const uint8_t *p = CFDataGetBytePtr(d);
    const size_t n = (size_t)CFDataGetLength(d);
    uint64_t h = 1469598103934665603ull;   // FNV-1a over whole 32-bit pixels
    uint32_t w;
    for (size_t i = 0; i + 4 <= n; i += 4) {
        memcpy(&w, p + i, 4);
        h = (h ^ w) * 1099511628211ull;
    }
    CFRelease(d);
    return h;
}
static void *pollMain(void *arg) {
    @autoreleasepool {
        WsmFrames *f = (__bridge WsmFrames *)arg;
        [f pollLoop];
    }
    CFBridgingRelease(arg);   // the reference startPollWindow gave this thread
    return NULL;
}
- (void)pollLoop {
    static WsmWinImageFn shot;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ shot = (WsmWinImageFn)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"); });
    const uint64_t period = 1000000000ull / 240;
    uint64_t next = monoNs(), last = 0;
    BOOL have = NO;
    while (!_stopPoll) {
        @autoreleasepool {
            CGImageRef img = _pollServer ? serverPicture(_pollWid)
                                         : shot(CGRectNull, kCGWindowListOptionIncludingWindow, _pollWid,
                                                kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution);
            const uint64_t now = monoNs(), h = imageHash(img);
            if (img) CGImageRelease(img);
            if (h) self.polls = self.polls + 1;   // pictures actually taken
            if (h && have && h != last) [self addFrameAt:now];
            if (h) { last = h; have = YES; }
        }
        next += period;
        const uint64_t now = monoNs();
        if (next < now) next = now;   // slower than 240 a second: as fast as it goes
        else sleepUntilNs(next);
    }
    return;
}
- (BOOL)startPollWindow:(CGWindowID)wid server:(BOOL)server {
    self.method = server ? @"window-server" : @"window-poll";
    if (server && !loadCGS()) { self.error = @"CGSHWCaptureWindowList is not in this macOS"; return NO; }
    if (!server && !dlsym(RTLD_DEFAULT, "CGWindowListCreateImage")) { self.error = @"CGWindowListCreateImage is not in this macOS"; return NO; }
    _pollServer = server;
    _pollWid = wid;
    _stopPoll = 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INTERACTIVE, 0);
    const int rc = pthread_create(&_poller, &at, pollMain, (__bridge_retained void *)self);
    pthread_attr_destroy(&at);
    if (rc) {
        CFBridgingRelease((__bridge void *)self);   // take back the reference the thread did not get
        self.error = @"could not start the polling thread";
        return NO;
    }
    // The first picture, within 3 s (the call has no time limit of its own): else the thread is let go, to end
    // when its call returns.
    for (int i = 0; i < 150 && self.polls == 0; i++) usleep(20000);
    if (self.polls == 0) {
        _stopPoll = 1;
        pthread_detach(_poller);
        self.error = server ? @"CGSHWCaptureWindowList gave no picture of the window in 3 s"
                            : @"CGWindowListCreateImage gave no picture of the window in 3 s";
        return NO;
    }
    _polling = YES;
    return YES;
}

- (void)stop {
    self.stopping = YES;
    if (_stream) {
        if (@available(macOS 12.3, *)) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            [(SCStream *)_stream stopCaptureWithCompletionHandler:^(NSError *e) { (void)e; dispatch_semaphore_signal(sem); }];
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        }
        _stream = nil;
    }
    if (_ds) {
        _dsStop(_ds);
        dispatch_semaphore_wait(_dsStopped, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        CFRelease((CFTypeRef)_ds);
        _ds = NULL;
    }
    if (_polling) {
        _stopPoll = 1;
        pthread_join(_poller, NULL);   // it lets go of its own reference
        _polling = NO;
    }
}
- (int)copyTimes:(uint64_t *)out max:(int)max {
    [_lock lock];
    int n = _n < max ? _n : max;
    if (n > 0) memcpy(out, _t, sizeof(uint64_t) * (size_t)n);
    [_lock unlock];
    return n;
}
- (int)countFrom:(uint64_t)t {
    [_lock lock];
    int c = 0;
    for (int i = 0; i < _n; i++) if (_t[i] >= t) c++;
    [_lock unlock];
    return c;
}
@end

// ---------------------------------------------------------------- the process that captures

// launchctl's word on this process: is it the job `label` in the GUI domain gui/<uid>? Asked once (the answer
// does not change while the process lives). 1 yes, 0 no, -1 could not tell.
static int inGuiDomain(const char *label, int uid, int pid) {
    static int answer = -2;
    @synchronized([NSProcessInfo processInfo]) {
        if (answer != -2) return answer;
        answer = -1;
        NSTask *t = [[NSTask alloc] init];
        t.executableURL = [NSURL fileURLWithPath:@"/bin/launchctl"];
        t.arguments = @[ @"print", [NSString stringWithFormat:@"gui/%d/%s", uid, label] ];
        NSPipe *p = [NSPipe pipe];
        t.standardOutput = p;
        t.standardError = [NSFileHandle fileHandleWithNullDevice];
        if (![t launchAndReturnError:nil]) return answer;
        NSData *d = [p.fileHandleForReading readDataToEndOfFile];
        [t waitUntilExit];
        NSString *out = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
        // Not loaded there (launchctl exits non-zero), or loaded with another pid: this process is not that job.
        answer = t.terminationStatus != 0 ? 0 : wsm_ui_launchctl_pid(out.UTF8String) == pid ? 1 : 0;
        return answer;
    }
}

// Where this process runs, for fps answers and errors: launchd job and domain, audit session, GUI session.
static void captureProcess(wsm_ui_proc *p) {
    memset(p, 0, sizeof *p);
    p->pid = (int)getpid();
    p->ppid = (int)getppid();
    p->uid = (int)getuid();
    const char *label = getenv("XPC_SERVICE_NAME");   // launchd sets it to the job's label ("0" outside a job)
    if (label && *label && strcmp(label, "0") && strlen(label) < sizeof p->label) snprintf(p->label, sizeof p->label, "%s", label);
    p->gui_domain = p->label[0] ? inGuiDomain(p->label, p->uid, p->pid) : -1;
    auditinfo_addr_t ai;
    memset(&ai, 0, sizeof ai);
    if (getaudit_addr(&ai, sizeof ai) == 0) {
        p->audit_ok = 1;
        p->asid = (unsigned)ai.ai_asid;
        p->aflags = (unsigned long long)ai.ai_flags;
    }
    CFDictionaryRef cs = CGSessionCopyCurrentDictionary();   // NULL: no window server session at all
    p->on_console = p->login_done = -1;
    if (cs) {
        p->cg_session = 1;
        CFBooleanRef c = (CFBooleanRef)CFDictionaryGetValue(cs, kCGSessionOnConsoleKey);
        CFBooleanRef l = (CFBooleanRef)CFDictionaryGetValue(cs, kCGSessionLoginDoneKey);
        if (c) p->on_console = CFBooleanGetValue(c) ? 1 : 0;
        if (l) p->login_done = CFBooleanGetValue(l) ? 1 : 0;
        CFRelease(cs);
    }
    p->screen_capture = CGPreflightScreenCaptureAccess() ? 1 : 0;
}
static NSString *captureProcessText(const wsm_ui_proc *p) {
    char t[700];
    wsm_ui_proc_text(p, t, sizeof t);
    return @(t);
}

static NSString *framesUnavailable(void) {
    if (!CGPreflightScreenCaptureAccess())
        return @"WSM's Mac helper (wsm-agent) has no Screen Recording permission (wsmg grants, or System Settings > Privacy & Security)";
    return nil;
}

// Starts counting window wid with `capture` (auto: each in turn until one works). The counter, or nil with *why
// listing what failed ("screencapturekit: ...; display-stream: ...").
// auto skips ScreenCaptureKit and the display stream for 10 minutes after one of them failed in this process
// (each costs seconds to give up on: 30 and 5), and says so; asked for by name, each is always tried.
#define WSM_CAPTURE_SKIP_MS (10LL * 60 * 1000)
static int64_t gCaptureFailedAt[WSM_CAPTURE_N];
static NSString *gCaptureFailedWhy[WSM_CAPTURE_N];
static WsmFrames *startFrames(long wid, CGRect bounds, int capture, int sckTimeoutMs, NSString **why) {
    NSMutableArray<NSString *> *failed = [NSMutableArray array];
    for (int m = WSM_CAPTURE_SCK; m < WSM_CAPTURE_N; m++) {
        if (capture != WSM_CAPTURE_AUTO && capture != m) continue;
        if (capture == WSM_CAPTURE_AUTO && (m == WSM_CAPTURE_SCK || m == WSM_CAPTURE_DISPLAY)) {
            int64_t at;
            NSString *was;
            @synchronized([WsmFrames class]) { at = gCaptureFailedAt[m]; was = gCaptureFailedWhy[m]; }
            const int64_t ago = wsm_now_ms() - at;
            if (at && ago < WSM_CAPTURE_SKIP_MS) {
                [failed addObject:[NSString stringWithFormat:@"%s: skipped, it failed %lld s ago (%@)", wsm_capture_name(m),
                                                             (long long)(ago / 1000), was ?: @"?"]];
                continue;
            }
        }
        WsmFrames *f = [[WsmFrames alloc] init];
        BOOL ok = NO;
        if (m == WSM_CAPTURE_SCK) {
            if (@available(macOS 12.3, *)) {
                ok = [f startWindow:(CGWindowID)wid timeoutMs:sckTimeoutMs];
                // A stream that runs sends the whole window at once; one that sends nothing at all counts nothing.
                if (ok && ![f waitFirstFrameMs:2000]) {
                    [f stop];
                    f.error = @"ScreenCaptureKit started but sent no frame in 2 s";
                    ok = NO;
                }
            } else {
                f.error = @"ScreenCaptureKit needs macOS 12.3";
            }
        } else if (m == WSM_CAPTURE_DISPLAY) {
            ok = [f startDisplayStreamForWindow:bounds];
        } else {
            ok = [f startPollWindow:(CGWindowID)wid server:m == WSM_CAPTURE_SERVER];
        }
        @synchronized([WsmFrames class]) {
            gCaptureFailedAt[m] = ok ? 0 : wsm_now_ms();
            gCaptureFailedWhy[m] = ok ? nil : f.error;
        }
        if (ok) {
            if (failed.count) f.error = [failed componentsJoinedByString:@"; "];   // what it fell back from
            return f;
        }
        [failed addObject:[NSString stringWithFormat:@"%s: %@", wsm_capture_name(m), f.error ?: @"failed"]];
    }
    *why = [failed componentsJoinedByString:@"; "];
    return nil;
}

// fps: counts window r->window's frames for r->ms on a queue of its own and answers then; the agent goes on with
// other requests meanwhile (a client scrolls while it counts, from when <id>.started appears).
// {"ok":true,"method":"screencapturekit"|"display-stream"|"window-server"|"window-poll","window":N,"seconds","frames",
// "fps","p50_ms","p95_ms","max_ms","display_hz","moving_s","moving_fps"[,"fallback_from"][,"polls","poll_hz"]
// [,"warning"],"capture_process":{...},"capture_process_text"}. Errors name the capturing process too.
static void uiFps(const wsm_ui_req *r, NSRunningApplication *a) {
    // Which process counts, and is it in the GUI session? Outside it (an ssh session, a job that is not the one in
    // gui/<uid>) the window server and replayd give it nothing, whatever the permissions say.
    wsm_ui_proc proc;
    captureProcess(&proc);
    NSString *where = captureProcessText(&proc);
    if (!wsm_ui_proc_gui(&proc)) {
        NSString *e = [NSString stringWithFormat:@"this wsm-agent can't see the screen: it is not in the logged-in user's GUI session "
                                                 @"(capturing process: %@). The capture belongs in `wsm-agent apps watch`, the "
                                                 @"LaunchAgent com.wsm.apps in gui/%d: log in at the Mac's screen, then "
                                                 @"`wsmg agents disable apps; wsmg agents enable apps`", where, proc.uid];
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_FAIL, e.UTF8String);
        return;
    }
    NSString *why = framesUnavailable();
    if (why) {
        why = [why stringByAppendingFormat:@" (capturing process: %@)", where];
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOGRANT, why.UTF8String);
        return;
    }
    CGRect wr;
    if (!cgWindowBounds(r->window, a.processIdentifier, &wr)) {
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "that window is gone (list the windows again)");
        return;
    }
    const double dhz = displayHzAt(CGPointMake(CGRectGetMidX(wr), CGRectGetMidY(wr)));
    NSString *ident = @(r->id);
    const long wid = r->window;
    const int ms = r->ms, capture = r->capture;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *failed = nil;
        WsmFrames *f = startFrames(wid, wr, capture, WSM_UI_FPS_START_MS, &failed);
        if (!f) {
            wsm_ui_respond_error(gSupport, ident.UTF8String, WSM_UI_EXIT_FAIL,
                                 [NSString stringWithFormat:@"could not count the window's frames: %@ (capturing process: %@)",
                                                            failed ?: @"?", where].UTF8String);
            return;
        }
        NSString *fellBack = f.error;
        f.error = nil;
        // Tell a scrolling client to begin now: its first fling is under way when the count starts. ScreenCaptureKit's
        // first frame is the whole window, not one the app drew; the others need a moment too.
        wsm_ui_mark_started(gSupport, ident.UTF8String);
        usleep(250000);
        const uint64_t from = monoNs();
        const int polls0 = f.polls;
        sleepUntilNs(from + (uint64_t)ms * 1000000ull);
        const uint64_t to = monoNs();
        const int polls = f.polls - polls0;
        [f stop];
        const int cap = 200000;
        uint64_t *t = malloc(sizeof(uint64_t) * cap);
        const int n = t ? [f copyTimes:t max:cap] : 0;
        wsm_frame_stats st;
        wsm_frame_stats_of(t, n, from, to, &st);
        free(t);
        char tx[600];
        snprintf(tx, sizeof tx,
                 ",\"window\":%ld,\"seconds\":%.3f,\"frames\":%d,\"fps\":%.2f,\"p50_ms\":%.2f,\"p95_ms\":%.2f,\"max_ms\":%.1f,\"display_hz\":%.0f,"
                 "\"moving_s\":%.2f,\"moving_fps\":%.2f",
                 wid, st.seconds, st.frames, st.fps, st.p50_ms, st.p95_ms, st.max_ms, dhz, st.moving_s, st.moving_fps);
        wsm_buf b;
        wsm_buf_init(&b);
        wsm_buf_json_kv(&b, 1, "method", f.method.UTF8String);
        wsm_buf_puts(&b, tx);
        if ([f.method isEqualToString:@"window-poll"] || [f.method isEqualToString:@"window-server"]) {
            snprintf(tx, sizeof tx, ",\"polls\":%d,\"poll_hz\":%.1f", polls, st.seconds > 0 ? polls / st.seconds : 0.0);
            wsm_buf_puts(&b, tx);
        }
        if (f.startMs > 0) {
            snprintf(tx, sizeof tx, ",\"start_ms\":%.0f", f.startMs);
            wsm_buf_puts(&b, tx);
        }
        if (fellBack.length) wsm_buf_json_kv(&b, 1, "fallback_from", fellBack.UTF8String);
        if (f.error.length) wsm_buf_json_kv(&b, 1, "warning", f.error.UTF8String);
        wsm_ui_proc_json(&proc, &b);
        wsm_buf_json_kv(&b, 1, "capture_process_text", where.UTF8String);
        uiOk(ident.UTF8String, &b);
        wsm_buf_free(&b);
    });
}

// A tap, and (retry) once more when the window drew nothing within 0.7 s of it. Writes "reacted" and "retried".
static void tapWithRetry(const wsm_ui_req *r, NSRunningApplication *a, int hz, GestureInfo *gi, wsm_buf *b) {
    NSString *why = framesUnavailable();
    CGRect wr;
    if (!why && !cgWindowBounds(r->window, a.processIdentifier, &wr)) why = @"the window is gone";
    if (!why) {
        // Any way of watching the window will do; ScreenCaptureKit gets 5 s here, not 30: this blocks the agent.
        WsmFrames *f = startFrames(r->window, wr, WSM_CAPTURE_AUTO, 5000, &why);
        if (f) {
            usleep(300000);   // let the first frames pass
            uint64_t t0 = monoNs();
            postGesture(r, hz, gi);
            sleepUntilNs(t0 + 700000000ull + (uint64_t)gi->took_ms * 1000000ull);
            BOOL reacted = [f countFrom:t0] > 0, retried = NO;
            if (!reacted) {
                retried = YES;
                t0 = monoNs();
                postGesture(r, hz, gi);
                sleepUntilNs(t0 + 700000000ull + (uint64_t)gi->took_ms * 1000000ull);
                reacted = [f countFrom:t0] > 0;
            }
            [f stop];
            wsm_buf_puts(b, reacted ? ",\"reacted\":true" : ",\"reacted\":false");
            wsm_buf_puts(b, retried ? ",\"retried\":true" : ",\"retried\":false");
            wsm_buf_json_kv(b, 1, "watched_with", f.method.UTF8String);
            return;
        }
    }
    postGesture(r, hz, gi);
    wsm_buf_json_kv(b, 1, "retry_unavailable", why.UTF8String ?: "?");
}

static void putRect(wsm_buf *b, CGRect r) {
    char t[200];
    snprintf(t, sizeof t, ",\"x\":%.0f,\"y\":%.0f,\"width\":%.0f,\"height\":%.0f", r.origin.x, r.origin.y, r.size.width, r.size.height);
    wsm_buf_puts(b, t);
}

// ,"displays":[{"x","y","width","height","main":bool,"visible":[x,y,w,h],"hz":N}]: every active display in screen
// points (top-left origin); "visible" leaves out the menu bar and the Dock.
static void putDisplays(wsm_buf *b) {
    CGDirectDisplayID ids[16];
    uint32_t n = 0;
    if (CGGetActiveDisplayList(16, ids, &n) != kCGErrorSuccess) n = 0;
    const double mainH = CGDisplayBounds(CGMainDisplayID()).size.height;
    wsm_buf_puts(b, ",\"displays\":[");
    for (uint32_t i = 0; i < n; i++) {
        const CGRect r = CGDisplayBounds(ids[i]);
        CGRect vis = r;
        for (NSScreen *s in [NSScreen screens]) {
            NSNumber *num = s.deviceDescription[@"NSScreenNumber"];
            if (num.unsignedIntValue != ids[i]) continue;
            const NSRect v = s.visibleFrame;   // bottom-left origin
            vis = CGRectMake(v.origin.x, mainH - (v.origin.y + v.size.height), v.size.width, v.size.height);
        }
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(ids[i]);
        const double hz = m ? CGDisplayModeGetRefreshRate(m) : 0;
        if (m) CGDisplayModeRelease(m);
        char t[300];
        snprintf(t, sizeof t, "%s{\"x\":%.0f,\"y\":%.0f,\"width\":%.0f,\"height\":%.0f,\"main\":%s,\"visible\":[%.0f,%.0f,%.0f,%.0f],\"hz\":%.0f}",
                 i ? "," : "", r.origin.x, r.origin.y, r.size.width, r.size.height, CGDisplayIsMain(ids[i]) ? "true" : "false",
                 vis.origin.x, vis.origin.y, vis.size.width, vis.size.height, hz);
        wsm_buf_puts(b, t);
    }
    wsm_buf_puts(b, "]");
}

// windows: {"pid":N,"active":bool,"titles":bool,"windows":[{"id","title","x","y","width","height"}],"displays":[...]},
// windows front to back.
// "titles" false: no Screen Recording grant, so macOS hides every title.
static void uiWindows(const wsm_ui_req *r, NSRunningApplication *a, wsm_buf *b) {
    char t[200];
    BOOL titles = CGPreflightScreenCaptureAccess();
    snprintf(t, sizeof t, ",\"pid\":%d,\"active\":%s,\"titles\":%s,\"windows\":[", a.processIdentifier, a.active ? "true" : "false",
             titles ? "true" : "false");
    wsm_buf_puts(b, t);
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    int n = 0;
    for (NSDictionary *w in (__bridge NSArray *)list) {
        if ([w[(__bridge NSString *)kCGWindowOwnerPID] intValue] != a.processIdentifier || [w[(__bridge NSString *)kCGWindowLayer] intValue] != 0) continue;
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(__bridge NSString *)kCGWindowBounds], &bounds) || bounds.size.width < 2) continue;
        NSString *title = w[(__bridge NSString *)kCGWindowName] ?: @"";
        snprintf(t, sizeof t, "%s{\"id\":%ld", n++ ? "," : "", [w[(__bridge NSString *)kCGWindowNumber] longValue]);
        wsm_buf_puts(b, t);
        wsm_buf_json_kv(b, 1, "title", title.UTF8String);
        putRect(b, bounds);
        wsm_buf_puts(b, "}");
    }
    if (list) CFRelease(list);
    wsm_buf_puts(b, "]");
    putDisplays(b);
    (void)r;
}

static void uiOk(const char *id, wsm_buf *extra) {   // {"ok":true<extra>}
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{\"ok\":true");
    if (extra && extra->p) wsm_buf_append(&b, extra->p, extra->len);
    wsm_buf_puts(&b, "}");
    if (!b.oom) wsm_ui_respond(gSupport, id, b.p, b.len);
    else wsm_ui_respond_error(gSupport, id, WSM_UI_EXIT_FAIL, "out of memory");
    wsm_buf_free(&b);
}

static void uiScreenshot(const wsm_ui_req *r, NSRunningApplication *a) {
    if (!CGPreflightScreenCaptureAccess()) {
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOGRANT,
                             "WSM's Mac helper (wsm-agent) has no Screen Recording permission (wsmg grants, or System Settings > Privacy & Security)");
        return;
    }
    char png[1300];
    if (wsm_ui_png_path(png, sizeof png, gSupport, r->id)) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_FAIL, "bad id"); return; }
    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithArray:@[ @"-x", @"-o", @"-t", @"png" ]];
    CGRect area = CGDisplayBounds(CGMainDisplayID());
    if (r->app[0]) {
        if (!a) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "that app is not running"); return; }
        // The app's frontmost normal window (layer 0) that is on screen.
        CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
        long wid = -1;
        for (NSDictionary *w in (__bridge NSArray *)list) {
            if ([w[(__bridge NSString *)kCGWindowOwnerPID] intValue] != a.processIdentifier || [w[(__bridge NSString *)kCGWindowLayer] intValue] != 0) continue;
            CGRect b;
            if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(__bridge NSString *)kCGWindowBounds], &b) || b.size.width < 2) continue;
            wid = [w[(__bridge NSString *)kCGWindowNumber] longValue];
            area = b;
            break;
        }
        if (list) CFRelease(list);
        if (wid < 0) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "that app has no window on screen"); return; }
        [args addObjectsFromArray:@[ @"-l", [NSString stringWithFormat:@"%ld", wid] ]];
    }
    [args addObject:@(png)];
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/screencapture"];
    t.arguments = args;
    BOOL ran = [t launchAndReturnError:nil];
    if (ran) [t waitUntilExit];
    NSBitmapImageRep *rep = ran && t.terminationStatus == 0 ? [NSBitmapImageRep imageRepWithContentsOfFile:@(png)] : nil;
    if (!rep) {
        unlink(png);
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_FAIL, "screencapture failed");
        return;
    }
    NSInteger pw = rep.pixelsWide, ph = rep.pixelsHigh;
    if (pw > r->max_px || ph > r->max_px) {   // scale down in place (sips keeps the aspect ratio)
        NSTask *s = [[NSTask alloc] init];
        s.executableURL = [NSURL fileURLWithPath:@"/usr/bin/sips"];
        s.arguments = @[ @"-Z", [NSString stringWithFormat:@"%d", r->max_px], @(png) ];
        s.standardOutput = [NSFileHandle fileHandleWithNullDevice];
        if ([s launchAndReturnError:nil]) [s waitUntilExit];
        NSBitmapImageRep *small = [NSBitmapImageRep imageRepWithContentsOfFile:@(png)];
        if (small) { pw = small.pixelsWide; ph = small.pixelsHigh; }
    }
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_json_kv(&b, 1, "png", png);
    putRect(&b, area);
    char tx[120];
    snprintf(tx, sizeof tx, ",\"pixel_width\":%ld,\"pixel_height\":%ld", (long)pw, (long)ph);
    wsm_buf_puts(&b, tx);
    uiOk(r->id, &b);
    wsm_buf_free(&b);
}

static void uiHandle(const wsm_ui_req *r) {
    if (r->op != WSM_UI_SHOT && r->op != WSM_UI_FPS && !AXIsProcessTrusted()) {   // fps needs Screen Recording only
        wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOGRANT,
                             "WSM's Mac helper (wsm-agent) has no Accessibility permission (wsmg grants, or System Settings > Privacy & Security)");
        return;
    }
    NSRunningApplication *a = uiApp(r->app);
    if (r->op == WSM_UI_SHOT) { uiScreenshot(r, a); return; }
    if (r->app[0] && !a) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "that app is not running"); return; }
    if (r->op == WSM_UI_FPS) { uiFps(r, a); return; }   // answers later, from its own queue
    if (r->op == WSM_UI_MOVE) {
        CGRect now;
        NSString *why = nil;
        int rc = moveWindow(a, r->window, CGPointMake(r->x, r->y), &now, &why);
        if (rc) { wsm_ui_respond_error(gSupport, r->id, rc, why.UTF8String); return; }
        wsm_buf mb;
        wsm_buf_init(&mb);
        putRect(&mb, now);
        uiOk(r->id, &mb);
        wsm_buf_free(&mb);
        return;
    }
    if (r->window) {
        NSString *why = nil;
        int rc = raiseWindow(a, r->window, &why);
        if (rc) { wsm_ui_respond_error(gSupport, r->id, rc, why.UTF8String); return; }
    } else if (r->op == WSM_UI_TYPE || r->op == WSM_UI_KEY || ((r->op == WSM_UI_CLICK || r->op == WSM_UI_DRAG) && r->app[0])) {
        bringForward(a);
    }
    wsm_buf b;
    wsm_buf_init(&b);
    if (r->op == WSM_UI_WINDOWS) {
        uiWindows(r, a, &b);
    } else if (r->op == WSM_UI_DRAG) {
        CGPoint p0 = CGPointMake(r->path[0][0], r->path[0][1]);
        NSString *owner = nil;
        long top = windowAt(p0, &owner);
        if (r->window) {
            const BOOL front = ensureFront(a, r->window, p0);
            wsm_buf_puts(&b, front ? ",\"frontmost\":true" : ",\"frontmost\":false");
            top = windowAt(p0, &owner);
        }
        if (r->window && top >= 0 && top != r->window) {
            wsm_buf_json_kv(&b, 1, "covered_by", owner.UTF8String);
        }
        const int hz = wsm_motion_hz_resolve(r->hz, r->hz == WSM_MOTION_HZ_DISPLAY ? displayHzAt(p0) : 0);
        GestureInfo gi;
        if (r->retry) tapWithRetry(r, a, hz, &gi, &b);
        else postGesture(r, hz, &gi);
        char t[300];
        snprintf(t, sizeof t, ",\"points\":%d,\"ms\":%d,\"hz\":%d,\"events\":%d,\"late_ms\":%.2f,\"took_ms\":%.1f,\"ease\":\"%s\",\"strokes\":%d",
                 r->npath, r->ms, hz, gi.events, gi.late_ms, gi.took_ms, wsm_ease_name(r->ease >= 0 ? r->ease : WSM_EASE_LINEAR), gi.strokes);
        wsm_buf_puts(&b, t);
    } else if (r->op == WSM_UI_TREE) {
        if (!a) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "no app is in front"); wsm_buf_free(&b); return; }
        AXUIElementRef app = AXUIElementCreateApplication(a.processIdentifier);
        if (!app) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_FAIL, "accessibility failed"); wsm_buf_free(&b); return; }
        AXUIElementSetMessagingTimeout(app, 1.0f);
        __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray array];
        __attribute__((objc_precise_lifetime)) NSMutableArray *blocks = [NSMutableArray array];
        wsm_ui_node *top = NULL;
        int budget = r->max_nodes;
        size_t n = fillUI(app, 0, r->depth, &top, &budget, keep, blocks);
        CFRelease(app);
        char *j = wsm_ui_tree_json(a.bundleIdentifier.UTF8String ?: "", (long)a.processIdentifier, top, n, r->depth, r->max_nodes);
        (void)keep; (void)blocks;
        if (!j) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_FAIL, "out of memory"); wsm_buf_free(&b); return; }
        // {"ok":true,"app":...}: the tree document with "ok" in front.
        wsm_buf_puts(&b, ",");
        wsm_buf_puts(&b, j + 1);
        b.len--;   // drop the tree's closing brace: uiOk adds one
        free(j);
    } else if (r->op == WSM_UI_CLICK) {
        CGPoint pt = CGPointMake(r->x, r->y);
        if (r->target[0]) {
            if (!a) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "no app is in front"); wsm_buf_free(&b); return; }
            AXUIElementRef app = AXUIElementCreateApplication(a.processIdentifier);
            AXUIElementRef e = app ? uiResolve(app, r->target) : NULL;
            if (app) CFRelease(app);
            if (!e) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "no such element (the window changed? get the tree again)"); wsm_buf_free(&b); return; }
            NSString *role = axString(e, kAXRoleAttribute) ?: @"";
            wsm_buf_json_kv(&b, 1, "role", role.UTF8String);
            CGRect fr;
            BOOL hasFrame = axFrame(e, &fr);
            // A plain left click on something pressable: AXPress works even when the window is covered.
            if (!r->right && !r->dbl && AXUIElementPerformAction(e, kAXPressAction) == kAXErrorSuccess) {
                wsm_buf_puts(&b, ",\"how\":\"press\"");
                CFRelease(e);
                uiOk(r->id, &b);
                wsm_buf_free(&b);
                return;
            }
            CFRelease(e);
            if (!hasFrame) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_NOTFOUND, "that element has no place on screen"); wsm_buf_free(&b); return; }
            bringForward(a);
            pt = CGPointMake(fr.origin.x + fr.size.width / 2, fr.origin.y + fr.size.height / 2);
        }
        postClick(pt, r->right, r->dbl);
        char t[120];
        snprintf(t, sizeof t, ",\"how\":\"click\",\"at\":[%.0f,%.0f]", pt.x, pt.y);
        wsm_buf_puts(&b, t);
    } else if (r->op == WSM_UI_TYPE) {
        NSString *s = r->text ? @(r->text) : nil;
        if (!s) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_USAGE, "text is not UTF-8"); wsm_buf_free(&b); return; }
        if (r->keycodes) postTextAsKeys(s);
        else postText(s);
    } else if (r->op == WSM_UI_KEY) {
        uint16_t code;
        uint32_t flags;
        if (wsm_key_parse(r->keys, &code, &flags)) { wsm_ui_respond_error(gSupport, r->id, WSM_UI_EXIT_USAGE, "bad keys"); wsm_buf_free(&b); return; }
        if (r->window) postKeyChord(code, flags);
        else postKey(code, flags);
    }
    uiOk(r->id, &b);
    wsm_buf_free(&b);
}

static int64_t gUiPruned;
static void uiStep(int64_t now) {
    wsm_ui_req r;
    for (int i = 0; i < 4 && wsm_ui_take(gSupport, now, &r) == 1; i++) {
        @autoreleasepool { uiHandle(&r); }
        wsm_ui_req_free(&r);
    }
    if (now - gUiPruned > 30000) { wsm_ui_prune(gSupport, now, 120000); gUiPruned = now; }
}

// `wsm_apps ui ...`: the client (any session, e.g. ssh). Prints the answer (JSON) on stdout.
static int uiClient(int argc, const char **argv) {
    wsm_ui_req r;
    int wantsStdin = 0, outMode = 0;
    char outFile[1024], err[240];
    if (wsm_ui_parse_args(argc, argv, &r, &wantsStdin, &outMode, outFile, sizeof outFile, err, sizeof err)) {
        fprintf(stderr, "wsm_apps ui: %s\n", err);
        return WSM_UI_EXIT_USAGE;
    }
    if (wantsStdin) {
        size_t cap = WSM_UI_MAX_TEXT + 2, n = 0;
        char *t = malloc(cap);
        if (!t) return WSM_UI_EXIT_FAIL;
        size_t k;
        while (n < cap - 1 && (k = fread(t + n, 1, cap - 1 - n, stdin)) > 0) n += k;
        t[n] = 0;
        if (n == 0 || n > WSM_UI_MAX_TEXT || strlen(t) != n) {
            free(t);
            fprintf(stderr, "wsm_apps ui: the text on stdin is empty, over %u bytes, or holds a NUL\n", WSM_UI_MAX_TEXT);
            return WSM_UI_EXIT_USAGE;
        }
        r.text = t;
    }
    char *resp = NULL;
    size_t len = 0;
    int got = wsm_ui_call(gSupport, &r, 25000, &resp, &len, err, sizeof err);   // the agent drops requests after 30 s
    if (got) {
        wsm_ui_req_free(&r);
        fprintf(stderr, "wsm_apps ui: %s\n", err);
        return got;
    }
    char jerr[80];
    wj *v = wj_parse(resp, len, jerr, sizeof jerr);
    const wj *ok = v ? wj_get(v, "ok") : NULL;
    int rc = 0;
    if (!ok || ok->t != WJ_BOOL) {
        fprintf(stderr, "wsm_apps ui: unreadable answer\n");
        rc = WSM_UI_EXIT_FAIL;
    } else if (!ok->b) {
        const wj *c = wj_get(v, "code");
        const char *m = wj_str(wj_get(v, "error"));
        fprintf(stderr, "wsm_apps ui: %s\n", m ? m : "failed");
        rc = c && c->t == WJ_NUM && c->n >= 1 && c->n <= 125 ? (int)c->n : WSM_UI_EXIT_FAIL;
    } else if (r.op == WSM_UI_SHOT && outMode != 0) {
        const char *png = wj_str(wj_get(v, "png"));
        char expect[1300];
        // Only the picture this request asked for: never a path the answer names otherwise.
        if (!png || wsm_ui_png_path(expect, sizeof expect, gSupport, r.id) || strcmp(png, expect)) {
            fprintf(stderr, "wsm_apps ui: the answer named no picture\n");
            rc = WSM_UI_EXIT_FAIL;
        } else if (outMode == 2) {
            NSError *e = nil;
            [[NSFileManager defaultManager] removeItemAtPath:@(outFile) error:nil];
            if (![[NSFileManager defaultManager] moveItemAtPath:@(png) toPath:@(outFile) error:&e]) {
                fprintf(stderr, "wsm_apps ui: could not write %s\n", outFile);
                rc = WSM_UI_EXIT_FAIL;
            } else {
                fputs(resp, stdout);
                fputc('\n', stdout);
            }
        } else {
            NSData *d = [NSData dataWithContentsOfFile:@(png)];
            unlink(png);
            char *b64 = d ? wsm_b64_encode_alloc(d.bytes, d.length) : NULL;
            if (!b64) {
                fprintf(stderr, "wsm_apps ui: could not read the picture\n");
                rc = WSM_UI_EXIT_FAIL;
            } else {
                // The answer with "png_b64" in place of the path.
                wsm_buf b;
                wsm_buf_init(&b);
                wsm_buf_puts(&b, "{\"png_b64\":\"");
                wsm_buf_puts(&b, b64);
                wsm_buf_puts(&b, "\"");
                for (size_t i = 0; i < v->count; i++) {
                    if (!strcmp(v->keys[i], "png") || !strcmp(v->keys[i], "ok") || v->items[i]->t != WJ_NUM) continue;
                    char t[120];
                    snprintf(t, sizeof t, ",\"%.40s\":%.10g", v->keys[i], v->items[i]->n);
                    wsm_buf_puts(&b, t);
                }
                wsm_buf_puts(&b, "}\n");
                if (!b.oom) fwrite(b.p, 1, b.len, stdout);
                else rc = WSM_UI_EXIT_FAIL;
                wsm_buf_free(&b);
                free(b64);
            }
        }
    } else {
        fputs(resp, stdout);
        fputc('\n', stdout);
    }
    wj_free(v);
    free(resp);
    wsm_ui_req_free(&r);
    return rc;
}

@implementation Watcher
- (void)mark:(NSNotification *)n { (void)n; self.dirty = YES; }
- (void)dragTick:(NSTimer *)t {
    (void)t;
    int64_t now = wsm_now_ms();
    @autoreleasepool { dragStep(self.hostWasAway, now); }
    uiStep(now);   // agents (`wsmg ui`): answered within 0.1 s
}
- (void)step:(NSTimer *)t {
    (void)t;
    int64_t now = wsm_now_ms();
    self.tick++;
    wsm_apps_agent_touch(gSupport);
    wsm_appcmd_take(gSupport, now, onCommand, (__bridge void *)self);
    // The host came back (a new reporter runs pump again): send everything once more.
    int64_t seen = wsm_host_seen_age_ms(gSupport, now);
    BOOL away = seen < 0 || seen > WSM_HOST_SEEN_FRESH_MS;
    if (self.hostWasAway && !away) self.forceNext = YES;
    self.hostWasAway = away;
    @autoreleasepool { clipStep(away, now); }   // every 0.5 s: changeCount is a cheap read
    @autoreleasepool { progressStep(away, now); }
    if (away && !self.forceNext && self.tick % 15) return;   // nobody listening: look every 15 s only
    BOOL force = self.forceNext;
    if (self.dirty || force || self.tick % 4 == 0) {   // every 2 s, at once after a workspace event
        char *a = appsJSON(self.tick % 20 == 0);        // badges every 10 s
        if (a) wsm_emit_snapshot(gSupport, &gApps, 'A', a, now, WSM_APPS_REFRESH_MS, force);
        free(a);
        char *m = menubarJSON(0);
        if (m) wsm_emit_snapshot(gSupport, &gMenu, 'M', m, now, 0, force);
        free(m);
        self.dirty = NO;
        self.forceNext = NO;
    }
}
@end

static int watch(void) {
    Watcher *w = [[Watcher alloc] init];
    w.forceNext = YES;
    NSNotificationCenter *nc = [[NSWorkspace sharedWorkspace] notificationCenter];
    for (NSString *name in @[ NSWorkspaceDidLaunchApplicationNotification, NSWorkspaceDidTerminateApplicationNotification,
                              NSWorkspaceDidActivateApplicationNotification, NSWorkspaceDidHideApplicationNotification,
                              NSWorkspaceDidUnhideApplicationNotification, NSWorkspaceActiveSpaceDidChangeNotification ])
        [nc addObserver:w selector:@selector(mark:) name:name object:nil];
    [NSTimer scheduledTimerWithTimeInterval:0.5 target:w selector:@selector(step:) userInfo:nil repeats:YES];
    // Drags: a changeCount read every 0.1 s (a drag reaches the window edge in well under a second).
    [NSTimer scheduledTimerWithTimeInterval:0.1 target:w selector:@selector(dragTick:) userInfo:nil repeats:YES];
    progressWatch();
    [[NSRunLoop mainRunLoop] run];
    return 0;
}

int apps_main(int argc, const char **argv) {
    @autoreleasepool {
        if (wsm_support_dir(gSupport, sizeof gSupport) != 0) { fprintf(stderr, "wsm_apps: HOME is not set\n"); return 2; }
        gIconDir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/WSM/app-icons"];
        gClipDir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/WSM/clip"];
        gClipInDir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/WSM/clip-in"];
        const char *sub = argc > 1 ? argv[1] : "";
        if (!strcmp(sub, "list")) {
            char *j = appsJSON(YES);
            if (!j) return 1;
            puts(j); free(j); return 0;
        }
        if (!strcmp(sub, "menubar")) {
            pid_t pid = (argc > 3 && !strcmp(argv[2], "--pid")) ? (pid_t)atoi(argv[3]) : 0;
            char *j = menubarJSON(pid);
            if (!j) return 1;
            puts(j); free(j); return 0;
        }
        if (!strcmp(sub, "watch")) {
            [NSApplication sharedApplication];   // a connection to the window server for activate/hide
            {   // in the agent's log: where it runs (fps answers say the same)
                wsm_ui_proc p;
                captureProcess(&p);
                fprintf(stderr, "wsm_apps watch: %s%s\n", captureProcessText(&p).UTF8String,
                        wsm_ui_proc_gui(&p) ? "" : " -- NOT in the GUI session: screen capture (fps) will not work");
            }
            wsm_outbox_prepare(gSupport);
            gPbSeen = [NSPasteboard generalPasteboard].changeCount;   // what was copied before WSM started stays put
            gDragSeen = [NSPasteboard pasteboardWithName:NSPasteboardNameDrag].changeCount;
            return watch();
        }
        if (!strcmp(sub, "ui")) return uiClient(argc - 2, argv + 2);
        if (!strcmp(sub, "check")) {
            printf("accessibility=%s\n", AXIsProcessTrusted() ? "granted" : "denied");
            return AXIsProcessTrusted() ? 0 : 1;
        }
        if (argc == 3) {
            const char *verbs[][2] = { {"activate", "ACTIVATE"}, {"hide", "HIDE"}, {"unhide", "UNHIDE"}, {"quit", "QUIT"} };
            for (size_t i = 0; i < sizeof verbs / sizeof verbs[0]; i++)
                if (!strcmp(sub, verbs[i][0])) {
                    [NSApplication sharedApplication];
                    int rc = runCommand(verbs[i][1], argv[2]);
                    if (rc == 4) fprintf(stderr, "wsm_apps: %s is never quit by WSM\n", argv[2]);
                    else if (rc == 3) fprintf(stderr, "wsm_apps: %s is not running\n", argv[2]);
                    return rc;
                }
        }
        fprintf(stderr, "usage: wsm-agent apps list | menubar [--pid N] | watch | check | activate|hide|unhide|quit <bundle>\n"
                        "       wsm-agent apps ui tree|click|type|key|screenshot|windows|drag|move|fps ...   (docs/agents.md)\n");
        return 2;
    }
}
