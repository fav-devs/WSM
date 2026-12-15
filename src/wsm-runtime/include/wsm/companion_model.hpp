#pragma once
// WSM Companion (the Mac menu-bar app that shows the Windows side), host side: the pure model (no OS
// calls, unit tested by wsm_companion_tests anywhere). Contract and security rules: docs/companion.md.
//
//   host -> guest  W <base64(json)>   the Windows apps WSM may launch, the open Windows windows, the
//                                     Windows folders as the Mac sees them, host/VM status
//                                     (send_guest_command(line, kMaxWLine))
//   guest -> host  L <base64(json)>   {"v":1,"kind":"app|file|folder|url|window","target":...}
//
// An L line is a request from inside the VM, so it is untrusted: check_launch() allows only
//   app     an id this host put in the last W (resolved to the Start-menu shortcut it stands for),
//   window  an id this host put in the last W,
//   file    a path under a shared drive (~/Windows/<letter>/...) that is not executable or a shortcut,
//   folder  a path under a shared drive (opened in Explorer),
//   url     http, https, mailto, tel (lk::check_url),
// never a command line, never a path outside the shared drives, and at most kLaunchBurst a minute.
#include <cctype>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "wsm/link_rules.hpp"
#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // base64

namespace wsm::runtime::companion {

inline constexpr size_t kMaxWLine = 61440;           // send_guest_command's ceiling for W
inline constexpr size_t kMaxWJson = 45 * 1024;       // base64 grows 4/3: 46080 * 4 / 3 = 61440
inline constexpr size_t kMaxLBytes = 16 * 1024;
inline constexpr int kLaunchBurst = 10;               // L requests acted on per minute

struct WinApp {
    std::string id;            // opaque token sent to the Mac (app_id_for)
    std::string name;
    std::string launch;        // host only, never sent: the .lnk path or AUMID it launches
    bool running = false;
};
struct WinWindow {
    std::string id;            // opaque token sent to the Mac
    std::string app_id;        // WinApp::id or ""
    std::string title;
    uint64_t hwnd = 0;         // host only
};
struct Folders { std::string documents, downloads, desktop, mac_outbox; };   // guest paths
struct HostInfo { std::string name, wsm_version, vm_state; int cpus = 0, ram_mb = 0, guest_cpus = 0, guest_ram_mb = 0; };
struct Snapshot {
    HostInfo host;
    Folders folders;
    std::vector<WinApp> apps;
    std::vector<WinWindow> windows;
};

// Stable 16-hex id for a launch target (FNV-1a 64 of the lower-cased text).
inline std::string app_id_for(const std::string& launch) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : launch) { h ^= static_cast<unsigned char>(std::tolower(c)); h *= 1099511628211ULL; }
    static const char* hex = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i) { s[static_cast<size_t>(i)] = hex[h & 15]; h >>= 4; }
    return s;
}
inline std::string window_id_for(uint64_t hwnd) { return "w" + std::to_string(hwnd); }

// A packaged (Store) app's AppUserModelID, "<PackageFamilyName>!<AppId>", e.g.
// "Microsoft.WindowsCalculator_8wekyb3d8bbwe!App". The family name is <Name>_<PublisherId> (13 base32
// characters). Only such ids are launched through IApplicationActivationManager; anything else (a path,
// a desktop app's id) is refused.
inline bool packaged_aumid_valid(const std::string& a) {
    if (a.size() < 17 || a.size() > 255) return false;
    const size_t bang = a.find('!'), us = a.rfind('_', bang);
    if (bang == std::string::npos || a.find('!', bang + 1) != std::string::npos) return false;
    if (us == std::string::npos || us == 0 || bang - us - 1 != 13 || bang + 1 == a.size()) return false;
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    for (size_t i = 0; i < us; ++i) if (!alnum(a[i]) && a[i] != '.' && a[i] != '-') return false;
    for (size_t i = us + 1; i < bang; ++i) if (!((a[i] >= 'a' && a[i] <= 'z') || (a[i] >= '0' && a[i] <= '9'))) return false;
    for (size_t i = bang + 1; i < a.size(); ++i) if (!alnum(a[i]) && a[i] != '.') return false;
    return a[0] != '.' && a[0] != '-';
}
// The package family name of a packaged app's AUMID ("" if it is not one).
inline std::string package_family_of(const std::string& aumid) {
    return packaged_aumid_valid(aumid) ? aumid.substr(0, aumid.find('!')) : std::string();
}

