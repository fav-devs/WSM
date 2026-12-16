// The watchdog (wsm-agent watchdog), the pure part. See wsm_watchdog_core.h and docs/guest-watchdog.md.
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "wsm_watchdog_core.h"
#include "../common/wsm_json.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---------------------------------------------------------------- small helpers

// Copies len bytes of src as one tidy line: control characters become spaces, runs of spaces collapse,
// the ends are trimmed, and a cut never splits a UTF-8 sequence.
static void line_copy(char *dst, size_t dn, const char *src, size_t len) {
    size_t o = 0;
    int space = 1;
    if (!dn) return;
    for (size_t i = 0; i < len && src[i]; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 0x20 || ch == 0x7f || ch == ' ') {
            if (!space && o + 1 < dn) { dst[o++] = ' '; space = 1; }
            continue;
        }
        if (o + 1 >= dn) break;
        dst[o++] = (char)ch;
        space = 0;
    }
    while (o > 0 && dst[o - 1] == ' ') o--;
    // do not leave half a UTF-8 sequence at the end
    size_t k = o;
    while (k > 0 && ((unsigned char)dst[k - 1] & 0xC0) == 0x80) k--;
    if (k > 0 && ((unsigned char)dst[k - 1] & 0x80)) {
        unsigned char lead = (unsigned char)dst[k - 1];
        size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
        if (o - (k - 1) < need) o = k - 1;
    }
    dst[o] = 0;
}
static void str_copy(char *dst, size_t dn, const char *src) { line_copy(dst, dn, src ? src : "", src ? strlen(src) : 0); }

static const char *memfind(const char *h, size_t hn, const char *needle) {
    size_t nn = strlen(needle);
    if (!nn || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++)
        if (h[i] == needle[0] && memcmp(h + i, needle, nn) == 0) return h + i;
    return NULL;
}
static const char *line_end(const char *p, const char *end) {
    while (p < end && *p != '\n' && *p != '\r') p++;
    return p;
}
static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}
static int parse_int(const char *s, long lo, long hi, long *out) {
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    long v = strtol(s, &e, 10);
    if (e == s) return -1;
    while (*e == ' ' || *e == '\t') e++;
    if (*e) return -1;
    if (v < lo || v > hi) return -1;
    *out = v;
    return 0;
}
static void appendf(char *out, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void appendf(char *out, size_t n, const char *fmt, ...) {
    size_t l = strlen(out);
    if (l + 1 >= n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + l, n - l, fmt, ap);
    va_end(ap);
}

// Decodes the JSON string literal that starts at p (at the opening quote). Returns a malloc'ed string
// (cut off where the input ends) or NULL.
static char *json_lit(const char *p, const char *end) {
    if (p >= end || *p != '"') return NULL;
    p++;
    size_t cap = (size_t)(end - p) + 1, o = 0;
    char *s = malloc(cap);
    if (!s) return NULL;
    while (p < end && *p != '"') {
        char c = *p++;
        if (c != '\\') { s[o++] = c; continue; }
        if (p >= end) break;
        c = *p++;
        switch (c) {
            case 'n': s[o++] = '\n'; break;
            case 't': s[o++] = '\t'; break;
            case 'r': s[o++] = '\r'; break;
            case 'b': case 'f': s[o++] = ' '; break;
            case 'u': {
                unsigned v = 0;
                int k = 0;
                for (; k < 4 && p < end && isxdigit((unsigned char)*p); k++, p++)
                    v = v * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
                if (k < 4) break;
                if (v >= 0xD800 && v <= 0xDFFF) { s[o++] = '?'; break; }   // a surrogate half: not worth a pairing here
                if (v < 0x80) s[o++] = (char)v;
                else if (v < 0x800) { s[o++] = (char)(0xC0 | (v >> 6)); s[o++] = (char)(0x80 | (v & 0x3F)); }
                else { s[o++] = (char)(0xE0 | (v >> 12)); s[o++] = (char)(0x80 | ((v >> 6) & 0x3F)); s[o++] = (char)(0x80 | (v & 0x3F)); }
                break;
            }
            default: s[o++] = c; break;   // \" \\ \/
        }
    }
    s[o] = 0;
    return s;
}
// The string value of the first "key" : "..." in text (a cut-off JSON document is fine). malloc'ed or NULL.
static char *json_scan(const char *text, size_t n, const char *key) {
    char k[96];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *end = text + n, *p = text;
    while ((p = memfind(p, (size_t)(end - p), k)) != NULL) {
        const char *q = p + strlen(k);
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
        if (q < end && *q == ':') {
            q++;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
            if (q < end && *q == '"') return json_lit(q, end);
        }
        p += strlen(k);
    }
    return NULL;
}
static const char *jstr(const wj *o, const char *k) { return wj_str(wj_get(o, k)); }

// ---------------------------------------------------------------- configuration

void wd_config_default(wd_config *c) {
    memset(c, 0, sizeof *c);
    c->enabled = 1;
    c->notify = 0;   // opt-in: the history is always written, Windows notifications only when asked for
    c->notify_crashes = 1;
    c->loop_runs = 5;
    c->loop_window_s = 600;
    c->loop_scan_s = 60;
    c->load_factor_x10 = 20;
    c->load_sustain_s = 120;
    c->runaway_pct = 90;
    c->runaway_s = 600;
    c->notify_gap_s = 3600;
    c->notify_per_hour = 6;
    c->history_max_kb = 1024;
}

static int onoff(const char *v, int *out) {
    if (!strcmp(v, "on") || !strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "1")) { *out = 1; return 0; }
    if (!strcmp(v, "off") || !strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "0")) { *out = 0; return 0; }
    return -1;
}

int wd_config_set(wd_config *c, const char *key, const char *value) {
    long v;
    if (!strcmp(key, "enabled")) return onoff(value, &c->enabled);
    if (!strcmp(key, "notify")) return onoff(value, &c->notify);
    if (!strcmp(key, "notify_crashes")) return onoff(value, &c->notify_crashes);
    if (!strcmp(key, "load_factor")) {
        char *e;
        double d = strtod(value, &e);
        if (e == value || *e || !(d >= 0.5 && d <= 100)) return -1;
        c->load_factor_x10 = (int)(d * 10 + 0.5);
        return 0;
    }
    static const struct { const char *k; size_t off; long lo, hi; } ints[] = {
        {"loop_runs", offsetof(wd_config, loop_runs), 2, 1000},
        {"loop_window_s", offsetof(wd_config, loop_window_s), 60, 86400},
        {"loop_scan_s", offsetof(wd_config, loop_scan_s), 10, 3600},
        {"load_sustain_s", offsetof(wd_config, load_sustain_s), 0, 86400},
        {"runaway_pct", offsetof(wd_config, runaway_pct), 10, 10000},
        {"runaway_s", offsetof(wd_config, runaway_s), 60, 86400},
        {"notify_gap_s", offsetof(wd_config, notify_gap_s), 0, 7 * 86400},
        {"notify_per_hour", offsetof(wd_config, notify_per_hour), 0, 60},
        {"history_max_kb", offsetof(wd_config, history_max_kb), 16, 1024 * 1024},
    };
    for (size_t i = 0; i < sizeof ints / sizeof ints[0]; i++) {
        if (strcmp(key, ints[i].k)) continue;
        if (parse_int(value, ints[i].lo, ints[i].hi, &v)) return -1;
        *(int *)((char *)c + ints[i].off) = (int)v;
        return 0;
    }
    return -1;
}

int wd_config_parse(wd_config *c, const char *text, size_t n) {
    const char *p = text, *end = text + n;
    while (p < end) {
        const char *e = line_end(p, end);
        char line[256];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char key[64], val[128];
        str_copy(key, sizeof key, line);
        str_copy(val, sizeof val, eq + 1);
        (void)wd_config_set(c, key, val);   // unknown keys and bad values: ignored (the default stays)
    }
    return 0;
}

