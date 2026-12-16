#pragma once
// The app library's daemon side, OS-free (docs/app-library.md): the /api/library/*, /api/settings/integration,
// /api/guest/config and /api/guest/settings (docs/wsm-menu.md) endpoints, the jobs behind them (inspect, install, check, update, rollback, guest config) and the
// updater's tick. Everything that touches Windows or the Mac goes through Host (src/app_library_service.cpp on Windows,
// a fake in tests/wsm_app_library_tests.cpp).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wsm/app_library.hpp"
#include "wsm/guest_settings.hpp"
#include "wsm/guest_app_path.hpp"

namespace wsm::library {

struct RegApp { std::string id, name, version, path, icon; };   // AppRegistry's view: path inside macOS, icon .ico on Windows
struct InstallJob { uint64_t job = 0; bool done = false, ok = false; std::string error, stage; int percent = 0; std::vector<std::string> ids; };

class Host {
public:
    virtual ~Host() = default;
    virtual std::vector<RegApp> registry() = 0;
    virtual void set_registry_version(const std::string& id, const std::string& version) = 0;
    virtual bool mac_running() = 0;
    virtual bool start_mac(std::string& err) = 0;                       // boot or resume, then wait until it answers
    virtual bool push_helpers(std::string& err) = 0;                    // wsm-lib-*.sh, wsm-guest-config.sh -> ~/Library/Caches/WSM/lib
    // Runs a shell command in macOS as the Mac user; each output line goes to on_line. Returns the exit status (-1: no answer).
    virtual int guest(const std::string& sh, const std::function<void(const std::string&)>& on_line, int timeout_ms) = 0;
    virtual bool stage_file(const std::string& windows_path, std::string& guest_path, std::string& err) = 0;   // share or copy
    virtual bool fetch_icon(const std::string& guest_png, const std::string& local_png) = 0;
    virtual std::string icon_cache_path(const std::string& sha, size_t index) = 0;
    virtual std::string sha256_file(const std::string& windows_path) = 0;   // "" when unreadable
    virtual bool file_exists(const std::string& windows_path) = 0;
    virtual uint64_t install_file(const std::string& windows_path, bool open_after, std::string& err) = 0;
    virtual uint64_t install_builtin(const std::string& guest_app, std::string& err) = 0;
    virtual InstallJob install_status() = 0;
    virtual void apps_changed() = 0;          // reconcile the Start menu now
    virtual void integration_changed() = 0;   // registry + Start menu
    virtual void notify(const std::string& title, const std::string& body) = 0;
    virtual bool save(const std::string& store_json) = 0;
    virtual int64_t now_ms() = 0;
    virtual int local_minutes() = 0;
    virtual void sleep_ms(int ms) = 0;
};

// Where the helpers live in macOS, and a command line that runs one with quoted arguments.
inline const char* kLib = "~/Library/Caches/WSM/lib";
// An argument for the guest shell: quoted, except that a leading ~/ or $HOME/ still means the Mac user's home.
inline std::string guest_arg(const std::string& a) {
    if (a.rfind("~/", 0) == 0) return "\"$HOME\"/" + wsm::runtime::guest_shell_quote(a.substr(2));
    if (a.rfind("$HOME/", 0) == 0) return "\"$HOME\"/" + wsm::runtime::guest_shell_quote(a.substr(6));
    return wsm::runtime::guest_shell_quote(a);
}
// The guest payload's copy of a script (`wsmg lib-update ...`, docs/guest-bundle.md) when wsmg has that command, else the
// copy push_helpers put in kLib. One { } group, so a caller can still pipe into it or after it.
inline std::string prefer_wsmg(const std::string& sub, const std::string& script, const std::string& args) {
    return "{ W=\"$HOME/bin/wsmg\"; if [ -x \"$W\" ] && \"$W\" commands 2>/dev/null | grep -qx " + sub + "; then \"$W\" " + sub + args +
           "; else sh " + kLib + "/" + script + args + "; fi; }";
}
inline std::string helper(const std::string& script, const std::vector<std::string>& args) {
    std::string a;
    for (auto& x : args) a += " " + guest_arg(x);
    // wsm-lib-update.sh -> lib-update; anything else runs from kLib as before.
    if (script.rfind("wsm-lib-", 0) == 0 && script.size() > 11 && script.compare(script.size() - 3, 3, ".sh") == 0)
        return prefer_wsmg(script.substr(4, script.size() - 7), script, a);
    return std::string("sh ") + kLib + "/" + script + a;
}

// ---------------------------------------------------------------- jobs

struct Job {
    uint64_t id = 0;
    std::string kind;
    bool done = false, ok = false;
    int percent = 0;
    std::string stage, error, result;   // result: JSON for the caller (inspect items, guest results)
};

class Library {
public:
    explicit Library(Host& h) : host_(h) {}
    ~Library() { wait_idle(); }