// ---------------------------------------------------------------- paths
// share_root: the guest path of the shared drives, e.g. "/Users/wsm/Windows" (mount_share: ~/Windows/<letter>).
inline bool windows_name_ok(const std::string& c) {
    if (c.empty() || c == "." || c == "..") return false;
    if (c.back() == '.' || c.back() == ' ') return false;            // Windows strips these: "a.exe." is a.exe
    for (unsigned char ch : c) if (ch < 0x20 || ch == 0x7f || std::string("<>:\"|?*\\").find(static_cast<char>(ch)) != std::string::npos) return false;
    std::string base = c.substr(0, c.find('.'));
    for (auto& ch : base) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    static const char* const dev[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    for (const char* d : dev) if (base == d) return false;
    if (base.size() == 4 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) && std::isdigit(static_cast<unsigned char>(base[3]))) return false;
    return true;
}

// "/Users/wsm/Windows/C/Users/bob/a.txt" -> "C:\Users\bob\a.txt". False for anything else.
inline bool guest_to_windows_path(const std::string& guest, std::string share_root, std::string& win, std::string* drive = nullptr) {
    while (share_root.size() > 1 && share_root.back() == '/') share_root.pop_back();
    if (guest.size() > 4096 || guest.compare(0, share_root.size() + 1, share_root + "/") != 0) return false;
    std::string rest = guest.substr(share_root.size() + 1);
    if (rest.empty() || !std::isalpha(static_cast<unsigned char>(rest[0])) || (rest.size() > 1 && rest[1] != '/')) return false;
    char d = static_cast<char>(std::toupper(static_cast<unsigned char>(rest[0])));
    win = std::string(1, d) + ":\\";
    if (drive) *drive = std::string(1, d);
    size_t i = rest.size() > 1 ? 2 : 1;
    bool first = true;
    while (i < rest.size()) {
        size_t j = rest.find('/', i);
        std::string comp = rest.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (comp.empty()) { if (j == std::string::npos) break; i = j + 1; continue; }   // "//" or a trailing "/"
        if (!windows_name_ok(comp)) return false;
        if (!first) win += '\\';
        win += comp;
        first = false;
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return true;
}
// "C:\Users\bob\Documents" -> "/Users/wsm/Windows/C/Users/bob/Documents" (for the W folders).
inline std::string windows_to_guest_path(const std::string& win, std::string share_root) {
    while (share_root.size() > 1 && share_root.back() == '/') share_root.pop_back();
    if (win.size() < 2 || !std::isalpha(static_cast<unsigned char>(win[0])) || win[1] != ':') return {};
    std::string out = share_root + "/" + std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(win[0]))));
    for (size_t i = 2; i < win.size(); ++i) {
        char c = win[i] == '\\' ? '/' : win[i];
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out += c;
    }
    while (out.size() > share_root.size() + 2 && out.back() == '/') out.pop_back();
    return out;
}

