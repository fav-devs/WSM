// WSM Link Router.app: the Mac's default handler for http/https/mailto/tel links and HTML files.
// Every link is routed by the rules in ~/Library/Application Support/WSM/link-rules.json
// (wsm_link.c): to Windows as a "U" line in the outbox (the bridge relays it to the host), or to
// a real Mac app (the browser/mail app that was the default before, saved at install time).
// Faceless (LSUIElement), quits ten seconds after the last link. See docs/link-router.md.
//
// Build: link_router/build-link-router.sh. Install as default: link_router/install-link-router.sh.
#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#include "wsm_link.h"
#include "wsm_link_open.h"
#include "../common/wsm_outbox.h"

@interface WSMLinkRouter : NSObject <NSApplicationDelegate>
@end

@implementation WSMLinkRouter {
    NSTimer *_quitTimer;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    [self scheduleQuit];   // also when started without a link (double-click in Finder)
}

- (void)scheduleQuit {
    [_quitTimer invalidate];
    _quitTimer = [NSTimer scheduledTimerWithTimeInterval:10 repeats:NO block:^(NSTimer *t) {
        [NSApp terminate:nil];
    }];
}

// URL schemes (GURL Apple events) and documents (public.html) both arrive here (macOS 10.13+).
- (void)application:(NSApplication *)app openURLs:(NSArray<NSURL *> *)urls {
    for (NSURL *u in urls) [self route:u];
    [self scheduleQuit];
}

- (void)route:(NSURL *)url {
    const char *s = url.absoluteString.UTF8String;
    char support[1024];
    if (!s || wsm_support_dir(support, sizeof support) != 0) { [self openInMac:url bundle:@""]; return; }
    wl_config *c = (wl_config *)calloc(1, sizeof *c);
    if (!c) { [self openInMac:url bundle:@""]; return; }
    char err[256];
    if (wl_config_load(c, support, err, sizeof err)) NSLog(@"[WSM Link Router] link-rules.json ignored: %s", err);
    if (c->warnings[0]) NSLog(@"[WSM Link Router] link-rules.json: %s", c->warnings);
    int64_t now = wsm_now_ms();
    int guard = 0;
    size_t n = strlen(s) + 1;
    char *key = (char *)malloc(n);
    if (key && wl_loop_key(s, key, n) == 0) guard = wl_guard_check(support, key, now, c->loop_guard_seconds);
    free(key);
    int64_t age = wsm_host_seen_age_ms(support, now);
    wl_decision d;
    wl_decide(c, s, guard, age >= 0 && age <= WSM_HOST_SEEN_FRESH_MS, &d);
    wl_config_free(c);
    free(c);
    NSString *scheme = url.scheme.lowercaseString ?: @"?";
    if (d.target == WL_TO_WINDOWS) {
        if (wsm_link_queue(support, s) == 0) {
            NSLog(@"[WSM Link Router] %@ link -> Windows (%s)", scheme, d.reason);
            return;
        }
        NSLog(@"[WSM Link Router] could not queue the link for Windows; opening it in the Mac");
    }
    NSLog(@"[WSM Link Router] %@ link -> Mac %s (%s)", scheme, d.bundle[0] ? d.bundle : "default app", d.reason);
    [self openInMac:url bundle:[NSString stringWithUTF8String:d.bundle] ?: @""];
}

