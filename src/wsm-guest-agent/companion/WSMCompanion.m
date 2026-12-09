// WSM Companion: the Mac-side menu-bar app (docs/companion.md).
//
//   * Shows the Windows host's open windows and Start-menu apps, from the host->guest W snapshot that
//     `wsm-guest-agent pump` stores in <support>/host-windows.json. Choosing one queues a guest->host
//     L line; the host checks it against its own allowlist (registered apps / listed windows / files
//     under the shared drives) before it does anything.
//   * Opens the Windows folders (Documents, Downloads, Desktop, the drives) from the ~/Windows share in
//     Finder; with Option held, on Windows instead.
//   * "Open on Windows": a Finder Service (Info.plist NSServices) and a menu item with an open panel.
//     Same code path as `wsmg open-on-windows <path>` (wsm_open_on_windows in common/wsm_apps.c).
//   * A status panel: host, WSM version, VM state and resources, guest payload version.
//
// No Accessibility or other TCC grant is needed. It never runs anything itself: every request goes to
// the host as data, and the host decides.
//
// Build: build-companion.sh (clang -fobjc-arc, Cocoa). Runs as the LaunchAgent com.wsm.companion.
#import <Cocoa/Cocoa.h>
#include "common/wsm_apps.h"
#include "common/wsm_outbox.h"
#include <stdlib.h>
#include <string.h>

static const NSUInteger kMaxWindowItems = 40;
static const NSUInteger kMaxTitle = 70;
static const int64_t kHostStaleMs = 60 * 1000;   // pump has not run for a minute: host not connected

static NSString *Clip(NSString *s) {
    if (![s isKindOfClass:[NSString class]]) return @"";
    if (s.length <= kMaxTitle) return s;
    NSRange r = [s rangeOfComposedCharacterSequencesForRange:NSMakeRange(0, kMaxTitle - 1)];
    return [[s substringWithRange:r] stringByAppendingString:@"…"];
}

static NSString *Str(NSDictionary *d, NSString *k) {
    id v = [d isKindOfClass:[NSDictionary class]] ? d[k] : nil;
    return [v isKindOfClass:[NSString class]] ? v : @"";
}

static long long Num(NSDictionary *d, NSString *k) {
    id v = [d isKindOfClass:[NSDictionary class]] ? d[k] : nil;
    return [v isKindOfClass:[NSNumber class]] ? [v longLongValue] : 0;
}

static NSString *Mb(long long mb) {
    if (mb <= 0) return @"?";
    if (mb >= 1024) return [NSString stringWithFormat:@"%.1f GB", mb / 1024.0];
    return [NSString stringWithFormat:@"%lld MB", mb];
}

@interface WSMCompanion : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem *item;
@property(strong) NSMenu *menu;
@property(strong) NSPanel *statusPanel;
@property(strong) NSTextField *statusText;
@property(strong) NSTimer *timer;
@property(copy) NSString *support;
@end

@implementation WSMCompanion

- (void)applicationDidFinishLaunching:(NSNotification *)n {
    (void)n;
    char sup[1024];
    if (wsm_support_dir(sup, sizeof sup) != 0 || wsm_outbox_prepare(sup) != 0) {
        fprintf(stderr, "WSM Companion: no support directory (HOME not set?)\n");
        [NSApp terminate:nil];
        return;
    }
    self.support = [NSString stringWithUTF8String:sup];
    self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSImage *img = nil;
    if (@available(macOS 11.0, *)) img = [NSImage imageWithSystemSymbolName:@"pc" accessibilityDescription:@"WSM Companion"];
    if (img) { img.template = YES; self.item.button.image = img; }
    else self.item.button.title = @"WSM";
    self.menu = [[NSMenu alloc] initWithTitle:@"WSM"];
    self.menu.delegate = self;
    self.menu.autoenablesItems = NO;
    self.item.menu = self.menu;
    [NSApp setServicesProvider:self];
    NSRegisterServicesProvider(self, @"WSM Companion");   // the NSPortName in Info.plist
    NSUpdateDynamicServices();
    self.timer = [NSTimer scheduledTimerWithTimeInterval:5.0 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [self tick:nil];
}

// ------------------------------------------------------------------ state

- (NSDictionary *)snapshot {
    NSString *p = [self.support stringByAppendingPathComponent:@"host-windows.json"];
    NSData *d = [NSData dataWithContentsOfFile:p];
    if (!d) return nil;
    id j = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
    if (![j isKindOfClass:[NSDictionary class]] || Num(j, @"v") != 1) return nil;
    return j;
}

- (int64_t)hostAgeMs {
    return wsm_host_seen_age_ms(self.support.fileSystemRepresentation, wsm_now_ms());
}

- (BOOL)connected {
    int64_t a = [self hostAgeMs];
    return a >= 0 && a < kHostStaleMs;
}

- (NSString *)sharedRoot {
    char r[1024];
    if (wsm_shared_root(r, sizeof r) != 0) return nil;
    return [NSString stringWithUTF8String:r];
}

- (NSString *)payloadVersion {
    NSString *m = [NSHomeDirectory() stringByAppendingPathComponent:
                   @"Library/Application Support/WSM/guest/current/guest-manifest.json"];
    NSData *d = [NSData dataWithContentsOfFile:m];
    id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    NSString *v = Str(j, @"version");
    return v.length ? v : @"not installed";
}

- (void)tick:(NSTimer *)t {
    (void)t;
    BOOL on = [self connected];
    self.item.button.appearsDisabled = !on;
    NSString *host = Str([self snapshot][@"host"], @"name");
    self.item.button.toolTip = on ? [NSString stringWithFormat:@"WSM Companion: connected to %@", host.length ? host : @"Windows"]
                                  : @"WSM Companion: Windows host not connected";
    if (self.statusPanel.isVisible) [self refreshStatus];
}

// ------------------------------------------------------------------ menu

- (NSMenuItem *)header:(NSString *)title {
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    m.enabled = NO;
    return m;
}

- (NSMenuItem *)launchItem:(NSString *)title kind:(NSString *)kind target:(NSString *)target {
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:Clip(title) action:@selector(launch:) keyEquivalent:@""];
    m.target = self;
    m.representedObject = @[kind, target];
    m.toolTip = title;
    return m;
}

