#pragma once
// `wsm macos27`: start the macOS 27 build, follow its stage and progress, and choose which macOS starts, through
// wsmd's API (GET/POST /api/macos27/build, /api/macos27/status, /switch, /apps, /check, /remove-26, /license;
// docs/macos27.md).
// Pure: the daemon call, the output streams and the wait between polls are passed in (unit tested on Linux).
#include <chrono>
#include <functional>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

#include "mini_json.hpp"

namespace wsm::runtime::macos27_cli {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;
using Sleep = std::function<void(int seconds)>;

inline const char* usage() {
    return "usage: wsm macos27 [status] [--json]\n"
           "       wsm macos27 build --accept-license   start the build, or carry on from the step it stopped at\n"
           "       wsm macos27 watch [--every S]        follow the build until it ends\n"
           "       wsm macos27 switch 26|27             start that macOS from now on (shuts the Mac down first; both stay)\n"
           "       wsm macos27 apps                     copy macOS 26's apps into macOS 27 again (WSM does it once by itself)\n"
           "       wsm macos27 check                    which macOS versions the disk has (changes nothing)\n"
           "       wsm macos27 remove-26 --yes          delete macOS 26 once macOS 27 works (cannot be undone)\n"
           "       wsm macos27 license                  open Liberator's license (PolyForm Noncommercial 1.0.0)\n"
           "Read docs/macos27.md first: the build takes hours, needs about 100 GB on the runtime's drive and\n"
           "35 GB free inside macOS 26, and downloads Liberator's kit from its official release.\n";
}

struct Status {
    bool ok = false;     // wsmd answered with a build status
    bool busy = false;
    std::string step, label, state, error, detail;
    int index = -1, count = 0;
    std::string job, job_error;   // busy with: "build", "apps", "to26", "to27"; why the last one stopped
    bool on26 = false;            // macOS 26 starts and 27 is parked on the disk
    bool can_go_26 = false;
    mj::Value apps;               // what the last copy of 26's apps did, or null
};

inline Status parse_status(const std::string& json) {
    Status s;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || !v.get("state")) return s;
    s.ok = true;
    s.busy = v.boolean("busy", false);
    s.step = v.str("step");
    s.label = v.str("label");
    s.state = v.str("state");
    s.error = v.str("error");
    s.detail = v.str("detail");
    s.index = static_cast<int>(v.num("index", -1));
    s.count = static_cast<int>(v.num("count", 0));
    s.job = v.str("job");
    s.job_error = v.str("job_error");
    s.on26 = v.boolean("on26", false);
    s.can_go_26 = v.boolean("can_go_26", false);
    if (const mj::Value* a = v.get("apps")) s.apps = *a;
    return s;
}

// Steps finished, as a whole percentage (the running step counts as not done).
inline int percent(const Status& s) {
    if (s.state == "done") return 100;
    if (s.count <= 0 || s.index < 0) return 0;
    return s.index * 100 / s.count;
}

// What the last copy of macOS 26's apps did, or "".
inline std::string describe_apps(const mj::Value& a) {
    if (!a.is_obj()) return "";
    if (!a.str("error").empty()) return "macOS 26's apps weren't copied: " + a.str("error") + "\n";
    std::string r = std::to_string(static_cast<int>(a.num("brought", 0))) + " apps came over from macOS 26.\n";
    if (!a.str("no_room").empty()) r += "  No room for: " + a.str("no_room") + "\n";
    if (!a.str("failed").empty()) r += "  Couldn't be copied: " + a.str("failed") + "\n";
    return r;
}

