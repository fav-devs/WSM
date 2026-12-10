/*
 * wsm-memd: the adaptive-memory daemon in the Mac (docs/adaptive-memory.md). Installed by `wsmg memory enable` as the
 * LaunchDaemon com.wsm.memd (root: the balloon is admin-only). Once a second it reads macOS's memory statistics, asks
 * the policy (wsm_mem_policy.c) how much macOS should be allowed, and moves WsmBus.kext's balloon there.
 *
 *   wsm-memd run [--config FILE] [--status FILE] [--dry-run]
 *       --config  default /Library/Application Support/WSM/memory.conf (key = value, see wsm_mem_policy.h; SIGHUP reloads)
 *       --status  default /Library/Application Support/WSM/memory.json (rewritten each second, world-readable:
 *                 `wsmg memory status`)
 *       --dry-run decide but take nothing: a pretend balloon. No root, no kext needed: shows what it WOULD do on this Mac.
 *   wsm-memd sample      one reading of the statistics it uses, as JSON
 *
 * SIGTERM / SIGINT give macOS everything back before exiting. If the daemon dies without that, the kext does it.
 */
#include "wsm_memd_core.h"
#include "wsm_bus_client.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_CONFIG "/Library/Application Support/WSM/memory.conf"
#define DEFAULT_STATUS "/Library/Application Support/WSM/memory.json"   /* root-owned folder, world-readable file */

static volatile sig_atomic_t g_stop, g_reload;
static void on_signal(int sig) { if (sig == SIGHUP) g_reload = 1; else g_stop = 1; }

struct mac_ctx {
    wsmbus_client *bus;
    int dry_run;
    uint64_t fake_balloon;      /* --dry-run */
};

static uint64_t now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom / 1000000ull;
}

static void log_line(void *ctx, const char *line)
{
    (void)ctx;
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "%s wsm-memd: %s\n", ts, line);
}

static int mac_sample(void *vctx, struct wsm_mem_sample *s)
{
    struct mac_ctx *ctx = vctx;
    vm_statistics64_data_t vs;
    mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    uint64_t memsize = 0, page = vm_kernel_page_size ? vm_kernel_page_size : 4096;
    size_t len = sizeof(memsize);
    int level = 1;
    size_t llen = sizeof(level);

    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &cnt) != KERN_SUCCESS) return -EIO;
    if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) != 0 || !memsize) return -EIO;
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &llen, NULL, 0) != 0) level = 1;

    memset(s, 0, sizeof(*s));
    s->t_ms = now_ms();
    s->total = memsize;
    s->free_b = (uint64_t)vs.free_count * page;          /* free_count includes the speculative pages */
    s->internal = (uint64_t)vs.internal_page_count * page;
    s->purgeable = (uint64_t)vs.purgeable_count * page;
    s->external = (uint64_t)vs.external_page_count * page;
    s->wired = (uint64_t)vs.wire_count * page;
    s->compressor = (uint64_t)vs.compressor_page_count * page;
    s->compressions = vs.compressions;
    s->swapouts = vs.swapouts;
    s->decompressions = vs.decompressions;
    s->swapins = vs.swapins;
    s->pageins = vs.pageins;
    s->inactive = (uint64_t)vs.inactive_count * page;
    s->pressure = level >= 4 ? WSM_MEM_PRESSURE_CRITICAL : level >= 2 ? WSM_MEM_PRESSURE_WARN : WSM_MEM_PRESSURE_NORMAL;
    if (ctx && ctx->dry_run) s->wired += ctx->fake_balloon;   /* as if the pretend balloon were wired */
    return 0;
}

static int mac_balloon(void *vctx, uint64_t target, uint64_t step, struct wsm_memd_balloon *out)
{
    struct mac_ctx *ctx = vctx;
    struct wsmbus_balloon_state st;
    int rc;

    memset(out, 0, sizeof(*out));
    if (ctx->dry_run) {
        uint64_t chunk = WSMBUS_BALLOON_CHUNK, want = target / chunk * chunk;
        if (step) {
            uint64_t n = want > ctx->fake_balloon ? want - ctx->fake_balloon : ctx->fake_balloon - want;
            if (n > step) n = (step + chunk - 1) / chunk * chunk;
            ctx->fake_balloon = want > ctx->fake_balloon ? ctx->fake_balloon + n : ctx->fake_balloon - n;
        }
        out->bytes = ctx->fake_balloon;
        out->max = UINT64_MAX;
        return 0;
    }
    if (!ctx->bus && (rc = wsmbus_client_open(&ctx->bus)) != 0) return rc;
    rc = wsmbus_client_balloon(ctx->bus, target, step, &st);
    if (rc != 0) return rc;
    out->bytes = st.bytes;
    out->released = st.released;
    out->caps = st.caps;
    out->max = st.max;
    out->last_error = st.last_error;
    return 0;
}