- (void)addFolder:(NSString *)title path:(NSString *)path to:(NSMenu *)menu {
    BOOL dir = NO;
    BOOL ok = path.length && [[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&dir] && dir;
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:@selector(openFolder:) keyEquivalent:@""];
    m.target = self;
    m.representedObject = path ?: @"";
    m.enabled = ok;
    m.toolTip = path;
    [menu addItem:m];
    // Option held: the same folder, opened by Explorer on the Windows side.
    NSMenuItem *alt = [[NSMenuItem alloc] initWithTitle:[title stringByAppendingString:@" (on Windows)"]
                                                 action:@selector(launch:) keyEquivalent:@""];
    alt.target = self;
    alt.representedObject = @[@"folder", path ?: @""];
    alt.alternate = YES;
    alt.keyEquivalentModifierMask = NSEventModifierFlagOption;
    alt.enabled = ok && [self connected];
    [menu addItem:alt];
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    [menu removeAllItems];
    NSDictionary *s = [self snapshot];
    BOOL on = [self connected];
    NSDictionary *host = [s[@"host"] isKindOfClass:[NSDictionary class]] ? s[@"host"] : @{};
    NSString *hn = Str(host, @"name");
    [menu addItem:[self header:on ? [NSString stringWithFormat:@"Windows: %@", hn.length ? hn : @"connected"]
                                   : @"Windows host not connected"]];

    NSArray *apps = [s[@"apps"] isKindOfClass:[NSArray class]] ? s[@"apps"] : @[];
    NSArray *wins = [s[@"windows"] isKindOfClass:[NSArray class]] ? s[@"windows"] : @[];
    NSMutableDictionary *names = [NSMutableDictionary dictionary];
    for (NSDictionary *a in apps) if (Str(a, @"id").length) names[Str(a, @"id")] = Str(a, @"name");

    if (wins.count) {
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:[self header:@"Open on Windows"]];
        NSUInteger k = 0;
        for (NSDictionary *w in wins) {
            if (k++ >= kMaxWindowItems) break;
            NSString *id_ = Str(w, @"id"), *t = Str(w, @"title"), *an = names[Str(w, @"app")] ?: @"";
            if (!id_.length) continue;
            NSString *label = t.length ? t : an;
            if (an.length && t.length && ![t containsString:an]) label = [NSString stringWithFormat:@"%@ — %@", t, an];
            NSMenuItem *m = [self launchItem:label kind:@"window" target:id_];
            m.indentationLevel = 1;
            m.enabled = on;
            [menu addItem:m];
        }
        if (wins.count > kMaxWindowItems)
            [menu addItem:[self header:[NSString stringWithFormat:@"   and %lu more", (unsigned long)(wins.count - kMaxWindowItems)]]];
    }

    if (apps.count) {
        NSMenu *sub = [[NSMenu alloc] initWithTitle:@"Windows Apps"];
        sub.autoenablesItems = NO;
        NSArray *sorted = [apps sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
            return [Str(a, @"name") localizedCaseInsensitiveCompare:Str(b, @"name")];
        }];
        for (NSDictionary *a in sorted) {
            if (!Str(a, @"id").length || !Str(a, @"name").length) continue;
            NSMenuItem *m = [self launchItem:Str(a, @"name") kind:@"app" target:Str(a, @"id")];
            m.state = [a[@"running"] boolValue] ? NSControlStateValueOn : NSControlStateValueOff;
            m.enabled = on;
            [sub addItem:m];
        }
        NSMenuItem *top = [[NSMenuItem alloc] initWithTitle:@"Windows Apps" action:nil keyEquivalent:@""];
        top.submenu = sub;
        [menu addItem:[NSMenuItem separatorItem]];
        [menu addItem:top];
    }

    // Folders: the known folders the host named, then the drives found under the share.
    NSDictionary *f = [s[@"folders"] isKindOfClass:[NSDictionary class]] ? s[@"folders"] : @{};
    NSMenu *fm = [[NSMenu alloc] initWithTitle:@"Windows Folders"];
    fm.autoenablesItems = NO;
    [self addFolder:@"Documents" path:Str(f, @"documents") to:fm];
    [self addFolder:@"Downloads" path:Str(f, @"downloads") to:fm];
    [self addFolder:@"Desktop" path:Str(f, @"desktop") to:fm];
    [self addFolder:@"From Mac" path:Str(f, @"mac_outbox") to:fm];
    NSString *root = [self sharedRoot];
    NSArray *drives = root ? [[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:nil] : nil;
    BOOL first = YES;
    for (NSString *d in [drives sortedArrayUsingSelector:@selector(compare:)]) {
        if (d.length != 1 || ![[NSCharacterSet letterCharacterSet] characterIsMember:[d characterAtIndex:0]]) continue;
        if (first) { [fm addItem:[NSMenuItem separatorItem]]; first = NO; }
        [self addFolder:[NSString stringWithFormat:@"Drive %@:", d.uppercaseString]
                   path:[root stringByAppendingPathComponent:d] to:fm];
    }
    NSMenuItem *ft = [[NSMenuItem alloc] initWithTitle:@"Windows Folders" action:nil keyEquivalent:@""];
    ft.submenu = fm;
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItem:ft];

    NSMenuItem *open = [[NSMenuItem alloc] initWithTitle:@"Open on Windows…" action:@selector(chooseAndOpen:) keyEquivalent:@""];
    open.target = self;
    open.enabled = on;
    [menu addItem:open];

    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *st = [[NSMenuItem alloc] initWithTitle:@"Status…" action:@selector(showStatus:) keyEquivalent:@""];
    st.target = self;
    [menu addItem:st];
    NSMenuItem *q = [[NSMenuItem alloc] initWithTitle:@"Quit WSM Companion" action:@selector(terminate:) keyEquivalent:@"q"];
    q.target = NSApp;
    [menu addItem:q];
}

