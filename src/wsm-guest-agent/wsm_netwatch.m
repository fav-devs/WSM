// wsm_netwatch: pushes the Mac's TCP listeners to the host as they appear and disappear (docs/networking.md,
// "Loopback ports"). Run as root over the host's SSH connection (sudo -n ~/bin/wsm_netwatch); it writes one line per
// change to stdout and exits when stdin closes (the SSH connection went away).
//
//   LISTEN <port> <4|6> <lo|any> <pid> <process name>     a socket started listening (also once per listener at start-up)
//   UNLISTEN <port> <4|6>                                  the last listener on that port and family went away
//   READY                                                  the start-up listing is complete
//
// How: the kernel's network-statistics channel (the one nettop reads) through NetworkStatistics.framework. The kernel
// tells us when a TCP socket is created and when it is destroyed, but not when it moves to LISTEN, so each new socket is
// looked at again at 20, 60, 150, 400, 1000, 2500 and 6000 ms (a bind+listen follows socket creation within microseconds to a few
// hundred ms); that is event-driven, no timer runs while nothing is happening. Private framework, looked up with dlsym:
// if it is missing or changed, this exits with "ERR ..." and the host falls back to one `lsof` listing.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <unistd.h>

typedef void *Ref;

static NSMutableDictionary<NSString *, NSNumber *> *g_ports;   // "port/fam" -> number of listening sources
static dispatch_queue_t g_q;

static void emit(NSString *line) { printf("%s\n", line.UTF8String); fflush(stdout); }

// One tracked kernel socket.
@interface Src : NSObject
@property BOOL listening, finished;
@property unsigned port;
@property int fam;
@end
@implementation Src
@end

static void listener_up(Src *s, BOOL lo, int pid, NSString *proc) {
    NSString *k = [NSString stringWithFormat:@"%u/%d", s.port, s.fam];
    const int n = g_ports[k].intValue;
    g_ports[k] = @(n + 1);
    if (n == 0) emit([NSString stringWithFormat:@"LISTEN %u %d %@ %d %@", s.port, s.fam, lo ? @"lo" : @"any", pid, proc ?: @"?"]);
}
static void listener_down(Src *s) {
    NSString *k = [NSString stringWithFormat:@"%u/%d", s.port, s.fam];
    const int n = g_ports[k].intValue - 1;
    if (n <= 0) { [g_ports removeObjectForKey:k]; emit([NSString stringWithFormat:@"UNLISTEN %u %d", s.port, s.fam]); }
    else g_ports[k] = @(n);
}

int netwatch_main(int argc, const char **argv) { (void)argc; (void)argv; @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    void *h = dlopen("/System/Library/PrivateFrameworks/NetworkStatistics.framework/NetworkStatistics", RTLD_NOW);
    Ref (*create)(CFAllocatorRef, dispatch_queue_t, void (^)(Ref)) = h ? dlsym(h, "NStatManagerCreate") : NULL;
    int (*addtcp)(Ref, uint64_t, uint64_t) = h ? dlsym(h, "NStatManagerAddAllTCPWithFilter") : NULL;
    void (*setdesc)(Ref, void (^)(CFDictionaryRef)) = h ? dlsym(h, "NStatSourceSetDescriptionBlock") : NULL;
    void (*setrem)(Ref, void (^)(void)) = h ? dlsym(h, "NStatSourceSetRemovedBlock") : NULL;
    void (*query)(Ref) = h ? dlsym(h, "NStatSourceQueryDescription") : NULL;
    if (!create || !addtcp || !setdesc || !setrem || !query) { emit(@"ERR NetworkStatistics.framework is not usable on this macOS"); return 3; }
    if (geteuid() != 0) { emit(@"ERR run as root (sudo -n)"); return 4; }

    g_ports = [NSMutableDictionary dictionary];
    g_q = dispatch_queue_create("wsm.netwatch", DISPATCH_QUEUE_SERIAL);
    Ref mgr = create(kCFAllocatorDefault, g_q, ^(Ref src) {
        Src *s = [Src new];
        setdesc(src, ^(CFDictionaryRef d) {
            NSDictionary *x = (__bridge NSDictionary *)d;
            NSString *state = x[@"TCPState"];
            if (s.finished) return;
            if ([state isEqual:@"Listen"]) {
                if (s.listening) return;
                NSData *loc = x[@"localAddress"];
                if (loc.length < 8) return;
                const uint8_t *b = loc.bytes;
                s.fam = b[1] == 30 ? 6 : 4;                           // AF_INET6 = 30, AF_INET = 2
                s.port = (unsigned)((b[2] << 8) | b[3]);
                BOOL lo;
                if (s.fam == 4) lo = loc.length >= 8 && b[4] == 127;   // 127.0.0.0/8
                else {
                    static const uint8_t v6lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
                    lo = loc.length >= 24 && memcmp(b + 8, v6lo, 16) == 0;
                }
                s.listening = YES;
                listener_up(s, lo, [x[@"processID"] intValue], x[@"processName"]);
            } else if (state && ![state isEqual:@"Closed"]) {
                s.finished = YES;                                     // connecting/established: never a listener
            }
        });
        setrem(src, ^{
            if (s.listening) { s.listening = NO; listener_down(s); }
            s.finished = YES;
        });
        query(src);
        static const int delays[] = {20, 60, 150, 400, 1000, 2500, 6000};
        for (int i = 0; i < 7; i++)
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delays[i] * NSEC_PER_MSEC), g_q, ^{ if (!s.finished && !s.listening) query(src); });
    });
    if (!mgr || addtcp(mgr, 0, 0) != 1) { emit(@"ERR could not subscribe to network statistics"); return 5; }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), g_q, ^{ emit(@"READY"); });

    // The host's SSH connection is our lifeline: stdin closes when it goes away.
    dispatch_source_t in = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(in, ^{ char b[256]; if (read(0, b, sizeof b) <= 0) _exit(0); });
    dispatch_resume(in);
    dispatch_main();
} }
