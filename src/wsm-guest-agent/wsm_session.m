// wsm_session: list / switch macOS login sessions (fast user switching) from a root or user shell.
// macOS 26 no longer ships CGSession, so this resolves the SkyLight session calls it used.
//
//   wsm_session list                 JSON-ish lines: uid, session id, onConsole, loginDone, name
//   wsm_session console              uid that owns the console session ("-1" = login window / none)
//   wsm_session switch <uid>         bring the logged-in session of <uid> to the console
//   wsm_session loginwindow          show the login window (all sessions keep running)
//
// Exit codes: 0 ok, 2 usage, 3 SkyLight symbol missing, 4 no such session, 5 switch refused.
#import <Foundation/Foundation.h>
#import <dlfcn.h>

typedef CFArrayRef (*CopySessionListFn)(void);
typedef int (*SwitchToSessionIDFn)(int sessionID);

static void* sl(const char* name) {
    static void* h;
    if (!h) h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    return h ? dlsym(h, name) : NULL;
}

static NSArray* sessions(void) {
    CopySessionListFn f = (CopySessionListFn)sl("SLSCopySessionList");
    if (!f) return nil;
    CFArrayRef a = f();
    return a ? (__bridge_transfer NSArray*)a : @[];
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: wsm_session list|console|switch <uid>|loginwindow\n"); return 2; }
        NSString* cmd = [NSString stringWithUTF8String:argv[1]];
        NSArray* all = sessions();
        if (!all) { fprintf(stderr, "SLSCopySessionList not available\n"); return 3; }
        if ([cmd isEqualToString:@"list"]) {
            for (NSDictionary* s in all) {
                printf("uid=%s sid=%s console=%s logindone=%s name=%s\n",
                       [[s[@"kCGSSessionUserIDKey"] description] UTF8String] ?: "?",
                       [[s[@"kCGSSessionIDKey"] description] UTF8String] ?: "?",
                       [[s[@"kCGSSessionOnConsoleKey"] description] UTF8String] ?: "?",
                       [[s[@"kCGSessionLoginDoneKey"] description] UTF8String] ?: "?",
                       [[s[@"kCGSSessionUserNameKey"] description] UTF8String] ?: "?");
            }
            return 0;
        }
        if ([cmd isEqualToString:@"dump"]) { NSLog(@"%@", all); return 0; }
        if ([cmd isEqualToString:@"console"]) {
            for (NSDictionary* s in all) if ([s[@"kCGSSessionOnConsoleKey"] boolValue]) { printf("%s\n", [[s[@"kCGSSessionUserIDKey"] description] UTF8String]); return 0; }
            printf("-1\n"); return 0;
        }
        SwitchToSessionIDFn sw = (SwitchToSessionIDFn)sl("SLSSessionSwitchToSessionID");
        if (!sw) { fprintf(stderr, "SLSSessionSwitchToSessionID not available\n"); return 3; }
        NSNumber* target = nil;
        if ([cmd isEqualToString:@"switch"] && argc >= 3) {
            int uid = atoi(argv[2]);
            for (NSDictionary* s in all)
                if ([s[@"kCGSSessionUserIDKey"] intValue] == uid && [s[@"kCGSessionLoginDoneKey"] boolValue]) target = s[@"kCGSSessionIDKey"];
        } else if ([cmd isEqualToString:@"loginwindow"]) {
            for (NSDictionary* s in all) if (![s[@"kCGSessionLoginDoneKey"] boolValue]) target = s[@"kCGSSessionIDKey"];
        } else { fprintf(stderr, "usage: wsm_session list|console|switch <uid>|loginwindow\n"); return 2; }
        if (!target) { fprintf(stderr, "no such session\n"); return 4; }
        return sw([target intValue]) == 0 ? 0 : 5;
    }
}