// File types WSM never opens from an L line: anything Windows runs, installs or follows.
inline bool executable_extension(const std::string& win_path) {
    size_t slash = win_path.find_last_of('\\'), dot = win_path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return false;
    std::string e = win_path.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const char* const bad[] = {
        "exe", "com", "bat", "cmd", "ps1", "psm1", "psd1", "ps1xml", "ps2", "ps2xml", "psc1", "psc2", "vbs", "vbe", "js", "jse",
        "wsf", "wsh", "ws", "wsc", "msi", "msp", "mst", "msix", "msixbundle", "appx", "appxbundle", "appinstaller", "scr", "pif",
        "lnk", "url", "website", "hta", "cpl", "msc", "jar", "reg", "inf", "scf", "application", "appref-ms", "gadget", "chm",
        "dll", "sys", "drv", "ocx", "library-ms", "searchconnector-ms", "settingcontent-ms", "diagcab", "msh", "msh1", "msh2",
        "mshxml", "msh1xml", "msh2xml", "iso", "img", "vhd", "vhdx", "xll", "xlam", "ppam", "sct", "shb", "shs", "theme",
        "themepack", "desktopthemepack", "rdp", "py", "pyw", "pl", "rb", "sh", "bash",
        // also run on open, without a prompt, by common handlers (Python launcher zipapps and bytecode, Ruby, AutoHotkey/AutoIt,
        // Windows Sandbox, Excel add-ins and web queries, Word macro templates, Java Web Start)
        "pyz", "pyzw", "pyc", "pyo", "rbw", "ahk", "au3", "wsb", "xla", "iqy", "slk", "dotm", "jnlp"};
    for (const char* b : bad) if (e == b) return true;
    return false;
}

// ---------------------------------------------------------------- W
inline std::string w_json(const Snapshot& s, size_t max_bytes = kMaxWJson) {
    auto head = [&] {
        std::string o = "{\"v\":1,\"host\":{\"name\":" + mj::quote(s.host.name) +
                        ",\"wsm_version\":" + mj::quote(s.host.wsm_version) + ",\"vm_state\":" + mj::quote(s.host.vm_state) +
                        ",\"cpus\":" + std::to_string(s.host.cpus) + ",\"ram_mb\":" + std::to_string(s.host.ram_mb) +
                        ",\"guest_cpus\":" + std::to_string(s.host.guest_cpus) + ",\"guest_ram_mb\":" + std::to_string(s.host.guest_ram_mb) +
                        "},\"folders\":{\"documents\":" + mj::quote(s.folders.documents) + ",\"downloads\":" + mj::quote(s.folders.downloads) +
                        ",\"desktop\":" + mj::quote(s.folders.desktop) + ",\"mac_outbox\":" + mj::quote(s.folders.mac_outbox) + "}";
        return o;
    };
    auto app = [](const WinApp& a) {
        return "{\"id\":" + mj::quote(a.id) + ",\"name\":" + mj::quote(nt::clip(a.name, 128)) + ",\"running\":" + (a.running ? "true" : "false") + "}";
    };
    auto win = [](const WinWindow& w) {
        return "{\"id\":" + mj::quote(w.id) + ",\"app\":" + mj::quote(w.app_id) + ",\"title\":" + mj::quote(nt::clip(w.title, 160)) + "}";
    };
    // Windows first (what is open now), then apps; whatever does not fit is left out and "truncated" says so.
    std::string base = head(), wins, apps;
    bool truncated = false;
    const size_t tail = 64;
    for (const auto& w : s.windows) {
        std::string e = win(w);
        if (base.size() + wins.size() + e.size() + tail > max_bytes) { truncated = true; break; }
        wins += (wins.empty() ? "" : ",") + e;
    }
    for (const auto& a : s.apps) {
        std::string e = app(a);
        if (base.size() + wins.size() + apps.size() + e.size() + tail > max_bytes) { truncated = true; break; }
        apps += (apps.empty() ? "" : ",") + e;
    }
    return base + ",\"windows\":[" + wins + "],\"apps\":[" + apps + "]" + (truncated ? ",\"truncated\":true" : "") + "}";
}
inline std::string w_line(const Snapshot& s) { return "W " + nt::b64_encode_str(w_json(s)); }

// ---------------------------------------------------------------- L
enum class Kind { App, File, Folder, Url, Window };
inline const char* kind_name(Kind k) {
    switch (k) { case Kind::App: return "app"; case Kind::File: return "file"; case Kind::Folder: return "folder"; case Kind::Url: return "url"; case Kind::Window: return "window"; }
    return "?";
}