char *wd_config_format(const wd_config *c) {
    char *o = malloc(1024);
    if (!o) return NULL;
    snprintf(o, 1024,
             "enabled = %s\nnotify = %s\nnotify_crashes = %s\nloop_runs = %d\nloop_window_s = %d\nloop_scan_s = %d\n"
             "load_factor = %d.%d\nload_sustain_s = %d\nrunaway_pct = %d\nrunaway_s = %d\nnotify_gap_s = %d\n"
             "notify_per_hour = %d\nhistory_max_kb = %d\n",
             c->enabled ? "on" : "off", c->notify ? "on" : "off", c->notify_crashes ? "on" : "off", c->loop_runs,
             c->loop_window_s, c->loop_scan_s, c->load_factor_x10 / 10, c->load_factor_x10 % 10, c->load_sustain_s,
             c->runaway_pct, c->runaway_s, c->notify_gap_s, c->notify_per_hour, c->history_max_kb);
    return o;
}

// ---------------------------------------------------------------- reports

const char *wd_kind_name(wd_kind k) {
    switch (k) {
        case WD_K_PANIC: return "panic";
        case WD_K_CRASH: return "crash";
        case WD_K_JETSAM: return "jetsam";
        case WD_K_LOOP: return "crash_loop";
        case WD_K_LOAD: return "load";
        case WD_K_LOAD_OK: return "load_ok";
        case WD_K_RUNAWAY: return "runaway";
        case WD_K_START: return "start";
        default: return "none";
    }
}
static wd_kind kind_from_name(const char *s) {
    for (int k = WD_K_PANIC; k <= WD_K_START; k++)
        if (s && !strcmp(s, wd_kind_name((wd_kind)k))) return (wd_kind)k;
    return WD_K_NONE;
}

int wd_report_name_ok(const char *name) {
    if (!name || !*name || name[0] == '.') return 0;
    if (strlen(name) >= 160) return 0;
    return ends_with(name, ".panic") || ends_with(name, ".ips") || ends_with(name, ".crash");
}

// Frames of the panic backtrace that only say "a panic happened": skipped when naming where it happened.
static int helper_frame(const char *sym) {
    static const char *const skip[] = {"handle_debugger_trap", "DebuggerTrapWithState", "DebuggerXCallEnter",
        "panic_trap_to_debugger", "panic", "panic_with_options", "debugger_collect_diagnostics", "Debugger",
        "kernel_trap", "trap_from_kernel", "return_from_trap", "hndl_alltraps", "hndl_alltraps_cont",
        "panic_64", "sleh_synchronous", "fleh_synchronous", "assert_wait", "kdp_raise_exception", "__assert_rtn",
        "panic_with_thread_kernel_state", "machine_trace_thread", "Assert"};
    for (size_t i = 0; i < sizeof skip / sizeof skip[0]; i++)
        if (!strcmp(sym, skip[i])) return 1;
    return strncmp(sym, "panic", 5) == 0 || strncmp(sym, "Debugger", 8) == 0 || strncmp(sym, "kdp_", 4) == 0 ||
           strstr(sym, "_trap") != NULL;
}

// From the panic text: the first kernel function in the backtrace that is not the panic machinery
// ("mach_kernel : _pmap_page_protect_options + 0x1a2" -> "pmap_page_protect_options").
static void panic_frame(const char *ps, char *out, size_t n) {
    out[0] = 0;
    const char *p = ps, *end = ps + strlen(ps);
    while ((p = memfind(p, (size_t)(end - p), "mach_kernel : ")) != NULL) {
        p += 14;
        if (*p == '_') p++;
        const char *e = p;
        while (e < end && (isalnum((unsigned char)*e) || *e == '_')) e++;
        char sym[96];
        size_t l = (size_t)(e - p) < sizeof sym ? (size_t)(e - p) : sizeof sym - 1;
        memcpy(sym, p, l);
        sym[l] = 0;
        if (l && !helper_frame(sym)) { str_copy(out, n, sym); return; }
        p = e;
    }
}

static void panic_from_string(const char *ps, wd_report *r) {
    const char *end = ps + strlen(ps);
    // cause: the text after "panic(cpu N caller 0x...): "
    const char *p = memfind(ps, (size_t)(end - ps), "panic(cpu");
    char cause[WD_CAUSE * 2] = "";
    if (p) {
        const char *q = memfind(p, (size_t)(line_end(p, end) - p), "): ");
        const char *s = q ? q + 3 : p;
        const char *e = line_end(s, end);
        char raw[WD_CAUSE * 2];
        line_copy(raw, sizeof raw, s, (size_t)(e - s));
        // "\"pmap_page_protect: ...\"@/AppleInternal/.../pmap.c:1234" -> pmap_page_protect: ... (pmap.c:1234)
        char *at = strstr(raw, "@/");
        if (!at) at = strstr(raw, " @");
        if (raw[0] == '"') {
            char *close = at ? at : raw + strlen(raw);
            while (close > raw + 1 && close[-1] == ' ') close--;
            if (close > raw + 1 && close[-1] == '"') close--;
            char inner[WD_CAUSE * 2];
            line_copy(inner, sizeof inner, raw + 1, (size_t)(close - raw - 1));
            snprintf(cause, sizeof cause, "%s", inner);
        } else {
            if (at) *at = 0;
            // "Kernel trap at 0x..., type 14=page fault, registers:" -> without the register dump's lead-in
            size_t rl = strlen(raw);
            if (rl > 11 && !strcmp(raw + rl - 11, ", registers")) raw[rl - 11] = 0;
            else if (rl > 12 && !strcmp(raw + rl - 12, ", registers:")) raw[rl - 12] = 0;
            snprintf(cause, sizeof cause, "%s", raw);
        }
        if (at) {
            char where[96];
            str_copy(where, sizeof where, base_name(at + 1));
            if (where[0]) appendf(cause, sizeof cause, " (%s)", where);
        }
    } else {
        // no panic header: the first non-empty line
        const char *s = ps;
        while (s < end && (*s == '\n' || *s == '\r' || *s == ' ')) s++;
        line_copy(cause, sizeof cause, s, (size_t)(line_end(s, end) - s));
    }
    char frame[96];
    panic_frame(ps, frame, sizeof frame);
    if (frame[0] && !strstr(cause, frame)) appendf(cause, sizeof cause, " in %s", frame);
    str_copy(r->cause, sizeof r->cause, cause);

    // process: "Panicked task 0x...: 1234 pages, 7 threads: pid 412: bluetoothd"
    //          "Process name corresponding to current thread (0xffffff86...): bluetoothd"
    //          "BSD process name corresponding to current thread: bluetoothd"
    const char *t = memfind(ps, (size_t)(end - ps), "Panicked task");
    if (t) {
        const char *e = line_end(t, end);
        const char *pid = memfind(t, (size_t)(e - t), ": pid ");
        if (pid) {
            r->pid = atoi(pid + 6);
            const char *nm = memfind(pid + 6, (size_t)(e - pid - 6), ": ");
            if (nm) line_copy(r->process, sizeof r->process, nm + 2, (size_t)(e - nm - 2));
        }
    }
    if (!r->process[0]) {
        const char *k = memfind(ps, (size_t)(end - ps), "process name corresponding to current thread");
        if (k) {
            const char *e = line_end(k, end);
            const char *c = k;
            const char *colon = NULL;
            for (; c < e; c++) if (*c == ':' ) colon = c;   // the last ':' on the line
            if (colon) line_copy(r->process, sizeof r->process, colon + 1, (size_t)(e - colon - 1));
        }
    }
}