static int mac_report(void *vctx, const struct wsmbus_mem_guest *g, struct wsmbus_mem_host *h)
{
    struct mac_ctx *ctx = vctx;
    memset(h, 0, sizeof(*h));
    if (ctx->dry_run || !ctx->bus) return 0;
    return wsmbus_client_mem_report(ctx->bus, g, h);
}

static void load_config(const char *path, struct wsm_mem_config *cfg)
{
    char buf[4096];
    size_t n = 0;
    FILE *f = fopen(path, "r");
    wsm_mem_config_default(cfg);
    if (!f) return;   /* no file: the defaults */
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    int bad = wsm_mem_config_parse(cfg, buf);
    if (bad) {
        char line[160];
        snprintf(line, sizeof(line), "%s: %d line(s) ignored", path, bad);
        log_line(NULL, line);
    }
    wsm_mem_config_sanitize(cfg);
}

static void write_status(const char *path, const char *json)
{
    char tmp[1100];
    int fd;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    /* never write through something already there (a link planted in a folder others can write to): a new file only */
    unlink(tmp);
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    if (fd < 0) return;
    fchmod(fd, 0644);
    if (write(fd, json, strlen(json)) < 0 || write(fd, "\n", 1) < 0) {
        close(fd);
        unlink(tmp);
        return;
    }
    close(fd);
    if (rename(tmp, path) != 0) unlink(tmp);
}

static int cmd_sample(void)
{
    struct wsm_mem_sample s;
    if (mac_sample(NULL, &s) != 0) {
        fprintf(stderr, "wsm-memd: cannot read the statistics\n");
        return 1;
    }
    printf("{\"total_mib\":%llu,\"used_mib\":%llu,\"app_mib\":%llu,\"wired_mib\":%llu,\"compressed_mib\":%llu,"
           "\"cache_mib\":%llu,\"free_mib\":%llu,\"inactive_mib\":%llu,\"purgeable_mib\":%llu,\"pressure\":%d,"
           "\"compressions\":%llu,\"swapouts\":%llu,\"decompressions\":%llu,\"swapins\":%llu,\"pageins\":%llu}\n",
           (unsigned long long)(s.total >> 20), (unsigned long long)(wsm_mem_used(&s) >> 20),
           (unsigned long long)((s.internal - (s.purgeable < s.internal ? s.purgeable : s.internal)) >> 20),
           (unsigned long long)(s.wired >> 20), (unsigned long long)(s.compressor >> 20),
           (unsigned long long)(s.external >> 20), (unsigned long long)(s.free_b >> 20),
           (unsigned long long)(s.inactive >> 20), (unsigned long long)(s.purgeable >> 20), s.pressure,
           (unsigned long long)s.compressions, (unsigned long long)s.swapouts, (unsigned long long)s.decompressions,
           (unsigned long long)s.swapins, (unsigned long long)s.pageins);
    return 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: wsm-memd run [--config FILE] [--status FILE] [--dry-run]\n       wsm-memd sample\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *config = DEFAULT_CONFIG, *status = DEFAULT_STATUS;
    struct mac_ctx ctx = {0};
    struct wsm_mem_config cfg;
    struct wsm_memd d;
    char js[2048];

    if (argc < 2) return usage();
    if (!strcmp(argv[1], "sample")) return cmd_sample();
    if (strcmp(argv[1], "run") != 0) return usage();
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) config = argv[++i];
        else if (!strcmp(argv[i], "--status") && i + 1 < argc) status = argv[++i];
        else if (!strcmp(argv[i], "--dry-run")) ctx.dry_run = 1;
        else return usage();
    }
    if (!ctx.dry_run && geteuid() != 0) {
        fprintf(stderr, "wsm-memd: needs root (the balloon is admin-only); try --dry-run\n");
        return 5;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    load_config(config, &cfg);

    struct wsm_memd_ops ops = { &ctx, mac_sample, mac_balloon, mac_report, log_line };
    wsm_memd_init(&d, &ops, &cfg);
    snprintf(js, sizeof(js), "started%s: headroom %llu MiB, floor %llu MiB, shrink after %u s",
             ctx.dry_run ? " (dry run: nothing is taken)" : "", (unsigned long long)(cfg.headroom >> 20),
             (unsigned long long)(cfg.floor >> 20), cfg.shrink_after_ms / 1000);
    log_line(NULL, js);

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            load_config(config, &cfg);
            wsm_memd_reconfigure(&d, &cfg);
            log_line(NULL, "configuration reloaded");
        }
        wsm_memd_tick(&d);
        if (wsm_memd_status_json(&d, js, sizeof(js)) > 0) write_status(status, js);
        /* a lost kext connection (kext reloaded): reopen on the next tick */
        if (!ctx.dry_run && ctx.bus && d.balloon_err == WSMBUS_E_IO) {
            wsmbus_client_close(ctx.bus);
            ctx.bus = NULL;
        }
        sleep(1);
    }
    log_line(NULL, "stopping: giving macOS its memory back");
    wsm_memd_release(&d);
    if (ctx.bus) wsmbus_client_close(ctx.bus);
    unlink(status);
    return 0;
}