// ------------------------------------------------------------------ actions

- (void)fail:(NSString *)what reason:(const char *)err {
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = what;
    a.informativeText = (err && *err) ? [NSString stringWithUTF8String:err] : @"unknown error";
    [NSApp activateIgnoringOtherApps:YES];
    [a runModal];
}

- (void)launch:(NSMenuItem *)sender {
    NSArray *ro = sender.representedObject;
    if (![ro isKindOfClass:[NSArray class]] || ro.count != 2) return;
    char err[200] = "";
    if (wsm_launch_put(self.support.fileSystemRepresentation, [ro[0] UTF8String], [ro[1] UTF8String], wsm_now_ms(),
                       err, sizeof err) != 0)
        [self fail:@"Could not send this to Windows" reason:err];
}

- (void)openFolder:(NSMenuItem *)sender {
    NSString *p = sender.representedObject;
    if ([p isKindOfClass:[NSString class]] && p.length) [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:p]];
}

- (BOOL)openPathOnWindows:(NSString *)path error:(NSString **)why {
    char err[200] = "";
    if (wsm_open_on_windows(self.support.fileSystemRepresentation, path.fileSystemRepresentation, wsm_now_ms(),
                            err, sizeof err) == 0) return YES;
    if (why) *why = [NSString stringWithFormat:@"%@: %s", path.lastPathComponent, err];
    return NO;
}

- (void)chooseAndOpen:(id)sender {
    (void)sender;
    NSOpenPanel *p = [NSOpenPanel openPanel];
    p.canChooseFiles = YES;
    p.canChooseDirectories = YES;
    p.allowsMultipleSelection = YES;
    p.prompt = @"Open on Windows";
    [NSApp activateIgnoringOtherApps:YES];
    if ([p runModal] != NSModalResponseOK) return;
    for (NSURL *u in p.URLs) {
        NSString *why = nil;
        if (![self openPathOnWindows:u.path error:&why]) { [self fail:@"Could not open on Windows" reason:why.UTF8String]; break; }
    }
}

