#pragma once
// `wsm config ...` (docs/wsmfile.md). validate, show and init work on the file alone; diff, apply, export and rollback
// ask wsmd (POST/GET /api/config/*), which owns the live settings. Pure: the caller passes the daemon call and the files
// (src/wsm-runtime/src/wsm_config_cli.hpp on Windows, tests/wsm_wsmfile_tests.cpp on Linux).
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "wsm/wsmfile/engine.hpp"

namespace wsm::wsmfile::cli {

struct Io {
    std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)> call;   // 0: no wsmd
    Loader read_file;
    std::function<bool(const std::string& path, const std::string& text)> write_file;
    std::function<bool(const std::string& path)> exists;
    std::function<std::string(const std::string&)> getenv_fn;
    std::string default_path;   // runtime\config\wsm.toml
};

inline const char* usage() {
    return "usage: wsm config validate [file]           check wsm.toml (errors with line:column)\n"
           "       wsm config show [file]               the merged result after [include]\n"
           "       wsm config diff [file]               what apply would change\n"
           "       wsm config apply [file] [--dry-run] [--no-rollback]\n"
           "       wsm config export [file]             write the current settings as wsm.toml (stdout without a file)\n"
           "       wsm config init [file] [--force]     write a commented starting file\n"
           "       wsm config rollback                  undo the last apply\n"
           "       wsm config path                      where the default wsm.toml is\n";
}

namespace detail {

inline void print_diags(const mj::Value& v, std::ostream& err) {
    const mj::Value* d = v.get("diagnostics");
    if (!d || !d->is_arr()) return;
    for (auto& e : d->a) err << e.str("text") << "\n";
}

// Prints wsmd's answer; returns the exit code (0 ok, 1 failed).
inline int daemon(const Io& io, const std::string& method, const std::string& path, const std::string& body, mj::Value& v, std::ostream& err) {
    std::string out;
    const int code = io.call ? io.call(method, path, body, out) : 0;
    if (code == 0) { err << "WSM is not running (wsmd does not answer on 127.0.0.1:17421). Start it, or use `wsm config validate` offline.\n"; return 1; }
    if (code == 404 && out.find("not_found") != std::string::npos) { err << "this wsmd is older than wsm.toml support: update WSM\n"; return 1; }
    if (!mj::parse(out, v) || !v.is_obj()) { err << "wsmd answered " << code << " with something that is not JSON\n"; return 1; }
    if (code != 200 && !v.get("steps")) { print_diags(v, err); err << (v.str("error").empty() ? "request failed" : v.str("error")) << "\n"; return 1; }
    return 0;
}

inline std::string status_label(const std::string& st) {
    if (st == "done") return "ok   ";
    if (st == "would_apply") return "plan ";
    if (st == "failed") return "FAIL ";
    if (st == "undone") return "undone";
    if (st == "undo_failed") return "UNDO FAILED";
    if (st == "done_no_undo") return "kept (no undo)";
    if (st == "deferred") return "later";
    if (st == "skipped") return "skip ";
    return st;
}

inline std::string request_body(const std::string& text, const std::string& path, bool dry, bool rollback, bool save) {
    return "{\"text\":" + mj::quote(text) + ",\"path\":" + mj::quote(path) + ",\"dry_run\":" + (dry ? "true" : "false") +
           ",\"rollback_on_error\":" + (rollback ? "true" : "false") + ",\"save\":" + (save ? "true" : "false") + "}";
}

}  // namespace detail

