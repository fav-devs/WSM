#pragma once
// qmp_locate.hpp - which QMP socket wsmd talks to (pure C++20, no Windows API; tests/wsm_qmp_locate_tests.cpp).
//
// WSM used to assume reims-ctl's QMP socket at <vm dir>\qmp.sock. The reims-ctl on the real Mac's PC creates it under
// %TEMP%\reims-ctl\<hash>.qmp instead, so every QMP call failed: wsmd kept macOS in "starting" for ever, and everything
// gated on "running" (the WSM bus watcher among them) never started. Now:
//   - WSM adds a QMP socket of its own, <vm dir>\wsm-ctl.sock, to vm.toml's extra args (next to wsm-in.sock and
//     wsm-cap.sock), so it never depends on where reims-ctl puts its socket;
//   - until a start has added it (an older vm.toml), the socket is looked for: another -qmp named in vm.toml (a
//     hand-made workaround), <vm dir>\qmp.sock (older reims-ctl), the newest %TEMP%\reims-ctl\*.qmp.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "qemu_extra_args.hpp"

namespace wsm::runtime::qmploc {

inline constexpr const char* kOwnSocket = "wsm-ctl.sock";

// The -qmp argument for WSM's own socket in `vm_dir` (backslashes or slashes), quoted for reims-ctl --extra-args.
inline std::string own_qmp_arg(const std::string& vm_dir) {
    return "-qmp " + qemu_extra_arg("unix:" + qemu_option_path(vm_dir) + "/" + kOwnSocket + ",server=on,wait=off");
}

// Does vm.toml (or a QEMU command line) already carry WSM's own socket for `vm_dir`?
inline bool has_own_qmp(const std::string& text, const std::string& vm_dir) {
    return text.find("unix:" + qemu_option_path(vm_dir) + "/" + kOwnSocket) != std::string::npos;
}

// The unix: paths of every -qmp in `text` (vm.toml's extra_args, a command line), in order, with QEMU's ",," unescaped
// and slashes as written.
inline std::vector<std::string> qmp_paths(const std::string& text) {
    std::vector<std::string> out;
    for (size_t at = text.find("-qmp"); at != std::string::npos; at = text.find("-qmp", at + 4)) {
        size_t u = text.find("unix:", at + 4);
        if (u == std::string::npos) break;
        // the value follows within the next couple of characters (a space, a quote, `", "` in a TOML array)
        if (u - (at + 4) > 6) continue;
        u += 5;
        std::string p;
        for (size_t i = u; i < text.size(); ++i) {
            const char c = text[i];
            if (c == ',') {
                if (i + 1 < text.size() && text[i + 1] == ',') { p += ','; ++i; continue; }
                break;
            }
            if (c == '"' || c == '\'' || c == ' ' || c == '\n' || c == '\r' || c == '\t') break;
            p += c;
        }
        if (!p.empty()) out.push_back(p);
    }
    return out;
}

// To Windows form (the sockets are files; `exists` is asked about these).
inline std::string win_path(std::string p) {
    for (auto& c : p) if (c == '/') c = '\\';
    return p;
}

inline bool ends_with(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

struct TempSocket {
    std::string path;      // %TEMP%\reims-ctl\<hash>.qmp
    uint64_t mtime = 0;    // any monotonic file time
};

struct Choice {
    std::string path;
    std::string from;      // "own", "vm.toml", "vm dir", "reims-ctl temp", "expected"
};

// `vm_dir` in Windows form; `vm_toml` its text; `exists` checks a path; `temp` reims-ctl's sockets under %TEMP%.
inline Choice choose(const std::string& vm_dir, const std::string& vm_toml, const std::function<bool(const std::string&)>& exists,
                     const std::vector<TempSocket>& temp) {
    const std::string own = vm_dir + "\\" + kOwnSocket;
    if (has_own_qmp(vm_toml, vm_dir) && exists(own)) return {own, "own"};
    for (const auto& p : qmp_paths(vm_toml)) {
        const std::string w = win_path(p);
        if (ends_with(w, "\\wsm-in.sock") || ends_with(w, "\\wsm-cap.sock") || ends_with(w, std::string("\\") + kOwnSocket)) continue;
        if (exists(w)) return {w, "vm.toml"};
    }
    if (exists(vm_dir + "\\qmp.sock")) return {vm_dir + "\\qmp.sock", "vm dir"};
    const TempSocket* best = nullptr;
    for (const auto& t : temp)
        if (!best || t.mtime > best->mtime) best = &t;
    if (best) return {best->path, "reims-ctl temp"};
    if (exists(own)) return {own, "own"};   // vm.toml rewritten since QEMU started: still the running one's socket
    return {own, "expected"};
}

} // namespace wsm::runtime::qmploc
