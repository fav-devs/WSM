#pragma once
// Wsmfile engine: validate, diff, apply (with a rollback journal) and export, driving the daemon's existing endpoints
// through an injected HTTP transport. The same code runs in wsmd (POST /api/config/...) and is unit tested on Linux
// against a fake daemon (tests/wsm_wsmfile_tests.cpp). No OS calls: files, time and sleeping are injected too.
#include "wsm/mini_json.hpp"
#include "wsm/wsmfile/model.hpp"
#include "wsm/wsmfile/plan.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace wsm::wsmfile {

struct Env {
    // One request to wsmd: returns the HTTP status (0 = no answer) and the body.
    std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)> http;
    std::function<void(int ms)> sleep_ms = [](int) {};
    std::function<int64_t()> now_ms = [] { return int64_t{0}; };
    Loader read_file;                                                            // includes and the saved wsm.toml
    std::function<bool(const std::string& path, const std::string& text)> write_file;
    std::function<std::string(const std::string&)> getenv_fn;
    std::string config_path;                                                     // the user's wsm.toml (runtime\config\wsm.toml)
    std::string journal_path;                                                    // the last apply's journal
    int poll_limit_ms = 2 * 60 * 60 * 1000;                                     // an app install can take a long time
};

// ---------------------------------------------------------------- JSON for answers

inline std::string diags_json(const Loaded& L) {
    std::string o = "[";
    for (size_t i = 0; i < L.diags.size(); ++i) {
        const Diag& d = L.diags[i];
        const std::string file = d.pos.src >= 0 && static_cast<size_t>(d.pos.src) < L.files.size() ? L.files[d.pos.src].path : std::string();
        o += std::string(i ? "," : "") + "{\"severity\":\"" + (d.sev == Diag::Sev::Error ? "error" : "warning") + "\",\"file\":" + mj::quote(file) +
             ",\"main\":" + (d.pos.src == 0 ? "true" : "false") + ",\"line\":" + std::to_string(d.pos.line) + ",\"col\":" + std::to_string(d.pos.col) +
             ",\"path\":" + mj::quote(d.path) + ",\"message\":" + mj::quote(d.message) + ",\"text\":" + mj::quote(format_diag(L, d)) + "}";
    }
    return o + "]";
}

inline std::string call_json(const Call& c) {
    return c.empty() ? std::string("null") : "{\"method\":" + mj::quote(c.method) + ",\"path\":" + mj::quote(c.path) + ",\"body\":" + mj::quote(c.body) + "}";
}

inline std::string plan_json(const Plan& p) {
    std::string o = "{\"steps\":[";
    for (size_t i = 0; i < p.steps.size(); ++i) {
        const Step& s = p.steps[i];
        o += std::string(i ? "," : "") + "{\"key\":" + mj::quote(s.key) + ",\"summary\":" + mj::quote(s.summary) + ",\"call\":" + call_json(s.call) +
             ",\"undoable\":" + (s.undo.empty() ? "false" : "true") + ",\"restart_needed\":" + (s.restart_needed ? "true" : "false") +
             ",\"deferred\":" + (s.deferred ? "true" : "false") + "}";
    }
    o += "],\"notes\":[";
    for (size_t i = 0; i < p.notes.size(); ++i) o += std::string(i ? "," : "") + mj::quote(p.notes[i]);
    o += std::string("],\"changes\":") + std::to_string([&] { size_t n = 0; for (auto& s : p.steps) n += !s.deferred; return n; }()) +
         ",\"restart_needed\":" + (p.restart_needed() ? "true" : "false") + "}";
    return o;
}

// "wsm config diff" text.
inline std::string plan_text(const Plan& p) {
    std::string o;
    size_t n = 0;
    for (auto& s : p.steps) {
        o += (s.deferred ? "  (later) " : "  ~ ") + s.summary;
        if (s.restart_needed) o += "   [next macOS start]";
        if (s.undo.empty() && !s.deferred) o += "   [no undo]";
        o += "\n";
        n += !s.deferred;
    }
    for (auto& note : p.notes) o += "  note: " + note + "\n";
    if (!n) o = "No changes: WSM already matches wsm.toml.\n" + o;
    else o = std::to_string(n) + " change" + (n == 1 ? "" : "s") + ":\n" + o;
    return o;
}

// ---------------------------------------------------------------- reading the live state

