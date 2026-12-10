/*
 * wsm_audio_plugin.c - "WSM Audio", a user-space CoreAudio AudioServerPlugIn (HAL plug-in, no kext) for the macOS guest.
 *
 * Two devices, each bridged to Windows over one WSM bus channel (docs/virtual-devices.md, "Audio"):
 *   "WSM Speakers"    output, 48 kHz stereo float32  -> AUDIO_OUT channel -> a Windows render endpoint (WASAPI)
 *   "WSM Microphone"  input,  48 kHz mono float32    <- AUDIO_IN channel  <- a Windows microphone (WASAPI capture)
 * Each has a volume and a mute control. The speakers' volume/mute IS the Windows "Mac (WSM)" session volume (synced both
 * ways); the microphone's is applied here (and the mute also forwarded, so Windows can stop capturing work).
 *
 * The device clock is the Mac's own (mach_absolute_time at the nominal rate): Windows' clock drift and any rate
 * difference are handled on the host (src/wsm-runtime/include/wsm/devices/audio/), so this plug-in only copies samples.
 *
 * Threads:
 *   - coreaudiod's IO thread: DoIOOperation -> wsm_audio_link.c (lock free, no system calls).
 *   - the worker thread (here): opens a channel when a device starts IO and closes it when IO stops (Windows only opens
 *     the microphone - and lights its privacy indicator - while a Mac app actually records), notices host-side closes,
 *     relays volume. Bus access goes through libwsmbus -> WsmBus.kext's user client; Info.plist lists that user client
 *     under AudioServerPlugIn_IOKitUserClients so the sandboxed driver-service process may open it.
 *   - HAL property calls: any thread; they only touch atomics or the small state under g.lock.
 *
 * Structure follows Apple's NullAudio sample (AudioServerPlugIn.h). Objects:
 *   1 plug-in; 2 speakers, 3 its stream, 4 its volume, 5 its mute; 6 microphone, 7 stream, 8 volume, 9 mute.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/time.h>

#include "wsm_audio_link.h"
#include "wsm_bus_client.h"

#define WSM_ELEMENT_MAIN 0u          /* kAudioObjectPropertyElementMain (named Master before macOS 12) */
#define WSM_RATE 48000.0
#define WSM_RING_FRAMES 16384u       /* zero time stamp period */
#define WSM_DB_MIN (-64.0f)
#define WSM_FACTORY_UUID "6C0E6A3B-5C5B-4C1D-9B0E-57534D415544"   /* also in Info.plist */

enum { kObjPlugIn = kAudioObjectPlugInObject, kObjOut = 2, kObjIn = 6 };

struct wsm_dev {
    AudioObjectID dev, stream, volume, mute;
    int is_input;
    UInt32 channels;
    CFStringRef name, uid;
    uint32_t bus_class;
    /* IO timing: written by StartIO before IO begins, then by the IO thread only */
    Float64 ticks_per_frame;
    UInt64 anchor_host_time, ts_count;
    /* controls (any thread) */
    _Atomic uint32_t volume_bits;
    _Atomic uint32_t muted;
    _Atomic uint32_t stream_active;
    _Atomic uint32_t io_frames;      /* last IO buffer size, for the OPEN parameters */
    /* under g.lock */
    UInt32 io_clients;
    int want_open;
    /* worker thread only */
    struct wsmbus_channel ch;
    struct wsmbus_audio_open params;
    int32_t last_status;
    uint64_t retry_at_ms;
    /* IO thread <-> worker */
    struct wsmaudio_link link;
};