// One status, as `wsm macos27 status` prints it.
inline std::string describe(const Status& s) {
    if (s.busy && (s.job == "to26" || s.job == "to27" || s.job == "apps"))
        return std::string(s.job == "apps" ? "Copying macOS 26's apps into macOS 27" : "Switching to macOS " + s.job.substr(2)) +
               (s.detail.empty() ? "" : ": " + s.detail) + ".\n";
    const std::string stopped = s.job_error.empty() ? "" : "  The last change stopped: " + s.job_error + "\n";
    if (s.on26 && !s.busy)   // also after a rollback by hand, when no build state is left
        return "This runtime starts macOS 26. macOS 27 is still on the disk: `wsm macos27 switch 27` starts it.\n" + stopped;
    const std::string where = s.index >= 0 && s.count > 0
        ? "step " + std::to_string(s.index + 1) + " of " + std::to_string(s.count) + ": " + (s.label.empty() ? s.step : s.label)
        : s.step;
    if (s.state == "done")
        return "macOS 27 is built and starts in place of macOS 26." +
               std::string(s.can_go_26 ? " `wsm macos27 switch 26` goes back to macOS 26." : "") + "\n" + stopped + describe_apps(s.apps);
    if (s.state == "failed")
        return "The build stopped at " + where + ".\n  " + (s.error.empty() ? std::string("No reason was given.") : s.error) +
               "\nFix that, then run `wsm macos27 build --accept-license` again: it carries on from this step.\n";
    if (s.state == "running" || s.busy) {
        std::string r = "Building macOS 27, " + where + " (" + std::to_string(percent(s)) + "% of the steps done)" +
                        (s.busy ? "" : ", waiting for WSM to carry on") + ".\n";
        if (!s.detail.empty()) r += "  " + s.detail + "\n";
        return r;
    }
    return "macOS 27 has not been built. Start with `wsm macos27 build --accept-license` (docs/macos27.md).\n";
}

inline int daemon_error(const char* what, int code, const std::string& resp, std::ostream& err) {
    mj::Value v;
    std::string msg = code <= 0 ? "wsmd is not running" : "wsmd answered " + std::to_string(code);
    if (mj::parse(resp, v) && v.is_obj() && !v.str("error").empty()) msg = v.str("error");
    err << "wsm macos27 " << what << ": " << msg << "\n";
    return 4;
}

// The last check or removal (GET /api/macos27/status "last"), in one or two lines.
inline std::string describe_last(const mj::Value& last) {
    if (!last.is_obj()) return "No check has run yet.\n";
    if (!last.boolean("macos27", false))
        return "This runtime runs macOS " + (last.str("version").empty() ? std::string("26") : last.str("version")) + ", not macOS 27.\n";
    std::string r = "macOS " + last.str("version") + " is running.";
    if (last.boolean("removed", false)) r += " macOS 26 was removed.";
    else if (last.boolean("has26", false)) {
        const double mb = last.num("frees_mb", 0);
        r += " macOS 26 is still on the disk" + (mb > 0 ? " (removing it frees about " + std::to_string(static_cast<long long>(mb / 1000)) + " GB)" : std::string()) + ".";
    }
    if (!last.str("error").empty()) r += "\n  " + last.str("error");
    return r + "\n";
}