inline Live gather(const Config& want, Env& env) {
    Reads r;
    for (auto& what : live_reads()) {
        const auto sp = what.find(' ');
        std::string out;
        const int code = env.http(what.substr(0, sp), what.substr(sp + 1), "", out);
        r[what] = {code, out};
    }
    Live L = read_live(r);
    if (want.guest.any() && L.mac_running) {
        const auto ops = guest_ops(want.guest);
        std::string body = "{\"mode\":\"check\",\"ops\":[";
        for (size_t i = 0; i < ops.size(); ++i) body += std::string(i ? "," : "") + mj::quote(ops[i].line);
        std::string out;
        int code = env.http("POST", "/api/guest/config", body + "]}", out);
        // The check runs in the background like the apply (one request at a time in wsmd); wait for its result.
        mj::Value v;
        if ((code == 200 || code == 202) && mj::parse(out, v) && v.is_obj() && v.num("job", 0) > 0) {
            const std::string job = std::to_string(static_cast<long long>(v.num("job", 0)));
            for (int waited = 0; waited < 10 * 60 * 1000; waited += 1000) {
                code = env.http("GET", "/api/guest/config/job?id=" + job, "", out);
                mj::Value j;
                if (code != 200 || !mj::parse(out, j) || !j.is_obj() || j.boolean("done", false)) break;
                env.sleep_ms(1000);
            }
        }
        read_guest_check(L, code, out, ops.size());
    }
    return L;
}

// ---------------------------------------------------------------- apply with a journal

struct StepResult { std::string key, summary, status, message; bool restart_needed = false; };
struct ApplyResult {
    bool ok = true, rolled_back = false, dry_run = false;
    std::vector<StepResult> steps;
    std::string error;
};

namespace detail {

// A call succeeded: 2xx and, when the body is a JSON object with "ok", ok is true. Async: waits for the job.
inline bool run_call(Env& env, const Call& c, const std::string& poll, std::string& err) {
    std::string out;
    const int code = env.http(c.method, c.path, c.body, out);
    mj::Value v;
    const bool json = mj::parse(out, v) && v.is_obj();
    if (code == 0) { err = "WSM did not answer"; return false; }
    if (code < 200 || code >= 300 || (json && !v.boolean("ok", true))) {
        err = json && !v.str("error").empty() ? v.str("error") : "HTTP " + std::to_string(code) + " from " + c.path;
        return false;
    }
    if (poll.empty()) return true;
    const long long job = json ? static_cast<long long>(v.num("job", 0)) : 0;
    for (int waited = 0; waited <= env.poll_limit_ms; waited += 1000) {
        std::string pj;
        const int pc = env.http("GET", poll + (job ? "?id=" + std::to_string(job) : std::string()), "", pj);
        mj::Value j;
        if (pc == 200 && mj::parse(pj, j) && j.is_obj() && j.boolean("done", false)) {
            if (j.boolean("ok", false)) return true;
            err = j.str("error", "the job failed");
            return false;
        }
        if (pc == 0) { err = "WSM stopped answering while the job ran"; return false; }
        env.sleep_ms(1000);
    }
    err = "the job did not finish in time";
    return false;
}

}  // namespace detail

// The journal: the plan with each step's undo and status, rewritten after every step, so a crash or a power cut leaves a
// record `wsm config rollback` can use. {"version":1,"state":"in_progress|applied|failed|rolled_back","steps":[...]}.
inline std::string journal_json(const Plan& p, const ApplyResult& r, const std::string& state, int64_t started, int64_t finished) {
    std::string o = "{\"version\":1,\"state\":" + mj::quote(state) + ",\"started_ms\":" + std::to_string(started) + ",\"finished_ms\":" + std::to_string(finished) + ",\"steps\":[";
    for (size_t i = 0; i < p.steps.size(); ++i) {
        const Step& s = p.steps[i];
        const std::string status = i < r.steps.size() ? r.steps[i].status : "pending";
        const std::string msg = i < r.steps.size() ? r.steps[i].message : "";
        o += std::string(i ? "," : "") + "{\"key\":" + mj::quote(s.key) + ",\"summary\":" + mj::quote(s.summary) + ",\"call\":" + call_json(s.call) +
             ",\"undo\":" + call_json(s.undo) + ",\"status\":" + mj::quote(status) + ",\"message\":" + mj::quote(msg) + "}";
    }
    return o + "]}";
}