static struct {
    AudioServerPlugInHostRef host;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t worker;
    int worker_started;
    _Atomic int64_t clock_offset_ns;   /* host_ns = guest_ns + offset */
    _Atomic int clock_valid;
    mach_timebase_info_data_t tb;
    os_log_t log;
    UInt32 refs;
    struct wsm_dev dev[2];
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static uint32_t f2u(Float32 f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static Float32 u2f(uint32_t u) { Float32 f; memcpy(&f, &u, 4); return f; }

static struct wsm_dev *dev_of(AudioObjectID obj)
{
    for (int i = 0; i < 2; i++)
        if (obj >= g.dev[i].dev && obj <= g.dev[i].mute) return &g.dev[i];
    return NULL;
}

static uint64_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
}

static void changed(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress a = { sel, scope, WSM_ELEMENT_MAIN };
    if (g.host) g.host->PropertiesChanged(g.host, obj, 1, &a);
}

/* ===== volume curve: scalar 0..1 <-> -64..0 dB (linear in dB; 0 = silence) ===================================== */
static Float32 scalar_to_db(Float32 s)
{
    if (!(s > 0.0f)) return WSM_DB_MIN;
    if (s > 1.0f) s = 1.0f;
    return WSM_DB_MIN * (1.0f - s);
}
static Float32 db_to_scalar(Float32 db)
{
    if (!(db < 0.0f)) return 1.0f;
    if (db <= WSM_DB_MIN) return 0.0f;
    return 1.0f - db / WSM_DB_MIN;
}
static Float32 gain_of(Float32 scalar)   /* input gain from the control position */
{
    return scalar <= 0.0f ? 0.0f : powf(10.0f, scalar_to_db(scalar) / 20.0f);
}

/* ===== the worker thread: channel lifecycle and control relay ============================================== */
static void close_link(wsmbus_client *c, struct wsm_dev *d, const char *why)
{
    if (!d->ch.chan) return;
    wsmaudio_link_quiesce(&d->link);   /* no IO cycle is inside the rings after this */
    wsmbus_client_close_channel(c, &d->ch);
    os_log(g.log, "WSM Audio: %{public}@ channel closed (%{public}s)", d->name, why);
}

static void try_open(wsmbus_client *c, struct wsm_dev *d)
{
    struct wsmbus_uc_device ud;
    uint32_t period;
    int32_t status = 0;
    int rc;
    if (now_ms() < d->retry_at_ms) return;
    d->retry_at_ms = now_ms() + 2000;   /* until it works */
    if (wsmbus_client_find(c, d->bus_class, NULL, &ud) < 0) return;   /* Windows offers no such device (yet) */
    period = atomic_load(&d->io_frames);
    if (period < 16 || period > 8192) period = 512;
    d->params.rate = (uint32_t)WSM_RATE;
    d->params.channels = (uint16_t)d->channels;
    d->params.format = WSMBUS_AUDIO_F32;
    d->params.period_frames = period;
    d->params.target_frames = period * 2 > 1024 ? period * 2 : 1024;
    rc = wsmbus_client_open_channel(c, &ud, &d->params, sizeof(d->params), &d->ch, &status);
    if (rc != 0 || status != 0) {
        if (status != d->last_status || rc)
            os_log(g.log, "WSM Audio: %{public}@ open refused (rc %d, status %d%{public}s)", d->name, rc, status,
                   status == WSMBUS_E_PERM ? ": Windows microphone access is off for WSM" : "");
        d->last_status = status ? status : rc;
        memset(&d->ch, 0, sizeof(d->ch));
        return;
    }
    d->last_status = 0;
    {
        Float32 v = u2f(atomic_load(&d->volume_bits));
        wsmaudio_set_volume(&d->link, v, (int)atomic_load(&d->muted));
    }
    wsmaudio_link_attach(&d->link, &d->ch.rx, &d->ch.tx, &d->params);
    os_log(g.log, "WSM Audio: %{public}@ live on bus channel %u (%u frames/cycle)", d->name, d->ch.chan, period);
}

static void service_link(wsmbus_client *c, struct wsm_dev *d)
{
    struct wsmbus_uc_device ud;
    if (wsmbus_client_device(c, d->ch.chan, &ud) != 0 || !ud.mine || ud.gen != d->ch.gen) {
        close_link(c, d, "closed by Windows");   /* device unplugged, disabled in the Manager, or host restarted */
        d->retry_at_ms = now_ms() + 1000;
        return;
    }
    if (d->is_input) {
        if (wsmaudio_send_input_mute(&d->link) < 0) close_link(c, d, "ring error");
    } else {
        Float32 v = 0;
        int m = 0, got_status = 0;
        struct wsmbus_audio_status st;
        int r = wsmaudio_poll_control(&d->link, &v, &m, &st, &got_status);
        if (r < 0) {
            close_link(c, d, "ring error");
        } else if (r == 1) {   /* Windows Volume Mixer moved the "Mac (WSM)" session: reflect it in the Mac's controls */
            atomic_store(&d->volume_bits, f2u(v));
            atomic_store(&d->muted, (uint32_t)m);
            changed(d->volume, kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal);
            changed(d->volume, kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal);
            changed(d->mute, kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal);
        }
    }
}

static void *worker_main(void *arg)
{
    wsmbus_client *c = NULL;
    uint64_t next_clock = 0, next_connect = 0;
    (void)arg;
    pthread_setname_np("WSM Audio bus");
    for (;;) {
        int want[2];
        struct timespec ts;
        struct timeval tv;
        int any;
        pthread_mutex_lock(&g.lock);
        gettimeofday(&tv, NULL);
        ts.tv_sec = tv.tv_sec;
        ts.tv_nsec = (long)tv.tv_usec * 1000 + 50L * 1000 * 1000;   /* 50 ms */
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g.cond, &g.lock, &ts);
        want[0] = g.dev[0].want_open;
        want[1] = g.dev[1].want_open;
        pthread_mutex_unlock(&g.lock);
        any = want[0] || want[1] || g.dev[0].ch.chan || g.dev[1].ch.chan;
        if (!c) {
            if (!any || now_ms() < next_connect) continue;
            if (wsmbus_client_open(&c) != 0) {   /* no WsmBus.kext / no wsm-bus-pci device: the devices stay silent */
                c = NULL;
                next_connect = now_ms() + 5000;
                continue;
            }
        }
        for (int i = 0; i < 2; i++) {
            struct wsm_dev *d = &g.dev[i];
            if (d->ch.chan && !want[i]) close_link(c, d, "IO stopped");
            else if (d->ch.chan) service_link(c, d);
            else if (want[i]) try_open(c, d);
        }
        if (now_ms() >= next_clock) {
            int64_t off = 0;
            uint64_t rtt = 0;
            next_clock = now_ms() + 1000;
            if (wsmbus_client_clock(c, &off, &rtt) == 0 && rtt) {
                atomic_store(&g.clock_offset_ns, off);
                atomic_store(&g.clock_valid, 1);
            }
        }
        if (!any) {   /* idle: let go of the kext until the next StartIO */
            wsmbus_client_close(c);
            c = NULL;
        }
    }
    return NULL;
}

