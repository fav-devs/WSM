/*
 * macfsd_fsevents.c - one FSEventStream over the export roots, delivered on a private serial dispatch queue. The flags
 * are mapped to MACFSD_EVF_* and handed to the daemon's callback, which translates them (macfsd_translate_events).
 * macOS only.
 */
#include "macfsd.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>

#define LATENCY_S 0.05

struct macfsd_fsev {
    FSEventStreamRef stream;
    dispatch_queue_t q;
    macfsd_fsev_cb cb;
    void *ctx;
    int stopped;                     /* only touched on q */
};

static uint32_t map_flags(FSEventStreamEventFlags fl)
{
    uint32_t r = 0;
    if (fl & kFSEventStreamEventFlagMustScanSubDirs) r |= MACFSD_EVF_SUBTREE;
    if (fl & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped)) r |= MACFSD_EVF_DROPPED;
    if (fl & kFSEventStreamEventFlagRootChanged) r |= MACFSD_EVF_ROOT;
    if (fl & (kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) r |= MACFSD_EVF_MOUNT;
    if (fl & (kFSEventStreamEventFlagHistoryDone | kFSEventStreamEventFlagEventIdsWrapped)) r |= MACFSD_EVF_IGNORE;
    return r;
}

static void on_events(ConstFSEventStreamRef ref, void *info, size_t n, void *event_paths,
                      const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[])
{
    struct macfsd_fsev *f = info;
    const char *const *paths = (const char *const *)event_paths;   /* char ** without kFSEventStreamCreateFlagUseCFTypes */
    uint32_t *evf = NULL, *raw = NULL;
    size_t i;
    (void)ref;
    (void)ids;
    if (f->stopped || n == 0) return;
    if (n <= MACFSD_COALESCE_MAX) {
        evf = malloc(n * sizeof(*evf));
        raw = malloc(n * sizeof(*raw));
        if (evf && raw) {
            for (i = 0; i < n; i++) { evf[i] = map_flags(flags[i]); raw[i] = (uint32_t)flags[i]; }
        } else {
            free(evf);
            free(raw);
            evf = raw = NULL;        /* no memory: the translation posts "drop everything" */
        }
    }
    f->cb(f->ctx, n, paths, evf, raw);
    free(evf);
    free(raw);
}

struct macfsd_fsev *macfsd_fsev_start(const char *const *roots, int n, macfsd_fsev_cb cb, void *ctx)
{
    CFStringRef strs[MACFS_MAX_EXPORTS];
    CFArrayRef arr;
    FSEventStreamContext c;
    struct macfsd_fsev *f;
    int i, k = 0;
    if (n <= 0 || !cb) return NULL;
    f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->cb = cb;
    f->ctx = ctx;
    for (i = 0; i < n && k < MACFS_MAX_EXPORTS; i++) {
        CFStringRef s = CFStringCreateWithFileSystemRepresentation(kCFAllocatorDefault, roots[i]);
        if (s) strs[k++] = s;
    }
    if (k == 0) { free(f); return NULL; }
    arr = CFArrayCreate(kCFAllocatorDefault, (const void **)strs, k, &kCFTypeArrayCallBacks);
    for (i = 0; i < k; i++) CFRelease(strs[i]);
    if (!arr) { free(f); return NULL; }

    memset(&c, 0, sizeof(c));
    c.version = 0;
    c.info = f;
    f->stream = FSEventStreamCreate(kCFAllocatorDefault, on_events, &c, arr, kFSEventStreamEventIdSinceNow, LATENCY_S,
                                    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagIgnoreSelf |
                                    kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot);
    CFRelease(arr);
    if (!f->stream) { free(f); return NULL; }
    f->q = dispatch_queue_create("com.wsm.macfsd.fsevents", DISPATCH_QUEUE_SERIAL);
    if (!f->q) { FSEventStreamRelease(f->stream); free(f); return NULL; }
    FSEventStreamSetDispatchQueue(f->stream, f->q);
    if (!FSEventStreamStart(f->stream)) {
        FSEventStreamInvalidate(f->stream);
        FSEventStreamRelease(f->stream);
        dispatch_release(f->q);
        free(f);
        return NULL;
    }
    return f;
}

static void stop_on_queue(void *arg)
{
    struct macfsd_fsev *f = arg;
    f->stopped = 1;
    FSEventStreamStop(f->stream);
    FSEventStreamInvalidate(f->stream);
    FSEventStreamRelease(f->stream);
    f->stream = NULL;
}

static void flush_queue(void *arg) { (void)arg; }

void macfsd_fsev_stop(struct macfsd_fsev *f)
{
    if (!f) return;
    /* On the stream's own serial queue: no callback runs meanwhile, and after the invalidation none is scheduled. The
     * second, empty block drains anything the stream had queued just before. Never call this from the callback. */
    dispatch_sync_f(f->q, f, stop_on_queue);
    dispatch_sync_f(f->q, NULL, flush_queue);
    dispatch_release(f->q);
    free(f);
}
