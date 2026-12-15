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
#include "common/wsm_apps.h"
#include "common/wsm_clip.h"
#include "common/wsm_outbox.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

@implementation Watcher
- (void)mark:(NSNotification *)n { (void)n; self.dirty = YES; }
- (void)dragTick:(NSTimer *)t { (void)t; @autoreleasepool { dragStep(self.hostWasAway, wsm_now_ms()); } }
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

int main(int argc, const char **argv) {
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
            wsm_outbox_prepare(gSupport);
            gPbSeen = [NSPasteboard generalPasteboard].changeCount;   // what was copied before WSM started stays put
            gDragSeen = [NSPasteboard pasteboardWithName:NSPasteboardNameDrag].changeCount;
            return watch();
        }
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
        fprintf(stderr, "usage: wsm_apps list | menubar [--pid N] | watch | check | activate|hide|unhide|quit <bundle>\n");
        return 2;
    }
}