/* ===== COM boilerplate ===================================================================================== */
static HRESULT WsmAudio_QueryInterface(void *drv, REFIID uuid, LPVOID *out);
static ULONG WsmAudio_AddRef(void *drv);
static ULONG WsmAudio_Release(void *drv);
static OSStatus WsmAudio_Initialize(AudioServerPlugInDriverRef drv, AudioServerPlugInHostRef host);
static OSStatus WsmAudio_CreateDevice(AudioServerPlugInDriverRef drv, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci,
                                      AudioObjectID *out);
static OSStatus WsmAudio_DestroyDevice(AudioServerPlugInDriverRef drv, AudioObjectID dev);
static OSStatus WsmAudio_AddDeviceClient(AudioServerPlugInDriverRef drv, AudioObjectID dev, const AudioServerPlugInClientInfo *ci);
static OSStatus WsmAudio_RemoveDeviceClient(AudioServerPlugInDriverRef drv, AudioObjectID dev, const AudioServerPlugInClientInfo *ci);
static OSStatus WsmAudio_PerformConfigChange(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt64 action, void *info);
static OSStatus WsmAudio_AbortConfigChange(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt64 action, void *info);
static Boolean WsmAudio_HasProperty(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a);
static OSStatus WsmAudio_IsPropertySettable(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                            const AudioObjectPropertyAddress *a, Boolean *out);
static OSStatus WsmAudio_GetPropertyDataSize(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                             const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 *out);
static OSStatus WsmAudio_GetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                         const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size,
                                         UInt32 *outSize, void *out);
static OSStatus WsmAudio_SetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                         const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size,
                                         const void *data);
static OSStatus WsmAudio_StartIO(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client);
static OSStatus WsmAudio_StopIO(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client);
static OSStatus WsmAudio_GetZeroTimeStamp(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, Float64 *sample,
                                          UInt64 *host, UInt64 *seed);
static OSStatus WsmAudio_WillDoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                           Boolean *will, Boolean *inplace);
static OSStatus WsmAudio_BeginIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                          UInt32 frames, const AudioServerPlugInIOCycleInfo *ci);
static OSStatus WsmAudio_DoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, AudioObjectID stream, UInt32 client,
                                       UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *main_buf,
                                       void *secondary);
static OSStatus WsmAudio_EndIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                        UInt32 frames, const AudioServerPlugInIOCycleInfo *ci);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    WsmAudio_QueryInterface, WsmAudio_AddRef, WsmAudio_Release,
    WsmAudio_Initialize, WsmAudio_CreateDevice, WsmAudio_DestroyDevice,
    WsmAudio_AddDeviceClient, WsmAudio_RemoveDeviceClient,
    WsmAudio_PerformConfigChange, WsmAudio_AbortConfigChange,
    WsmAudio_HasProperty, WsmAudio_IsPropertySettable, WsmAudio_GetPropertyDataSize, WsmAudio_GetPropertyData,
    WsmAudio_SetPropertyData,
    WsmAudio_StartIO, WsmAudio_StopIO, WsmAudio_GetZeroTimeStamp,
    WsmAudio_WillDoIOOperation, WsmAudio_BeginIOOperation, WsmAudio_DoIOOperation, WsmAudio_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