inline ApplyResult apply(const Plan& p, Env& env, bool rollback_on_error = true, bool dry_run = false) {
    ApplyResult r;
    r.dry_run = dry_run;
    for (auto& s : p.steps) r.steps.push_back({s.key, s.summary, s.deferred ? "deferred" : "pending", "", s.restart_needed});
    if (dry_run) { for (auto& s : r.steps) if (s.status == "pending") s.status = "would_apply"; return r; }
    // Nothing to run: keep the last real apply's journal, so `wsm config rollback` still undoes it.
    bool runnable = false;
    for (auto& s : p.steps) runnable |= !s.deferred;
    if (!runnable) return r;
    const int64_t started = env.now_ms();
    auto save = [&](const std::string& state) { if (env.write_file && !env.journal_path.empty()) env.write_file(env.journal_path, journal_json(p, r, state, started, env.now_ms())); };
    save("in_progress");
    size_t failed_at = p.steps.size();
    for (size_t i = 0; i < p.steps.size(); ++i) {
        if (p.steps[i].deferred) continue;
        std::string err;
        if (detail::run_call(env, p.steps[i].call, p.steps[i].poll, err)) r.steps[i].status = "done";
        else { r.steps[i].status = "failed"; r.steps[i].message = err; r.ok = false; r.error = p.steps[i].summary + ": " + err; failed_at = i; save("failed"); break; }
        save("in_progress");
    }
    if (!r.ok) {
        for (size_t i = failed_at + 1; i < r.steps.size(); ++i) if (r.steps[i].status == "pending") r.steps[i].status = "skipped";
        if (rollback_on_error) {
            r.rolled_back = true;
            for (size_t i = failed_at; i-- > 0;) {
                if (r.steps[i].status != "done") continue;
                if (p.steps[i].undo.empty()) { r.steps[i].status = "done_no_undo"; r.rolled_back = false; continue; }
                std::string err;
                if (detail::run_call(env, p.steps[i].undo, "", err)) r.steps[i].status = "undone";
                else { r.steps[i].status = "undo_failed"; r.steps[i].message = err; r.rolled_back = false; }
            }
        }
        save(r.rolled_back ? "rolled_back" : "failed");
        return r;
    }
    save("applied");
    return r;
}

// Undoes the last journal's completed steps (newest first). The journal is rewritten with the new statuses.
inline ApplyResult rollback(Env& env, std::string& err) {
    ApplyResult r;
    std::string text, rerr;
    if (!env.read_file || !env.read_file(env.journal_path, text, rerr)) { err = "there is no journal of an earlier apply"; r.ok = false; return r; }
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj() || !v.get("steps") || !v.get("steps")->is_arr()) { err = "the journal is damaged"; r.ok = false; return r; }
    if (v.str("state") == "rolled_back") { err = "the last apply was already rolled back"; r.ok = false; return r; }
    Plan p;
    auto call_of = [](const mj::Value* c) { Call x; if (c && c->is_obj()) { x.method = c->str("method"); x.path = c->str("path"); x.body = c->str("body"); } return x; };
    for (auto& s : v.get("steps")->a) {
        Step st; st.key = s.str("key"); st.summary = s.str("summary"); st.call = call_of(s.get("call")); st.undo = call_of(s.get("undo"));
        p.steps.push_back(st);
        r.steps.push_back({st.key, st.summary, s.str("status"), s.str("message"), false});
    }
    r.rolled_back = true;
    for (size_t i = p.steps.size(); i-- > 0;) {
        if (r.steps[i].status != "done") continue;
        if (p.steps[i].undo.empty()) { r.steps[i].status = "done_no_undo"; r.rolled_back = false; continue; }
        std::string e;
        if (detail::run_call(env, p.steps[i].undo, "", e)) r.steps[i].status = "undone";
        else { r.steps[i].status = "undo_failed"; r.steps[i].message = e; r.ok = false; r.rolled_back = false; }
    }
    if (env.write_file) env.write_file(env.journal_path, journal_json(p, r, r.rolled_back ? "rolled_back" : "failed", static_cast<int64_t>(v.num("started_ms", 0)), env.now_ms()));
    if (!r.ok) err = "some steps could not be undone";
    return r;
}

inline std::string result_json(const ApplyResult& r) {
    std::string o = std::string("{\"ok\":") + (r.ok ? "true" : "false") + ",\"dry_run\":" + (r.dry_run ? "true" : "false") +
                    ",\"rolled_back\":" + (r.rolled_back ? "true" : "false") + ",\"error\":" + mj::quote(r.error) + ",\"steps\":[";
    bool restart = false;
    for (size_t i = 0; i < r.steps.size(); ++i) {
        const auto& s = r.steps[i];
        restart |= s.restart_needed && s.status == "done";
        o += std::string(i ? "," : "") + "{\"key\":" + mj::quote(s.key) + ",\"summary\":" + mj::quote(s.summary) + ",\"status\":" + mj::quote(s.status) +
             ",\"message\":" + mj::quote(s.message) + "}";
    }
    return o + "],\"restart_needed\":" + (restart ? "true" : "false") + "}";
}