// A .panic file: JSON header line + JSON body with "panicString" (macOS 12 and later), or the old
// plain-text form that starts with the panic string itself.
static int parse_panic(const char *text, size_t n, const wj *hdr, wd_report *r) {
    r->kind = WD_K_PANIC;
    if (hdr) str_copy(r->when, sizeof r->when, jstr(hdr, "timestamp"));
    char *ps = json_scan(text, n, "panicString");
    if (!ps) ps = json_scan(text, n, "macOSPanicString");
    if (ps) {
        panic_from_string(ps, r);
        free(ps);
        return 0;
    }
    if (!memfind(text, n, "panic(")) return -1;
    char *copy = malloc(n + 1);
    if (!copy) return -1;
    memcpy(copy, text, n);
    copy[n] = 0;
    panic_from_string(copy, r);
    free(copy);
    return 0;
}

// The cause of a crash from the .ips body: "EXC_BAD_ACCESS (SIGSEGV) KERN_INVALID_ADDRESS at 0x0; abort() called"
static void crash_cause(const wj *exc, const wj *term, const wj *asi, char *out, size_t n) {
    char c[WD_CAUSE * 2] = "";
    const char *type = jstr(exc, "type"), *sig = jstr(exc, "signal"), *sub = jstr(exc, "subtype");
    if (type) appendf(c, sizeof c, "%s", type);
    if (sig) appendf(c, sizeof c, c[0] ? " (%s)" : "%s", sig);
    if (sub) appendf(c, sizeof c, c[0] ? " %s" : "%s", sub);
    const char *ind = jstr(term, "indicator"), *ns = jstr(term, "namespace");
    if (!c[0] && ind) appendf(c, sizeof c, "%s", ind);
    else if (ns && strcmp(ns, "SIGNAL") != 0 && ind) appendf(c, sizeof c, "; %s: %s", ns, ind);
    if (asi && asi->t == WJ_OBJ) {
        for (size_t i = 0; i < asi->count; i++) {
            const wj *v = asi->items[i];
            const char *msg = v && v->t == WJ_ARR && v->count ? wj_str(v->items[0]) : wj_str(v);
            if (msg && *msg) { appendf(c, sizeof c, "; %s", msg); break; }
        }
    }
    line_copy(out, n, c, strlen(c));
}

static int parse_ips(const char *text, size_t n, const wj *hdr, wd_report *r) {
    const char *bt = jstr(hdr, "bug_type");
    const char *nl = memchr(text, '\n', n);
    const char *body = nl ? nl + 1 : text + n;
    size_t bn = (size_t)(text + n - body);
    str_copy(r->when, sizeof r->when, jstr(hdr, "timestamp"));
    const char *hname = jstr(hdr, "name");
    if (!hname || !*hname) hname = jstr(hdr, "app_name");
    if (!bt) return -1;
    if (!strcmp(bt, "210") || !strcmp(bt, "110")) return parse_panic(text, n, hdr, r);
    if (!strcmp(bt, "298")) {   // JetsamEvent: macOS ran out of memory and closed processes
        r->kind = WD_K_JETSAM;
        char *lp = json_scan(body, bn, "largestProcess");
        str_copy(r->process, sizeof r->process, lp ? lp : "");
        free(lp);
        snprintf(r->cause, sizeof r->cause, "macOS ran out of memory and closed processes%s%s%s",
                 r->process[0] ? " (largest: " : "", r->process, r->process[0] ? ")" : "");
        return 0;
    }
    if (strcmp(bt, "309") != 0 && strcmp(bt, "109") != 0) { r->kind = WD_K_NONE; return 0; }   // hangs, resources, ...
    r->kind = WD_K_CRASH;
    char err[64];
    wj *b = wj_parse(body, bn, err, sizeof err);
    if (b && b->t == WJ_OBJ) {
        const char *pn = jstr(b, "procName");
        str_copy(r->process, sizeof r->process, pn && *pn ? pn : hname);
        const wj *pid = wj_get(b, "pid");
        if (pid && pid->t == WJ_NUM) r->pid = (int)pid->n;
        crash_cause(wj_get(b, "exception"), wj_get(b, "termination"), wj_get(b, "asi"), r->cause, sizeof r->cause);
    } else {
        // cut off (a huge report read in part): what string scans can find
        char *pn = json_scan(body, bn, "procName");
        str_copy(r->process, sizeof r->process, pn && *pn ? pn : hname);
        free(pn);
        char *ty = json_scan(body, bn, "type"), *sg = json_scan(body, bn, "signal"), *sb = json_scan(body, bn, "subtype");
        char c[WD_CAUSE * 2] = "";
        if (ty) appendf(c, sizeof c, "%s", ty);
        if (sg) appendf(c, sizeof c, c[0] ? " (%s)" : "%s", sg);
        if (sb) appendf(c, sizeof c, c[0] ? " %s" : "%s", sb);
        str_copy(r->cause, sizeof r->cause, c);
        free(ty); free(sg); free(sb);
    }
    wj_free(b);
    if (!r->cause[0]) str_copy(r->cause, sizeof r->cause, "crashed (no exception in the report)");
    return 0;
}

// The text form (.crash, before macOS 12): "Process: clang [1234]", "Exception Type: EXC_CRASH (SIGABRT)".
static int parse_crash_text(const char *text, size_t n, wd_report *r) {
    const char *end = text + n, *p = text;
    char exc[128] = "", sub[128] = "", app[160] = "";
    int want_app = 0;
    while (p < end) {
        const char *e = line_end(p, end);
        char line[512];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        if (want_app) { if (line[0]) { str_copy(app, sizeof app, line); want_app = 0; } continue; }
        if (!strncmp(line, "Process:", 8)) {
            char v[160];
            str_copy(v, sizeof v, line + 8);
            char *br = strchr(v, '[');
            if (br) { r->pid = atoi(br + 1); *br = 0; }
            str_copy(r->process, sizeof r->process, v);
        } else if (!strncmp(line, "Exception Type:", 15)) str_copy(exc, sizeof exc, line + 15);
        else if (!strncmp(line, "Exception Subtype:", 18)) str_copy(sub, sizeof sub, line + 18);
        else if (!strncmp(line, "Date/Time:", 10)) str_copy(r->when, sizeof r->when, line + 10);
        else if (!strncmp(line, "Application Specific Information:", 33)) want_app = 1;
    }
    if (!r->process[0] && !exc[0]) return -1;
    r->kind = WD_K_CRASH;
    char c[WD_CAUSE * 2] = "";
    appendf(c, sizeof c, "%s", exc[0] ? exc : "crashed");
    if (sub[0]) appendf(c, sizeof c, " %s", sub);
    if (app[0]) appendf(c, sizeof c, "; %s", app);
    str_copy(r->cause, sizeof r->cause, c);
    return 0;
}

int wd_parse_report(const char *name, const char *text, size_t n, wd_report *out) {
    memset(out, 0, sizeof *out);
    if (!text || !n) return -1;
    // the JSON header line (.panic since macOS 12, every .ips)
    const char *nl = memchr(text, '\n', n);
    size_t hl = nl ? (size_t)(nl - text) : n;
    wj *hdr = NULL;
    if (hl && text[0] == '{') {
        char err[64];
        hdr = wj_parse(text, hl, err, sizeof err);
        if (hdr && hdr->t != WJ_OBJ) { wj_free(hdr); hdr = NULL; }
    }
    int rc;
    const char *bt = hdr ? jstr(hdr, "bug_type") : NULL;
    if (name && ends_with(name, ".panic") && (!bt || !strcmp(bt, "210") || !strcmp(bt, "110")))
        rc = parse_panic(text, n, hdr, out);
    else if (hdr && bt) rc = parse_ips(text, n, hdr, out);
    else if (memfind(text, n < 4096 ? n : 4096, "panic(cpu")) rc = parse_panic(text, n, hdr, out);
    else rc = parse_crash_text(text, n, out);
    wj_free(hdr);
    if (rc) memset(out, 0, sizeof *out);
    return rc;
}

// ---------------------------------------------------------------- hints

static int name_in(const char *p, const char *const *list, size_t n, int prefix) {
    if (!p || !*p) return 0;
    for (size_t i = 0; i < n; i++)
        if (prefix ? strncmp(p, list[i], strlen(list[i])) == 0 : strcmp(p, list[i]) == 0) return 1;
    return 0;
}

