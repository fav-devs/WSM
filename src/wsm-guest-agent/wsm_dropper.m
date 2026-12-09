// wsm_dropper: drops files onto the window under a screen point, the way a user dragging them from Finder would.
//   wsm_dropper <x> <y> <file>...          x, y in runtime screen points (CG coordinates, origin top-left)
//
// UNTESTED: written without a Mac to run it on (the host side, tests/wsm_drop_target_tests.cpp, is tested). Not built or installed by
// the Makefile or the provisioning scripts yet. To try it by hand inside the runtime:
//   clang -O2 -fobjc-arc wsm_dropper.m -o wsm_dropper -framework AppKit -framework CoreGraphics
//   mkdir -p ~/Library/Caches/WSM && cp wsm_dropper ~/Library/Caches/WSM/
// The host then uses it automatically (window_streamer.cpp drop_files_at); without it a drop just opens the files.
//
// How: macOS has no API to deliver a file drop into another app's window. The only route is a real drag. This tool creates a tiny
// borderless window under the pointer, starts a drag session with the files from it (NSDraggingSession, needs a mouse-down in that
// window), and moves the pointer to the target with synthetic mouse events (CGEventPost) before releasing. Needs the Accessibility
// grant the WSM window helper already asks for, and a GUI session: the host runs it through `launchctl asuser`.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

@interface DropSource : NSView <NSDraggingSource>
@property(nonatomic, copy) NSArray<NSURL *> *urls;
@property(nonatomic) BOOL started;
@end

@implementation DropSource
- (NSDragOperation)draggingSession:(NSDraggingSession *)s sourceOperationMaskForDraggingContext:(NSDraggingContext)c { return NSDragOperationCopy; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { return YES; }
- (void)mouseDown:(NSEvent *)event {
    NSMutableArray<NSDraggingItem *> *items = [NSMutableArray array];
    NSInteger i = 0;
    for (NSURL *u in self.urls) {
        NSDraggingItem *it = [[NSDraggingItem alloc] initWithPasteboardWriter:u];
        it.draggingFrame = NSMakeRect(4 + 6 * i, 4 + 6 * i, 32, 32);
        it.imageComponentsProvider = nil;
        [items addObject:it];
        i++;
    }
    self.started = YES;
    [self beginDraggingSessionWithItems:items event:event source:self];
}
@end

static void post_mouse(CGEventType type, CGPoint p) {
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, kCGMouseButtonLeft);
    if (!e) return;
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}
static void pump(NSTimeInterval seconds) {
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while ([until timeIntervalSinceNow] > 0) {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01] inMode:NSDefaultRunLoopMode dequeue:YES];
        if (ev) [NSApp sendEvent:ev];
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 4) { fprintf(stderr, "usage: wsm_dropper <x> <y> <file>...\n"); return 2; }
        const double tx = atof(argv[1]), ty = atof(argv[2]);
        NSMutableArray<NSURL *> *urls = [NSMutableArray array];
        for (int i = 3; i < argc; i++) {
            NSString *path = [NSString stringWithUTF8String:argv[i]];
            if (![[NSFileManager defaultManager] fileExistsAtPath:path]) { fprintf(stderr, "no such file: %s\n", argv[i]); return 3; }
            [urls addObject:[NSURL fileURLWithPath:path]];
        }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        // The start point: 70 points left of the target (or right of it near the left edge), same height.
        const CGFloat screen_h = NSMaxY([[NSScreen screens] firstObject].frame);
        double sx = tx - 70; if (sx < 20) sx = tx + 70;
        const double sy = ty;
        NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(sx - 20, screen_h - sy - 20, 40, 40) styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered defer:NO];
        w.level = NSScreenSaverWindowLevel;
        w.backgroundColor = [NSColor colorWithWhite:0.2 alpha:0.01];   // nearly invisible but hit-testable
        w.opaque = NO; w.hasShadow = NO;
        DropSource *view = [[DropSource alloc] initWithFrame:NSMakeRect(0, 0, 40, 40)];
        view.urls = urls;
        w.contentView = view;
        [w orderFrontRegardless];
        pump(0.15);
        post_mouse(kCGEventMouseMoved, CGPointMake(sx, sy));
        pump(0.1);
        post_mouse(kCGEventLeftMouseDown, CGPointMake(sx, sy));
        pump(0.15);
        // Walk to the target in steps so the destination sees dragEntered / draggingUpdated.
        const int steps = 14;
        for (int i = 1; i <= steps; i++) {
            post_mouse(kCGEventLeftMouseDragged, CGPointMake(sx + (tx - sx) * i / steps, sy + (ty - sy) * i / steps));
            pump(0.03);
        }
        pump(0.25);                                                     // hover a moment: spring-loading, drop highlights
        post_mouse(kCGEventLeftMouseUp, CGPointMake(tx, ty));
        pump(0.5);
        if (!view.started) { fprintf(stderr, "the drag did not start (Accessibility not granted, or no GUI session)\n"); return 4; }
        [w orderOut:nil];
    }
    return 0;
}