// ---------------------------------------------------------------- the /api/config endpoints (and the CLI's local verbs)

// Body: {"text": "...", "path": "C:\\...\\wsm.toml"?} or the TOML text itself (it can never start with '{').
inline bool request_text(const std::string& body, const Env& env, std::string& text, std::string& path, mj::Value& opts) {
    path = env.config_path;
    if (!body.empty() && body.front() == '{') {
        if (!mj::parse(body, opts) || !opts.is_obj()) return false;
        if (const mj::Value* t = opts.get("text"); t && t->is_str()) text = t->s;
        else {
            std::string err;
            if (!env.read_file || !env.read_file(env.config_path, text, err)) text.clear();
        }
        if (!opts.str("path").empty()) path = opts.str("path");
        return true;
    }
    text = body;
    return true;
}

inline Loaded load_request(const std::string& text, const std::string& path, Env& env) {
    return load_text(text, path, env.read_file, env.getenv_fn);
}

// True when the request was a /api/config one; `code` and `json` are then the answer.
inline std::string init_template();

inline bool handle_config_api(const std::string& method, const std::string& path, const std::string& body, Env& env, int& code, std::string& json) {
    auto fail = [&](int c, const std::string& e) { code = c; json = "{\"ok\":false,\"error\":" + mj::quote(e) + "}"; return true; };
    if (path == "/api/config/current" && method == "GET") {
        std::string text, err;
        const bool exists = env.read_file && env.read_file(env.config_path, text, err);
        code = 200; json = "{\"ok\":true,\"path\":" + mj::quote(env.config_path) + ",\"exists\":" + (exists ? "true" : "false") + ",\"text\":" + mj::quote(text) + "}";
        return true;
    }
    if (path == "/api/config/template" && method == "GET") {
        code = 200; json = "{\"ok\":true,\"text\":" + mj::quote(init_template()) + "}";
        return true;
    }
    if (path == "/api/config/export" && method == "GET") {
        const Live L = gather(Config{}, env);
        code = 200; json = "{\"ok\":true,\"text\":" + mj::quote(to_toml(L)) + "}";
        return true;
    }
    if (path == "/api/config/journal" && method == "GET") {
        std::string text, err;
        if (!env.read_file || !env.read_file(env.journal_path, text, err)) return fail(404, "no apply has been journaled yet");
        code = 200; json = "{\"ok\":true,\"journal\":" + text + "}";
        return true;
    }
    if (path == "/api/config/rollback" && method == "POST") {
        std::string err;
        const ApplyResult r = rollback(env, err);
        code = r.ok ? 200 : 409;
        json = result_json(r);
        if (!r.ok) json = json.substr(0, json.size() - 1) + ",\"message\":" + mj::quote(err) + "}";
        return true;
    }
    if (method != "POST" || (path != "/api/config/validate" && path != "/api/config/diff" && path != "/api/config/apply")) return false;
    std::string text, file;
    mj::Value opts;
    if (!request_text(body, env, text, file, opts)) return fail(400, "the body must be {\"text\": \"...\"} or the wsm.toml text");
    const Loaded L = load_request(text, file, env);
    const std::string diags = diags_json(L);
    if (path == "/api/config/validate" || !L.ok()) {
        code = 200;
        json = std::string("{\"ok\":") + (L.ok() ? "true" : "false") + ",\"valid\":" + (L.ok() ? "true" : "false") + ",\"diagnostics\":" + diags +
               (L.ok() ? "" : ",\"error\":\"wsm.toml has errors\"") + "}";
        return true;
    }
    const Live live = gather(L.config, env);
    const Plan plan = diff(L.config, live);
    if (path == "/api/config/diff") {
        code = 200; json = "{\"ok\":true,\"valid\":true,\"diagnostics\":" + diags + ",\"plan\":" + plan_json(plan) + ",\"text\":" + mj::quote(plan_text(plan)) + "}";
        return true;
    }
    const bool dry = opts.is_obj() && opts.boolean("dry_run", false);
    const ApplyResult r = apply(plan, env, !opts.is_obj() || opts.boolean("rollback_on_error", true), dry);
    // A successful apply of the editor's text becomes the saved wsm.toml (unless it came from another file).
    if (r.ok && !dry && opts.is_obj() && opts.boolean("save", false) && env.write_file) env.write_file(env.config_path, text);
    code = 200;
    json = result_json(r);
    json = json.substr(0, json.size() - 1) + ",\"diagnostics\":" + diags + ",\"plan\":" + plan_json(plan) + "}";
    return true;
}