inline int run(const std::vector<std::string>& args, const Io& io, std::ostream& out, std::ostream& err) {
    const std::string sub = args.empty() ? "validate" : args[0];
    std::string file;
    bool dry = false, rollback = true, force = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--dry-run") dry = true;
        else if (a == "--no-rollback") rollback = false;
        else if (a == "--force") force = true;
        else if (!a.empty() && a[0] == '-') { err << "unknown option " << a << "\n" << usage(); return 2; }
        else if (file.empty()) file = a;
        else { err << "one file only\n" << usage(); return 2; }
    }
    const bool file_given = !file.empty();
    if (file.empty()) file = io.default_path;

    if (sub == "path") { out << io.default_path << "\n"; return 0; }
    if (sub == "help" || sub == "--help" || sub == "-h") { out << usage(); return 0; }

    if (sub == "init") {
        if (io.exists && io.exists(file) && !force) { err << file << " exists; use --force to replace it\n"; return 1; }
        if (!io.write_file || !io.write_file(file, init_template())) { err << "cannot write " << file << "\n"; return 1; }
        out << "Wrote " << file << ". Everything in it is commented out: applying it changes nothing until you uncomment keys.\n";
        return 0;
    }

    if (sub == "validate" || sub == "show") {
        const Loaded L = load(file, io.read_file, io.getenv_fn);
        for (auto& d : L.diags) err << format_diag(L, d) << "\n";
        if (!L.ok()) { err << file << ": not valid\n"; return 1; }
        if (sub == "show") { out << "schema_version = " << L.config.schema_version << "\n" << toml::write(L.merged); return 0; }
        size_t warnings = L.diags.size();
        out << file << ": ok" << (warnings ? " (" + std::to_string(warnings) + " warning" + (warnings == 1 ? "" : "s") + ")" : std::string()) << "\n";
        return 0;
    }

    if (sub == "diff" || sub == "apply") {
        std::string text, rerr;
        if (!io.read_file || !io.read_file(file, text, rerr)) { err << "cannot read " << file << (rerr.empty() ? "" : ": " + rerr) << "\n"; return 1; }
        mj::Value v;
        const std::string body = detail::request_body(text, file, dry, rollback, false);
        if (int rc = detail::daemon(io, "POST", "/api/config/" + sub, body, v, err)) return rc;
        detail::print_diags(v, err);
        if (!v.boolean("valid", true)) { err << file << ": not valid\n"; return 1; }
        if (sub == "diff") {
            out << v.str("text");
            return 0;
        }
        const mj::Value* steps = v.get("steps");
        if (steps && steps->is_arr()) {
            if (steps->a.empty()) out << "Nothing to change: WSM already matches " << file << ".\n";
            for (auto& s : steps->a) {
                const std::string st = s.str("status");
                out << "  " << detail::status_label(st) << "  " << s.str("summary") << (s.str("message").empty() ? "" : "  (" + s.str("message") + ")") << "\n";
            }
        }
        if (v.boolean("dry_run", false)) out << "Dry run: nothing was changed.\n";
        if (!v.boolean("ok", false)) {
            err << "apply failed: " << v.str("error") << (v.boolean("rolled_back", false) ? " (the steps already done were undone)" : "") << "\n";
            return 1;
        }
        if (v.boolean("restart_needed", false)) out << "Some changes take effect at the next start of macOS.\n";
        return 0;
    }

    if (sub == "export") {
        mj::Value v;
        if (int rc = detail::daemon(io, "GET", "/api/config/export", "", v, err)) return rc;
        const std::string text = v.str("text");
        if (!file_given) { out << text; return 0; }
        if (io.exists && io.exists(file) && !force) { err << file << " exists; use --force to replace it\n"; return 1; }
        if (!io.write_file || !io.write_file(file, text)) { err << "cannot write " << file << "\n"; return 1; }
        out << "Wrote WSM's current settings to " << file << ".\n";
        return 0;
    }

    if (sub == "rollback") {
        mj::Value v;
        if (int rc = detail::daemon(io, "POST", "/api/config/rollback", "{}", v, err)) return rc;
        const mj::Value* steps = v.get("steps");
        if (steps && steps->is_arr())
            for (auto& s : steps->a) out << "  " << detail::status_label(s.str("status")) << "  " << s.str("summary") << (s.str("message").empty() ? "" : "  (" + s.str("message") + ")") << "\n";
        if (!v.boolean("ok", false)) { err << "rollback: " << (v.str("message").empty() ? v.str("error") : v.str("message")) << "\n"; return 1; }
        out << "Rolled back the last apply.\n";
        return 0;
    }

    err << usage();
    return 2;
}

}  // namespace wsm::wsmfile::cli