    void load(const std::string& json) { std::lock_guard<std::mutex> l(mu_); Store s; if (load_store(json, s)) st_ = s; }
    Store store() { std::lock_guard<std::mutex> l(mu_); return st_; }
    Integration integration() { std::lock_guard<std::mutex> l(mu_); return st_.integration; }
    void set_shortcut_folder_made(const std::string& f) { std::lock_guard<std::mutex> l(mu_); st_.shortcut_folder_made = f; save_locked(); }

    // The updater: called every few minutes by the service.
    void tick() {
        Due d;
        { std::lock_guard<std::mutex> l(mu_); d = update_due(st_, host_.now_ms(), host_.local_minutes(), host_.mac_running()); if (busy_check_) return; }
        if (d == Due::No) return;
        start_job("check", [this, d](Job& j) { run_check(j, d == Due::CheckStartingMac); });
    }

    bool handle(const std::string& method, const std::string& path, const std::string& query, const std::string& body, int& code, std::string& json);

    // Records where an app came from (an install through the library, or the first check).
    void note_source(const std::string& id, const std::string& source, const std::string& policy = "", const std::string& pin = "") {
        std::lock_guard<std::mutex> l(mu_);
        auto& m = st_.apps[id];
        if (!source.empty()) m.source = source;
        if (!policy.empty()) m.policy = policy;
        if (!pin.empty()) m.pin = pin;
        save_locked();
    }

    void wait_idle() {
        std::unique_lock<std::mutex> l(jobs_mu_);
        jobs_cv_.wait(l, [&] { return running_ == 0; });
    }
    Job job(uint64_t id) {
        std::lock_guard<std::mutex> l(jobs_mu_);
        for (auto& j : jobs_) if (j->id == id) return *j;
        Job none; none.done = true; none.error = "no such job"; return none;
    }

private:
    Host& host_;
    std::mutex mu_;          // st_
    Store st_;
    bool busy_check_ = false;
    std::mutex jobs_mu_;
    std::condition_variable jobs_cv_;
    std::deque<std::shared_ptr<Job>> jobs_;
    uint64_t next_job_ = 1;
    int running_ = 0;
    std::mutex guest_mu_;    // one job in macOS at a time (and never two installs)

    void save_locked() { host_.save(store_json(st_)); }

    uint64_t start_job(const std::string& kind, std::function<void(Job&)> fn) {
        auto j = std::make_shared<Job>();
        Job work;
        {
            std::lock_guard<std::mutex> l(jobs_mu_);
            j->id = next_job_++; j->kind = kind; j->stage = "Waiting";
            jobs_.push_back(j);
            while (jobs_.size() > 20) jobs_.pop_front();
            ++running_;
            work = *j;
        }
        const uint64_t id = work.id;
        std::thread([this, j, fn, work]() mutable {
            {
                std::lock_guard<std::mutex> g(guest_mu_);
                try { fn(work); } catch (const std::exception& e) { work.ok = false; work.error = e.what(); }
            }
            work.done = true; work.percent = 100;
            std::lock_guard<std::mutex> l(jobs_mu_);
            *j = work;
            --running_;
            jobs_cv_.notify_all();
        }).detach();
        return id;
    }
    void progress(Job& j, int pct, const std::string& stage) {
        j.percent = pct; j.stage = stage;
        std::lock_guard<std::mutex> l(jobs_mu_);
        for (auto& x : jobs_) if (x->id == j.id) { x->percent = pct; x->stage = stage; }
    }

    bool ready(Job& j, bool may_start) {
        std::string err;
        if (!host_.mac_running()) {
            if (!may_start) { j.error = "macOS is not running"; return false; }
            progress(j, 5, "Starting macOS");
            if (!host_.start_mac(err)) { j.error = "macOS couldn't start: " + err; return false; }
        }
        if (!host_.push_helpers(err)) { j.error = "the helpers couldn't be copied into macOS: " + err; return false; }
        return true;
    }

    // ------------------------------------------------------------ check and update