struct Decision {
    bool allowed = false;
    Kind kind = Kind::App;
    std::string reason;        // why not (for the log; never shown as a path to the user)
    std::string resolved;      // App: the launch target; File/Folder: the Windows path; Url: the URL; Window: the window id
    uint64_t hwnd = 0;         // Window
};

// shared_drives: the drive letters mounted in the guest (WebDavServer::set_share), e.g. {"C","D"}.
inline Decision check_launch(const std::string& b64, const Snapshot& cur, const std::string& share_root,
                             const std::vector<std::string>& shared_drives) {
    Decision d;
    if (b64.size() > kMaxLBytes * 2) { d.reason = "too long"; return d; }
    std::string json;
    if (!nt::b64_decode_strict(b64, json)) { d.reason = "bad base64"; return d; }
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.num("v", 0) != 1) { d.reason = "bad json"; return d; }
    std::string kind = v.str("kind"), target = v.str("target");
    if (target.empty() || target.size() > 4096) { d.reason = "no target"; return d; }
    for (unsigned char c : target) if (c < 0x20 || c == 0x7f) { d.reason = "control characters"; return d; }
    if (kind == "app") {
        d.kind = Kind::App;
        for (const auto& a : cur.apps) if (a.id == target && !a.launch.empty()) { d.allowed = true; d.resolved = a.launch; return d; }
        d.reason = "unknown app id";
        return d;
    }
    if (kind == "window") {
        d.kind = Kind::Window;
        for (const auto& w : cur.windows) if (w.id == target && w.hwnd) { d.allowed = true; d.resolved = w.id; d.hwnd = w.hwnd; return d; }
        d.reason = "unknown window id";
        return d;
    }
    if (kind == "url") {
        d.kind = Kind::Url;
        if (lk::check_url(target) != lk::UrlCheck::Ok) { d.reason = "url not allowed"; return d; }
        d.allowed = true; d.resolved = target;
        return d;
    }
    if (kind == "file" || kind == "folder") {
        d.kind = kind == "file" ? Kind::File : Kind::Folder;
        std::string win, drive;
        if (!guest_to_windows_path(target, share_root, win, &drive)) { d.reason = "not under the shared drives"; return d; }
        bool shared = false;
        for (const auto& s : shared_drives) if (!s.empty() && std::toupper(static_cast<unsigned char>(s[0])) == drive[0]) shared = true;
        if (!shared) { d.reason = "drive not shared"; return d; }
        if (d.kind == Kind::File && (win.size() <= 3 || executable_extension(win))) { d.reason = "file type not allowed"; return d; }
        d.allowed = true; d.resolved = win;
        return d;
    }
    d.reason = "unknown kind";
    return d;
}

// At most kLaunchBurst allowed requests per rolling minute (a looping script in the VM must not open
// a thousand Explorer windows).
class LaunchGate {
public:
    bool allow(int64_t now_ms) {
        while (!recent_.empty() && now_ms - recent_.front() >= 60000) recent_.pop_front();
        if (static_cast<int>(recent_.size()) >= kLaunchBurst) return false;
        recent_.push_back(now_ms);
        return true;
    }
private:
    std::deque<int64_t> recent_;
};

// The W folders from the Windows known folders (SHGetKnownFolderPath on the host side).
inline Folders folders_for(const std::string& documents_win, const std::string& downloads_win, const std::string& desktop_win,
                           const std::string& share_root) {
    Folders f;
    f.documents = windows_to_guest_path(documents_win, share_root);
    f.downloads = windows_to_guest_path(downloads_win, share_root);
    f.desktop = windows_to_guest_path(desktop_win, share_root);
    if (!f.downloads.empty()) f.mac_outbox = f.downloads + "/From Mac";
    return f;
}

// ---------------------------------------------------------------- wsmd glue
// One per wsmd (guard with the daemon's mutex). The Windows side fills the Snapshot (Start-menu apps,
// EnumWindows, known folders, VM status) and calls update(); whatever line it returns goes to the guest
// with send_guest_command(line, kMaxWLine). Every L line from on_guest_event goes through on_launch();
// only an allowed Decision is acted on (ShellExecuteW for app/file/folder/url, SetForegroundWindow for
// window), and the Windows side re-checks the file type on the final path (GetFinalPathNameByHandleW)
// because a link on the share can point elsewhere.
struct LogEntry { int64_t at_ms = 0; std::string kind, outcome; };
class Hub {
public:
    std::string share_root = "/Users/wsm/Windows";
    std::vector<std::string> shared_drives;