const char *wd_hint(wd_kind kind, const char *process, const char *cause) {
    const char *p = process ? base_name(process) : "";
    // a launchd label: com.apple.bluetoothd -> bluetoothd
    const char *dot = strrchr(p, '.');
    const char *last = dot && !strncmp(p, "com.", 4) ? dot + 1 : p;
    if (!strcmp(last, "bluetoothd") || (cause && strstr(cause, "bluetoothd")) ||
        (kind == WD_K_PANIC && cause && strstr(cause, "pmap_page_protect")))
        return "The VM has no Bluetooth controller, so bluetoothd exits and launchd restarts it every few seconds; "
               "those restarts have panicked the kernel (pmap_page_protect). Turn it off: "
               "sudo launchctl disable system/com.apple.bluetoothd, then restart macOS.";
    if (kind == WD_K_PANIC) return NULL;   // the hints below are about load and crashes, not the kernel
    if (kind == WD_K_JETSAM)
        return "Give the Mac more memory in WSM's settings, or close apps it does not need.";
    static const char *const sim[] = {"Simulator", "CoreSimulator", "com.apple.CoreSimulator", "launchd_sim",
                                      "simdiskimaged", "SimRender", "SimulatorTrampoline", "SimAudioProcessor"};
    if (name_in(p, sim, sizeof sim / sizeof sim[0], 1) || name_in(last, sim, sizeof sim / sizeof sim[0], 1))
        return "The iOS Simulator is booting a device for the first time and builds its caches; this settles in a few "
               "minutes. wsmg sim-tune keeps the simulator's background services down.";
    static const char *const mds[] = {"mds", "mds_stores", "mdworker", "mdworker_shared", "mdsync", "corespotlightd"};
    if (name_in(p, mds, sizeof mds / sizeof mds[0], 0))
        return "Spotlight is indexing (after an install or a big copy); it settles when it is done. To leave a folder "
               "out: System Settings > Spotlight > Search Privacy.";
    static const char *const build[] = {"clang", "clang++", "swift-frontend", "swift-driver", "swift", "ld", "ld64",
                                        "xcodebuild", "XCBBuildService", "SWBBuildService", "ibtool", "actool", "swiftc"};
    if (name_in(p, build, sizeof build / sizeof build[0], 0)) {
        if (kind == WD_K_CRASH)
            return "A build tool crashed, so the build that ran it failed. Run the build again; if it crashes at the "
                   "same place, the report is in ~/Library/Logs/DiagnosticReports.";
        return "A build is running.";
    }
    if (!strcmp(p, "kernel_task"))
        return "kernel_task holds CPU time back when macOS is short of memory or too hot; in the VM look at memory "
               "first (wsmg memory status).";
    return NULL;
}

// ---------------------------------------------------------------- launchd

static int status_token(const char *t, int *out) {
    if (!strcmp(t, "-")) { *out = 0; return 0; }
    char *e;
    long v = strtol(t, &e, 10);
    if (e == t) { *out = 1; return 0; }   // something else ("(signal)"): not zero
    *out = (int)v;
    return 0;
}

size_t wd_parse_services(const char *text, size_t n, wd_service *out, size_t max) {
    const char *p = text, *end = text + n;
    int in = 0;
    size_t k = 0;
    while (p < end && k < max) {
        const char *e = line_end(p, end);
        char line[512];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        if (!in) { if (!strcmp(line, "services = {")) in = 1; continue; }
        if (!strcmp(line, "}")) break;
        char a[32], b[32], label[160];
        if (sscanf(line, "%31s %31s %159s", a, b, label) != 3) continue;
        wd_service s;
        memset(&s, 0, sizeof s);
        s.pid = !strcmp(a, "-") ? 0 : atoi(a);
        if (s.pid < 0) s.pid = 0;
        status_token(b, &s.status);
        str_copy(s.label, sizeof s.label, label);
        if (!s.label[0]) continue;
        out[k++] = s;
    }
    return k;
}

int wd_parse_job(const char *text, size_t n, wd_job *out) {
    memset(out, 0, sizeof *out);
    out->runs = -1;
    const char *p = text, *end = text + n;
    int depth = 0, have_exit = 0;
    while (p < end) {
        const char *e = line_end(p, end);
        char line[512];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        size_t l = strlen(line);
        if (l && line[l - 1] == '{') { depth++; continue; }
        if (!strcmp(line, "}")) { depth--; continue; }
        if (depth != 1) continue;
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        const char *v = eq + 3;
        if (!strcmp(line, "runs")) out->runs = atol(v);
        else if (!strcmp(line, "pid")) out->pid = atoi(v);
        else if (!strcmp(line, "state")) str_copy(out->state, sizeof out->state, v);
        else if (!strcmp(line, "program")) str_copy(out->program, sizeof out->program, v);
        else if (!strcmp(line, "last exit code")) {
            if (isdigit((unsigned char)v[0]) || v[0] == '-') { out->last_exit = atoi(v); have_exit = 1; }
        } else if (!strcmp(line, "last terminating signal") && !have_exit) out->last_exit = -1;
    }
    return out->runs >= 0 ? 0 : -1;
}

void wd_loops_init(wd_loops *l) { memset(l, 0, sizeof *l); }

static wd_loop_entry *loop_find(wd_loops *l, const char *domain, const char *label, int create) {
    wd_loop_entry *lru = &l->e[0];
    for (int i = 0; i < WD_LOOP_MAX; i++) {
        wd_loop_entry *e = &l->e[i];
        if (e->label[0] && !strcmp(e->label, label) && !strcmp(e->domain, domain)) { e->used = ++l->clock; return e; }
        if (!e->label[0]) { if (lru->label[0]) lru = e; }
        else if (lru->label[0] && e->used < lru->used && !e->active_since) lru = e;
    }
    if (!create) return NULL;
    memset(lru, 0, sizeof *lru);
    str_copy(lru->label, sizeof lru->label, label);
    str_copy(lru->domain, sizeof lru->domain, domain);
    lru->used = ++l->clock;
    return lru;
}

int wd_loops_wants(wd_loops *l, const char *domain, const wd_service *s, int64_t now_s) {
    wd_loop_entry *e = loop_find(l, domain, s->label, 0);
    if (!e) return s->status != 0;                       // never looked at: only jobs whose last run failed
    int restarted = s->pid && e->last_pid && s->pid != e->last_pid;
    e->last_pid = s->pid ? s->pid : e->last_pid;
    if (restarted && e->backoff > 60) e->next_check = now_s;   // it moved: look now
    return now_s >= e->next_check;
}

static long growth_since(const wd_loop_entry *e, int64_t from) {
    if (e->ns < 2) return 0;
    long last = e->runs[e->ns - 1];
    for (int i = 0; i < e->ns; i++)
        if (e->t[i] >= from) return last - e->runs[i];
    return 0;
}

int wd_loops_observe(wd_loops *l, const wd_config *c, const char *domain, const char *label, long runs,
                     int last_exit, int64_t now_s) {
    wd_loop_entry *e = loop_find(l, domain, label, 1);
    int64_t base = c->loop_scan_s > 0 ? c->loop_scan_s : 60;
    if (e->ns && runs < e->runs[e->ns - 1]) e->ns = 0;   // reloaded (or a new boot): start over
    int grew = e->ns && runs > e->runs[e->ns - 1];
    if (grew || !e->ns) { e->backoff = base; if (grew) e->last_growth = now_s; }
    else e->backoff = e->backoff * 2 > 900 ? 900 : (e->backoff ? e->backoff * 2 : base);
    e->next_check = now_s + e->backoff;
    e->last_exit = last_exit;
    if (e->ns == WD_LOOP_SAMPLES) {
        memmove(e->t, e->t + 1, sizeof e->t[0] * (WD_LOOP_SAMPLES - 1));
        memmove(e->runs, e->runs + 1, sizeof e->runs[0] * (WD_LOOP_SAMPLES - 1));
        e->ns--;
    }
    // samples that left the window are not needed, except the newest of them (the baseline)
    while (e->ns >= 2 && e->t[1] <= now_s - c->loop_window_s) {
        memmove(e->t, e->t + 1, sizeof e->t[0] * (size_t)(e->ns - 1));
        memmove(e->runs, e->runs + 1, sizeof e->runs[0] * (size_t)(e->ns - 1));
        e->ns--;
    }
    e->t[e->ns] = now_s;
    e->runs[e->ns] = runs;
    e->ns++;
    // the baseline may be just outside the window: growth over at most window + one scan
    long g = growth_since(e, now_s - c->loop_window_s - base);
    if (g >= c->loop_runs && !e->active_since) { e->active_since = now_s; e->quiet = 0; return 1; }
    return 0;
}