/* CFPlugIn factory (Info.plist CFPlugInFactories). */
__attribute__((visibility("default"))) void *WsmAudio_Create(CFAllocatorRef alloc, CFUUIDRef type);
__attribute__((visibility("default"))) void *WsmAudio_Create(CFAllocatorRef alloc, CFUUIDRef type)
{
    (void)alloc;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    return gDriverRef;
}

static HRESULT WsmAudio_QueryInterface(void *drv, REFIID uuid, LPVOID *out)
{
    CFUUIDRef req;
    HRESULT r = E_NOINTERFACE;
    if (drv != gDriverRef || !out) return kAudioHardwareBadObjectError;
    req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (!req) return kAudioHardwareIllegalOperationError;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&g.lock);
        g.refs++;
        pthread_mutex_unlock(&g.lock);
        *out = gDriverRef;
        r = S_OK;
    }
    CFRelease(req);
    return r;
}

static ULONG WsmAudio_AddRef(void *drv)
{
    ULONG r;
    if (drv != gDriverRef) return 0;
    pthread_mutex_lock(&g.lock);
    r = ++g.refs;
    pthread_mutex_unlock(&g.lock);
    return r;
}

static ULONG WsmAudio_Release(void *drv)
{
    ULONG r;
    if (drv != gDriverRef) return 0;
    pthread_mutex_lock(&g.lock);
    if (g.refs) g.refs--;
    r = g.refs;   /* the driver is a static object: nothing to free */
    pthread_mutex_unlock(&g.lock);
    return r;
}

static void dev_init(struct wsm_dev *d, AudioObjectID base, int input)
{
    d->dev = base;
    d->stream = base + 1;
    d->volume = base + 2;
    d->mute = base + 3;
    d->is_input = input;
    d->channels = input ? 1 : 2;
    d->name = input ? CFSTR("WSM Microphone") : CFSTR("WSM Speakers");
    d->uid = input ? CFSTR("com.wsm.audio.microphone") : CFSTR("com.wsm.audio.speakers");
    d->bus_class = input ? WSMBUS_CLASS_AUDIO_IN : WSMBUS_CLASS_AUDIO_OUT;
    d->ticks_per_frame = (Float64)g.tb.denom / (Float64)g.tb.numer * 1e9 / WSM_RATE;
    atomic_store(&d->volume_bits, f2u(input ? 0.75f : 1.0f));
    atomic_store(&d->muted, 0);
    atomic_store(&d->stream_active, 1);
    atomic_store(&d->io_frames, 512);
}