// Finder > Services > Open on Windows (Info.plist NSServices, NSMessage openOnWindows).
- (void)openOnWindows:(NSPasteboard *)pb userData:(NSString *)userData error:(NSString *__autoreleasing *)error {
    (void)userData;
    NSArray *urls = [pb readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (!urls.count) { if (error) *error = @"No files were given."; return; }
    if (![self connected]) { if (error) *error = @"The Windows host is not connected."; return; }
    NSUInteger n = 0;
    for (NSURL *u in urls) {
        if (n++ >= 20) { if (error) *error = @"Only the first 20 items were sent."; return; }
        NSString *why = nil;
        if (![self openPathOnWindows:u.path error:&why]) { if (error) *error = why; return; }
    }
}

// ------------------------------------------------------------------ status panel

- (NSString *)statusString {
    NSDictionary *s = [self snapshot];
    NSDictionary *h = [s[@"host"] isKindOfClass:[NSDictionary class]] ? s[@"host"] : @{};
    NSProcessInfo *pi = [NSProcessInfo processInfo];
    int64_t age = [self hostAgeMs];
    double load[3] = {0, 0, 0};
    int nl = getloadavg(load, 3);
    NSDictionary *fs = [[NSFileManager defaultManager] attributesOfFileSystemForPath:@"/" error:nil];
    long long freeMb = [fs[NSFileSystemFreeSize] longLongValue] / (1024 * 1024);
    long long totalMb = [fs[NSFileSystemSize] longLongValue] / (1024 * 1024);
    NSMutableString *o = [NSMutableString string];
    [o appendFormat:@"Windows host:   %@\n", Str(h, @"name").length ? Str(h, @"name") : @"(unknown)"];
    [o appendFormat:@"Connection:     %@\n", age < 0 ? @"never connected"
                                           : age < kHostStaleMs ? @"connected"
                                           : [NSString stringWithFormat:@"last seen %lld s ago", (long long)(age / 1000)]];
    [o appendFormat:@"WSM version:    %@\n", Str(h, @"wsm_version").length ? Str(h, @"wsm_version") : @"?"];
    [o appendFormat:@"VM state:       %@\n", Str(h, @"vm_state").length ? Str(h, @"vm_state") : @"?"];
    [o appendFormat:@"Host:           %lld CPUs, %@ RAM\n", Num(h, @"cpus"), Mb(Num(h, @"ram_mb"))];
    [o appendFormat:@"VM (host view): %lld CPUs, %@ RAM\n", Num(h, @"guest_cpus"), Mb(Num(h, @"guest_ram_mb"))];
    [o appendString:@"\n"];
    [o appendFormat:@"macOS:          %@\n", pi.operatingSystemVersionString];
    [o appendFormat:@"This Mac:       %lu CPUs, %@ RAM\n", (unsigned long)pi.activeProcessorCount,
                    Mb((long long)(pi.physicalMemory / (1024 * 1024)))];
    if (nl == 3) [o appendFormat:@"Load:           %.2f %.2f %.2f\n", load[0], load[1], load[2]];
    if (totalMb > 0) [o appendFormat:@"Disk:           %@ free of %@\n", Mb(freeMb), Mb(totalMb)];
    [o appendFormat:@"Uptime:         %.0f min\n", pi.systemUptime / 60.0];
    [o appendFormat:@"Guest payload:  %@\n", [self payloadVersion]];
    if ([s[@"truncated"] boolValue]) [o appendString:@"\n(The Windows list was too long and was cut.)\n"];
    return o;
}

- (void)refreshStatus {
    self.statusText.stringValue = [self statusString];
}

- (void)showStatus:(id)sender {
    (void)sender;
    if (!self.statusPanel) {
        NSRect r = NSMakeRect(0, 0, 440, 320);
        self.statusPanel = [[NSPanel alloc] initWithContentRect:r
                                                      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                        backing:NSBackingStoreBuffered defer:NO];
        self.statusPanel.title = @"WSM Status";
        self.statusPanel.releasedWhenClosed = NO;
        self.statusText = [NSTextField wrappingLabelWithString:@""];
        self.statusText.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
        self.statusText.selectable = YES;
        self.statusText.frame = NSInsetRect(r, 16, 16);
        self.statusText.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [self.statusPanel.contentView addSubview:self.statusText];
        [self.statusPanel center];
    }
    [self refreshStatus];
    [NSApp activateIgnoringOtherApps:YES];
    [self.statusPanel makeKeyAndOrderFront:nil];
}

@end

int main(int argc, const char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        WSMCompanion *d = [[WSMCompanion alloc] init];
        app.delegate = d;
        [app run];
    }
    return 0;
}