    void run_check(Job& j, bool may_start) {
        { std::lock_guard<std::mutex> l(mu_); busy_check_ = true; }
        struct Done { Library* s; ~Done() { std::lock_guard<std::mutex> l(s->mu_); s->busy_check_ = false; } } done{this};
        if (!ready(j, may_start)) return;
        const auto apps = host_.registry();
        // Sources the library doesn't know yet come from the bundles themselves (App Store receipt, Caskroom, SUFeedURL).
        std::vector<std::string> unknown;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (auto& a : apps) if (st_.apps[a.id].source.empty() && wsm::runtime::is_guest_app_path(a.path)) unknown.push_back(a.path);
        }
        if (!unknown.empty()) {
            progress(j, 10, "Finding update sources");
            std::string out;
            host_.guest(helper("wsm-lib-meta.sh", unknown), [&](const std::string& l) { out += l + "\n"; }, 120000);
            std::lock_guard<std::mutex> l(mu_);
            for (auto& m : parse_meta(out)) {
                if (m.id.empty()) continue;
                auto& meta = st_.apps[m.id];
                if (meta.source.empty()) meta.source = m.source.empty() ? (m.path.rfind("/System/", 0) == 0 ? "builtin:" + m.path : "") : m.source;
                if (meta.team.empty()) meta.team = m.team;
            }
            save_locked();
        }
        int n = 0, found = 0;
        std::vector<std::string> auto_ids;
        for (auto& a : apps) {
            ++n;
            AppMeta m; Settings s;
            { std::lock_guard<std::mutex> l(mu_); m = st_.apps[a.id]; s = st_.settings; }
            const std::string policy = effective_policy(m, s);
            if (policy == "off" || !updatable_source(m.source) || !wsm::runtime::is_guest_app_path(a.path)) continue;
            progress(j, 15 + 80 * n / static_cast<int>(apps.size() + 1), "Checking " + a.name);
            std::vector<std::string> args = {"check", "--app", a.path, "--source", m.source};
            if (!m.pin.empty()) { args.push_back("--pin"); args.push_back(m.pin); }
            if (!m.sha.empty()) { args.push_back("--sha"); args.push_back(m.sha); }
            std::string out;
            host_.guest(helper("wsm-lib-update.sh", args), [&](const std::string& l) { out += l + "\n"; }, 10 * 60000);
            UpdateOut u = parse_update(out);
            // A download URL has no version to compare until it is opened: a changed file counts as an update to try.
            if (m.source.rfind("url:", 0) == 0 && u.update == "unknown" && !u.sha.empty() && u.sha != m.sha) {
                u.update = "yes";
                if (u.latest.empty()) u.latest = "a new download";
            }
            std::lock_guard<std::mutex> l(mu_);
            auto& meta = st_.apps[a.id];
            meta.latest = u.latest; meta.update = u.update; meta.reason = u.reason; meta.checked_ms = host_.now_ms();
            if (!u.current.empty() && u.current != a.version) host_.set_registry_version(a.id, u.current);
            if (u.update == "yes") {
                ++found;
                if (policy == "auto") auto_ids.push_back(a.id);
                else if (meta.notified != u.latest) {
                    meta.notified = u.latest;
                    host_.notify(u.latest == "a new download" ? "A new download of " + a.name + " is available" : a.name + " " + u.latest + " is available",
                                 "Open WSM's Apps page to update it.");
                }
            }
        }
        {
            std::lock_guard<std::mutex> l(mu_);
            st_.last_check_ms = host_.now_ms();   // a manual check counts too: the timer waits a day after it
            save_locked();
        }
        for (auto& id : auto_ids) run_update_one(j, id, false);
        j.ok = true;
        j.result = "{\"available\":" + std::to_string(found) + "}";
        progress(j, 100, found ? std::to_string(found) + " update" + (found == 1 ? "" : "s") + " available" : "Everything is up to date");
    }

    // Updates one app (already in a job with macOS running). Returns true when it was updated.
    bool run_update_one(Job& j, const std::string& id, bool report_errors) {
        RegApp app;
        for (auto& a : host_.registry()) if (a.id == id) app = a;
        if (app.id.empty() || !wsm::runtime::is_guest_app_path(app.path)) { if (report_errors) j.error = "that app isn't installed"; return false; }
        AppMeta m;
        { std::lock_guard<std::mutex> l(mu_); m = st_.apps[id]; }
        if (!updatable_source(m.source)) { if (report_errors) j.error = app.name + " has no update source"; return false; }
        progress(j, 50, "Updating " + app.name);
        std::vector<std::string> args = {"apply", "--app", app.path, "--source", m.source};
        if (!m.pin.empty()) { args.push_back("--pin"); args.push_back(m.pin); }
        if (!m.sha.empty()) { args.push_back("--sha"); args.push_back(m.sha); }
        std::string out;
        host_.guest(helper("wsm-lib-update.sh", args), [&](const std::string& l) {
            out += l + "\n";
            if (l.rfind("STAGE ", 0) == 0) progress(j, 60, l.substr(6));
        }, 60 * 60000);
        const UpdateOut u = parse_update(out);
        const bool updated = u.result == "ok";
        {
            std::lock_guard<std::mutex> l(mu_);
            auto& meta = st_.apps[id];
            // The download's checksum is remembered once it was opened, so an unchanged or older file is not offered again.
            if (!u.sha.empty() && (updated || u.result == "nothing")) meta.sha = u.sha;
            if (updated || u.result == "nothing") { meta.update = "no"; meta.notified.clear(); }
            if (u.result != "nothing")
                add_history(meta, {host_.now_ms(), "update", u.current, updated ? u.latest : "", u.result.empty() ? "fail" : u.result,
                                   u.message.empty() ? "the update did not finish" : u.message});
            save_locked();
        }
        if (updated) {
            // The version the bundle has now (the message names it; LATEST may be "-" for a url source).
            std::string now = u.latest;
            const auto to = u.message.rfind(" to ");
            if (to != std::string::npos) now = u.message.substr(to + 4);
            host_.set_registry_version(id, now);
            host_.notify(app.name + " was updated", "Now version " + now + ".");
            host_.apps_changed();
        } else if (u.result != "nothing") {
            if (report_errors) j.error = u.message.empty() ? "the update did not finish" : u.message;
            host_.notify(app.name + " was not updated", u.message.empty() ? "The update did not finish." : u.message);
        }
        return updated;
    }

