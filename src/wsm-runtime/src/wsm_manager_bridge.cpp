// wsm_manager_bridge.dll: the native calls the WinUI Manager (src/wsm-manager-winui) needs and that must not go
// through wsmd's HTTP API. wsmd answers any local page (Access-Control-Allow-Origin: *), so passwords never travel
// over it. The WebView2 Manager (wsm_manager_launcher.cpp) runs this same code in-process; the WinUI app loads it
// with P/Invoke (Bridge.cs). Every function is C ABI, returns 1 on success and 0 on failure, and writes
// NUL-terminated UTF-8 into the caller's buffers.
#include "wsm/paths.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/session_secret.hpp"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <string>

namespace {
void put(const std::string& text, char* buf, int cap) {
    if (!buf || cap <= 0) return;
    const size_t n = (std::min)(text.size(), static_cast<size_t>(cap - 1));
    std::memcpy(buf, text.data(), n);
    buf[n] = '\0';
}
void wipe(std::string& s) {
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
    s.clear();
}
// The password must fit with its terminator; a truncated password would be worse than none.
int put_secret(std::string& secret, char* pw, int pw_cap, char* err, int err_cap) {
    if (!pw || pw_cap <= 0 || secret.size() >= static_cast<size_t>(pw_cap)) {
        wipe(secret);
        put("The password buffer is too small.", err, err_cap);
        return 0;
    }
    put(secret, pw, pw_cap);
    wipe(secret);
    return 1;
}
std::string root() { return wsm::core::resolve_wsm_root(); }
}

extern "C" {

__declspec(dllexport) int wsm_bridge_version() { return 1; }

__declspec(dllexport) int wsm_bridge_runtime_password_pending() {
    return wsm::runtime::runtime_password_pending(root()) ? 1 : 0;
}

__declspec(dllexport) int wsm_bridge_runtime_password_read(char* pw, int pw_cap, char* err, int err_cap) {
    std::string password, error;
    if (!wsm::runtime::read_runtime_password(root(), password, error)) {
        wipe(password);
        put(error.empty() ? "Password is unavailable." : error, err, err_cap);
        return 0;
    }
    return put_secret(password, pw, pw_cap, err, err_cap);
}

// After an interrupted change: ask macOS which password it accepts and keep that one. Needs the runtime awake.
__declspec(dllexport) int wsm_bridge_runtime_password_reconcile(char* err, int err_cap) {
    std::string error;
    if (wsm::runtime::reconcile_runtime_password(root(), error)) return 1;
    put(error.empty() ? "The pending password change couldn't be finished." : error, err, err_cap);
    return 0;
}

__declspec(dllexport) int wsm_bridge_runtime_password_change(const char* pw, char* err, int err_cap) {
    if (!pw) { put("No password given.", err, err_cap); return 0; }
    std::string password(pw), error;
    for (char c : password)
        if (c < 0x20 || c > 0x7e) { wipe(password); put("Use standard printable characters without line breaks.", err, err_cap); return 0; }
    if (password.size() < 8 || password.size() > 128) { wipe(password); put("Use 8 to 128 standard printable characters.", err, err_cap); return 0; }
    const bool ok = wsm::runtime::change_runtime_password(root(), password, error);
    wipe(password);
    if (!ok) put(error.empty() ? "Password could not be changed." : error, err, err_cap);
    return ok ? 1 : 0;
}

__declspec(dllexport) int wsm_bridge_session_password_read(char* pw, int pw_cap, char* err, int err_cap) {
    std::string password, error;
    if (!wsm::runtime::fullsession::load_password(root(), password, error)) {
        wipe(password);
        put(error.empty() ? "The password isn't available." : error, err, err_cap);
        return 0;
    }
    return put_secret(password, pw, pw_cap, err, err_cap);
}

} // extern "C"