void wd_loops_set_quiet(wd_loops *l, const char *domain, const char *label) {
    wd_loop_entry *e = loop_find(l, domain, label, 0);
    if (e) e->quiet = 1;
}

long wd_loops_growth(const wd_loops *l, const char *domain, const char *label, int64_t window_s, int64_t now_s) {
    for (int i = 0; i < WD_LOOP_MAX; i++) {
        const wd_loop_entry *e = &l->e[i];
        if (e->label[0] && !strcmp(e->label, label) && !strcmp(e->domain, domain))
            return growth_since(e, now_s - window_s - 60);
    }
    return -1;
}

int wd_loops_settle(wd_loops *l, const wd_config *c, int64_t now_s, const wd_loop_entry **top) {
    int n = 0;
    long best = -1;
    if (top) *top = NULL;
    for (int i = 0; i < WD_LOOP_MAX; i++) {
        wd_loop_entry *e = &l->e[i];
        if (!e->label[0] || !e->active_since) continue;
        if (now_s - e->last_growth >= c->loop_window_s) { e->active_since = 0; e->quiet = 0; continue; }
        if (e->quiet) continue;
        n++;
        long g = growth_since(e, now_s - c->loop_window_s - c->loop_scan_s);
        if (top && g > best) { best = g; *top = e; }
    }
    return n;
}

// ---------------------------------------------------------------- what WSM turns off on purpose

void wd_quiet_parse(wd_quiet *q, const char *text, size_t n) {
    q->njob = q->nproc = 0;
    const char *p = text, *end = text + n;
    while (p < end) {
        const char *e = line_end(p, end);
        char line[256];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        // "<kind> <name>": the name is the rest of the line (process names may have spaces)
        char *sp = strchr(line, ' ');
        if (!sp) continue;
        *sp = 0;
        const char *kind = line;
        char name[200];
        str_copy(name, sizeof name, sp + 1);
        if (!name[0]) continue;
        if (!strcmp(kind, "job") && q->njob < WD_QUIET_JOBS && !wd_quiet_has_job(q, name))
            str_copy(q->job[q->njob++], sizeof q->job[0], name);
        else if (!strcmp(kind, "proc") && q->nproc < WD_QUIET_PROCS && !wd_quiet_has_proc(q, name))
            str_copy(q->proc[q->nproc++], sizeof q->proc[0], name);
    }
}

int wd_quiet_has_job(const wd_quiet *q, const char *label) {
    for (int i = 0; i < q->njob; i++) if (!strcmp(q->job[i], label)) return 1;
    return 0;
}

int wd_quiet_has_proc(const wd_quiet *q, const char *name) {
    for (int i = 0; i < q->nproc; i++) if (!strcmp(q->proc[i], name)) return 1;
    return 0;
}

int wd_parse_disabled(const char *text, size_t n, const char *label) {
    const char *p = text, *end = text + n;
    size_t ll = strlen(label);
    while (p < end) {
        const char *e = line_end(p, end);
        char line[512];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        // "com.apple.foo" => disabled
        if (line[0] != '"' || strncmp(line + 1, label, ll) || line[ll + 1] != '"') continue;
        const char *v = strstr(line + ll + 2, "=>");
        if (!v) continue;
        v += 2;
        while (*v == ' ') v++;
        return !strcmp(v, "disabled") || !strcmp(v, "true");
    }
    return 0;
}

// ---------------------------------------------------------------- processes and load

double wd_parse_cputime(const char *s) {
    // [dd-][hh:]mm:ss[.frac]  or  [dd-]hh:mm:ss
    double days = 0;
    const char *dash = strchr(s, '-');
    if (dash) { days = atof(s); s = dash + 1; }
    double f[3] = {0, 0, 0};
    int k = 0;
    const char *p = s;
    while (*p && k < 3) {
        char *e;
        double v = strtod(p, &e);
        if (e == p || v < 0) return -1;
        f[k++] = v;
        if (*e == ':') p = e + 1;
        else if (!*e) break;
        else return -1;
    }
    if (k == 0) return -1;
    double sec = k == 1 ? f[0] : k == 2 ? f[0] * 60 + f[1] : f[0] * 3600 + f[1] * 60 + f[2];
    return days * 86400 + sec;
}

size_t wd_parse_ps(const char *text, size_t n, wd_proc *out, size_t max) {
    const char *p = text, *end = text + n;
    size_t k = 0;
    while (p < end && k < max) {
        const char *e = line_end(p, end);
        char line[1100];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        char *s = line, *sp;
        sp = strchr(s, ' ');
        if (!sp) continue;
        *sp = 0;
        long pid;
        if (parse_int(s, 0, 99999999, &pid)) continue;
        s = sp + 1;
        sp = strchr(s, ' ');
        if (!sp) continue;
        *sp = 0;
        double t = wd_parse_cputime(s);
        if (t < 0) continue;
        const char *name = base_name(sp + 1);
        // "/Applications/Xcode.app/Contents/MacOS/Xcode" -> Xcode; a name ending in '/' keeps the path
        if (!*name) name = sp + 1;
        wd_proc pr;
        pr.pid = (int)pid;
        pr.cpu_s = t;
        str_copy(pr.name, sizeof pr.name, name);
        out[k++] = pr;
    }
    return k;
}

size_t wd_top_compute(const wd_proc *prev, size_t np, const wd_proc *cur, size_t nc, double dt_s,
                      double min_pct, wd_top *out, size_t k) {
    size_t m = 0;
    if (dt_s <= 0 || !k) return 0;
    for (size_t i = 0; i < nc; i++) {
        const wd_proc *c = &cur[i];
        double before = -1;
        for (size_t j = 0; j < np; j++)
            if (prev[j].pid == c->pid) { before = strcmp(prev[j].name, c->name) ? -2 : prev[j].cpu_s; break; }
        if (before == -2) before = -1;   // pid reused by another program: counts as new
        double used;
        if (before >= 0) { if (c->cpu_s < before) continue; used = c->cpu_s - before; }
        else { if (c->cpu_s > dt_s * 64 + 1) continue; used = c->cpu_s; }   // new: all of it falls in the interval
        double pct = used / dt_s * 100.0;
        if (pct < min_pct) continue;
        // insert sorted (highest first), keeping k
        size_t at = m;
        while (at > 0 && out[at - 1].pct < pct) at--;
        if (at >= k) continue;
        size_t moved = (m < k ? m : k - 1) - at;
        memmove(out + at + 1, out + at, moved * sizeof *out);
        out[at].pid = c->pid;
        out[at].pct = pct;
        str_copy(out[at].name, sizeof out[at].name, c->name);
        if (m < k) m++;
    }
    return m;
}

void wd_runaways_init(wd_runaways *r) { memset(r, 0, sizeof *r); }