    // ------------------------------------------------------------ inspect ("Open with WSM")

    void run_inspect(Job& j, const std::string& file, const std::string& sha) {
        if (!ready(j, true)) return;
        progress(j, 20, "Opening " + file.substr(file.find_last_of("\\/") + 1));
        std::string guest_path, err;
        if (!host_.stage_file(file, guest_path, err)) { j.error = "the file couldn't be made visible to macOS: " + err; return; }
        std::string out, errs;
        const int rc = host_.guest(helper("wsm-lib-inspect.sh", {"inspect", guest_path, "~/Library/Caches/WSM/icons/inspect"}),
                                   [&](const std::string& l) { out += l + "\n"; if (l.rfind("ERROR ", 0) == 0) errs = l.substr(6); }, 10 * 60000);
        InspectResult r = parse_inspect(out);
        if (rc != 0 || r.items.empty()) { j.error = errs.empty() ? "nothing to install was found in it" : errs; return; }
        if (r.sha256.empty()) r.sha256 = sha;
        for (size_t i = 0; i < r.items.size(); ++i) {
            if (r.items[i].icon.empty()) continue;
            const std::string local = host_.icon_cache_path(r.sha256, i);
            r.items[i].icon = host_.fetch_icon(r.items[i].icon, local) ? local : "";
        }
        r.at_ms = host_.now_ms();
        { std::lock_guard<std::mutex> l(mu_); if (r.sha256.size() == 64) remember_inspect(st_, r); save_locked(); }
        j.ok = true;
        j.result = "{\"cached\":false," + inspect_json(r).substr(1);
    }

    // ------------------------------------------------------------ install from a source

    bool wait_install(Job& j, uint64_t job, std::vector<std::string>& ids) {
        for (int i = 0; i < 2 * 3600 * 2; ++i) {
            const InstallJob s = host_.install_status();
            if (s.job == job) {
                if (!s.stage.empty()) progress(j, std::max(10, s.percent), s.stage);
                if (s.done) {
                    if (!s.ok) { j.error = s.error.empty() ? "the install failed" : s.error; return false; }
                    ids = s.ids; return true;
                }
            }
            host_.sleep_ms(500);
        }
        j.error = "the install did not finish in time";
        return false;
    }