static OSStatus WsmAudio_Initialize(AudioServerPlugInDriverRef drv, AudioServerPlugInHostRef host)
{
    if (drv != gDriverRef) return kAudioHardwareBadObjectError;
    g.host = host;
    g.log = os_log_create("com.wsm.audio", "plugin");
    mach_timebase_info(&g.tb);
    dev_init(&g.dev[0], kObjOut, 0);
    dev_init(&g.dev[1], kObjIn, 1);
    if (!g.worker_started && pthread_create(&g.worker, NULL, worker_main, NULL) == 0) {
        pthread_detach(g.worker);
        g.worker_started = 1;
    }
    os_log(g.log, "WSM Audio: plug-in loaded");
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_CreateDevice(AudioServerPlugInDriverRef drv, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci,
                                      AudioObjectID *out)
{
    (void)drv; (void)desc; (void)ci; (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus WsmAudio_DestroyDevice(AudioServerPlugInDriverRef drv, AudioObjectID dev)
{
    (void)drv; (void)dev;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus WsmAudio_AddDeviceClient(AudioServerPlugInDriverRef drv, AudioObjectID dev, const AudioServerPlugInClientInfo *ci)
{
    (void)drv; (void)dev; (void)ci;
    return kAudioHardwareNoError;
}
static OSStatus WsmAudio_RemoveDeviceClient(AudioServerPlugInDriverRef drv, AudioObjectID dev, const AudioServerPlugInClientInfo *ci)
{
    (void)drv; (void)dev; (void)ci;
    return kAudioHardwareNoError;
}
static OSStatus WsmAudio_PerformConfigChange(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt64 action, void *info)
{
    (void)drv; (void)dev; (void)action; (void)info;
    return kAudioHardwareNoError;   /* never requested: the format is fixed */
}
static OSStatus WsmAudio_AbortConfigChange(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt64 action, void *info)
{
    (void)drv; (void)dev; (void)action; (void)info;
    return kAudioHardwareNoError;
}

/* ===== properties ======================================================================================== */
/* One function answers both "how big" (out == NULL) and "what": no duplicated tables. */
struct out {
    void *p;
    UInt32 cap, size;
};

static OSStatus put(struct out *o, const void *v, UInt32 n)
{
    if (!o->p) { o->size = n; return kAudioHardwareNoError; }
    if (o->cap < n) return kAudioHardwareBadPropertySizeError;
    memcpy(o->p, v, n);
    o->size = n;
    return kAudioHardwareNoError;
}
static OSStatus put_u32(struct out *o, UInt32 v) { return put(o, &v, sizeof(v)); }
static OSStatus put_f64(struct out *o, Float64 v) { return put(o, &v, sizeof(v)); }
static OSStatus put_f32(struct out *o, Float32 v) { return put(o, &v, sizeof(v)); }
static OSStatus put_str(struct out *o, CFStringRef s) { return put(o, &s, sizeof(s)); }   /* CFSTR constants: no retain */
static OSStatus put_ids(struct out *o, const AudioObjectID *ids, UInt32 n)
{
    UInt32 k;
    if (!o->p) { o->size = n * (UInt32)sizeof(AudioObjectID); return kAudioHardwareNoError; }
    k = o->cap / (UInt32)sizeof(AudioObjectID);   /* lists may be read partially (HAL rule) */
    if (k > n) k = n;
    memcpy(o->p, ids, k * sizeof(AudioObjectID));
    o->size = k * (UInt32)sizeof(AudioObjectID);
    return kAudioHardwareNoError;
}

static AudioStreamBasicDescription asbd_of(const struct wsm_dev *d)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate = WSM_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4 * d->channels;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 4 * d->channels;
    f.mChannelsPerFrame = d->channels;
    f.mBitsPerChannel = 32;
    return f;
}

static int scope_matches(const struct wsm_dev *d, AudioObjectPropertyScope s)
{
    return s == kAudioObjectPropertyScopeGlobal ||
           s == (d->is_input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
}

static OSStatus plugin_prop(const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, struct out *o)
{
    static const AudioObjectID devs[2] = { kObjOut, kObjIn };
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return put_u32(o, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return put_u32(o, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: return put_u32(o, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: return put_str(o, CFSTR("WSM"));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList: return put_ids(o, devs, 2);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        AudioObjectID id = kAudioObjectUnknown;
        if (o->p) {
            CFStringRef uid;
            if (qsize != sizeof(CFStringRef) || !q) return kAudioHardwareBadPropertySizeError;
            memcpy(&uid, q, sizeof(uid));
            for (int i = 0; i < 2; i++)
                if (uid && CFStringCompare(uid, g.dev[i].uid, 0) == kCFCompareEqualTo) id = g.dev[i].dev;
        }
        return put_u32(o, id);
    }
    case kAudioPlugInPropertyResourceBundle: return put_str(o, CFSTR(""));
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus device_prop(struct wsm_dev *d, const AudioObjectPropertyAddress *a, struct out *o)
{
    const int mine = scope_matches(d, a->mScope);
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return put_u32(o, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return put_u32(o, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner: return put_u32(o, kObjPlugIn);
    case kAudioObjectPropertyName: return put_str(o, d->name);
    case kAudioObjectPropertyManufacturer: return put_str(o, CFSTR("WSM (Windows host)"));
    case kAudioObjectPropertyOwnedObjects: {
        AudioObjectID ids[3] = { d->stream, d->volume, d->mute };
        return put_ids(o, ids, mine ? 3 : 0);
    }
    case kAudioDevicePropertyDeviceUID: return put_str(o, d->uid);
    case kAudioDevicePropertyModelUID: return put_str(o, CFSTR("com.wsm.audio.model"));
    case kAudioDevicePropertyTransportType: return put_u32(o, kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices: return put_ids(o, &d->dev, 1);
    case kAudioDevicePropertyClockDomain: return put_u32(o, 0);
    case kAudioDevicePropertyDeviceIsAlive: return put_u32(o, 1);
    case kAudioDevicePropertyDeviceIsRunning: {
        UInt32 v;
        pthread_mutex_lock(&g.lock);
        v = d->io_clients > 0;
        pthread_mutex_unlock(&g.lock);
        return put_u32(o, v);
    }
    case kAudioDevicePropertyDeviceCanBeDefaultDevice: return put_u32(o, (UInt32)mine);
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return put_u32(o, (UInt32)(mine && !d->is_input));
    case kAudioDevicePropertyLatency: return put_u32(o, 0);
    case kAudioDevicePropertyStreams: return put_ids(o, &d->stream, mine ? 1 : 0);
    case kAudioObjectPropertyControlList: {
        AudioObjectID ids[2] = { d->volume, d->mute };
        return put_ids(o, ids, 2);
    }
    case kAudioDevicePropertySafetyOffset: return put_u32(o, 0);
    case kAudioDevicePropertyNominalSampleRate: return put_f64(o, WSM_RATE);
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        AudioValueRange r = { WSM_RATE, WSM_RATE };
        return put(o, &r, sizeof(r));
    }
    case kAudioDevicePropertyIsHidden: return put_u32(o, 0);
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        UInt32 ch[2] = { 1, d->channels > 1 ? 2u : 1u };
        return put(o, ch, sizeof(ch));
    }
    case kAudioDevicePropertyZeroTimeStampPeriod: return put_u32(o, WSM_RING_FRAMES);
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus stream_prop(struct wsm_dev *d, const AudioObjectPropertyAddress *a, struct out *o)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return put_u32(o, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return put_u32(o, kAudioStreamClassID);
    case kAudioObjectPropertyOwner: return put_u32(o, d->dev);
    case kAudioObjectPropertyOwnedObjects: return put_ids(o, NULL, 0);
    case kAudioStreamPropertyIsActive: return put_u32(o, atomic_load(&d->stream_active));
    case kAudioStreamPropertyDirection: return put_u32(o, (UInt32)d->is_input);
    case kAudioStreamPropertyTerminalType:
        return put_u32(o, d->is_input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel: return put_u32(o, 1);
    case kAudioStreamPropertyLatency: return put_u32(o, 0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
        AudioStreamBasicDescription f = asbd_of(d);
        return put(o, &f, sizeof(f));
    }
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        AudioStreamRangedDescription r;
        r.mFormat = asbd_of(d);
        r.mSampleRateRange.mMinimum = r.mSampleRateRange.mMaximum = WSM_RATE;
        return put(o, &r, sizeof(r));
    }
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus volume_prop(struct wsm_dev *d, const AudioObjectPropertyAddress *a, struct out *o)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return put_u32(o, kAudioLevelControlClassID);
    case kAudioObjectPropertyClass: return put_u32(o, kAudioVolumeControlClassID);
    case kAudioObjectPropertyOwner: return put_u32(o, d->dev);
    case kAudioObjectPropertyOwnedObjects: return put_ids(o, NULL, 0);
    case kAudioControlPropertyScope: return put_u32(o, d->is_input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement: return put_u32(o, WSM_ELEMENT_MAIN);
    case kAudioLevelControlPropertyScalarValue: return put_f32(o, u2f(atomic_load(&d->volume_bits)));
    case kAudioLevelControlPropertyDecibelValue: return put_f32(o, scalar_to_db(u2f(atomic_load(&d->volume_bits))));
    case kAudioLevelControlPropertyDecibelRange: {
        AudioValueRange r = { WSM_DB_MIN, 0.0 };
        return put(o, &r, sizeof(r));
    }
    case kAudioLevelControlPropertyConvertScalarToDecibels:
    case kAudioLevelControlPropertyConvertDecibelsToScalar: {
        /* in/out: the caller's Float32 is converted in place */
        Float32 v = 0;
        if (o->p) {
            if (o->cap < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            memcpy(&v, o->p, sizeof(v));
            v = a->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ? scalar_to_db(v) : db_to_scalar(v);
        }
        return put_f32(o, v);
    }
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus mute_prop(struct wsm_dev *d, const AudioObjectPropertyAddress *a, struct out *o)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return put_u32(o, kAudioBooleanControlClassID);
    case kAudioObjectPropertyClass: return put_u32(o, kAudioMuteControlClassID);
    case kAudioObjectPropertyOwner: return put_u32(o, d->dev);
    case kAudioObjectPropertyOwnedObjects: return put_ids(o, NULL, 0);
    case kAudioControlPropertyScope: return put_u32(o, d->is_input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement: return put_u32(o, WSM_ELEMENT_MAIN);
    case kAudioBooleanControlPropertyValue: return put_u32(o, atomic_load(&d->muted));
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus get_prop(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, struct out *o)
{
    struct wsm_dev *d;
    if (!a) return kAudioHardwareIllegalOperationError;
    if (obj == kObjPlugIn) return plugin_prop(a, qsize, q, o);
    d = dev_of(obj);
    if (!d) return kAudioHardwareBadObjectError;
    if (obj == d->dev) return device_prop(d, a, o);
    if (obj == d->stream) return stream_prop(d, a, o);
    if (obj == d->volume) return volume_prop(d, a, o);
    return mute_prop(d, a, o);
}

static Boolean WsmAudio_HasProperty(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
    struct out o = { NULL, 0, 0 };
    (void)pid;
    if (drv != gDriverRef || !a) return false;
    if (a->mSelector == kAudioPlugInPropertyTranslateUIDToDevice) return obj == kObjPlugIn;
    return get_prop(obj, a, 0, NULL, &o) == kAudioHardwareNoError;
}

static OSStatus WsmAudio_IsPropertySettable(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                            const AudioObjectPropertyAddress *a, Boolean *out)
{
    struct out o = { NULL, 0, 0 };
    struct wsm_dev *d = dev_of(obj);
    OSStatus st;
    (void)pid;
    if (drv != gDriverRef || !out) return kAudioHardwareIllegalOperationError;
    st = get_prop(obj, a, 0, NULL, &o);
    if (st != kAudioHardwareNoError) return st;
    *out = false;
    if (!d) return kAudioHardwareNoError;
    if (obj == d->stream)
        *out = a->mSelector == kAudioStreamPropertyIsActive || a->mSelector == kAudioStreamPropertyVirtualFormat ||
               a->mSelector == kAudioStreamPropertyPhysicalFormat;
    else if (obj == d->volume)
        *out = a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue;
    else if (obj == d->mute)
        *out = a->mSelector == kAudioBooleanControlPropertyValue;
    else if (obj == d->dev)
        *out = a->mSelector == kAudioDevicePropertyNominalSampleRate;
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_GetPropertyDataSize(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                             const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 *out)
{
    struct out o = { NULL, 0, 0 };
    OSStatus st;
    (void)pid;
    if (drv != gDriverRef || !out) return kAudioHardwareIllegalOperationError;
    st = get_prop(obj, a, qsize, q, &o);
    if (st == kAudioHardwareNoError) *out = o.size;
    return st;
}

static OSStatus WsmAudio_GetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                         const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size,
                                         UInt32 *outSize, void *out)
{
    struct out o = { out, size, 0 };
    OSStatus st;
    (void)pid;
    if (drv != gDriverRef || !outSize || !out) return kAudioHardwareIllegalOperationError;
    st = get_prop(obj, a, qsize, q, &o);
    if (st == kAudioHardwareNoError) *outSize = o.size;
    return st;
}

static OSStatus WsmAudio_SetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID obj, pid_t pid,
                                         const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size,
                                         const void *data)
{
    struct wsm_dev *d = dev_of(obj);
    (void)pid; (void)qsize; (void)q;
    if (drv != gDriverRef || !a || !data) return kAudioHardwareIllegalOperationError;
    if (!d) return obj == kObjPlugIn ? kAudioHardwareUnknownPropertyError : kAudioHardwareBadObjectError;
    if (obj == d->dev && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        Float64 r;
        if (size < sizeof(r)) return kAudioHardwareBadPropertySizeError;
        memcpy(&r, data, sizeof(r));
        return r == WSM_RATE ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
    if (obj == d->stream) {
        if (a->mSelector == kAudioStreamPropertyIsActive) {
            UInt32 v;
            if (size < sizeof(v)) return kAudioHardwareBadPropertySizeError;
            memcpy(&v, data, sizeof(v));
            atomic_store(&d->stream_active, v ? 1u : 0u);
            changed(obj, kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal);
            return kAudioHardwareNoError;
        }
        if (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat) {
            AudioStreamBasicDescription f, want = asbd_of(d);
            if (size < sizeof(f)) return kAudioHardwareBadPropertySizeError;
            memcpy(&f, data, sizeof(f));
            return (f.mSampleRate == want.mSampleRate && f.mFormatID == want.mFormatID &&
                    f.mChannelsPerFrame == want.mChannelsPerFrame && f.mBitsPerChannel == want.mBitsPerChannel)
                       ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    if (obj == d->volume) {
        Float32 v;
        if (a->mSelector != kAudioLevelControlPropertyScalarValue && a->mSelector != kAudioLevelControlPropertyDecibelValue)
            return kAudioHardwareUnknownPropertyError;
        if (size < sizeof(v)) return kAudioHardwareBadPropertySizeError;
        memcpy(&v, data, sizeof(v));
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = db_to_scalar(v);
        if (!(v >= 0.0f)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        atomic_store(&d->volume_bits, f2u(v));
        wsmaudio_set_volume(&d->link, v, (int)atomic_load(&d->muted));
        changed(obj, kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal);
        changed(obj, kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }
    if (obj == d->mute) {
        UInt32 v;
        if (a->mSelector != kAudioBooleanControlPropertyValue) return kAudioHardwareUnknownPropertyError;
        if (size < sizeof(v)) return kAudioHardwareBadPropertySizeError;
        memcpy(&v, data, sizeof(v));
        atomic_store(&d->muted, v ? 1u : 0u);
        wsmaudio_set_volume(&d->link, u2f(atomic_load(&d->volume_bits)), v != 0);
        changed(obj, kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }
    return kAudioHardwareUnknownPropertyError;
}

/* ===== IO ================================================================================================ */
static OSStatus WsmAudio_StartIO(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client)
{
    struct wsm_dev *d = dev_of(dev);
    (void)client;
    if (drv != gDriverRef || !d || dev != d->dev) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g.lock);
    if (d->io_clients++ == 0) {
        d->anchor_host_time = mach_absolute_time();
        d->ts_count = 0;
        d->want_open = 1;
        pthread_cond_signal(&g.cond);
    }
    pthread_mutex_unlock(&g.lock);
    changed(dev, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal);
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_StopIO(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client)
{
    struct wsm_dev *d = dev_of(dev);
    (void)client;
    if (drv != gDriverRef || !d || dev != d->dev) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g.lock);
    if (d->io_clients && --d->io_clients == 0) {
        d->want_open = 0;   /* the worker closes the channel: Windows releases the endpoint (microphone light off) */
        pthread_cond_signal(&g.cond);
    }
    pthread_mutex_unlock(&g.lock);
    changed(dev, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal);
    return kAudioHardwareNoError;
}

/* Called on the IO thread only (StartIO set the anchor before IO began). */
static OSStatus WsmAudio_GetZeroTimeStamp(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, Float64 *sample,
                                          UInt64 *host, UInt64 *seed)
{
    struct wsm_dev *d = dev_of(dev);
    Float64 ticks_per_ring;
    UInt64 now, next;
    (void)client;
    if (drv != gDriverRef || !d) return kAudioHardwareBadObjectError;
    ticks_per_ring = d->ticks_per_frame * WSM_RING_FRAMES;
    now = mach_absolute_time();
    next = d->anchor_host_time + (UInt64)((Float64)(d->ts_count + 1) * ticks_per_ring);
    if (next <= now) d->ts_count++;
    *sample = (Float64)(d->ts_count * WSM_RING_FRAMES);
    *host = d->anchor_host_time + (UInt64)((Float64)d->ts_count * ticks_per_ring);
    *seed = 1;
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_WillDoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                           Boolean *will, Boolean *inplace)
{
    struct wsm_dev *d = dev_of(dev);
    (void)client;
    if (drv != gDriverRef || !d) return kAudioHardwareBadObjectError;
    *will = d->is_input ? op == kAudioServerPlugInIOOperationReadInput : op == kAudioServerPlugInIOOperationWriteMix;
    *inplace = true;
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_BeginIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                          UInt32 frames, const AudioServerPlugInIOCycleInfo *ci)
{
    (void)drv; (void)dev; (void)client; (void)op; (void)frames; (void)ci;
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_DoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, AudioObjectID stream, UInt32 client,
                                       UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *main_buf,
                                       void *secondary)
{
    struct wsm_dev *d = dev_of(dev);
    (void)client; (void)secondary; (void)stream;
    if (drv != gDriverRef || !d || !main_buf) return kAudioHardwareBadObjectError;
    atomic_store_explicit(&d->io_frames, frames, memory_order_relaxed);
    if (!d->is_input && op == kAudioServerPlugInIOOperationWriteMix) {
        if (wsmaudio_io_begin(&d->link)) {
            uint64_t ts = 0;
            if (ci && atomic_load_explicit(&g.clock_valid, memory_order_relaxed)) {
                /* host-clock time of the first frame: lets Windows line the sound up with the video it shows */
                uint64_t ns = ci->mOutputTime.mHostTime * g.tb.numer / g.tb.denom;
                ts = ns + (uint64_t)atomic_load_explicit(&g.clock_offset_ns, memory_order_relaxed);
            }
            wsmaudio_out_write(&d->link, (const float *)main_buf, frames, ts);   /* errors: the worker sees the ring */
            wsmaudio_io_end(&d->link);
        }
    } else if (d->is_input && op == kAudioServerPlugInIOOperationReadInput) {
        float *out = (float *)main_buf;
        const UInt32 n = frames * d->channels;
        if (wsmaudio_io_begin(&d->link)) {
            wsmaudio_in_read(&d->link, out, frames);
            wsmaudio_io_end(&d->link);
        } else {
            memset(out, 0, (size_t)n * sizeof(float));
        }
        if (atomic_load_explicit(&d->muted, memory_order_relaxed)) {
            memset(out, 0, (size_t)n * sizeof(float));
        } else {
            const Float32 gain = gain_of(u2f(atomic_load_explicit(&d->volume_bits, memory_order_relaxed)));
            if (gain != 1.0f)
                for (UInt32 i = 0; i < n; i++) out[i] *= gain;
        }
    }
    return kAudioHardwareNoError;
}

static OSStatus WsmAudio_EndIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, UInt32 client, UInt32 op,
                                        UInt32 frames, const AudioServerPlugInIOCycleInfo *ci)
{
    (void)drv; (void)dev; (void)client; (void)op; (void)frames; (void)ci;
    return kAudioHardwareNoError;
}