int wd_runaways_observe(wd_runaways *r, const wd_config *c, const wd_top *top, size_t n, int64_t interval_s,
                        int64_t now_s, wd_top *found, int64_t *since) {
    int hit = 0;
    // forget the ones not above the limit any more
    for (int i = 0; i < WD_RUNAWAY_MAX; i++) {
        if (!r->e[i].pid) continue;
        int still = 0;
        for (size_t j = 0; j < n; j++)
            if (top[j].pid == r->e[i].pid && top[j].pct >= c->runaway_pct && !strcmp(top[j].name, r->e[i].name)) still = 1;
        if (!still) memset(&r->e[i], 0, sizeof r->e[i]);
    }
    for (size_t j = 0; j < n; j++) {
        if (top[j].pct < c->runaway_pct) continue;
        int slot = -1, free_slot = -1;
        for (int i = 0; i < WD_RUNAWAY_MAX; i++) {
            if (r->e[i].pid == top[j].pid && !strcmp(r->e[i].name, top[j].name)) { slot = i; break; }
            if (!r->e[i].pid && free_slot < 0) free_slot = i;
        }
        if (slot < 0) {
            if (free_slot < 0) continue;
            slot = free_slot;
            r->e[slot].pid = top[j].pid;
            str_copy(r->e[slot].name, sizeof r->e[slot].name, top[j].name);
            r->e[slot].since = now_s - interval_s;
        }
        r->e[slot].last_seen = now_s;
        r->e[slot].pct = top[j].pct;
        if (!hit && !r->e[slot].reported && now_s - r->e[slot].since >= c->runaway_s) {
            r->e[slot].reported = 1;
            if (found) *found = top[j];
            if (since) *since = r->e[slot].since;
            hit = 1;
        }
    }
    return hit;
}

int wd_runaways_active(const wd_runaways *r, const wd_config *c, int64_t now_s, wd_top *top) {
    int n = 0;
    double best = -1;
    for (int i = 0; i < WD_RUNAWAY_MAX; i++) {
        if (!r->e[i].pid || now_s - r->e[i].since < c->runaway_s) continue;
        n++;
        if (top && r->e[i].pct > best) {
            best = r->e[i].pct;
            top->pid = r->e[i].pid;
            top->pct = r->e[i].pct;
            str_copy(top->name, sizeof top->name, r->e[i].name);
        }
    }
    return n;
}

void wd_load_init(wd_load *l) { memset(l, 0, sizeof *l); }
double wd_load_threshold(const wd_config *c, int ncpu) { return (ncpu > 0 ? ncpu : 1) * c->load_factor_x10 / 10.0; }

wd_kind wd_load_observe(wd_load *l, const wd_config *c, double load1, int ncpu, int64_t now_s) {
    double th = wd_load_threshold(c, ncpu);
    if (load1 >= th) {
        if (!l->high) { l->high = 1; l->high_since = now_s; l->peak = load1; l->reported = 0; l->episode_start = now_s; }
        if (load1 > l->peak) l->peak = load1;
        if (!l->reported && now_s - l->high_since >= c->load_sustain_s) { l->reported = 1; return WD_K_LOAD; }
        return WD_K_NONE;
    }
    if (l->high && load1 < th * 0.7) {   // hysteresis: a dip just under the line does not end it
        int was = l->reported;
        l->high = 0; l->high_since = 0; l->reported = 0;
        if (was) return WD_K_LOAD_OK;
    }
    return WD_K_NONE;
}

// ---------------------------------------------------------------- rate limit

void wd_rate_init(wd_rate *r) { memset(r, 0, sizeof *r); }

int wd_rate_allow(wd_rate *r, const wd_config *c, const char *key, int64_t gap_s, int64_t now_s) {
    int slot = -1;
    for (int i = 0; i < WD_RATE_KEYS; i++)
        if (r->e[i].key[0] && !strcmp(r->e[i].key, key)) { slot = i; break; }
    if (slot >= 0 && now_s - r->e[slot].last < gap_s) { r->suppressed++; return 0; }
    // the hourly cap
    int k = 0;
    for (int i = 0; i < r->nsent; i++) if (now_s - r->sent[i] < 3600) r->sent[k++] = r->sent[i];
    r->nsent = k;
    if (r->nsent >= c->notify_per_hour) { r->suppressed++; return 0; }
    if (r->nsent < (int)(sizeof r->sent / sizeof r->sent[0])) r->sent[r->nsent++] = now_s;
    if (slot < 0) {   // an empty slot, else the one used longest ago
        slot = 0;
        for (int i = 0; i < WD_RATE_KEYS; i++) {
            if (!r->e[i].key[0]) { slot = i; break; }
            if (r->e[i].last < r->e[slot].last) slot = i;
        }
        str_copy(r->e[slot].key, sizeof r->e[slot].key, key);
    }
    r->e[slot].last = now_s;
    return 1;
}

char *wd_rate_format(const wd_rate *r, int64_t now_s) {
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "");
    for (int i = 0; i < WD_RATE_KEYS; i++) {
        if (!r->e[i].key[0] || now_s - r->e[i].last > 2 * 86400) continue;
        char line[200];
        snprintf(line, sizeof line, "%lld %s\n", (long long)r->e[i].last, r->e[i].key);
        wsm_buf_puts(&b, line);
    }
    for (int i = 0; i < r->nsent; i++) {
        char line[64];
        snprintf(line, sizeof line, "%lld @sent\n", (long long)r->sent[i]);
        wsm_buf_puts(&b, line);
    }
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