    void run_install(Job& j, const std::string& source, const std::string& want_id, const std::string& policy, const std::string& pin) {
        const auto c = source.find(':');
        const std::string kind = source.substr(0, c), ref = c == std::string::npos ? "" : source.substr(c + 1);
        std::vector<std::string> ids;
        std::string err;
        if (kind == "file") {
            if (!host_.file_exists(ref)) { j.error = "the file " + ref + " was not found"; return; }
            const uint64_t job = host_.install_file(ref, false, err);
            if (!job) { j.error = err.empty() ? "another install is running" : err; return; }
            if (!wait_install(j, job, ids)) return;
        } else if (kind == "builtin") {
            if (!ready(j, true)) return;
            const uint64_t job = host_.install_builtin(ref, err);
            if (!job) { j.error = err.empty() ? "another install is running" : err; return; }
            if (!wait_install(j, job, ids)) return;
        } else {
            // cask, mas, url: installed by the tool in macOS, then added to the library like a built-in app.
            if (!ready(j, true)) return;
            std::string cmd;
            if (kind == "cask") cmd = "HOMEBREW_NO_AUTO_UPDATE=1 brew install --cask " + wsm::runtime::guest_shell_quote(ref) + " >&2";
            else if (kind == "mas") cmd = "mas install " + wsm::runtime::guest_shell_quote(ref) + " >&2";
            else if (kind == "url") cmd = "d=$(mktemp -d) && f=\"$d/$(basename " + wsm::runtime::guest_shell_quote(ref.substr(0, ref.find('?'))) + ")\" && "
                                          "curl -fsSL --proto =https -o \"$f\" " + wsm::runtime::guest_shell_quote(ref) + " && "
                                          "zsh ~/Library/Caches/WSM/wsm-install.sh \"$f\" ~/Library/Caches/WSM/icons; rc=$?; rm -rf \"$d\"; exit $rc";
            else { j.error = "unknown source " + source; return; }
            // Which apps it added: the bundles with the wanted id, or every /Applications app that is new.
            const std::string before = "ls -1d /Applications/*.app 2>/dev/null";
            std::string listing;
            host_.guest(before, [&](const std::string& l) { listing += l + "\n"; }, 30000);
            progress(j, 30, "Installing " + ref);
            std::string last_err;
            const int rc = host_.guest(cmd, [&](const std::string& l) {
                if (l.rfind("STAGE ", 0) == 0) progress(j, 50, l.substr(6));
                else if (l.rfind("ERROR ", 0) == 0) last_err = l.substr(6);
                else if (!l.empty()) last_err = l;
            }, 2 * 3600 * 1000);
            if (rc != 0) { j.error = "installing " + source + " failed" + (last_err.empty() ? "" : ": " + last_err); return; }
            std::string after;
            host_.guest(before, [&](const std::string& l) { after += l + "\n"; }, 30000);
            std::vector<std::string> added;
            size_t p = 0;
            while (p < after.size()) {
                size_t e = after.find('\n', p); if (e == std::string::npos) e = after.size();
                const std::string a = after.substr(p, e - p); p = e + 1;
                if (!a.empty() && listing.find(a + "\n") == std::string::npos) added.push_back(a);
            }
            if (!want_id.empty()) {
                // Already there before (a reinstall) or found by id.
                std::string out;
                host_.guest("mdfind " + wsm::runtime::guest_shell_quote("kMDItemCFBundleIdentifier == '" + want_id + "'") + " | grep '^/Applications/' | head -n 1",
                            [&](const std::string& l) { if (!l.empty()) out = l; }, 30000);
                if (!out.empty() && std::find(added.begin(), added.end(), out) == added.end()) added.push_back(out);
            }
            if (added.empty()) { j.error = "it installed, but no new app appeared in /Applications"; return; }
            for (auto& a : added) {
                if (!wsm::runtime::is_guest_app_path(a)) continue;
                progress(j, 80, "Adding " + wsm::runtime::guest_app_name(a));
                const uint64_t job = host_.install_builtin(a, err);
                std::vector<std::string> got;
                if (!job || !wait_install(j, job, got)) { if (j.error.empty()) j.error = err.empty() ? "the app couldn't be added" : err; return; }
                ids.insert(ids.end(), got.begin(), got.end());
            }
        }
        for (auto& id : ids) note_source(id, kind == "file" ? "" : source, policy, pin);
        if (!want_id.empty() && std::find(ids.begin(), ids.end(), want_id) == ids.end())
            { j.error = "installed, but it is not " + want_id + " (it added " + (ids.empty() ? std::string("nothing") : ids.front()) + ")"; return; }
        host_.apps_changed();
        j.ok = true;
        j.result = "{\"ids\":" + strings_json(ids) + "}";
    }

    // ------------------------------------------------------------ wsm.toml [guest]

    void run_guest_config(Job& j, const std::string& mode, const std::vector<std::string>& ops, bool may_start) {
        if (!ready(j, may_start)) return;
        std::string input;
        for (auto& o : ops) input += o + "\n";
        const std::string cmd = "printf %s " + wsm::runtime::guest_shell_quote(wsm::runtime::guest_command_base64(input)) +
                                " | " + prefer_wsmg("config", "wsm-guest-config.sh", " " + mode);
        std::vector<std::string> states(ops.size(), "fail"), messages(ops.size(), "no answer");
        host_.guest(cmd, [&](const std::string& l) {
            if (l.rfind("STAGE ", 0) == 0) { progress(j, 50, l.substr(6)); return; }
            if (l.rfind("RESULT ", 0) != 0) return;
            const auto a = l.find(' ', 7), b = a == std::string::npos ? a : l.find(' ', a + 1);
            if (b == std::string::npos) return;
            const size_t i = static_cast<size_t>(std::strtoul(l.c_str() + 7, nullptr, 10));
            if (i >= ops.size()) return;
            states[i] = l.substr(a + 1, b - a - 1);
            messages[i] = decode_b64(l.substr(b + 1));
        }, 2 * 3600 * 1000);
        std::string r = "[";
        bool all = true;
        for (size_t i = 0; i < ops.size(); ++i) {
            if (mode == "apply" && states[i] != "ok") all = false;
            if (mode == "check" && states[i] == "fail") all = false;
            r += std::string(i ? "," : "") + "{\"state\":" + mj::quote(states[i]) + ",\"message\":" + mj::quote(messages[i]) + "}";
        }
        j.result = "{\"results\":" + r + "]}";
        j.ok = all || mode == "check";
        if (!all) for (size_t i = 0; i < ops.size(); ++i) if (states[i] == "fail") { j.error = messages[i]; break; }
    }