// Opens url with the given app, or with the first app that can open it that is not this router.
- (void)openInMac:(NSURL *)url bundle:(NSString *)bundle {
    NSWorkspace *ws = NSWorkspace.sharedWorkspace;
    NSString *me = NSBundle.mainBundle.bundleIdentifier ?: @WL_SELF_BUNDLE;
    NSURL *appURL = nil;
    if (bundle.length && [bundle caseInsensitiveCompare:me] != NSOrderedSame)
        appURL = [ws URLForApplicationWithBundleIdentifier:bundle];
    if (!appURL) {
        NSArray<NSURL *> *apps = [ws URLsForApplicationsToOpenURL:url];
        // http and file links: prefer Safari when the configured app is missing.
        NSURL *safari = [ws URLForApplicationWithBundleIdentifier:@"com.apple.Safari"];
        BOOL web = [@[@"http", @"https", @"file"] containsObject:(url.scheme.lowercaseString ?: @"")];
        if (web && safari) appURL = safari;
        for (NSURL *a in apps) {
            if (appURL) break;
            NSString *bid = [NSBundle bundleWithURL:a].bundleIdentifier;
            if (bid && [bid caseInsensitiveCompare:me] != NSOrderedSame) appURL = a;
        }
    }
    if (!appURL) { NSLog(@"[WSM Link Router] no Mac app can open %@ links", url.scheme); return; }
    NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.activates = YES;
    [ws openURLs:@[url] withApplicationAtURL:appURL configuration:cfg
        completionHandler:^(NSRunningApplication *running, NSError *error) {
            if (error) NSLog(@"[WSM Link Router] open failed: %@", error.localizedDescription);
        }];
}

@end

// ---------------------------------------------------------------------------------------------
// Command-line mode, used by install-link-router.sh (no third-party tool such as duti needed):
//   WSMLinkRouter --get-handler <scheme>            print the default app's bundle id ("" if none)
//   WSMLinkRouter --set-handler <scheme> <bundle>   LSSetDefaultHandlerForURLScheme
//   WSMLinkRouter --get-role <uti>                  default viewer for a content type
//   WSMLinkRouter --set-role <uti> <bundle>         LSSetDefaultRoleHandlerForContentType (viewer)
//   WSMLinkRouter --write-ls-plist <bundle> <scheme|uti>...
//       writes the same choices straight into the LaunchServices preferences instead (no
//       confirmation dialog; takes effect after lsd restarts or at the next login: meant for first
//       boot, before anyone logs in). See docs/link-router.md.
// The LaunchServices calls are deprecated since macOS 12 but still work in macOS 26; their
// replacement (NSWorkspace setDefaultApplicationAtURL:) is asynchronous and shows the same dialog.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int valid_arg(const char *s) {
    if (!s || !*s || strlen(s) > 255) return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '+'))
            return 0;
    return 1;
}

static int write_ls_plist(NSString *bundle, NSArray<NSString *> *items) {
    NSURL *url = [[NSFileManager.defaultManager URLForDirectory:NSLibraryDirectory inDomain:NSUserDomainMask
        appropriateForURL:nil create:NO error:nil]
        URLByAppendingPathComponent:@"Preferences/com.apple.LaunchServices/com.apple.launchservices.secure.plist"];
    NSMutableDictionary *root = [[NSDictionary dictionaryWithContentsOfURL:url error:nil] mutableCopy] ?: [NSMutableDictionary new];
    NSArray *old = [root[@"LSHandlers"] isKindOfClass:NSArray.class] ? root[@"LSHandlers"] : @[];
    NSMutableArray *handlers = [NSMutableArray new];
    for (NSDictionary *h in old) {
        if (![h isKindOfClass:NSDictionary.class]) continue;
        NSString *sch = h[@"LSHandlerURLScheme"], *ct = h[@"LSHandlerContentType"];
        BOOL replaced = NO;
        for (NSString *it in items) {
            BOOL uti = [it containsString:@"."];
            if ((!uti && [sch isKindOfClass:NSString.class] && [sch caseInsensitiveCompare:it] == NSOrderedSame) ||
                (uti && [ct isKindOfClass:NSString.class] && [ct caseInsensitiveCompare:it] == NSOrderedSame)) replaced = YES;
        }
        if (!replaced) [handlers addObject:h];
    }
    for (NSString *it in items) {
        if ([it containsString:@"."])
            [handlers addObject:@{ @"LSHandlerContentType": it, @"LSHandlerRoleViewer": bundle,
                                   @"LSHandlerPreferredVersions": @{ @"LSHandlerRoleViewer": @"-" } }];
        else
            [handlers addObject:@{ @"LSHandlerURLScheme": it.lowercaseString, @"LSHandlerRoleAll": bundle,
                                   @"LSHandlerPreferredVersions": @{ @"LSHandlerRoleAll": @"-" } }];
    }
    root[@"LSHandlers"] = handlers;
    [NSFileManager.defaultManager createDirectoryAtURL:url.URLByDeletingLastPathComponent
        withIntermediateDirectories:YES attributes:nil error:nil];
    NSError *e = nil;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:root format:NSPropertyListBinaryFormat_v1_0
        options:0 error:&e];
    if (!data || ![data writeToURL:url options:NSDataWritingAtomic error:&e]) {
        fprintf(stderr, "cannot write %s: %s\n", url.path.UTF8String, e.localizedDescription.UTF8String);
        return 1;
    }
    printf("%s\n", url.path.UTF8String);
    return 0;
}