// `wsm config init`: a commented starting file. Everything is commented out, so applying it changes nothing.
inline std::string init_template() {
    return R"(# wsm.toml: how this PC's Mac (WSM) is set up. Reference: docs/wsmfile.md, schema: docs/wsmfile.schema.json.
# Every key is optional; a key you leave out is not managed. Check with `wsm config diff`, apply with `wsm config apply`.
# Never put passwords, tokens or keys here.
schema_version = 1

# [include]
# files = ['%ProgramData%\WSM\wsm.toml']   # a machine-wide file under this one (this file wins)
# required = false

[vm]
# cpus = 4
# memory_mib = 8192           # applies at the next macOS start
# gpu = "auto"                 # or "10de:2684" (vendor:device, see `wsm doctor`)
# auto_start = true            # start WSM when you sign in to Windows
# idle_shutdown = false        # shut macOS down after it has been paused for a while
# audio_input = false          # microphone for Mac apps (next macOS start)

# [vm.display]
# ui_scale = "auto"            # or 100..300 in steps of 25
# [vm.display.extra]           # real extra Mac displays for Desktop mode, one per extra Windows monitor (docs/multi-display.md)
# mode = "off"                 # off | auto | on (next macOS start)
# count = 1                    # 1 or 2 extra displays
# main_monitor = 0             # Windows monitor of the main Mac display (-1: where Desktop mode opens)
# monitor_1 = -1               # Windows monitor of extra display 1 (-1: the next free one)
# size_1 = "auto"              # "auto" (the monitor's own size) or "1920x1080"

[resources]
# host_usage = "balanced"      # balanced | low | unlimited
# [resources.profiles]
# enabled = false
# lean = { cpus = 3, memory_mib = 6144 }
# desktop = { cpus = 5, memory_mib = 10240 }

[apps]
# update_policy = "ask"        # auto | ask | off
# update_check = "daily"       # daily | weekly | off
# update_time = "03:30"        # "" = whenever the Mac is running
# start_vm_for_updates = false
# remove_unlisted = false
#
# [[apps.install]]
# id = "org.mozilla.firefox"
# source = "cask:firefox"      # cask:, mas:<id>, url:https://..., file:C:\..., builtin:/Applications/Safari.app
# update = "auto"

[links]
# mac_to_windows = true
# default = "windows"
# rules = [ { match = "github.com", target = "mac" } ]

[notifications]
# enabled = false
# show_body = true
# [[notifications.apps]]
# bundle = "com.apple.mail"
# mode = "silent"              # default | mute | silent

[hotkeys]
# show-hide = "Ctrl+Alt+H"     # "" turns a shortcut off, "default" restores it
# desktop = "Ctrl+Alt+M"

[memory]
# adaptive = true              # macOS gives memory it does not use back to Windows
# limit_mib = 0                # a ceiling for macOS in MiB (0 = none, else 2048 or more)
# release = "auto"             # auto | trim | trim-reset | off (next macOS start)

[files]
# windows_drives = true        # Windows drives in the Mac under ~/Windows
# mac_files = true             # Mac files in Explorer (needs macOS running)

[network]
# mode = "nat"                 # nat | bridged
# [[network.forward]]
# host = 8080
# guest = 80

[integration]
# start_menu_folder = "Mac Apps"
# desktop_shortcuts = true
# context_menu = true          # "Add to WSM" on .dmg, .pkg, .zip in Explorer
# open_with = [".dmg", ".pkg", ".app"]

[guest]
# start_vm = false
# command_line_tools = true
# brew = ["git", "jq"]
# [[guest.defaults]]
# domain = "com.apple.dock"
# key = "autohide"
# value = true

[shell]
# iconic_thumbnails = false
# sharper_scaling = false

[windows]
# canvas = "off"            # experimental canvas display: off | auto | on (docs/canvas-display.md)

[snapshots]
# keep_auto_points = 3

[devices]                      # virtual devices for the Mac, shared with Windows (docs/virtual-devices.md)
# wifi_status = false          # the PC's Wi-Fi name/signal for the Mac (cosmetic)
# [devices.audio]
# enabled = false              # WSM Speakers / WSM Microphone (next macOS start)
# output = "default"
# input = "default"            # or "off", or a microphone's name
# [devices.camera]
# mode = "off"                 # off | uvc | extension
# device = "default"
# [devices.input]
# enabled = false
# rules = [ { match = "gamepad", forward = "focused" } ]
# [[devices.usb.remember]]
# device = "0a12:0001@1-4"     # `wsm usb devices` shows the key
# choice = "mac"               # ask | mac | windows
)";
}

}  // namespace wsm::wsmfile
