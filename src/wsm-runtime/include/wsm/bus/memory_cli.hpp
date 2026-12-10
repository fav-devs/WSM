#pragma once
// memory_cli.hpp - `wsm memory ...` on Windows (docs/adaptive-memory.md): a thin client of wsmd's
// GET/POST /api/settings/memory. Pure C++20 (the daemon call is passed in), so tests/bus/wsm_memory_cli_tests.cpp runs it
// on Linux.
//
//   wsm memory [status] [--json]          settings, the Mac's report, QEMU's working set and the release check
//   wsm memory release auto|off|trim|trim-reset  the host half (balloon= in vm.toml; applies at the next start of macOS)
//   wsm memory on|off                      adaptive memory as a whole (off: the Mac gets all of its RAM back)
//   wsm memory limit <MiB>|0               cap on what macOS may use (0 = none)
//   wsm memory verify [--json]             did released memory leave QEMU's working set? exit 0 returned, 1 partly or
//                                          kept, 3 nothing to judge yet (idle, measuring, or the bus is not open)
// The Mac half is `wsmg memory enable` inside macOS: both must be on before Windows gets RAM back.
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "../mini_json.hpp"

namespace wsm::bus::mem::cli {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;

inline const char* usage() {
    return "usage: wsm memory [status] [--json] | release auto|off|trim|trim-reset | on | off | limit <MiB>|0 | verify [--json]\n";
}

namespace detail {
inline std::string num(const runtime::mj::Value& o, const char* k) {
    const runtime::mj::Value* v = o.get(k);
    if (!v || v->t != runtime::mj::Value::T::Num) return "?";
    return std::to_string(static_cast<long long>(v->n));
}
inline bool flag(const runtime::mj::Value& o, const char* k) {
    const runtime::mj::Value* v = o.get(k);
    return v && v->t == runtime::mj::Value::T::Bool && v->b;
}
// 0 ok; 4 wsmd not reachable / refused (its error printed)
inline int checked(int code, const std::string& body, std::ostream& err) {
    if (code == 200) return 0;
    runtime::mj::Value v;
    std::string msg = code <= 0 ? "wsmd is not running" : "wsmd answered " + std::to_string(code);
    if (runtime::mj::parse(body, v) && v.is_obj() && !v.str("error").empty()) msg = v.str("error");
    err << "wsm memory: " << msg << "\n";
    return 4;
}
// The verify object back as JSON (flat: strings, whole numbers, booleans; it is ReleaseCheck::json()'s shape).
inline std::string flat_json(const runtime::mj::Value& o) {
    std::string r = "{";
    for (const auto& [k, v] : o.o) {
        r += (r.size() > 1 ? "," : "") + runtime::mj::quote(k) + ":";
        if (v.t == runtime::mj::Value::T::Num) r += std::to_string(static_cast<long long>(v.n));
        else if (v.t == runtime::mj::Value::T::Bool) r += v.b ? "true" : "false";
        else if (v.is_str()) r += runtime::mj::quote(v.s);
        else r += "null";
    }
    return r + "}";
}
inline int verify_exit(const std::string& verdict) {
    if (verdict == "returned") return 0;
    if (verdict == "partly" || verdict == "kept") return 1;
    return 3;
}
} // namespace detail

inline int memory_command(const std::vector<std::string>& args, const DaemonCall& call, std::ostream& out, std::ostream& err) {
    using runtime::mj::Value;
    std::vector<std::string> a;
    bool json = false;
    for (const auto& s : args) {
        if (s == "--json") json = true;
        else a.push_back(s);
    }
    const std::string sub = a.empty() ? "status" : a[0];
    std::string body, resp;

    if (sub == "release" && a.size() == 2) body = "{\"release\":" + runtime::mj::quote(a[1]) + "}";
    else if ((sub == "on" || sub == "off") && a.size() == 1) body = std::string("{\"adaptive\":") + (sub == "on" ? "true" : "false") + "}";
    else if (sub == "limit" && a.size() == 2) {
        const std::string& n = a[1];
        if (n.empty() || n.size() > 7 || n.find_first_not_of("0123456789") != std::string::npos) {
            err << "wsm memory: limit is a whole number of MiB (0 = none)\n";
            return 2;
        }
        body = "{\"limit_mib\":" + n + "}";
    } else if (!((sub == "status" || sub == "verify") && a.size() <= 1)) {
        err << usage();
        return 2;
    }

    const int code = call(body.empty() ? "GET" : "POST", "/api/settings/memory", body, resp);
    if (int rc = detail::checked(code, resp, err)) return rc;
    Value v;
    if (!runtime::mj::parse(resp, v) || !v.is_obj()) {
        err << "wsm memory: wsmd sent something that is not JSON\n";
        return 4;
    }
    const Value* st = v.get("state");
    static const Value empty_obj = [] { Value e; e.t = Value::T::Obj; return e; }();
    const Value& state = st && st->is_obj() ? *st : empty_obj;
    const Value* ver = state.get("verify");
    const std::string verdict = ver && ver->is_obj() ? ver->str("verdict") : "";

    if (sub == "verify") {
        if (json) {
            out << (ver && ver->is_obj() ? detail::flat_json(*ver) : std::string("{\"verdict\":\"\"}")) << "\n";
            return detail::verify_exit(verdict);
        }
        if (!detail::flag(state, "bus_open")) {
            out << "The WSM bus is not open (macOS is off, or this QEMU has no wsm-bus-pci): nothing to check.\n";
            return 3;
        }
        if (!ver) {
            out << "No release check yet (no report from the Mac, or QEMU's process cannot be read).\n";
            return 3;
        }
        out << "release check: " << verdict << "\n";
        if (verdict != "idle" || detail::num(*ver, "given_mib") != "?") {
            out << "  given back by macOS since the baseline: " << detail::num(*ver, "given_mib") << " MiB ("
                << detail::num(*ver, "baseline_age_s") << " s ago)\n"
                << "  QEMU working set fell by:              " << detail::num(*ver, "qemu_ws_drop_mib") << " MiB ("
                << detail::num(*ver, "ratio_pct") << "%), now " << detail::num(*ver, "qemu_ws_mib") << " MiB\n"
                << "  PC available RAM rose by:              " << detail::num(*ver, "pc_avail_gain_mib") << " MiB\n"
                << "  PC commit charge fell by:              " << detail::num(*ver, "pc_commit_drop_mib")
                << " MiB (trim keeps the section's commit: 0 is expected)\n";
        }
        if (verdict == "kept")
            out << "Windows kept the pages: is release off (wsm memory release trim, then restart macOS)?\n";
        return detail::verify_exit(verdict);
    }

    if (json) {
        out << resp << "\n";
        return 0;
    }
    if (const Value* n = v.get("note"); n && n->is_str()) out << n->s << "\n";
    // "auto" is resolved by wsmd (trim-reset on WSM's shared-section RAM); the state's "release" is what QEMU gets
    const std::string chosen = v.str("release");
    const std::string effective = state.str("release").empty() ? chosen : state.str("release");
    out << "adaptive memory: " << (detail::flag(v, "adaptive") ? "on" : "off") << "   release on Windows: " << chosen
        << (effective != chosen ? " (" + effective + ")" : std::string())
        << "   limit: " << (detail::num(v, "limit_mib") == "0" ? std::string("none") : detail::num(v, "limit_mib") + " MiB") << "\n";
    if (const std::string why = v.str("off_reason"); !why.empty())
        out << "  WSM turned release off: " << why << ". `wsm memory release auto` tries again\n";
    if (const std::string started = state.str("started_release"); !started.empty() && started != effective)
        out << "  this macOS was started with release " << started << "; the change applies at its next start\n";
    if (!detail::flag(state, "bus_open")) {
        out << "macOS: not connected (the WSM bus is not open)\n";
        if (const Value* b = state.get("bus"); b && b->is_obj() && !b->str("problem").empty())
            out << "  why: " << b->str("problem") << "\n";
        if (const Value* q = v.get("qmp"); q && q->is_obj() && !detail::flag(*q, "reachable")) {
            out << "  QEMU's control socket (QMP) does not answer at " << q->str("socket") << " (" << q->str("from") << ")";
            if (detail::num(*q, "qemu_pid") == "0") out << "; QEMU is not running\n";
            else out << "; the bus does not need it. Restart macOS: WSM then adds its own QMP socket to vm.toml\n";
        }
        return 0;
    }
    if (detail::flag(state, "reported")) {
        out << "macOS: " << detail::num(state, "used_mib") << " MiB in use, may use " << detail::num(state, "allowance_mib") << " of "
            << detail::num(state, "total_mib") << " MiB; balloon " << detail::num(state, "balloon_mib") << " MiB, released "
            << detail::num(state, "released_mib") << " MiB" << (detail::flag(state, "stale") ? "  (report is stale)" : "") << "\n";
        if (!detail::flag(state, "active")) out << "  wsm-memd is not steering the balloon: run `wsmg memory enable` in macOS\n";
        if (detail::num(state, "hinted_mib") != "0")
            out << "  free-page hints: " << detail::num(state, "hinted_mib") << " MiB of macOS's free memory handed to Windows so far\n";
    } else {
        out << "macOS: no report (wsm-memd not running: `wsmg memory enable` in macOS)\n";
    }
    out << "PC: " << detail::num(state, "pc_avail_mib") << " of " << detail::num(state, "pc_total_mib") << " MiB available"
        << (detail::flag(state, "pc_low") ? " (low)" : "");
    if (state.get("qemu_ws_mib")) out << "; QEMU working set " << detail::num(state, "qemu_ws_mib") << " MiB";
    out << "\n";
    if (const Value* st = state.get("stale_trim"); st && st->is_obj()) {
        if (detail::flag(*st, "stale"))
            out << "  macOS is not reporting: Windows trims QEMU toward its last use (not below "
                << detail::num(*st, "floor_mib") << " MiB)\n";
        if (detail::num(*st, "trims") != "0")
            out << "  trims while macOS was not reporting: " << detail::num(*st, "trims") << " (last "
                << detail::num(*st, "last_from_mib") << " -> " << detail::num(*st, "last_to_mib") << " MiB)\n";
    }
    if (!verdict.empty()) out << "release check: " << verdict << " (wsm memory verify)\n";
    return 0;
}

} // namespace wsm::bus::mem::cli