    static std::string decode_b64(const std::string& in) {
        std::string out; int val = 0, bits = -8;
        for (unsigned char c : in) {
            int d;
            if (c >= 'A' && c <= 'Z') d = c - 'A'; else if (c >= 'a' && c <= 'z') d = c - 'a' + 26; else if (c >= '0' && c <= '9') d = c - '0' + 52;
            else if (c == '+') d = 62; else if (c == '/') d = 63; else break;
            val = (val << 6) | d; bits += 6;
            if (bits >= 0) { out.push_back(static_cast<char>((val >> bits) & 0xFF)); bits -= 8; }
        }
        return out;
    }

    std::string app_list_json() {
        const auto apps = host_.registry();
        std::lock_guard<std::mutex> l(mu_);
        std::string o = "[";
        int avail = 0;
        for (size_t i = 0; i < apps.size(); ++i) {
            const auto& a = apps[i];
            const AppMeta m = st_.apps.count(a.id) ? st_.apps.at(a.id) : AppMeta{};
            if (m.update == "yes") ++avail;
            o += std::string(i ? "," : "") + "{\"id\":" + mj::quote(a.id) + ",\"name\":" + mj::quote(a.name) + ",\"version\":" + mj::quote(a.version) +
                 ",\"source\":" + mj::quote(m.source) + ",\"policy\":" + mj::quote(m.policy) + ",\"effective_policy\":" + mj::quote(effective_policy(m, st_.settings)) +
                 ",\"pin\":" + mj::quote(m.pin) + ",\"latest\":" + mj::quote(m.latest) + ",\"update_available\":" + (m.update == "yes" ? "true" : "false") +
                 ",\"reason\":" + mj::quote(m.reason) + ",\"checked_ms\":" + std::to_string(m.checked_ms) + ",\"updatable\":" + (updatable_source(m.source) ? "true" : "false") +
                 ",\"rollback\":" + (std::any_of(m.history.begin(), m.history.end(), [](auto& h) { return h.action == "update" && h.result == "ok"; }) ? "true" : "false") + "}";
        }
        return o + "],\"updates_available\":" + std::to_string(avail);
    }
};

// ---------------------------------------------------------------- the endpoints

