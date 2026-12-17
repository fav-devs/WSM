#pragma once
// `wsm macos27`: start the macOS 27 build and follow its stage and progress through wsmd's API
// (GET/POST /api/macos27/build, /api/macos27/status, /check, /remove-26, /license; docs/macos27.md).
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
    return s;
}

// Steps finished, as a whole percentage (the running step counts as not done).
inline int percent(const Status& s) {
    if (s.state == "done") return 100;
    if (s.count <= 0 || s.index < 0) return 0;
    return s.index * 100 / s.count;
}

// One status, as `wsm macos27 status` prints it.
inline std::string describe(const Status& s) {
    const std::string where = s.index >= 0 && s.count > 0
        ? "step " + std::to_string(s.index + 1) + " of " + std::to_string(s.count) + ": " + (s.label.empty() ? s.step : s.label)
        : s.step;
    if (s.state == "done") return "macOS 27 is built. It starts in place of macOS 26 from now on (docs/macos27.md).\n";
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

// 0 ok; 1 the build stopped with an error (status/watch) or a check failed; 2 usage; 4 wsmd not reachable or refused.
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
    if (a.size() > 1) { err << usage(); return 2; }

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
