// wsm_notify: Mac notifications -> Windows toasts (guest side).
//
// A LaunchAgent (com.wsm.notify, Aqua session) that polls usernoted's database through the pure C
// tap (wsm_notify_tap.c) and queues one `N <base64(json)>` line per new notification in the WSM
// outbox, which `wsm-guest-agent bridge` relays to the Windows host. Nothing happens unless the
// switch file ~/Library/Application Support/WSM/notifications starts with "on".
//
// Build (guest, Command Line Tools):  sh build-notify.sh   (or see the Makefile one directory up)
//
// Usage:
//   wsm_notify run [--db <path>] [--interval <ms>]   the LaunchAgent loop (default command)
//   wsm_notify check [--db <path>]                    can the database be read? exit 0 yes, 3 no
//   wsm_notify once [--print] [--from-now]            one polling step; --print writes the lines to
//                                                     stdout instead of the outbox (dry run)
//   wsm_notify dump [<rec_id>]                        decoded plist of one record (newest by default),
//                                                     to verify the record format on a new macOS
//
// Permissions: reading the database needs Full Disk Access for this binary (macOS 15+ keeps it in
// a TCC-protected group container). See docs/unattended-grants.md. Without it, `check` exits 3 and
// `run` retries with backoff, logging the reason once.

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#include "wsm_notify_tap.h"
#include "../common/wsm_outbox.h"
#include <signal.h>
#include <string.h>
#include <unistd.h>

static NSMutableDictionary<NSString *, NSString *> *g_names, *g_icons;

static NSURL *app_url(const char *bundle) {
    return [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@(bundle)];
}

static char *hook_app_name(void *ctx, const char *bundle) {
    (void)ctx;
    @autoreleasepool {
        NSString *key = @(bundle), *name = g_names[key];
        if (!name) {
            NSURL *u = app_url(bundle);
            NSBundle *b = u ? [NSBundle bundleWithURL:u] : nil;
            name = [b objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: [b objectForInfoDictionaryKey:@"CFBundleName"];
            if (!name && u) name = [[NSFileManager defaultManager] displayNameAtPath:u.path].stringByDeletingPathExtension;
            g_names[key] = name ?: @"";
        }
        return name.length ? strdup(name.UTF8String) : NULL;
    }
}

// 64x64 PNG of the app's icon, cached per bundle id (the host shows it as the toast's app logo).
static char *hook_icon(void *ctx, const char *bundle) {
    (void)ctx;
    @autoreleasepool {
        NSString *key = @(bundle), *b64 = g_icons[key];
        if (!b64) {
            b64 = @"";
            NSURL *u = app_url(bundle);
            if (u) {
                NSImage *icon = [[NSWorkspace sharedWorkspace] iconForFile:u.path];
                NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:64 pixelsHigh:64
                    bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
                    bytesPerRow:0 bitsPerPixel:0];
                if (icon && rep) {
                    [NSGraphicsContext saveGraphicsState];
                    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
                    [icon drawInRect:NSMakeRect(0, 0, 64, 64) fromRect:NSZeroRect operation:NSCompositingOperationCopy fraction:1.0];
                    [NSGraphicsContext restoreGraphicsState];
                    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                    if (png.length && png.length < 256 * 1024) b64 = [png base64EncodedStringWithOptions:0];
                }
            }
            g_icons[key] = b64;
        }
        return b64.length ? strdup(b64.UTF8String) : NULL;
    }
}

static void print_line(void *ctx, const char *line) { (void)ctx; printf("%s\n", line); fflush(stdout); }

static volatile sig_atomic_t g_stop;
static void on_term(int sig) { (void)sig; g_stop = 1; }

static int usage(void) {
    fprintf(stderr, "usage: wsm-agent notify [run|check|once [--print] [--from-now]|dump [rec_id]] [--db <path>] [--interval <ms>]\n");
    return 2;
}

int notify_main(int argc, const char *argv[]) {
    @autoreleasepool {
        const char *cmd = "run", *db = NULL;
        int print = 0, from_now = 0, interval = 1000;
        long long dump_id = -1;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) db = argv[++i];
            else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--print")) print = 1;
            else if (!strcmp(argv[i], "--from-now")) from_now = 1;
            else if (i == 1 && argv[i][0] != '-') cmd = argv[i];
            else if (!strcmp(cmd, "dump") && argv[i][0] != '-') dump_id = atoll(argv[i]);
            else return usage();
        }
        if (interval < 200) interval = 200;
        if (interval > 60000) interval = 60000;
        char support[1024];
        if (wsm_support_dir(support, sizeof support) != 0) { fprintf(stderr, "wsm_notify: HOME is not set\n"); return 2; }
        g_names = [NSMutableDictionary dictionary];
        g_icons = [NSMutableDictionary dictionary];
        wn_hooks hooks = { hook_app_name, hook_icon, NULL, print ? print_line : NULL };
        wn_tap *t = wn_tap_new(db, support, &hooks);
        if (!t) { fprintf(stderr, "wsm_notify: no database path\n"); return 2; }
        if (from_now) wn_tap_skip_history(t);

        if (!strcmp(cmd, "check")) {
            char *out = NULL;
            int rc = wn_tap_dump(t, -1, &out);
            // An empty database is readable too: dump fails only on open/schema errors then.
            if (rc != 0 && wn_tap_error(t)[0]) { printf("db=denied %s\n", wn_tap_error(t)); wn_tap_free(t); return 3; }
            printf("db=ok\n");
            free(out); wn_tap_free(t);
            return 0;
        }
        if (!strcmp(cmd, "dump")) {
            char *out = NULL;
            int rc = wn_tap_dump(t, dump_id, &out);
            if (rc == 0) printf("%s\n", out);
            else fprintf(stderr, "wsm_notify: %s\n", wn_tap_error(t)[0] ? wn_tap_error(t) : "no such record");
            free(out); wn_tap_free(t);
            return rc == 0 ? 0 : 3;
        }
        if (!strcmp(cmd, "once")) {
            int n = wn_tap_poll(t, wsm_now_ms());
            if (n < 0) fprintf(stderr, "wsm_notify: %s\n", wn_tap_error(t));
            else fprintf(stderr, "wsm_notify: %d line(s) %s\n", n, print ? "printed" : "queued");
            wn_tap_free(t);
            return n < 0 ? 3 : 0;
        }
        if (strcmp(cmd, "run") != 0) return usage();

        signal(SIGTERM, on_term);
        signal(SIGINT, on_term);
        int backoff = interval;
        char last_err[256] = "";
        fprintf(stderr, "wsm_notify: running (db %s)\n", db ? db : "default");
        while (!g_stop) {
            @autoreleasepool {
                int n = wn_tap_poll(t, wsm_now_ms());
                if (n < 0) {
                    if (strcmp(last_err, wn_tap_error(t)) != 0) {      // log each new reason once
                        snprintf(last_err, sizeof last_err, "%s", wn_tap_error(t));
                        fprintf(stderr, "wsm_notify: %s\n", last_err);
                    }
                    backoff = backoff * 2 > 60000 ? 60000 : backoff * 2;
                } else {
                    if (last_err[0]) { fprintf(stderr, "wsm_notify: database readable again\n"); last_err[0] = 0; }
                    backoff = interval;
                    if (n > 0) fprintf(stderr, "wsm_notify: %d notification(s) queued\n", n);
                }
            }
            for (int slept = 0; slept < backoff && !g_stop; slept += 100) usleep(100 * 1000);
        }
        wn_tap_free(t);
    }
    return 0;
}