    // Returns the W line to send when the document changed (or force), else "".
    std::string update(Snapshot s, bool force = false) {
        cur_ = std::move(s);
        std::string line = w_line(cur_);
        if (!force && line == last_sent_) return {};
        last_sent_ = line;
        return line;
    }
    void reconnected() { last_sent_.clear(); }   // the guest lost its copy: next update() resends
    const Snapshot& current() const { return cur_; }

    Decision on_launch(const std::string& b64, int64_t now_ms) {
        Decision d = check_launch(b64, cur_, share_root, shared_drives);
        if (d.allowed && !gate_.allow(now_ms)) { d.allowed = false; d.reason = "rate limited"; }
        log_.push_back({now_ms, kind_name(d.kind), d.allowed ? "allowed" : d.reason});
        while (log_.size() > 50) log_.pop_front();
        return d;
    }
    // `at` is the daemon's monotonic clock; now_ms (same clock, when given) lets a client show "2 min ago".
    std::string log_json(int64_t now_ms = -1) const {
        std::string o = now_ms >= 0 ? "{\"now_ms\":" + std::to_string(now_ms) + ",\"log\":[" : std::string("{\"log\":[");
        for (size_t i = 0; i < log_.size(); ++i)
            o += (i ? "," : "") + std::string("{\"at\":") + std::to_string(log_[i].at_ms) + ",\"kind\":" + mj::quote(log_[i].kind) +
                 ",\"outcome\":" + mj::quote(log_[i].outcome) + "}";
        return o + "]}";
    }
private:
    Snapshot cur_;
    std::string last_sent_;
    LaunchGate gate_;
    std::deque<LogEntry> log_;
};

// Daemon endpoints (docs/companion.md):
//   GET  /api/companion/snapshot   the W document as the Mac sees it (launch targets stay out)
//   POST /api/companion/push       resend W now                         -> {"ok":bool}
//   GET  /api/companion/log        the last 50 L decisions (kind + outcome, no targets) and now_ms
struct ApiResponse { int status = 200; std::string json; };
inline std::optional<ApiResponse> handle_api(const std::string& method, const std::string& path, Hub& hub,
                                             const std::function<bool(const std::string&)>& send, int64_t now_ms = -1) {
    if (path == "/api/companion/snapshot") {
        if (method != "GET") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        return ApiResponse{200, w_json(hub.current())};
    }
    if (path == "/api/companion/log") {
        if (method != "GET") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        return ApiResponse{200, hub.log_json(now_ms)};
    }
    if (path == "/api/companion/push") {
        if (method != "POST") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        std::string line = hub.update(hub.current(), true);
        bool ok = send && send(line);
        return ApiResponse{ok ? 200 : 503, std::string("{\"ok\":") + (ok ? "true" : "false") + "}"};
    }
    return std::nullopt;
}

// Sample data for UI work without Windows APIs (Manager page) and for tests.
inline Snapshot stub_snapshot() {
    Snapshot s;
    s.host = {"DESKTOP-WSM", "0.2.6", "running", 16, 32768, 6, 8192};
    s.folders = folders_for("C:\\Users\\me\\Documents", "C:\\Users\\me\\Downloads", "C:\\Users\\me\\Desktop", "/Users/wsm/Windows");
    const char* lnk = "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Notepad.lnk";
    s.apps.push_back({app_id_for(lnk), "Notepad", lnk, true});
    const char* calc = "Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
    s.apps.push_back({app_id_for(calc), "Calculator", calc, false});
    s.windows.push_back({window_id_for(0x1234), s.apps[0].id, "notes.txt - Notepad", 0x1234});
    return s;
}

}  // namespace wsm::runtime::companion