inline bool Library::handle(const std::string& method, const std::string& path, const std::string& query, const std::string& body, int& code, std::string& json) {
    auto fail = [&](int c, const std::string& e) { code = c; json = "{\"ok\":false,\"error\":" + mj::quote(e) + "}"; return true; };
    auto ok_job = [&](uint64_t id) { code = 200; json = "{\"ok\":true,\"job\":" + std::to_string(id) + "}"; return true; };
    auto query_id = [&]() -> uint64_t { const auto p = query.find("id="); return p == std::string::npos ? 0 : std::strtoull(query.c_str() + p + 3, nullptr, 10); };
    auto job_json = [&](const Job& j) {
        code = 200;
        json = "{\"ok\":" + std::string(j.ok ? "true" : "false") + ",\"job\":" + std::to_string(j.id) + ",\"kind\":" + mj::quote(j.kind) +
               ",\"done\":" + (j.done ? "true" : "false") + ",\"percent\":" + std::to_string(j.percent) + ",\"stage\":" + mj::quote(j.stage) +
               ",\"error\":" + mj::quote(j.error) + (j.result.empty() ? "" : ",\"result\":" + j.result) + "}";
        if (j.ok && j.result.size() > 1 && j.result.front() == '{') json = json.substr(0, json.size() - 1) + "," + j.result.substr(1);   // fields at the top too
        return true;
    };
    mj::Value v;
    const bool has_json = mj::parse(body, v) && v.is_obj();

    if (path == "/api/library" && method == "GET") {
        std::string apps = app_list_json();
        std::lock_guard<std::mutex> l(mu_);
        code = 200;
        json = "{\"ok\":true,\"settings\":" + settings_json(st_.settings) + ",\"last_check_ms\":" + std::to_string(st_.last_check_ms) +
               ",\"checking\":" + (busy_check_ ? "true" : "false") + ",\"apps\":" + apps + "}";
        return true;
    }
    if (path == "/api/library/settings" && method == "POST") {
        if (!has_json) return fail(400, "the body must be a JSON object");
        std::string err;
        std::lock_guard<std::mutex> l(mu_);
        if (!patch_settings(v, st_.settings, err)) return fail(400, err);
        save_locked();
        code = 200; json = "{\"ok\":true,\"settings\":" + settings_json(st_.settings) + "}";
        return true;
    }
    if (path == "/api/settings/integration") {
        if (method == "GET") { std::lock_guard<std::mutex> l(mu_); code = 200; json = integration_json(st_.integration); return true; }
        if (method != "POST") return fail(405, "GET or POST");
        if (!has_json) return fail(400, "the body must be a JSON object");
        std::string err;
        {
            std::lock_guard<std::mutex> l(mu_);
            if (!patch_integration(v, st_.integration, err)) return fail(400, err);
            save_locked();
            json = integration_json(st_.integration);
        }
        host_.integration_changed();
        code = 200;
        return true;
    }
    if (path == "/api/library/policy" && method == "POST") {
        if (!has_json) return fail(400, "the body must be a JSON object");
        const std::string id = v.str("id"), policy = v.str("policy"), pin = v.str("pin");
        if (!bundle_id_ok(id)) return fail(400, "bad app id");
        if (!policy.empty() && !policy_ok(policy)) return fail(400, "policy is auto, ask, off or \"\" (the default)");
        if (!version_ok(pin)) return fail(400, "bad pin version");
        std::lock_guard<std::mutex> l(mu_);
        auto& m = st_.apps[id];
        if (v.get("policy")) m.policy = policy;
        if (v.get("pin")) m.pin = pin;
        save_locked();
        code = 200; json = "{\"ok\":true}";
        return true;
    }
    if (path == "/api/library/install" && method == "POST") {
        if (!has_json) return fail(400, "the body must be {\"source\": ...}");
        const std::string source = v.str("source"), id = v.str("id"), policy = v.str("policy"), pin = v.str("pin");
        std::string kind, why;
        if (!wsm::wsmfile::detail::source_ok(source, kind, why)) return fail(400, why);
        if (!id.empty() && !bundle_id_ok(id)) return fail(400, "bad app id");
        if (!policy.empty() && !policy_ok(policy)) return fail(400, "bad policy");
        if (!version_ok(pin)) return fail(400, "bad pin version");
        return ok_job(start_job("install", [=, this](Job& j) { run_install(j, source, id, policy, pin); }));
    }
    if (path == "/api/library/check" && method == "POST") {
        { std::lock_guard<std::mutex> l(mu_); if (busy_check_) return fail(409, "a check is already running"); }
        const bool start = has_json && v.boolean("start_vm", false);
        return ok_job(start_job("check", [=, this](Job& j) { run_check(j, start); }));
    }
    if (path == "/api/library/update" && method == "POST") {
        if (!has_json) return fail(400, "the body must be {\"id\": ...} or {\"all\": true}");
        std::vector<std::string> ids;
        if (v.boolean("all", false)) {
            std::lock_guard<std::mutex> l(mu_);
            for (auto& [id, m] : st_.apps) if (m.update == "yes") ids.push_back(id);
            if (ids.empty()) return fail(409, "no updates are available; check first");
        } else {
            if (!bundle_id_ok(v.str("id"))) return fail(400, "bad app id");
            ids.push_back(v.str("id"));
        }
        const bool start = v.boolean("start_vm", true);   // a person asked: macOS may start
        return ok_job(start_job("update", [=, this](Job& j) {
            if (!ready(j, start)) return;
            int done = 0;
            for (auto& id : ids) done += run_update_one(j, id, ids.size() == 1);
            j.ok = ids.size() == 1 ? done == 1 || j.error.empty() : true;
            j.result = "{\"updated\":" + std::to_string(done) + "}";
            progress(j, 100, std::to_string(done) + " updated");
        }));
    }
    if (path == "/api/library/rollback" && method == "POST") {
        if (!has_json || !bundle_id_ok(v.str("id"))) return fail(400, "the body must be {\"id\": ...}");
        const std::string id = v.str("id");
        return ok_job(start_job("rollback", [=, this](Job& j) {
            if (!ready(j, true)) return;
            RegApp app;
            for (auto& a : host_.registry()) if (a.id == id) app = a;
            if (app.id.empty()) { j.error = "that app isn't installed"; return; }
            std::string out;
            host_.guest(helper("wsm-lib-update.sh", {"rollback", "--app", app.path}), [&](const std::string& l) { out += l + "\n"; }, 30 * 60000);
            const UpdateOut u = parse_update(out);
            {
                std::lock_guard<std::mutex> l(mu_);
                add_history(st_.apps[id], {host_.now_ms(), "rollback", app.version, "", u.result.empty() ? "fail" : u.result, u.message});
                save_locked();
            }
            if (u.result != "ok") { j.error = u.message.empty() ? "the earlier version couldn't be put back" : u.message; return; }
            const auto sp = u.message.rfind(' ');
            if (sp != std::string::npos) host_.set_registry_version(id, u.message.substr(sp + 1));
            host_.apps_changed();
            j.ok = true;
        }));
    }
    if (path == "/api/library/history" && method == "GET") {
        const auto p = query.find("id=");
        const std::string id = p == std::string::npos ? "" : query.substr(p + 3, query.find('&', p) - p - 3);
        std::lock_guard<std::mutex> l(mu_);
        code = 200; json = "{\"ok\":true,\"history\":" + history_json(st_.apps.count(id) ? st_.apps[id].history : std::vector<HistoryEntry>{}) + "}";
        return true;
    }
    if (path == "/api/library/inspect" && method == "POST") {
        // Body: {"path": "C:\\Users\\...\\App.dmg"} (or the path itself). A file seen before answers at once, without macOS.
        const std::string file = has_json ? v.str("path") : body;
        if (file.empty() || !host_.file_exists(file)) return fail(404, "that file couldn't be found");
        const std::string sha = host_.sha256_file(file);
        {
            std::lock_guard<std::mutex> l(mu_);
            if (const InspectResult* r = sha.size() == 64 ? find_inspect(st_, sha) : nullptr) {
                code = 200; json = "{\"ok\":true,\"done\":true,\"cached\":true," + inspect_json(*r).substr(1);
                return true;
            }
        }
        return ok_job(start_job("inspect", [=, this](Job& j) { run_inspect(j, file, sha); }));
    }
    if ((path == "/api/library/job" || path == "/api/library/inspect/job" || path == "/api/guest/config/job") && method == "GET") return job_json(job(query_id()));
    if (path == "/api/guest/config" && method == "POST") {
        if (!has_json) return fail(400, "the body must be {\"mode\": \"check\"|\"apply\", \"ops\": [...]}");
        const std::string mode = v.str("mode");
        if (mode != "check" && mode != "apply") return fail(400, "mode is check or apply");
        std::vector<std::string> ops;
        if (const mj::Value* a = v.get("ops"); a && a->is_arr())
            for (auto& o : a->a) {
                if (!o.is_str() || o.s.empty() || o.s.size() > 300000 || o.s.find_first_of("\n\r") != std::string::npos) return fail(400, "each op is one line");
                ops.push_back(o.s);
            }
        if (ops.empty()) return fail(400, "no ops");
        const bool start = v.boolean("start_vm", false);
        if (mode == "check" && !host_.mac_running()) return fail(409, "macOS is not running");
        return ok_job(start_job("guest", [=, this](Job& j) { run_guest_config(j, mode, ops, start); }));
    }
    if (path == "/api/guest/settings") {
        // The Mac's switches (wsmg settings). Run on this request's own thread, never queued behind a job: a read is
        // quick, and a change is one wsmg call. GET: {"ok":true,"settings":[...],"actions":[...]}. POST {"id","value"}
        // or {"action"}: the same plus "output" (what wsmg printed: an action's report).
        namespace gs = wsm::runtime::guest_settings;
        if (method != "GET" && method != "POST") return fail(405, "GET or POST");
        std::string cmd;
        if (method == "POST") {
            if (!has_json) return fail(400, "the body must be {\"id\": ..., \"value\": ...} or {\"action\": ...}");
            const std::string id = v.str("id"), value = v.str("value"), action = v.str("action");
            if (!action.empty()) {
                if (!gs::valid_word(action) || !id.empty()) return fail(400, "action is one lowercase word, without id");
                cmd = gs::run_command(action);
            } else {
                if (!gs::valid_word(id) || !gs::valid_word(value)) return fail(400, "id and value are lowercase words");
                cmd = gs::set_command(id, value);
            }
        }
        if (!host_.mac_running()) return fail(409, "macOS is not running");
        auto run = [&](const std::string& sh, int timeout_ms, std::string& out) {
            return host_.guest(sh, [&](const std::string& l) { if (out.size() < gs::kMaxOutput) out += l + "\n"; }, timeout_ms);
        };
        std::string output;
        if (!cmd.empty()) {
            const int rc = run(cmd, 180000, output);
            if (rc != 0) return fail(gs::status_for(rc), gs::error_for(rc, output));
        }
        std::string listing, view, err;
        const int rc = run(gs::read_command(), 30000, listing);
        if (rc != 0) return fail(gs::status_for(rc), gs::error_for(rc, listing));
        if (!gs::sanitize(listing, view, err)) return fail(500, err);
        code = 200;
        json = "{\"ok\":true," + (method == "POST" ? "\"output\":" + mj::quote(output) + "," : std::string()) + view.substr(1);
        return true;
    }
    return false;
}

}  // namespace wsm::library