static int cli(int argc, const char **argv) {
    const char *op = argv[1];
    for (int i = 2; i < argc; i++) if (!valid_arg(argv[i])) { fprintf(stderr, "bad argument: %s\n", argv[i]); return 2; }
    if (!strcmp(op, "--get-handler") && argc == 3) {
        CFStringRef h = LSCopyDefaultHandlerForURLScheme((__bridge CFStringRef)@(argv[2]));
        printf("%s\n", h ? ((__bridge NSString *)h).UTF8String : "");
        if (h) CFRelease(h);
        return 0;
    }
    if (!strcmp(op, "--set-handler") && argc == 4) {
        OSStatus st = LSSetDefaultHandlerForURLScheme((__bridge CFStringRef)@(argv[2]), (__bridge CFStringRef)@(argv[3]));
        if (st) fprintf(stderr, "LSSetDefaultHandlerForURLScheme(%s): %d\n", argv[2], (int)st);
        return st ? 1 : 0;
    }
    if (!strcmp(op, "--get-role") && argc == 3) {
        CFStringRef h = LSCopyDefaultRoleHandlerForContentType((__bridge CFStringRef)@(argv[2]), kLSRolesViewer);
        printf("%s\n", h ? ((__bridge NSString *)h).UTF8String : "");
        if (h) CFRelease(h);
        return 0;
    }
    if (!strcmp(op, "--set-role") && argc == 4) {
        OSStatus st = LSSetDefaultRoleHandlerForContentType((__bridge CFStringRef)@(argv[2]), kLSRolesViewer,
                                                            (__bridge CFStringRef)@(argv[3]));
        if (st) fprintf(stderr, "LSSetDefaultRoleHandlerForContentType(%s): %d\n", argv[2], (int)st);
        return st ? 1 : 0;
    }
    if (!strcmp(op, "--write-ls-plist") && argc >= 4) {
        NSMutableArray *items = [NSMutableArray new];
        for (int i = 3; i < argc; i++) [items addObject:@(argv[i])];
        return write_ls_plist(@(argv[2]), items);
    }
    fprintf(stderr, "usage: WSMLinkRouter --get-handler <scheme> | --set-handler <scheme> <bundle> | "
                    "--get-role <uti> | --set-role <uti> <bundle> | --write-ls-plist <bundle> <scheme|uti>...\n");
    return 2;
}
#pragma clang diagnostic pop

int main(int argc, const char *argv[]) {
    // LaunchServices passes -psn_... on old systems; only our own --options select the CLI.
    if (argc >= 2 && !strncmp(argv[1], "--", 2)) {
        @autoreleasepool { return cli(argc, argv); }
    }
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        WSMLinkRouter *delegate = [WSMLinkRouter new];
        app.delegate = delegate;
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [app run];
    }
    return 0;
}