int wd_rate_parse(wd_rate *r, const char *text, size_t n) {
    const char *p = text, *end = text + n;
    int k = 0;
    wd_rate_init(r);
    while (p < end) {
        const char *e = line_end(p, end);
        char line[200];
        line_copy(line, sizeof line, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        char *sp = strchr(line, ' ');
        if (!sp) continue;
        *sp = 0;
        long long t = atoll(line);
        if (t <= 0) continue;
        if (!strcmp(sp + 1, "@sent")) {
            if (r->nsent < (int)(sizeof r->sent / sizeof r->sent[0])) r->sent[r->nsent++] = t;
        } else if (k < WD_RATE_KEYS && sp[1]) {
            str_copy(r->e[k].key, sizeof r->e[k].key, sp + 1);
            r->e[k].last = t;
            k++;
        }
    }
    return 0;
}

// ---------------------------------------------------------------- reports already handled

void wd_seen_init(wd_seen *s, int64_t mark) { memset(s, 0, sizeof *s); s->mark = mark; }

int wd_seen_is_new(const wd_seen *s, const char *name, int64_t mtime) {
    if (mtime > s->mark) return 1;
    if (mtime < s->mark) return 0;
    for (int i = 0; i < s->n; i++) if (!strcmp(s->names[i], name)) return 0;
    return 1;
}

void wd_seen_add(wd_seen *s, const char *name, int64_t mtime) {
    if (mtime < s->mark) return;
    if (mtime > s->mark) { s->mark = mtime; s->n = 0; }
    for (int i = 0; i < s->n; i++) if (!strcmp(s->names[i], name)) return;
    if (s->n < WD_SEEN_NAMES) str_copy(s->names[s->n++], sizeof s->names[0], name);
}

char *wd_seen_format(const wd_seen *s) {
    size_t cap = 32 + (size_t)s->n * 162;
    char *o = malloc(cap);
    if (!o) return NULL;
    snprintf(o, cap, "%lld\n", (long long)s->mark);
    for (int i = 0; i < s->n; i++) appendf(o, cap, "%s\n", s->names[i]);
    return o;
}

int wd_seen_parse(wd_seen *s, const char *text, size_t n) {
    const char *p = text, *end = text + n;
    const char *e = line_end(p, end);
    char first[40];
    line_copy(first, sizeof first, p, (size_t)(e - p));
    char *x;
    long long m = strtoll(first, &x, 10);
    if (x == first || *x || m < 0) return -1;
    wd_seen t;
    wd_seen_init(&t, m);
    p = e < end ? e + 1 : e;
    while (p < end) {
        e = line_end(p, end);
        char name[160];
        line_copy(name, sizeof name, p, (size_t)(e - p));
        p = e < end ? e + 1 : e;
        if (name[0] && t.n < WD_SEEN_NAMES) str_copy(t.names[t.n++], sizeof t.names[0], name);
    }
    *s = t;
    return 0;
}

// ---------------------------------------------------------------- events

void wd_iso8601(int64_t unix_s, char out[32]) {
    time_t t = (time_t)unix_s;
    struct tm tm;
    if (!gmtime_r(&t, &tm)) { snprintf(out, 32, "1970-01-01T00:00:00Z"); return; }
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

void wd_event_from_report(wd_event *e, const wd_report *r, const char *file, int64_t now_s) {
    memset(e, 0, sizeof *e);
    e->kind = r->kind;
    e->t = now_s;
    str_copy(e->process, sizeof e->process, r->process);
    str_copy(e->cause, sizeof e->cause, r->cause);
    str_copy(e->file, sizeof e->file, file);
    const char *h = wd_hint(r->kind, r->process, r->cause);
    str_copy(e->hint, sizeof e->hint, h);
}

static void top_json(wsm_buf *b, const wd_top *t, size_t n) {
    wsm_buf_puts(b, "[");
    for (size_t i = 0; i < n; i++) {
        char num[80];
        snprintf(num, sizeof num, "%s{\"pid\":%d,\"name\":", i ? "," : "", t[i].pid);
        wsm_buf_puts(b, num);
        wsm_buf_json_string(b, t[i].name, strlen(t[i].name));
        snprintf(num, sizeof num, ",\"cpu\":%.0f}", t[i].pct);
        wsm_buf_puts(b, num);
    }
    wsm_buf_puts(b, "]");
}

static void event_json_into(wsm_buf *b, const wd_event *e) {
    char tmp[96], iso[32];
    wd_iso8601(e->t, iso);
    snprintf(tmp, sizeof tmp, "{\"t\":%lld,\"time\":\"%s\",\"kind\":\"%s\"", (long long)e->t, iso, wd_kind_name(e->kind));
    wsm_buf_puts(b, tmp);
    if (e->process[0]) wsm_buf_json_kv(b, 1, "process", e->process);
    if (e->label[0]) wsm_buf_json_kv(b, 1, "label", e->label);
    if (e->cause[0]) wsm_buf_json_kv(b, 1, "cause", e->cause);
    if (e->hint[0]) wsm_buf_json_kv(b, 1, "hint", e->hint);
    if (e->file[0]) wsm_buf_json_kv(b, 1, "file", e->file);
    if (e->kind == WD_K_LOOP) { snprintf(tmp, sizeof tmp, ",\"runs\":%ld", e->runs); wsm_buf_puts(b, tmp); }
    if (e->ncpu > 0) { snprintf(tmp, sizeof tmp, ",\"load1\":%.2f,\"ncpu\":%d", e->load1, e->ncpu); wsm_buf_puts(b, tmp); }
    if (e->ntop) { wsm_buf_puts(b, ",\"top\":"); top_json(b, e->top, e->ntop); }
    wsm_buf_puts(b, e->notified ? ",\"notified\":true}" : ",\"notified\":false}");
}

char *wd_event_json(const wd_event *e) {
    wsm_buf b;
    wsm_buf_init(&b);
    event_json_into(&b, e);
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

int wd_event_parse(const char *line, size_t n, wd_event *e) {
    char err[64];
    memset(e, 0, sizeof *e);
    wj *v = wj_parse(line, n, err, sizeof err);
    if (!v || v->t != WJ_OBJ) { wj_free(v); return -1; }
    const wj *t = wj_get(v, "t");
    e->kind = kind_from_name(jstr(v, "kind"));
    if (!t || t->t != WJ_NUM || e->kind == WD_K_NONE) { wj_free(v); return -1; }
    e->t = (int64_t)t->n;
    str_copy(e->process, sizeof e->process, jstr(v, "process"));
    str_copy(e->label, sizeof e->label, jstr(v, "label"));
    str_copy(e->cause, sizeof e->cause, jstr(v, "cause"));
    str_copy(e->hint, sizeof e->hint, jstr(v, "hint"));
    str_copy(e->file, sizeof e->file, jstr(v, "file"));
    const wj *x;
    if ((x = wj_get(v, "runs")) && x->t == WJ_NUM) e->runs = (long)x->n;
    if ((x = wj_get(v, "load1")) && x->t == WJ_NUM) e->load1 = x->n;
    if ((x = wj_get(v, "ncpu")) && x->t == WJ_NUM) e->ncpu = (int)x->n;
    if ((x = wj_get(v, "notified")) && x->t == WJ_BOOL) e->notified = x->b;
    if ((x = wj_get(v, "top")) && x->t == WJ_ARR) {
        for (size_t i = 0; i < x->count && e->ntop < 5; i++) {
            const wj *o = x->items[i];
            if (!o || o->t != WJ_OBJ) continue;
            wd_top *tp = &e->top[e->ntop++];
            const wj *a = wj_get(o, "pid"), *c = wj_get(o, "cpu");
            tp->pid = a && a->t == WJ_NUM ? (int)a->n : 0;
            tp->pct = c && c->t == WJ_NUM ? c->n : 0;
            str_copy(tp->name, sizeof tp->name, jstr(o, "name"));
        }
    }
    wj_free(v);
    return 0;
}

static void top_text(const wd_top *t, size_t n, char *out, size_t on) {
    out[0] = 0;
    for (size_t i = 0; i < n && i < 3; i++) appendf(out, on, "%s%s %.0f%%", i ? ", " : "", t[i].name, t[i].pct);
}
// "com.apple.bluetoothd" stays as is; only very long labels are shortened by the toast's own width.
static void ago(int64_t secs, char *out, size_t n) {
    if (secs < 90) snprintf(out, n, "just now");
    else if (secs < 90 * 60) snprintf(out, n, "%lld min ago", (long long)(secs / 60));
    else if (secs < 36 * 3600) snprintf(out, n, "%lld h ago", (long long)(secs / 3600));
    else snprintf(out, n, "%lld days ago", (long long)(secs / 86400));
}

void wd_event_toast(const wd_event *e, unsigned extra, int window_s, char *title, size_t tl, char *body, size_t bl) {
    char tops[200];
    title[0] = body[0] = 0;
    const char *proc = e->process[0] ? e->process : "a process";
    switch (e->kind) {
        case WD_K_PANIC:
            snprintf(title, tl, "macOS restarted after a kernel panic");
            appendf(body, bl, "%s", e->cause[0] ? e->cause : "The panic report gives no reason.");
            if (e->process[0]) appendf(body, bl, "\nProcess: %s", e->process);
            break;
        case WD_K_CRASH:
            snprintf(title, tl, "%s crashed on the Mac", proc);
            appendf(body, bl, "%s", e->cause);
            break;
        case WD_K_JETSAM:
            snprintf(title, tl, "macOS ran out of memory");
            appendf(body, bl, "It closed processes to free memory%s%s%s.", e->process[0] ? " (largest: " : "",
                    e->process, e->process[0] ? ")" : "");
            break;
        case WD_K_LOOP: {
            // label: "<domain>/<label>" (system/com.apple.bluetoothd, gui/501/com.example.agent)
            const char *sl = strrchr(e->label, '/');
            snprintf(title, tl, "%s keeps crashing on the Mac", sl ? sl + 1 : e->label[0] ? e->label : proc);
            appendf(body, bl, "launchd restarted it %ld times in %d min", e->runs, window_s / 60);
            if (e->cause[0]) appendf(body, bl, " (%s)", e->cause);
            appendf(body, bl, ".");
            if (!e->hint[0])
                appendf(body, bl, "\nWhy it exits: log show --last 10m --predicate 'process == \"%s\"'. If the VM does not "
                                  "need it: %slaunchctl disable %s", proc, strncmp(e->label, "system/", 7) ? "" : "sudo ",
                        e->label);
            break;
        }
        case WD_K_LOAD:
            top_text(e->top, e->ntop, tops, sizeof tops);
            snprintf(title, tl, "The Mac is slow: load %.0f on %d CPUs", e->load1, e->ncpu);
            appendf(body, bl, "%s%s", tops[0] ? "Busiest: " : "No single process stands out.", tops);
            break;
        case WD_K_RUNAWAY:
            snprintf(title, tl, "%s is using a full CPU on the Mac", proc);
            appendf(body, bl, "%s", e->cause);
            break;
        default:
            snprintf(title, tl, "WSM Watchdog");
            appendf(body, bl, "%s", e->cause);
            break;
    }
    if (e->hint[0]) appendf(body, bl, "\n%s", e->hint);
    if (extra) appendf(body, bl, "\n(%u more alert%s held back: wsmg watchdog history)", extra, extra == 1 ? "" : "s");
}

char *wd_notify_json(const char *id, const char *title, const char *body, int64_t now_s) {
    char iso[32];
    wd_iso8601(now_s, iso);
    wsm_buf b;
    wsm_buf_init(&b);
    wsm_buf_puts(&b, "{");
    wsm_buf_json_kv(&b, 0, "id", id);
    wsm_buf_json_kv(&b, 1, "bundle", "com.wsm.watchdog");
    wsm_buf_json_kv(&b, 1, "app", "WSM Watchdog");
    wsm_buf_json_kv(&b, 1, "title", title);
    wsm_buf_json_kv(&b, 1, "subtitle", "");
    wsm_buf_json_kv(&b, 1, "body", body);
    wsm_buf_json_kv(&b, 1, "time_iso", iso);
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

void wd_event_text(const wd_event *e, char *out, size_t n) {
    char iso[32], tops[200];
    wd_iso8601(e->t, iso);
    snprintf(out, n, "%s  %-10s ", iso, wd_kind_name(e->kind));
    switch (e->kind) {
        case WD_K_LOOP: appendf(out, n, "%s: %ld restarts%s%s", e->label, e->runs, e->cause[0] ? ", " : "", e->cause); break;
        case WD_K_LOAD: case WD_K_LOAD_OK:
            top_text(e->top, e->ntop, tops, sizeof tops);
            appendf(out, n, "load %.1f on %d CPUs%s%s", e->load1, e->ncpu, tops[0] ? "; busiest: " : "", tops);
            break;
        default:
            appendf(out, n, "%s%s%s", e->process, e->process[0] && e->cause[0] ? ": " : "", e->cause);
            break;
    }
    if (e->notified) appendf(out, n, "  [notified]");
}

// ---------------------------------------------------------------- summary

const char *wd_level_name(wd_level l) { return l == WD_ALERT ? "alert" : l == WD_WARN ? "warn" : "ok"; }

wd_level wd_summary(const wd_state *s, int64_t now_s, char *out, size_t n) {
    char tops[200], a[32];
    top_text(s->top, s->ntop, tops, sizeof tops);
    out[0] = 0;
    if (s->loops_active) {
        snprintf(out, n, "crash loop: %s restarted %ld times in %d min", s->loop_label, s->loop_runs, s->loop_window_s / 60);
        if (s->loops_active > 1) appendf(out, n, " (+%d more)", s->loops_active - 1);
        return WD_ALERT;
    }
    if (s->have_panic && now_s - s->panic.t < 86400) {
        ago(now_s - s->panic.t, a, sizeof a);
        snprintf(out, n, "kernel panic %s: %s%s%s%s", a, s->panic.cause, s->panic.process[0] ? " (" : "",
                 s->panic.process, s->panic.process[0] ? ")" : "");
        return WD_ALERT;
    }
    if (s->load_high) {
        snprintf(out, n, "slow: load %.1f on %d CPUs%s%s", s->load[0], s->ncpu, tops[0] ? "; busiest: " : "", tops);
        return WD_WARN;
    }
    if (s->runaways) {
        snprintf(out, n, "runaway: %s at %.0f%% CPU for %lld min", s->runaway_name, s->runaway_pct,
                 (long long)((now_s - s->runaway_since) / 60));
        return WD_WARN;
    }
    if (s->have_last && now_s - s->last.t < 3600 && (s->last.kind == WD_K_CRASH || s->last.kind == WD_K_JETSAM)) {
        ago(now_s - s->last.t, a, sizeof a);
        if (s->last.kind == WD_K_JETSAM) snprintf(out, n, "out of memory %s: %s", a, s->last.cause);
        else snprintf(out, n, "%s crashed %s: %s", s->last.process, a, s->last.cause);
        return WD_WARN;
    }
    snprintf(out, n, "ok: load %.1f on %d CPUs%s%s", s->load[0], s->ncpu, tops[0] ? "; busiest: " : "", tops);
    return WD_OK;
}

char *wd_state_json(const wd_state *s, int64_t now_s, int64_t since_s, int pid) {
    char sum[400], tmp[200], iso[32];
    wd_level lv = wd_summary(s, now_s, sum, sizeof sum);
    wd_iso8601(now_s, iso);
    wsm_buf b;
    wsm_buf_init(&b);
    snprintf(tmp, sizeof tmp, "{\"v\":1,\"level\":\"%s\",\"summary\":", wd_level_name(lv));
    wsm_buf_puts(&b, tmp);
    wsm_buf_json_string(&b, sum, strlen(sum));
    snprintf(tmp, sizeof tmp, ",\"updated\":%lld,\"updated_iso\":\"%s\",\"since\":%lld,\"pid\":%d", (long long)now_s, iso,
             (long long)since_s, pid);
    wsm_buf_puts(&b, tmp);
    snprintf(tmp, sizeof tmp, ",\"load\":[%.2f,%.2f,%.2f],\"ncpu\":%d,\"load_high\":%s,\"load_threshold\":%.1f",
             s->load[0], s->load[1], s->load[2], s->ncpu, s->load_high ? "true" : "false", s->load_threshold);
    wsm_buf_puts(&b, tmp);
    snprintf(tmp, sizeof tmp, ",\"top_at\":%lld,\"top\":", (long long)s->top_at);
    wsm_buf_puts(&b, tmp);
    top_json(&b, s->top, s->ntop);
    snprintf(tmp, sizeof tmp, ",\"crash_loops\":%d,\"runaways\":%d", s->loops_active, s->runaways);
    wsm_buf_puts(&b, tmp);
    if (s->loops_active) {
        wsm_buf_json_kv(&b, 1, "crash_loop", s->loop_label);
    }
    snprintf(tmp, sizeof tmp, ",\"counts\":{\"panics\":%u,\"crashes\":%u,\"crash_loops\":%u}", s->panics, s->crashes, s->loops);
    wsm_buf_puts(&b, tmp);
    wsm_buf_puts(&b, ",\"last\":");
    if (s->have_last) event_json_into(&b, &s->last); else wsm_buf_puts(&b, "null");
    wsm_buf_puts(&b, ",\"last_panic\":");
    if (s->have_panic) event_json_into(&b, &s->panic); else wsm_buf_puts(&b, "null");
    wsm_buf_puts(&b, "}");
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}

char *wd_host_json(const wd_state *s, int64_t now_s) {
    char sum[400], tmp[160];
    wd_level lv = wd_summary(s, now_s, sum, sizeof sum);
    wsm_buf b;
    wsm_buf_init(&b);
    snprintf(tmp, sizeof tmp, "{\"v\":1,\"level\":\"%s\",\"summary\":", wd_level_name(lv));
    wsm_buf_puts(&b, tmp);
    wsm_buf_json_string(&b, sum, strlen(sum));
    snprintf(tmp, sizeof tmp, ",\"updated\":%lld,\"load1\":%.2f,\"ncpu\":%d}", (long long)now_s, s->load[0], s->ncpu);
    wsm_buf_puts(&b, tmp);
    if (b.oom) { wsm_buf_free(&b); return NULL; }
    return b.p;
}