// 0 ok; 1 the build, a switch or a copy stopped with an error, or a check failed; 2 usage; 4 wsmd not reachable or refused.
inline int macos27_command(const std::vector<std::string>& args, const DaemonCall& call, std::ostream& out, std::ostream& err,
                           const Sleep& sleep = [](int s) { std::this_thread::sleep_for(std::chrono::seconds(s)); },
                           int max_polls = -1) {
    std::vector<std::string> a;
    bool json = false, accept = false, yes = false;
    int every = 15;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& s = args[i];
        if (s == "--json") json = true;
        else if (s == "--accept-license") accept = true;
        else if (s == "--yes") yes = true;
        else if (s == "--every" && i + 1 < args.size()) {
            try { every = std::stoi(args[++i]); } catch (...) { every = 0; }
            if (every < 2 || every > 3600) { err << "wsm macos27: --every takes 2 to 3600 seconds\n"; return 2; }
        } else a.push_back(s);
    }
    const std::string sub = a.empty() ? "status" : a[0];
    if (sub == "help" || sub == "--help" || sub == "-h") { out << usage(); return 0; }
    const std::string to = sub == "switch" && a.size() == 2 ? a[1] : "";
    if (sub == "switch" ? to != "26" && to != "27" : a.size() > 1) { err << usage(); return 2; }

    std::string resp;
    if (sub == "status" || sub == "watch") {
        std::string last_line;
        for (int polls = 0;; ++polls) {
            const int code = call("GET", "/api/macos27/build", "", resp);
            if (code != 200) return daemon_error(sub.c_str(), code, resp, err);
            const Status s = parse_status(resp);
            if (!s.ok) { err << "wsm macos27: wsmd sent no build status (is wsmd older than wsm?)\n"; return 4; }
            if (sub == "status") {
                if (json) out << resp << "\n"; else out << describe(s);
                return s.state == "failed" ? 1 : 0;
            }
            const std::string line = describe(s);
            if (line != last_line) { out << line; out.flush(); last_line = line; }
            if (!s.busy && s.state != "running") return s.state == "failed" ? 1 : 0;
            if (max_polls >= 0 && polls + 1 >= max_polls) return 0;
            sleep(every);
        }
    }
    if (sub == "build") {
        if (!accept) {
            err << "wsm macos27 build: pass --accept-license to confirm the build and accept Liberator's license\n"
                   "(PolyForm Noncommercial 1.0.0: `wsm macos27 license` opens it). WSM downloads the kit from its official\n"
                   "release inside macOS 26 and never ships it. Read docs/macos27.md first.\n";
            return 2;
        }
        const int code = call("POST", "/api/macos27/build", "{\"confirm\":true,\"license\":true}", resp);
        if (code != 202 && code != 200) return daemon_error("build", code, resp, err);
        out << "The macOS 27 build started (or carries on). Follow it with `wsm macos27 watch`; it takes hours, and WSM\n"
               "carries on by itself after a restart of macOS, WSM or Windows.\n";
        return 0;
    }
    if (sub == "switch" || sub == "apps") {
        const bool apps = sub == "apps";
        const int code = call("POST", apps ? "/api/macos27/apps" : "/api/macos27/switch",
                              apps ? "" : "{\"confirm\":true,\"to\":\"" + to + "\"}", resp);
        if (code != 202 && code != 200) return daemon_error(sub.c_str(), code, resp, err);
        std::string last_line;
        for (int polls = 0;; ++polls) {
            const int sc = call("GET", "/api/macos27/build", "", resp);
            if (sc != 200) return daemon_error(sub.c_str(), sc, resp, err);
            const Status s = parse_status(resp);
            if (!s.ok) { err << "wsm macos27: wsmd sent no status\n"; return 4; }
            if (!s.busy) {
                if (!s.job_error.empty()) { err << "wsm macos27 " << sub << ": " << s.job_error << "\n"; return 1; }
                if (apps) { out << describe_apps(s.apps); return s.apps.is_obj() && s.apps.boolean("ok", false) ? 0 : 1; }
                out << "macOS " << to << " starts from now on.\n";
                return 0;
            }
            const std::string line = describe(s);
            if (line != last_line) { out << line; out.flush(); last_line = line; }
            if (max_polls >= 0 && polls + 1 >= max_polls) return 0;
            sleep(5);
        }
    }
    if (sub == "check" || sub == "remove-26") {
        const bool remove = sub == "remove-26";
        if (remove && !yes) {
            err << "wsm macos27 remove-26: this deletes macOS 26 and everything in it for good (Recovery stays). Run\n"
                   "`wsm macos27 check` first, then pass --yes.\n";
            return 2;
        }
        const int code = call("POST", remove ? "/api/macos27/remove-26" : "/api/macos27/check", remove ? "{\"confirm\":true}" : "", resp);
        if (code != 202 && code != 200) return daemon_error(sub.c_str(), code, resp, err);
        out << (remove ? "Removing macOS 26 (minutes; up to 20 while macOS is still starting)...\n" : "Checking...\n");
        out.flush();
        for (int polls = 0;; ++polls) {
            sleep(remove ? 10 : 3);
            const int sc = call("GET", "/api/macos27/status", "", resp);
            if (sc != 200) return daemon_error(sub.c_str(), sc, resp, err);
            mj::Value v;
            if (!mj::parse(resp, v) || !v.is_obj()) { err << "wsm macos27: wsmd sent no status\n"; return 4; }
            if (!v.boolean("busy", false)) {
                const mj::Value* last = v.get("last");
                out << describe_last(last ? *last : mj::Value{});
                return last && last->is_obj() && last->str("error").empty() ? 0 : 1;
            }
            if (max_polls >= 0 && polls + 1 >= max_polls) return 0;
        }
    }
    if (sub == "license") {
        const int code = call("POST", "/api/macos27/license", "", resp);
        if (code != 200) return daemon_error("license", code, resp, err);
        out << "Opened Liberator's license in your browser.\n";
        return 0;
    }
    err << usage();
    return 2;
}

}  // namespace wsm::runtime::macos27_cli
