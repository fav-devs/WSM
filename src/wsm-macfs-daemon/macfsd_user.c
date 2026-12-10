/*
 * macfsd_user.c - who the daemon acts for, and whether macOS privacy control lets it: the console user
 * (SystemConfiguration), per-thread credentials for the workers (pthread_setugid_np), and the Full Disk Access probe.
 * macOS only.
 */
#include "macfsd.h"

#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

int macfsd_console_user(uint32_t *uid)
{
    uid_t u = 0;
    gid_t g = 0;
    char name[256];
    Boolean ok;
    CFStringRef s = SCDynamicStoreCopyConsoleUser(NULL, &u, &g);
    if (!s) return 0;                                         /* nobody logged in */
    ok = CFStringGetCString(s, name, sizeof(name), kCFStringEncodingUTF8);
    CFRelease(s);
    if (!ok || !name[0] || strcmp(name, "loginwindow") == 0 || u == 0) return 0;   /* login window, or root */
    *uid = (uint32_t)u;
    return 1;
}

/* The calling thread takes uid/gid for every later system call (permission checks as that user, files created owned by
 * them). The process stays root; a thread can do this once (it would have to revert first to change again), which is why
 * the daemon restarts its workers when the user changes. */
int macfsd_set_thread_user(uint32_t uid, uint32_t gid)
{
    if (uid == 0) return EPERM;                               /* never serve as root */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   /* deprecated but the only per-thread identity switch; see above */
    if (pthread_setugid_np((uid_t)uid, (gid_t)gid) != 0) return errno ? errno : EPERM;
#pragma clang diagnostic pop
    return 0;
}

/* Full Disk Access: the TCC database itself is protected by it. Must run on a thread without a per-thread identity
 * (root), i.e. the daemon's main thread. */
int macfsd_fda_probe(void)
{
    int fd = open(MACFSD_TCC_DB, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    if (errno == EPERM || errno == EACCES) return 0;
    return -1;
}
