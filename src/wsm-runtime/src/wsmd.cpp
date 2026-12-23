#include "wsm/child_processes.hpp"
#include "wsm/busy_leases.hpp"
#include "wsm/api_auth.hpp"
#include "wsm/local_origin.hpp"
#include "wsm/api_events.hpp"
#include "wsm/event_log.hpp"
#include "wsm/tray_icon.hpp"
#include "wsm/icon_builder.hpp"
#include <algorithm>
#include <cstdlib>
#include "wsm/process_identity.hpp"
#include "wsm/manager_window.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/gpu_select.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/protocol.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/webdav_server.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/notify_api.hpp"
#include "wsm/canvas_api.hpp"
#include "wsm/canvas_display.hpp"
#include "wsm/guest_display_api.hpp"
#include "wsmfile_service.hpp"
#include "app_library_wiring.hpp"
#include "wsm/notify_service.hpp"
#include "wsm/desktop_api.hpp"
#include "wsm/resource_profiles.hpp"
#include "wsm/desktop_hotkey.hpp"
#include "wsm/tray_menu.hpp"
#include "wsm/hotkey_manager.hpp"
#include "wsm/host_governor.hpp"
#include "wsm/audio_input.hpp"
#include "wsm/dev_tools.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/app_installer.hpp"
#include <regex>
#include "wsm/diagnostic_output.hpp"
#include "wsm/reims_registry.hpp"
#include "wsm/network_service.hpp"
#include "wsm/usb_passthrough.hpp"
#include "usb_dedicated_backend.hpp"
#include "wsm/devices/device_host.hpp"
#include "wsm/usb_bridge.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/runtime_idle.hpp"
#include "wsm/wsmd_instance.hpp"
#include "wsm/updater.hpp"
#include "wsm/restore_manager.hpp"
#include "wsm/full_session_ctl.hpp"
#include "wsm/session_secret.hpp"
#include "wsm/guest_script.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_guest_detect.hpp"
#include "wsm/guest_integration.hpp"
#include "wsm/macos_sip.hpp"
#include "wsm/macos_glass.hpp"
#include "wsm/agent_policy.hpp"
#include "wsm/terminal_profile_win.hpp"
#include "guest_bundle.hpp"
#include "companion_host.hpp"
#include "mac_apps_taskbar.hpp"
#include "clip_transfer.hpp"
#include "drag_out.hpp"
#include "wsm/macos27.hpp"
#include "wsm/macos27_build_runner.hpp"
#include "wsm/opencore_switch.hpp"
#include "wsm/setup_messages.hpp"
#include "wsm/graphics_fallback.hpp"
#include "wsm/drive_kind.hpp"
#include <shobjidl.h>

#include "wsm/wake_proxy.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <intrin.h>
#include <cstring>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include "wsm/service_port.hpp"

#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <random>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")

namespace {

// Settings > macOS 27: whether this runtime is macOS 27 with macOS 26 still on its disk, and the
// removal of 26 (macos27.hpp). One job at a time; its last result is kept in
// runtime\config\macos27.json so Settings shows it after a restart of WSM too.
struct Macos27Job {
    std::mutex m;
    bool busy = false;
    std::string phase;   // "checking" or "removing" while busy
};
Macos27Job& macos27_job() { static Macos27Job j; return j; }
std::string json_escape_str(const std::string& s);

std::string macos27_report_json(bool is27, const std::string& version, const wsm::runtime::Remove26Report& r,
                                bool applied, bool recovery_file) {
    std::ostringstream o;
    o << "{\"checked\":true,\"macos27\":" << (is27 ? "true" : "false")
      << ",\"version\":\"" << json_escape_str(version) << "\""
      << ",\"has26\":" << (is27 && r.ok && !r.nothing && !applied ? "true" : "false")
      << ",\"frees_mb\":" << r.frees_mb
      << ",\"removed\":" << (applied && r.ok && !r.nothing ? "true" : "false")
      << ",\"recovery_kept\":" << (r.recovery_kept ? "true" : "false")
      << ",\"recovery_file\":" << (recovery_file ? "true" : "false")
      << ",\"error\":\"" << json_escape_str(r.error) << "\"}";
    return o.str();
}

std::string read_file_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string read_full_http_request(SOCKET client) {
    DWORD timeout_ms = 2000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    std::string req;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (req.size() < 262144) {
        int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                // Case-insensitive search for Content-Length
                std::string lower = req.substr(0, header_end);
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    size_t val_start = cl_pos + 15;
                    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) ++val_start;
                    content_length = static_cast<size_t>(std::strtoull(lower.c_str() + val_start, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos) {
            size_t body_have = req.size() - (header_end + 4);
            if (body_have >= content_length) break;
        }
    }
    return req;
}

std::string pick_macos_file_dialog() {
    std::string out;
    // Run GetOpenFileNameW on a dedicated STA thread so it never deadlocks wsmd's MTA thread
    std::thread sta_dlg([&]() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file_buf[MAX_PATH * 4] = {};
        HWND owner = wsm::runtime::find_manager_window();
        if (owner) SetForegroundWindow(owner);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = L"macOS Apps & Installers (*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg)\0*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.lpstrTitle = L"Select a macOS Application (.dmg, .pkg, .zip)";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            int len = WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                out.resize(static_cast<size_t>(len - 1));
                WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, out.data(), len, nullptr, nullptr);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    sta_dlg.join();
    return out;
}

std::string extract_http_body(const std::string& req) {
    auto pos = req.find("\r\n\r\n");
    if (pos == std::string::npos) return {};
    return req.substr(pos + 4);
}

std::string pick_storage_folder(const wchar_t* title = L"Choose a drive or folder for the macOS runtime") {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(title);
            if (SUCCEEDED(picker->Show(wsm::runtime::find_manager_window()))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}

// Setup > "Use an installer I already have…" (#191): a macOS-*-offline-installer.img made by
// WSM or reims-ctl earlier, on this PC or another one.
std::string pick_installer_file() {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            const COMDLG_FILTERSPEC types[] = {{L"macOS offline installer (*-offline-installer.img)", L"*-offline-installer.img"},
                                               {L"Disk images (*.img)", L"*.img"}};
            picker->SetFileTypes(2, types);
            picker->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(L"Choose a macOS offline installer");
            if (SUCCEEDED(picker->Show(wsm::runtime::find_manager_window()))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}

std::atomic<bool> g_running{true};

BOOL WINAPI console_ctrl_handler(DWORD) {
    g_running.store(false);
    return TRUE;
}

// wsmd.exe started by itself from Explorer: an old taskbar pin of a Mac window (before those windows carried
// a relaunch command) or a double click. Its console window must not stay on screen (#202). When the service
// already runs, show WSM instead and end; otherwise hide the console and run as usual. Started from a
// terminal (more than one process on the console) or by WSM's launchers (no visible console), nothing changes.
bool started_alone_from_explorer() {
    HWND console = GetConsoleWindow();
    DWORD ids[4]{};
    return console && IsWindowVisible(console) && GetConsoleProcessList(ids, 4) == 1;
}

// Value of an HTTP request header (case-insensitive name), or "" when absent.
std::string http_header(const std::string& req, const std::string& name) {
    size_t end = req.find("\r\n\r\n");
    std::string head = req.substr(0, end);
    std::string lname = name;
    for (char& c : lname) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t pos = head.find("\r\n");
    while (pos != std::string::npos) {
        size_t start = pos + 2, next = head.find("\r\n", start);
        std::string line = head.substr(start, next == std::string::npos ? std::string::npos : next - start);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = line.substr(0, colon);
            for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (key == lname) {
                size_t v = line.find_first_not_of(" \t", colon + 1);
                if (v == std::string::npos) return {};
                size_t ve = line.find_last_not_of(" \t");
                return line.substr(v, ve - v + 1);
            }
        }
        pos = next;
    }
    return {};
}

// Only WSM's own pages (served from this port) and WSM's own programs may use the API.
// Web pages on other sites are refused: the browser marks their requests with Origin /
// Sec-Fetch-Site, and DNS-rebinding pages arrive with a foreign Host header.
bool request_allowed(const std::string& req) {
    static const char* hosts[] = {"127.0.0.1", "127.0.0.1:17421", "localhost", "localhost:17421"};
    static const char* origins[] = {"http://127.0.0.1:17421", "http://localhost:17421"};
    std::string host = http_header(req, "Host");
    bool host_ok = false;
    for (const char* h : hosts) host_ok = host_ok || _stricmp(host.c_str(), h) == 0;
    if (!host_ok) return false;
    std::string origin = http_header(req, "Origin");
    if (!origin.empty()) {
        bool origin_ok = false;
        for (const char* o : origins) origin_ok = origin_ok || _stricmp(origin.c_str(), o) == 0;
        if (!origin_ok) return false;
    }
    std::string site = http_header(req, "Sec-Fetch-Site");
    if (!site.empty() && site != "same-origin" && site != "none") return false;
    return true;
}

std::string http_response(int code, const std::string& status, const std::string& body,
                          const std::string& content_type = "application/json") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        // No Access-Control-Allow-Origin: no web page may read wsmd's answers or send it the token header
        // (docs/architecture.md, "Talking to wsmd"). Its clients are native: the Manager, wsm.exe, scripts.
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

// True unless the request carries an Origin header from a web page other than WSM's own (127.0.0.1 /
// localhost). A browser tab on any site can reach 127.0.0.1 too; tools (wsm.exe, curl) send no Origin.
// Minutes a paused Mac idles before "Free memory when idle" shuts it down: the marker file holds "on <minutes>" (default 7).
static int idle_shutdown_minutes(const std::string& root) {
    std::ifstream f(root + "\\runtime\\config\\idle-shutdown"); std::string w; int m = 0;
    return (f >> w >> m && m >= 1 && m <= 1440) ? m : 7;
}

static bool local_origin(const std::string& req) {
    const std::string head = req.substr(0, req.find("\r\n\r\n"));
    std::string lower = head;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto o = lower.find("\r\norigin:");
    if (o == std::string::npos) return true;
    const auto e = head.find("\r\n", o + 2);
    std::string origin = head.substr(o + 9, e == std::string::npos ? std::string::npos : e - o - 9);
    origin.erase(0, origin.find_first_not_of(" \t"));
    while (!origin.empty() && (origin.back() == ' ' || origin.back() == '\t')) origin.pop_back();
    auto host_is = [&](const std::string& scheme_host) {
        return origin == scheme_host || origin.rfind(scheme_host + ":", 0) == 0;   // no "127.0.0.1.evil.com"
    };
    return origin == "null" || host_is("http://127.0.0.1") || host_is("http://localhost") || host_is("https://127.0.0.1") || host_is("http://[::1]");
}

std::string url_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        // Only a real "%XX" is decoded: std::stoi throws on "%zz", and an uncaught throw on a request thread ends wsmd
        // (GET /api/apps/icon is answered without the token).
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) && std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16))); i += 2;
        }
        else if (s[i] == '+') out.push_back(' ');
        else out.push_back(s[i]);
    }
    return out;
}

// The app's icon as PNG: the PNG payload stored inside the .ico written at import time.
std::string icon_png_cached(const std::string& root, const wsm::runtime::AppBundleInfo& info, int want = 256) {
    std::string ico = root + "\\runtime\\apps\\icons\\" + info.id + ".ico";
    if (!std::filesystem::exists(ico) && !info.icon_path.empty())
        wsm::runtime::convert_icns_to_ico(info.icon_path, ico);
    std::string d;
    {   // closed before it may be replaced below: an open file can't be renamed over
        std::ifstream f(ico, std::ios::binary);
        if (f) d.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    auto p = d.find("\x89PNG");
    const bool placeholder = p == std::string::npos || d.size() - p < wsm::runtime::kPlaceholderIconBytes;
    if (placeholder) {
        // Books' empty AppIcon.icns (#252): the icon macOS draws for it, from the System Apps
        // folder's set, also replaces the .ico that the Start menu and the taskbar show.
        const std::string sys = root + "\\runtime\\apps\\icons\\system\\" + info.id + ".png";
        std::error_code ec;
        if (std::filesystem::file_size(sys, ec) >= wsm::runtime::kPlaceholderIconBytes && !ec &&
            wsm::runtime::png_to_ico(sys, ico)) {
            std::ifstream g(sys, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
        }
    }
    if (p != std::string::npos && d.size() - p > 64) return d.substr(p);
    // Apps added from the guest keep the guest's PNG as their icon_path: with no .ico (it failed
    // to write, or was removed) the icon was a 404 and the tile showed a letter.
    const auto ext = std::filesystem::path(info.icon_path).extension().string();
    if (_stricmp(ext.c_str(), ".png") == 0) {
        std::ifstream g(info.icon_path, std::ios::binary);
        std::string png((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
        if (png.size() > 64 && png.compare(1, 3, "PNG") == 0) return png;
    }
    return {};
}

// Collects logs to the actual Desktop (which can be redirected to OneDrive), with fallbacks.
// ---- When wsmd itself fails: a line in logs\wsm.log and a small dump in logs, instead of a
// window that only stopped answering.
std::string g_crash_root;

LONG WINAPI log_crash(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> once{false};
    if (once.exchange(true) || g_crash_root.empty()) return EXCEPTION_CONTINUE_SEARCH;
    const auto* rec = info ? info->ExceptionRecord : nullptr;
    char text[256] = "wsmd crashed";
    if (rec) {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(rec->ExceptionAddress), &module))
            GetModuleFileNameA(module, name, MAX_PATH);
        const char* base = strrchr(name, '\\');
        snprintf(text, sizeof(text), "wsmd crashed: exception 0x%08lX in %s+0x%llX", rec->ExceptionCode, base ? base + 1 : name,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rec->ExceptionAddress) - reinterpret_cast<uintptr_t>(module)));
    }
    const std::string dump = g_crash_root + "\\logs\\wsmd-crash-" + wsm::core::log_timestamp().substr(0, 10) + ".dmp";
    HANDLE f = CreateFileA(dump.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, info ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(f);
    }
    wsm::core::log_event(g_crash_root, wsm::core::LogLevel::Error, "wsm", std::string(text) + " (dump: logs\\" +
                         dump.substr(dump.rfind('\\') + 1) + ")");
    return EXCEPTION_CONTINUE_SEARCH;
}

void install_crash_logging(const std::string& root) {
    g_crash_root = root;
    SetUnhandledExceptionFilter(log_crash);
    std::set_terminate([] {
        std::string what = "unknown";
        try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
        catch (const std::exception& ex) { what = ex.what(); } catch (...) {}
        wsm::core::log_event(g_crash_root, wsm::core::LogLevel::Error, "wsm", "wsmd stopped on an unhandled error: " + what);
        std::abort();
    });
}

// ---- What WSM runs on, for logs\wsm.log, logs\system.txt and diagnostic reports.

std::string reg_text(HKEY base, const char* key, const char* value) {
    char buf[256] = {};
    DWORD size = sizeof(buf) - 1, type = 0;
    if (RegGetValueA(base, key, value, RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type, buf, &size) != ERROR_SUCCESS) return {};
    if (type == REG_DWORD) return std::to_string(*reinterpret_cast<DWORD*>(buf));
    return buf;
}

std::string cpu_text() {
    int regs[4]{}; char vendor[13]{}; char brand[49]{};
    __cpuid(regs, 0);
    std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
        for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
    std::string b = brand;
    while (!b.empty() && b.back() == ' ') b.pop_back();
    SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
    return std::string(vendor) + " / " + b + " / " + std::to_string(si.dwNumberOfProcessors) + " logical processors";
}

// `key = value` of vm.toml's first such line, without quotes ("" when it has none).
std::string toml_line(const std::string& toml, const std::string& key) {
    std::istringstream in(toml);
    for (std::string line; std::getline(in, line);) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line.compare(first, key.size(), key) != 0) continue;
        auto eq = line.find('=', first + key.size());
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + key.size()) != eq) continue;
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        v.erase(0, v.find_first_not_of(" \t\""));
        if (!v.empty() && v.back() == '"') v.pop_back();
        return v;
    }
    return {};
}

std::string json_text(const std::string& json, const std::string& key) {
    const auto at = json.find("\"" + key + "\":");
    if (at == std::string::npos) return {};
    auto v = json.substr(at + key.size() + 3);
    if (!v.empty() && v[0] == '"') { v = v.substr(1); return v.substr(0, v.find('"')); }
    return v.substr(0, v.find_first_of(",}"));
}

std::string file_or(const std::string& path, const std::string& missing) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return missing;
    std::string t((std::istreambuf_iterator<char>(f)), {});
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    return t;
}

std::string system_summary(const std::string& root) {
    namespace fs = std::filesystem;
    std::ostringstream r;
    const char* nt = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    r << "WSM " << wsm::kWsmVersion << " (built " << __DATE__ << " " << __TIME__ << ")\n";
    r << "WSM folder: " << root << "\n";
    r << "Windows: " << reg_text(HKEY_LOCAL_MACHINE, nt, "ProductName") << " " << reg_text(HKEY_LOCAL_MACHINE, nt, "DisplayVersion")
      << ", build " << reg_text(HKEY_LOCAL_MACHINE, nt, "CurrentBuildNumber") << "." << reg_text(HKEY_LOCAL_MACHINE, nt, "UBR")
      << (wsm::core::host_is_arm64() ? ", ARM64" : ", x64") << "\n";
    const std::string outer_vm = wsm::runtime::windows_vm_product();
    r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
    r << "CPU: " << cpu_text() << "\n";
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Memory: " << (ms.ullTotalPhys >> 20) << " MiB, " << (ms.ullAvailPhys >> 20) << " MiB free; commit "
      << (ms.ullAvailPageFile >> 20) << " of " << (ms.ullTotalPageFile >> 20) << " MiB available\n";
    const auto gpu = wsm::core::probe_primary_gpu();
    char ids[32];
    snprintf(ids, sizeof(ids), "%04x:%04x", gpu.vendor_id, gpu.device_id);
    r << "GPU: " << (gpu.name.empty() ? "(none found)" : gpu.name) << " [" << ids << "], " << (gpu.dedicated_vram_bytes >> 20) << " MiB, "
      << (gpu.vulkan_supported ? "Vulkan " + std::to_string(gpu.vulkan_api_major) + "." + std::to_string(gpu.vulkan_api_minor) + "." +
                                 std::to_string(gpu.vulkan_api_patch) : std::string("no Vulkan"))
      << (gpu.vulkan_integrated ? ", integrated" : gpu.is_discrete ? ", discrete" : "") << "\n";
    const auto whpx = wsm::core::probe_whpx(false);
    r << "Windows Hypervisor Platform: " << (whpx.dll_present ? "installed" : "missing") << ", hypervisor "
      << (whpx.hypervisor_present ? "running" : "not running") << (whpx.error_detail.empty() ? "" : " (" + whpx.error_detail + ")") << "\n";
    std::error_code ec;
    const fs::path storage = wsm::runtime::runtime_storage_path(root);
    const std::string drive = storage.root_name().string();
    wchar_t volume[MAX_PATH + 1] = {}, format[MAX_PATH + 1] = {};
    std::string fmt = "?";
    if (GetVolumePathNameW(storage.c_str(), volume, MAX_PATH) &&
        GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr, format, MAX_PATH)) fmt = fs::path(format).string();
    const auto space = fs::space(storage.has_relative_path() && fs::exists(storage, ec) ? storage : storage.root_path(), ec);
    const std::string kind = wsm::runtime::drive_kind(drive);
    r << "Runtime storage: " << storage.string() << " (" << drive << " " << fmt << (kind.empty() ? "" : ", " + kind) << ", "
      << (ec ? std::string("?") : std::to_string(space.available >> 30)) << " GB free)\n";
    const std::string cfg = root + "\\runtime\\config\\", vmdir = root + "\\runtime\\reims-ctl\\vms\\wsm-default";
    const std::string toml = file_or(vmdir + "\\vm.toml", "");
    const bool ready = fs::exists(cfg + "runtime-ready.json", ec);
    r << "Runtime: " << (toml.empty() ? "not created" : ready ? "set up" : "setup not finished")
      << (fs::exists(cfg + "setup-running", ec) ? ", setup running" : "") << "\n";
    if (!toml.empty()) {
        r << "  " << toml_line(toml, "cpus") << " CPUs, " << toml_line(toml, "memory_mib") << " MiB, graphics "
          << toml_line(toml, "graphics") << ", screen " << toml_line(toml, "resolution") << ", OpenCore "
          << toml_line(toml, "opencore") << " (" << toml_line(toml, "opencore_format") << "), SSH port " << toml_line(toml, "ssh_port")
          << ", disk " << toml_line(toml, "disk_controller") << "\n";
        const std::string m = file_or(cfg + "macos27.json", "");
        r << "  macOS: " << (m.empty() ? "version not checked yet" : json_text(m, "version"))
          << (json_text(m, "macos27") == "true" ? " (macOS 27, macOS 26 " + std::string(json_text(m, "has26") == "true" ? "kept" : "removed") + ")" : "")
          << (fs::exists(vmdir + "\\macos26-active", ec) ? ", started as macOS 26" : "") << "\n";
        const std::string b = file_or(cfg + "macos27-build.json", "");
        if (!b.empty()) r << "  macOS 27 build: " << json_text(b, "step") << " " << json_text(b, "state")
                          << (json_text(b, "error").empty() ? "" : ": " + json_text(b, "error")) << "\n";
        const std::string g = file_or(cfg + "graphics-fallback.json", "");
        if (!g.empty()) r << "  Compatible graphics chosen by WSM: " << json_text(g, "reason") << "\n";
        const std::string lost = file_or(cfg + "gpu-lost", "");
        if (!lost.empty()) r << "  GPU losses: " << lost.substr(0, 120) << "\n";
        const std::string apps = file_or(cfg + "apps.json", "");
        size_t count = 0;
        for (size_t at = 0; (at = apps.find("\"id\"", at)) != std::string::npos; ++at) ++count;
        r << "  Apps in WSM: " << count << "\n";
    }
    return r.str();
}

bool export_diagnostics(const std::string& root, std::string& out_path) {
    namespace fs = std::filesystem;
    char user[256] = {}; DWORD n = sizeof(user); GetUserNameA(user, &n);
    char prof[MAX_PATH] = {}; GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
    auto redact = [&](std::string s) {
        for (const std::string& needle : {std::string(prof), std::string(user)}) {
            if (needle.size() < 2) continue;
            for (size_t p; (p = s.find(needle)) != std::string::npos;) s.replace(p, needle.size(), "<redacted>");
        }
        return s;
    };
    using wsm::runtime::read_diagnostic_tail;
    std::ostringstream r;
    r << "WSM diagnostic report\n\n";
    r << "Daemon build: " << wsm::kWsmVersion << " / desktop-recovery / paced-input / system-apps (" << __DATE__ << " " << __TIME__ << ")\n";
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Host RAM: " << (ms.ullTotalPhys >> 20) << " MiB total, " << (ms.ullAvailPhys >> 20) << " MiB free\n";
    r << "Host commit: " << (ms.ullAvailPageFile >> 20) << " MiB available, " << (ms.ullTotalPageFile >> 20) << " MiB limit\n";
    {
        // CPU vendor/model: AMD hosts and older Intel CPUs boot macOS differently (issue #138
        // had no way to tell which one it was).
        int regs[4]{}; char vendor[13]{}; char brand[49]{};
        __cpuid(regs, 0);
        std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
        __cpuid(regs, 0x80000000);
        if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
            for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
        SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
        r << "Host CPU: " << vendor << " / " << brand << " / " << si.dwNumberOfProcessors << " logical processors\n";
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
        r << "Mouse: primary button " << (GetSystemMetrics(SM_SWAPBUTTON) ? "right (swapped)" : "left")
          << ", " << GetSystemMetrics(SM_CMOUSEBUTTONS) << " buttons\n";
        std::error_code qec;
        const fs::path qexe = fs::path(root) / "runtime" / "reims-ctl" / "qemu" / "current" / "bin" / "qemu-system-x86_64.exe";
        const auto qsize = fs::file_size(qexe, qec);
        r << "QEMU: " << (qec ? std::string("(missing)") : std::to_string(qsize) + " bytes") << "\n";
    }
    fs::path vmdir = fs::path(root) / "runtime" / "reims-ctl" / "vms" / "wsm-default";
    const fs::path logdir = fs::path(root) / "logs", cfgdir = fs::path(root) / "runtime" / "config";
    // What WSM runs on now, then the main log: what went wrong, newest last.
    r << "\n== system ==\n" << system_summary(root);
    r << "\n== WSM log (logs\\wsm.log, tail) ==\n" << read_diagnostic_tail(logdir / "wsm.log", 64 * 1024);
    r << "\n== vm.toml ==\n" << read_diagnostic_tail(vmdir / "vm.toml", 8192);
    r << "\n== runtime log (tail) ==\n" << read_diagnostic_tail(vmdir / "logs" / "qemu.log", 64 * 1024);
    r << "\n== previous runtime log (tail) ==\n" << read_diagnostic_tail(logdir / "qemu-previous.log", 24 * 1024);
    r << "\n== setup log (tail) ==\n" << read_diagnostic_tail(logdir / "provision.log", 64 * 1024);
    r << "\n== daemon runtime log (logs\\runtime.log, tail) ==\n" << read_diagnostic_tail(logdir / "runtime.log", 48 * 1024);
    r << "\n== window log (logs\\window-stream.log, tail) ==\n" << read_diagnostic_tail(logdir / "window-stream.log", 16 * 1024);
    r << "\n== serial (tail) ==\n" << read_diagnostic_tail(vmdir / "logs" / "serial.log", 16 * 1024);
    r << "\n== previous serial (tail) ==\n" << read_diagnostic_tail(logdir / "serial-previous.log", 8 * 1024);
    std::error_code dec;
    if (fs::exists(cfgdir / "macos27-build.json", dec) || fs::exists(cfgdir / "macos27.json", dec)) {
        r << "\n== macOS 27 ==\n" << read_diagnostic_tail(cfgdir / "macos27.json", 4096) << read_diagnostic_tail(cfgdir / "macos27-build.json", 4096)
          << read_diagnostic_tail(cfgdir / "macos27-apps.json", 4096);
        for (const auto& e : fs::directory_iterator(logdir / "macos27", dec))
            r << "\n== macOS 27 step log " << e.path().filename().string() << " (tail) ==\n" << read_diagnostic_tail(e.path(), 12 * 1024);
        r << "\n== macOS 27 tune log (tail) ==\n" << read_diagnostic_tail(logdir / "macos27-tune.log", 8 * 1024);
    }
    r << "\n== Mac watchdog (tail) ==\n" << read_diagnostic_tail(logdir / "mac-watchdog.log", 16 * 1024);
    r << "\n== apps.json ==\n" << read_diagnostic_tail(cfgdir / "apps.json", 32 * 1024);
    char stamp[32]; SYSTEMTIME st; GetLocalTime(&st);
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::vector<fs::path> locations;
    PWSTR desktop = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) && desktop) locations.emplace_back(desktop);
    CoTaskMemFree(desktop);
    std::error_code ec;
    const fs::path logs = fs::path(root) / "logs";
    fs::create_directories(logs, ec);
    locations.push_back(logs);
    wchar_t temp[MAX_PATH]{};
    DWORD temp_len = GetTempPathW(MAX_PATH, temp);
    if (temp_len > 0 && temp_len < MAX_PATH) locations.emplace_back(temp);
    const bool saved = wsm::runtime::write_diagnostic_report(locations, std::string("WSM-diagnostics-") + stamp + ".txt", redact(r.str()), out_path);
    if (saved) {
        for (const char* screen : {"installer-error-screen", "last-installer-screen", "last-account-screen", "last-signin-screen"}) {
            std::vector<uint8_t> bmp;
            if (!wsm::core::ppm_file_to_bmp_bytes((logs / (std::string(screen) + ".ppm")).string(), bmp)) continue;
            fs::path image(out_path); image.replace_extension(std::string(".") + screen + ".bmp");
            std::ofstream output(image, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            if (output) std::ofstream(out_path, std::ios::app) << "\nSaved setup failure image: " << image.filename().string() << "\n";
        }
    }
    return saved;
}

// The macOS runtime must stay invisible: any top-level window owned by a QEMU process is hidden.
void hide_runtime_windows_once() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Process32FirstW(snap, &pe)) do {
        if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID);
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    if (pids.empty()) return;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* v = reinterpret_cast<std::vector<DWORD>*>(l);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        // SW_HIDE would stall reims-vgpu's swapchain and freeze the guest's display, so the window
        // stays rendered but off-screen, out of the taskbar and Alt+Tab, and click-through.
        for (DWORD p : *v) if (p == pid) {
            wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
            RECT r{}; GetWindowRect(h, &r);
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) && r.left <= -30000) continue;  // already parked
            ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
            SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&pids));
}

std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

struct ProvisionState {
    std::mutex mutex;
    bool running = false;
    std::string stage = "idle";
    int percent = 0;
    int exit_code = 0;
    HANDLE proc = nullptr;
    std::vector<std::string> logs;

    void append_log(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
        if (logs.size() > 250) logs.erase(logs.begin());

        // Infer real progress stage from reims-ctl / deploy-agent output
        if (line.find("download") != std::string::npos || line.find("Download") != std::string::npos || line.find("Fetching") != std::string::npos) {
            stage = "Downloading macOS installer from Apple...";
            if (percent < 35) percent = 35;
        } else if (line.find("OpenCore") != std::string::npos || line.find("opencore") != std::string::npos) {
            stage = "Configuring OpenCore & reims-vgpu Metal drivers...";
            if (percent < 65) percent = 65;
        } else if (line.find("disk") != std::string::npos || line.find("qcow2") != std::string::npos || line.find("Creating") != std::string::npos) {
            stage = "Allocating APFS virtual disk on " + wsm::core::resolve_wsm_root() + "...";
            if (percent < 80) percent = 80;
        } else if (line.find("Starting") != std::string::npos || line.find("QEMU") != std::string::npos) {
            stage = "Booting WHPX macOS environment...";
            if (percent < 92) percent = 92;
        } else if (line.find("Guest agent deployed") != std::string::npos) {
            stage = "WSM Guest Agent installed and running";
            percent = 100;
        }
    }

    bool start_command(const std::string& cmdline, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            running = false;
            stage = "Failed to create output pipe";
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        SetEnvironmentVariableA("XDG_DATA_HOME", (wsm::core::resolve_wsm_root() + "\\runtime").c_str());
        SetEnvironmentVariableA("XDG_CACHE_HOME", (wsm::core::resolve_wsm_root() + "\\cache").c_str());

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};

        std::string mutable_cmd = cmdline;
        BOOL ok = wsm::runtime::create_owned_process_a(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, (wsm::core::resolve_wsm_root() + "\\runtime").c_str(), &si, &pi);
        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            running = false;
            stage = "Failed to launch provisioning process";
            return false;
        }
        CloseHandle(pi.hThread);
        proc = pi.hProcess;

        std::thread([this, hRead, hProc = pi.hProcess]() {
            char buf[512];
            DWORD read = 0;
            std::string partial;
            while (ReadFile(hRead, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
                buf[read] = '\0';
                partial += buf;
                size_t pos = 0;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) append_log(line);
                    partial.erase(0, pos + 1);
                }
            }
            if (!partial.empty()) append_log(partial);
            CloseHandle(hRead);

            WaitForSingleObject(hProc, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(hProc, &code);
            CloseHandle(hProc);

            std::lock_guard<std::mutex> lk(mutex);
            proc = nullptr;
            exit_code = static_cast<int>(code);
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
        if (proc) {
            TerminateProcess(proc, 1);
        }
    }

    std::string to_json() {
        std::lock_guard<std::mutex> lock(mutex);
        std::ostringstream oss;
        oss << "{\"running\":" << (running ? "true" : "false")
            << ",\"stage\":\"" << json_escape_str(stage) << "\""
            << ",\"percent\":" << percent
            << ",\"exit_code\":" << exit_code
            << ",\"reims_ctl_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\cache\\cargo\\bin\\reims-ctl.exe") ? "true" : "false")
            << ",\"qemu_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe") ? "true" : "false")
            << ",\"vm_exists\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml") ? "true" : "false")
            << ",\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            oss << "\"" << json_escape_str(logs[i]) << "\"" << (i + 1 < logs.size() ? "," : "");
        }
        oss << "]}";
        return oss.str();
    }
};

std::string vm_state_to_string(wsm::core::VmState s) {
    switch (s) {
        case wsm::core::VmState::NotInstalled:    return "not_installed";
        case wsm::core::VmState::Stopped:         return "stopped";
        case wsm::core::VmState::Starting:        return "starting";
        case wsm::core::VmState::Booting:         return "booting";
        case wsm::core::VmState::WaitingForGuest: return "waiting_for_guest";
        case wsm::core::VmState::Ready:           return "ready";
        case wsm::core::VmState::Paused:          return "paused";
        case wsm::core::VmState::Stopping:        return "stopping";
        case wsm::core::VmState::Crashed:         return "crashed";
    }
    return "unknown";
}

} // namespace

// What kind of drive holds the runtime. macOS reads its disk constantly; on a spinning or USB
// disk everything (boot, app launch, even drawing) waits on it, so WSM says so.
struct StorageInfo { std::string bus; bool spinning = false; bool removable = false; };
StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    if (path.size() < 2 || path[1] != ':') return out;
    std::string dev = std::string("\\\\.\\") + path.substr(0, 2);
    HANDLE h = CreateFileA(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    DWORD got = 0;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
    std::vector<uint8_t> buf(1024);
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
        out.removable = d->RemovableMedia != 0;
        switch (d->BusType) {
            case BusTypeUsb: out.bus = "usb"; break;
            case BusTypeNvme: out.bus = "nvme"; break;
            case BusTypeSata: case BusTypeAta: out.bus = "sata"; break;
            default: out.bus = "other"; break;
        }
    }
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &sp, sizeof(sp), &got, nullptr))
        out.spinning = sp.IncursSeekPenalty != 0;
    CloseHandle(h);
    return out;
}

struct WindowStreamerHook { wsm::runtime::WindowStreamer* streamer; wsm::runtime::RuntimeHost* runtime; };
WindowStreamerHook* g_end_hook = nullptr;

LRESULT CALLBACK end_session_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) {
        ShutdownBlockReasonCreate(h, L"Closing your Mac apps safely");
        return TRUE;
    }
    if (msg == WM_ENDSESSION && wp && g_end_hook) {
        auto st = g_end_hook->runtime->status().state;
        if (st == wsm::runtime::RtState::Paused) { std::string e; g_end_hook->runtime->resume(e); Sleep(1500); }
        if (st == wsm::runtime::RtState::Running || st == wsm::runtime::RtState::Paused) {
            g_end_hook->streamer->quick("sync; sudo shutdown -h now", nullptr, 8000);
            for (int i = 0; i < 90 && g_end_hook->runtime->status().pid; ++i) Sleep(500);   // up to 45 s
        }
        ShutdownBlockReasonDestroy(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// cpus and memory (MB) of the runtime, as reims-ctl will start it.
std::pair<int, int> runtime_size() {
    int cpus = 4, mem = 4096;
    std::ifstream f(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpus = ", 0) == 0) cpus = std::atoi(line.c_str() + 7);
        else if (line.rfind("memory_mib = ", 0) == 0) mem = std::atoi(line.c_str() + 13);
    }
    return {cpus, mem};
}

int main(int argc, char** argv) {
    { int vk_rc = 0; if (wsm::core::run_vulkan_probe_child(argc, argv, vk_rc)) return vk_rc; }   // Vulkan probing runs in this child, never in the daemon
    // One wsmd per WSM root, decided before anything else (ports, token, files): a second start (a launcher that raced
    // another, a double click) leaves the running one alone. After the probe line above: that child is this exe too.
    static const HANDLE instance_mutex = wsm::runtime::claim_wsmd_instance(wsm::core::resolve_wsm_root());
    if (!instance_mutex) {
        std::cerr << "[wsmd] already running for this WSM root; exiting\n";
        return 0;
    }
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    if (!wsm::runtime::initialize_child_processes()) return 1;
    // Above normal: the windows, input and API must keep up while QEMU uses every core (Xcode building at 100 % CPU).
    // Children (reims-ctl, QEMU, 7z) still start at normal priority: Windows gives a child normal priority unless
    // the parent is idle or below normal, and the host-usage limiter sets QEMU's own priority.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[wsmd] WSAStartup failed\n";
        return 1;
    }
    if (started_alone_from_explorer()) {
        if (wsm::runtime::service_listening()) {
            wchar_t self[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            const auto manager = std::filesystem::path(self).parent_path() / L"WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
            return 0;
        }
        FreeConsole();
    }

    const std::string wsm_root = wsm::core::resolve_wsm_root();
    // A storage link whose folder is gone made every later filesystem call throw, and wsmd ended
    // at each start (#148). Repair it before anything else touches those folders.
    const std::string storage_notice = wsm::runtime::repair_runtime_storage(wsm_root);
    if (!storage_notice.empty()) {
        std::error_code lec;
        std::filesystem::create_directories(std::filesystem::path(wsm_root) / "logs", lec);
        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Warn, "storage") << storage_notice;
    }
    install_crash_logging(wsm_root);
    // The main log starts each run with what WSM runs on; system.txt keeps the latest copy. In the
    // background: the GPU probe takes a moment.
    std::thread([wsm_root] {
        const std::string summary = system_summary(wsm_root);
        std::ofstream(std::filesystem::path(wsm_root) / "logs" / "system.txt", std::ios::trunc)
            << "Written at " << wsm::core::log_timestamp() << " when WSM started.\n\n" << summary;
        wsm::core::log_event(wsm_root, wsm::core::LogLevel::Info, "wsm", "======== WSM started ========\n" + summary);
    }).detach();
    // Keep existing installations on their legacy registry; isolate new installations so
    // another copy's wsm-default cannot block creation or be accidentally controlled.
    if (!GetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", nullptr, 0) &&
        wsm::runtime::should_isolate_reims_registry(wsm_root)) {
        const auto registry_dir = std::filesystem::path(wsm_root) / "runtime" / "config" / "reims-ctl";
        std::error_code ec;
        std::filesystem::create_directories(registry_dir, ec);
        if (ec || !SetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", registry_dir.string().c_str())) {
            std::cerr << "[wsmd] Failed to configure the isolated runtime registry\n";
            return 1;
        }
    }
    // wsm.exe sits next to wsmd.exe. Its "macOS" profile in Windows Terminal (docs/mac-shell.md), unless removed.
    const std::filesystem::path exe_dir = [] {
        wchar_t buf[MAX_PATH * 4];
        const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
        return std::filesystem::path(std::wstring(buf, n)).parent_path();
    }();
    wsm::runtime::terminal::ensure_installed(std::filesystem::path(wsm_root), exe_dir / L"wsm.exe");

    wsm::core::VmManager vm;
    wsm::core::VmConfig vm_cfg;
    wsm::core::compute_recommended_guest_resources(vm_cfg.vcpus, vm_cfg.ram_mb);
    vm_cfg.shared_dir = wsm_root + "\\fs";
    ProvisionState provision;
    wsm::runtime::Provisioner provisioner(wsm_root);
    wsm::runtime::RuntimeHost runtime(wsm_root);

    // ---- Resource profiles (docs/resource-profiles.md): lean / desktop CPU and memory, applied at cold starts only
    namespace rp = wsm::runtime::profiles;
    const std::string rp_file = wsm_root + "\\runtime\\config\\resource-profiles.json";
    const std::string rp_active_file = wsm_root + "\\runtime\\config\\resource-profile-active.json";
    std::mutex rp_mu;
    rp::Config rp_cfg;
    std::atomic<bool> rp_want_desktop{false};          // true while a "restart for the desktop profile" job runs
    struct RpJob { std::mutex mu; std::string state = "idle", error; std::atomic<bool> busy{false}; } rp_job;
    auto rp_host_limits = [] {
        MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        return rp::host_limits(ms.ullTotalPhys >> 20, static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
    };
    auto rp_save = [&] {                               // rp_mu held
        std::error_code ec;
        std::filesystem::create_directories(wsm_root + "\\runtime\\config", ec);
        std::ofstream(rp_file, std::ios::trunc) << rp::config_json(rp_cfg) << "\n";
    };
    {
        std::ifstream f(rp_file);
        std::string text((std::istreambuf_iterator<char>(f)), {}), perr;
        if (!text.empty() && !rp::merge_json(text, rp_cfg, perr)) rp_cfg = {};
    }
    auto rp_effective = [&] {                          // rp_mu held: the configured sizes limited to this PC
        rp::Config e = rp_cfg;
        const auto l = rp_host_limits();
        e.lean = rp::clamp(e.lean, l);
        e.desktop = rp::clamp(e.desktop, l);
        if (e.desktop.cpus < e.lean.cpus) e.desktop.cpus = e.lean.cpus;
        if (e.desktop.memory_mib < e.lean.memory_mib) e.desktop.memory_mib = e.lean.memory_mib;
        return e;
    };
    auto rp_current_toml = [&] { int c = 0; uint64_t m = 0; runtime.resources(c, m); return rp::Size{c, static_cast<int>(m)}; };
    runtime.set_start_size_provider([&](int& cpus, uint64_t& mib) {
        std::lock_guard<std::mutex> lk(rp_mu);
        rp::Size out{};
        if (!rp::size_for_start(rp_effective(), rp_want_desktop.load(), rp_current_toml(), out)) return false;
        cpus = out.cpus; mib = static_cast<uint64_t>(out.memory_mib);
        return true;
    });
    runtime.set_started_callback([&](int cpus, uint64_t mib) {
        std::lock_guard<std::mutex> lk(rp_mu);
        const rp::Size s{cpus, static_cast<int>(mib)};
        std::ofstream(rp_active_file, std::ios::trunc) << "{\"name\":\"" << rp::identify(s, rp_effective()) << "\",\"cpus\":" << cpus
                                                      << ",\"memory_mib\":" << mib << "}\n";
        if (!rp_cfg.enabled && rp_cfg.has_original) { rp_cfg.has_original = false; rp_save(); }   // the user's own values are back
    });
    // What the running runtime was started with (the file written at its start; vm.toml when there is none).
    auto rp_active = [&](rp::Size& s, std::string& name) -> bool {
        if (!runtime.status().pid) return false;
        s = rp_current_toml();
        std::ifstream f(rp_active_file);
        std::string text((std::istreambuf_iterator<char>(f)), {});
        int v = 0;
        if (rp::detail::number(text, "cpus", v)) s.cpus = v;
        if (rp::detail::number(text, "memory_mib", v)) s.memory_mib = v;
        name = rp::identify(s, rp_effective());
        return true;
    };
    auto rp_named = [&](const rp::Size& s, const std::string& name) {
        return "{\"name\":\"" + name + "\",\"cpus\":" + std::to_string(s.cpus) + ",\"memory_mib\":" + std::to_string(s.memory_mib) + "}";
    };
    auto rp_status_json = [&]() -> std::string {
        std::lock_guard<std::mutex> lk(rp_mu);
        const rp::Config eff = rp_effective();
        const auto lim = rp_host_limits();
        rp::Size act{}, next = rp_current_toml();
        std::string act_name;
        const bool running = rp_active(act, act_name);
        rp::Size tmp{};
        if (rp::size_for_start(eff, false, next, tmp)) next = tmp;                // what the next cold start will write
        const bool pending = running && next != act;
        std::string transition_state, transition_error;
        { std::lock_guard<std::mutex> jl(rp_job.mu); transition_state = rp_job.state; transition_error = rp_job.error; }
        MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        std::ostringstream o;
        o << "{\"enabled\":" << (rp_cfg.enabled ? "true" : "false") << ",\"running\":" << (running ? "true" : "false")
          << ",\"active\":" << (running ? rp_named(act, act_name) : std::string("null"))
          << ",\"next_start\":" << rp_named(next, rp::identify(next, eff))
          << ",\"restart_pending\":" << (pending ? "true" : "false")
          << ",\"desktop_needs_restart\":" << (rp_cfg.enabled && running && !rp::at_least(act, eff.desktop) ? "true" : "false")
          << ",\"profiles\":{\"lean\":" << rp::size_json(eff.lean) << ",\"desktop\":" << rp::size_json(eff.desktop) << "}"
          << ",\"host\":{\"cpus\":" << GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) << ",\"memory_mib\":" << (ms.ullTotalPhys >> 20)
          << ",\"min_cpus\":" << lim.min_cpus << ",\"max_cpus\":" << lim.max_cpus
          << ",\"min_memory_mib\":" << lim.min_mib << ",\"max_memory_mib\":" << lim.max_mib << "}"
          << ",\"transition\":{\"state\":\"" << transition_state << "\",\"error\":\"" << json_escape_str(transition_error) << "\"}}";
        return o.str();
    };
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::services::SharedFolderManager shared_folders;
    wsm::runtime::AppRegistry apps(wsm_root + "\\runtime\\config\\apps.json");
    apps.load();

    wsm::runtime::GuestBridge guest_bridge(compositor, clipboard, audio);
    // Mac app windows on the Windows desktop (window list over SSH, pixels and input over QMP).
    wsm::runtime::WindowStreamer streamer(compositor, wsm_root);
    // ---- Settings > Network (docs/networking.md): NAT port forwards, optional LAN card
    wsm::runtime::NetworkService netsvc(wsm_root, runtime, [&](const std::string& cmd, std::string* out, uint32_t ms) {
        return streamer.quick(cmd, out, ms, false);
    });
    runtime.set_net_args_provider([&] { return netsvc.lan_args(); });
    const std::string audio_input_file = wsm_root + "\\runtime\\config\\audio-input";      // marker: microphone card for macOS (off by default)
    runtime.set_audio_args_provider([&] { return std::filesystem::exists(audio_input_file) ? wsm::runtime::audio::mic_extra_args() : std::string(); });
    runtime.set_after_start_callback([&] { netsvc.after_start(); });

    std::mutex apps_mu;  // the registry is shared by HTTP requests and the installer thread
    wsm::runtime::AppInstaller installer(wsm_root, runtime, streamer, apps, apps_mu);
    wsm::runtime::Updater updater(wsm_root);

    // Settings > macOS 27 > Build: hours of work inside macOS with restarts in between; nothing
    // else may pause, shut down or update the runtime meanwhile.
    wsm::runtime::Macos27Builder macos27_builder(wsm_root, runtime, streamer);
    wsm::runtime::UsbBridge usb_bridge(wsm_root);

    // ---- Restore points, clones and the active-VM switch (docs/snapshots.md). All offline: the Mac must be shut down.
    wsm::runtime::SnapshotManager snaps(wsm_root);
    snaps.set_busy_probe([&] {
        return runtime.status().pid != 0 || provisioner.busy() || macos27_builder.busy() ||
               std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running");
    });
    snaps.set_shutdown_hook([&](std::string& e) {
        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
        return runtime.shutdown(e);
    });
    {
        std::string note;
        snaps.recover(note);
        if (!note.empty()) wsm::core::LogTo(wsm_root, "runtime.log") << "restore points: " << note << "\n";
    }

    // Update checks: first a few minutes after start (never competing with a cold boot), then
    // the updater's own once-a-day rule; automatic installs only while macOS is stopped.
    std::thread([&] {
        Sleep(3 * 60 * 1000);
        for (;;) {
            const bool stopped = runtime.status().pid == 0 && !provisioner.busy() && !installer.busy() &&
                                 !macos27_builder.busy() &&
                                 !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running");
            updater.tick(stopped);
            Sleep(10 * 60 * 1000);
        }
    }).detach();

    std::atomic<bool> share_on_cache{false};   // the Windows drives are mounted in macOS (~/Windows)
    wsm::compositor::InputCallbacks input_cbs{};
    input_cbs.on_key = [&](const wsm::proto::InputKeyEvent& ev) {
        if (streamer.on_key(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputKey, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& ev) {
        if (streamer.on_mouse_move(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseMove, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& ev) {
        if (streamer.on_mouse_button(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseButton, &ev, sizeof(ev));
    };
    input_cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& ev) {
        if (streamer.on_scroll(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputScroll, &ev, sizeof(ev));
    };
    input_cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& ev) {
        if (streamer.on_window_action(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::WindowAction, &ev, sizeof(ev));
    };

    input_cbs.hit_caption = [&](uint64_t id, int x, int y) { return streamer.hit_caption(id, x, y); };
    input_cbs.on_traffic_light = [&](uint64_t id, int action) { streamer.on_traffic_light(id, action); };
    input_cbs.on_files_dropped = [&](uint64_t id, const std::vector<std::wstring>& paths) { streamer.open_dropped_files(id, paths); };
    input_cbs.on_files_dropped_at = [&](uint64_t id, int x, int y, const std::vector<std::wstring>& paths) { streamer.drop_files_at(id, x, y, paths); };
    input_cbs.on_text = [&](uint64_t id, const std::string& text) { streamer.on_text(id, text); };
    input_cbs.on_focus_lost = [&](uint64_t) { streamer.on_focus_lost(); };
    input_cbs.on_resize = [&](uint64_t id, int phase, int edge, int x, int y, int w, int h) {
        streamer.on_resize_drag(id, phase, edge, x, y, w, h);
    };
    // Dragging files out of a Mac window onto Windows (docs/drag-out.md): D offers from the guest, the left
    // button, and the compositor's "the pointer left the Mac windows".
    wsm::runtime::DragOut drag_out(wsm_root, streamer, {input_cbs.on_key, input_cbs.on_mouse_button}, [&] {
        return share_on_cache.load() ? wsm::runtime::companion_host::shared_drive_letters() : std::vector<std::string>{};
    });
    input_cbs.on_mouse_button = [&, forward = input_cbs.on_mouse_button](const wsm::proto::InputMouseButtonEvent& ev) {
        drag_out.on_mouse_button(ev);
        forward(ev);
    };
    input_cbs.drag_out = [&](uint64_t id) { return drag_out.on_leave(id); };

    // Settings > "Mac app size": "auto" (default) follows Windows' display scaling of the
    // primary monitor (150 % -> 1.5x), else a fixed percentage. Mac apps used to show at 100 %
    // on 150 %/200 % displays, with text far too small to read.
    auto ui_scale_setting = [&]() {
        std::ifstream f(wsm_root + "\\runtime\\config\\ui-scale");
        std::string v; std::getline(f, v);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        return v.empty() ? std::string("auto") : v;
    };
    auto apply_ui_scale = [&]() {
        const std::string v = ui_scale_setting();
        float k = 0;
        if (v != "auto") k = static_cast<float>(std::atoi(v.c_str())) / 100.0f;
        if (k < 1.0f || k > 3.0f) {
            const UINT dpi = GetDpiForSystem();
            k = dpi > 96 ? std::round(dpi / 96.0f * 4.0f) / 4.0f : 1.0f;   // nearest 25 %
        }
        compositor.set_ui_scale(k);
    };

    std::string err;
    if (compositor.start(input_cbs, err)) {
        std::cout << "[wsmd] DirectComposition compositor ready on " << compositor.gpu_adapter_name() << "\n";
    } else {
        std::cerr << "[wsmd] Compositor warning: " << err << "\n";
    }
    // After start(): the compositor makes the process per-monitor DPI-aware, before which
    // GetDpiForSystem() always reports 96 (100 %).
    apply_ui_scale();

    // Shared clipboard: Windows <-> the Mac apps. Text goes as before; images, HTML and RTF go as files
    // (ClipTransfer, docs/clipboard.md).
    wsm::runtime::ClipTransfer clip_transfer(wsm_root, streamer, clipboard);
    clipboard.set_rich_callback([&](const wsm::services::ClipboardBridge::RichClip& c) { clip_transfer.on_windows_change(c); });
    clipboard.start([&](const std::string& text) { streamer.set_guest_clipboard(text); });
    streamer.set_on_guest_clipboard([&](const std::string& text) { clipboard.set_host_text(text); });
    // Mac notifications -> Windows toasts, links between the two (docs/notifications.md, docs/link-handoff.md).
    std::string wsm_bin_dir;
    { wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH); wsm_bin_dir = std::filesystem::path(me).parent_path().string(); }
    wsm::runtime::NotifyService notify_svc(wsm_root, wsm_bin_dir);
    wsm::runtime::LinkService link_svc(wsm_root, wsm_bin_dir);
    notify_svc.set_ack([&](const std::string& id) { streamer.send_guest_command(wsm::runtime::nt::ack_command(id)); });
    link_svc.set_send_to_guest([&](const std::string& line) { return streamer.send_guest_command(line); });
    // Running Mac apps (A/M lines, docs/mac-apps-mirroring.md) and WSM Companion (W/L lines,
    // docs/companion.md). integ only queues guest commands; the sender thread below delivers them.
    const std::string companion_off_file = wsm_root + "\\runtime\\config\\companion-off";
    wsm::runtime::guestint::Integration integ(!std::filesystem::exists(companion_off_file));
    const auto steady_now_ms = [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    streamer.set_on_guest_event([&](char kind, const std::string& payload) {
        if (kind == 'N') { notify_svc.on_line(payload); return; }
        if (kind == 'U') { link_svc.on_guest_url(payload); return; }
        if (kind == 'B') { clip_transfer.on_mac_offer(payload); return; }
        if (kind == 'D') { drag_out.on_offer(payload); return; }
        auto d = integ.on_guest_event(kind, payload, steady_now_ms());
        if (kind == 'G') {
            // The Mac watchdog's findings go to WSM's own logs (and so into the diagnostics report), one line
            // each time the level or summary changes, whether or not notifications are on.
            static std::mutex mu;
            static std::string last;
            std::string now = integ.watchdog_json(steady_now_ms());
            const auto cut = now.find(",\"age_ms\"");
            if (cut != std::string::npos) now = now.substr(0, cut) + "}";
            std::lock_guard<std::mutex> lk(mu);
            // Compared without the age the summary carries ("... 9 min ago: ..."), which changes by itself.
            static const std::regex age("[0-9]+ (s|min|h|d) ago");
            const std::string key = std::regex_replace(now, age, "ago");
            if (key != last && now != "null") {
                last = key;
                SYSTEMTIME st; GetLocalTime(&st);
                char when[32];
                snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d:%02d ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                std::ofstream(std::filesystem::path(wsm_root) / "logs" / "mac-watchdog.log", std::ios::app) << when << now << "\n";
            }
        }
        if (!d) return;
        // Allowed L request: act off the watch thread (ShellExecute can block on a slow app or drive).
        std::thread([d = *d, &share_on_cache] {
            const auto drives = share_on_cache.load() ? wsm::runtime::companion_host::shared_drive_letters() : std::vector<std::string>{};
            std::string err;
            if (!wsm::runtime::companion_host::perform(d, drives, err))
                std::fprintf(stderr, "[wsmd] companion: %s request not performed: %s\n", wsm::runtime::companion::kind_name(d.kind), err.c_str());
        }).detach();
    });
    // One thread sends everything integ queued (ACTIVATE/HIDE/QUIT/APPS_SYNC, W) in order.
    std::thread([&] {
        while (!integ.stopping()) {
            for (const auto& o : integ.take(500))
                if (!streamer.send_guest_command(o.line, o.max_len) && o.line.size() > 1)
                    std::fprintf(stderr, "[wsmd] guest command not delivered (%c)\n", o.line[0]);
        }
    }).detach();

    // ---- SIP in macOS (wsm/macos_sip.hpp): runtime\config\macos.json. WSM changes it in the guest (`wsmg sip`) only
    // after the user chose in the Manager or with `wsm sip` (sip_acknowledged); it applies at the next full stop and start.
    // The same file holds "transparency" (visual effects, wsm/macos_glass.hpp, `wsmg glass`): each controller saves its
    // own keys and macos_file_json keeps the other's.
    const std::string macos_file = wsm_root + "\\runtime\\config\\macos.json";
    wsm::runtime::sip::Settings macos_settings;
    wsm::runtime::glass::Settings glass_settings;
    if (std::filesystem::exists(macos_file)) {
        const std::string text = read_file_text(macos_file);
        std::string problem = wsm::runtime::sip::merge_settings(macos_settings, text);
        if (!problem.empty()) std::cerr << "[wsmd] macos.json ignored for SIP: " << problem << "\n";
        problem = wsm::runtime::glass::merge_settings(glass_settings, text);
        if (!problem.empty()) std::cerr << "[wsmd] macos.json ignored for visual effects: " << problem << "\n";
    }
    std::mutex macos_file_mu;   // innermost: held only while the file is read and written
    const auto save_macos = [&](const std::string& json) {
        std::lock_guard<std::mutex> lk(macos_file_mu);
        const std::string existing = std::filesystem::exists(macos_file) ? read_file_text(macos_file) : std::string();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(macos_file).parent_path(), ec);
        std::ofstream(macos_file, std::ios::trunc) << wsm::runtime::glass::macos_file_json(existing, json) << "\n";
    };
    const auto log_runtime = [&](const std::string& line) {
        wsm::core::LogTo(wsm_root, "runtime.log") << line << "\n";
    };
    wsm::runtime::sip::Controller macos_sip(
        macos_settings,
        [&](const std::string& cmd, std::string& out, uint32_t ms) { return streamer.guest_exec(cmd, &out, ms); },
        [&] { return streamer.watching(); }, save_macos, log_runtime);
    wsm::runtime::glass::Controller macos_glass(
        glass_settings,
        [&](const std::string& cmd, std::string& out, uint32_t ms) { return streamer.guest_exec(cmd, &out, ms); },
        [&] { return streamer.watching(); }, save_macos, log_runtime);
    streamer.set_on_guest_ready([&] {
        // Not urgent: the apps the user is opening get the Mac first. A connection that drops meanwhile skips it.
        for (int i = 0; i < 15 && streamer.watching(); ++i) Sleep(1000);
        if (streamer.watching()) macos_glass.on_guest_ready();   // no informed-choice gate: the default (full) is wanted
        if (streamer.watching()) macos_sip.on_guest_ready();
    });

    // (The old in-guest agent bridge isn't started: windows, input and launching go through the
    // streamer, and nothing listens on the agent port, so it only spun reconnecting.)
    streamer.start();
    clip_transfer.start();

    // The Windows drives in macOS (~/Windows/C, ~/Windows/D ...), like WSL's /mnt/c. A random
    // token, made once per PC, is the only way in; off when runtime\config\share-off exists.
    const std::string share_token_file = wsm_root + "\\runtime\\config\\share-token";
    std::string share_token;
    {
        std::ifstream in(share_token_file);
        std::getline(in, share_token);
        bool good = share_token.size() == 32;
        for (char c : share_token) good = good && std::isxdigit(static_cast<unsigned char>(c));
        if (!good) {
            std::random_device rd;
            static const char* hex = "0123456789abcdef";
            share_token.clear();
            for (int i = 0; i < 32; ++i) share_token.push_back(hex[rd() % 16]);
            std::error_code dir_ec;
            std::filesystem::create_directories(wsm_root + "\\runtime\\config", dir_ec);
            std::ofstream(share_token_file, std::ios::trunc) << share_token << "\n";
        }
    }
    wsm::runtime::WebDavServer share(17422, share_token);
    const std::string share_off_file = wsm_root + "\\runtime\\config\\share-off";
    bool share_started = false;   // the WebDAV server is listening (the companion only offers shared drives then)
    {
        std::string serr;
        bool on = !std::filesystem::exists(share_off_file);
        share.set_enabled(on);
        share_started = share.start(serr);
        if (share_started) streamer.set_share(share.guest_url(), on);
        else std::fprintf(stderr, "[wsmd] Windows drives not shared: %s\n", serr.c_str());
        share_on_cache.store(share_started && on);
        integ.set_share("/Users/wsm/Windows", wsm::runtime::companion_host::shared_drive_letters(), share_started && on);
    }

    const std::string auto_start_file = wsm_root + "\\runtime\\config\\auto-start";
    const auto configure_startup = [&](bool enabled) {
        wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH);
        const std::string launcher = std::filesystem::path(me).parent_path().string() + "\\wsmlaunch.exe";
        const std::string expected = "\"" + launcher + "\" --background";
        HKEY run{};
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &run, nullptr) != ERROR_SUCCESS) return false;
        LONG result = ERROR_SUCCESS;
        if (enabled) {
            result = RegSetValueExA(run, "WSM", 0, REG_SZ, reinterpret_cast<const BYTE*>(expected.c_str()),
                                    static_cast<DWORD>(expected.size() + 1));
        } else {
            char value[4096]{}; DWORD type = 0, size = sizeof(value);
            if (RegQueryValueExA(run, "WSM", nullptr, &type, reinterpret_cast<BYTE*>(value), &size) == ERROR_SUCCESS &&
                type == REG_SZ && size > 0 && size < sizeof(value) && _stricmp(value, expected.c_str()) == 0)
                result = RegDeleteValueA(run, "WSM");
        }
        RegCloseKey(run);
        return result == ERROR_SUCCESS;
    };
    // Register file associations; automatic startup is an explicit user preference.
    {
        wchar_t me[MAX_PATH]{};
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        std::string bin = std::filesystem::path(me).parent_path().string();
        std::string launcher = bin + "\\wsmlaunch.exe";
        std::string assoc_err;
        wsm::runtime::register_windows_shell_associations(launcher, assoc_err);
        configure_startup(std::filesystem::exists(auto_start_file));
    }
    // App library (docs/app-library.md): the "Mac Apps" Start menu folder, Explorer's "Add to WSM", updates of Mac apps.
    wsm::runtime::AppLibraryService library(wsm_root, wsm::runtime::library_deps(wsm_root, runtime, streamer, apps, apps_mu, installer, notify_svc, share_off_file));
    library.start();

    std::atomic<bool> app_scan_busy{false};
    std::atomic<uint64_t> foreground_requests{0};
    // Keep-awake leases (POST /api/vm/busy): `wsm build` and `wsm exec` hold one while they run, so a long build over
    // ssh is not paused as idle. Times are GetTickCount64 ms.
    wsm::runtime::BusyLeases busy_leases;
    auto leased = [&] { return busy_leases.active(static_cast<int64_t>(GetTickCount64())); };

    // Keeps the runtime warm, like a phone keeps apps in memory: boot it in the background once
    // (so the first app opens in seconds, not minutes), and pause it (vCPUs stopped, no CPU use)
    // after a few minutes with no app window open. Opening an app resumes it instantly.
    // Wake on connect (include/wsm/wake_proxy.hpp): "listen:target" lines in runtime\config\wake-ports. A client of the listen
    // port (tailscale serve points there) resumes a frozen Mac or boots a stopped one and is passed on to the target port.
    static wsm::runtime::WakeProxy wake_proxy;
    static wsm::runtime::WakePolicy wake_policy;
    const std::string wake_policy_file = wsm_root + "\\runtime\\config\\wake-policy";
    wake_policy.load(read_file_text(wake_policy_file));
    auto wake_now_ms = [] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    {
        const auto routes = wsm::runtime::parse_wake_routes(read_file_text(wsm_root + "\\runtime\\config\\wake-ports"));
        if (!routes.empty()) {
            wsm::runtime::WakeProxy::Hooks h;
            h.state = [&] {
                const auto rs = runtime.status().state;
                if (rs == wsm::runtime::RtState::Paused) return wsm::runtime::WakeState::Frozen;
                return rs == wsm::runtime::RtState::Running ? wsm::runtime::WakeState::Ready : wsm::runtime::WakeState::Off;
            };
            h.resume = [&] { std::string e; runtime.resume(e); };
            h.start = [&] { std::string e; runtime.ensure_running(e); };
            h.guest_ready = [&] { return streamer.watching(); };
            h.decide = [&](int port, const std::string& who, const std::string& app) {
                bool created = false;
                const auto d = wake_policy.check(port, who, app, wake_now_ms(), &created);
                if (created) {   // a new caller wants to wake the sleeping Mac: tell the user, who decides in WSM > Network
                    wsm::runtime::ToastRequest t; t.app = "WSM"; t.title = "Wake the Mac?";
                    t.line2 = who + " is trying to reach " + (app.empty() ? "port " + std::to_string(port) : app) + " while the Mac sleeps.";
                    t.line3 = "Open WSM > Network to allow or deny it."; t.tag = "wsm-wake-" + std::to_string(port) + who;
                    std::string terr; wsm::runtime::show_toast(wsm_bin_dir, t, terr);
                }
                return d;
            };
            h.launch = [&](const std::string& app) { streamer.quick("open -a '" + app + "'", nullptr, 15000); };
            wake_proxy.start(routes, std::move(h));
        }
    }
    std::atomic<double> qemu_cores_now{0};   // the host governor's reading of QEMU's CPU use, for the idle rule below
    std::thread([&] {
        Sleep(3000);
        std::string e;
        // Only a runtime that finished setup; a half-set-up one belongs to setup.
        if (std::filesystem::exists(auto_start_file) && runtime.status().state != wsm::runtime::RtState::NotInstalled &&
            std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json"))
            runtime.ensure_running(e);
        macos27_builder.resume_if_interrupted();
        // iPhones and iPads connect to macOS by themselves while it runs (usb_bridge.hpp).
        std::thread([&usb_bridge] {
            while (g_running.load()) {
                usb_bridge.tick();
                Sleep(3000);
            }
        }).detach();
        int64_t idle_since = 0;
        int64_t idle_paused_at = 0;   // when the idle rule below paused the runtime
        bool paused_with_windows = false;   // paused while Mac windows were still open (they are frozen until input wakes them)
        int loop_n = 0;
        for (;;) {
            Sleep(1000);
            auto st = runtime.status().state;
            if (st != wsm::runtime::RtState::Paused) paused_with_windows = false;
            else if (paused_with_windows) {   // wake within a second of typing, clicking or a focused Mac window
                DWORD fgp = 0; GetWindowThreadProcessId(GetForegroundWindow(), &fgp);
                if (fgp == GetCurrentProcessId() || streamer.input_quiet_ms() < 3000) { runtime.resume(e); paused_with_windows = false; idle_paused_at = 0; continue; }
            }
            streamer.set_frozen(paused_with_windows);
            if (++loop_n % 5) continue;   // the rules below run every 5 s
            // Settings > "Free memory when idle": a pause keeps macOS's memory reserved; on PCs
            // with little RAM the user can have WSM shut macOS down instead, 10 minutes after it
            // went idle (an app then opens with a cold start).
            if (st != wsm::runtime::RtState::Paused) idle_paused_at = 0;
            // Never for a pause with Mac windows open: `shutdown -h now` would end those apps without asking to save.
            else if (idle_paused_at && !paused_with_windows && !streamer.full_session() && std::filesystem::exists(wsm_root + "\\runtime\\config\\idle-shutdown")) {
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (tnow - idle_paused_at > static_cast<int64_t>(idle_shutdown_minutes(wsm_root)) * 60 * 1000 && !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                    idle_paused_at = 0;
                    runtime.resume(e);
                    if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                    runtime.shutdown(e);
                    continue;
                }
            }
            {
                // The host GPU lost its Vulkan device (AMD integrated GPUs, some Radeon cards:
                // #147 #169 #184 #172). Every window stays black and nothing makes the device
                // again, so restart once on the GPU; a second loss within a day switches to
                // compatible graphics (VMware SVGA). macOS 27 stays on the GPU and Settings says so.
                static int64_t gpu_checked = 0;
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (st == wsm::runtime::RtState::Running && tnow - gpu_checked > 15000 &&
                    !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running") &&
                    runtime.graphics() == "reims-vgpu") {
                    gpu_checked = tnow;
                    const auto fault = static_cast<wsm::runtime::GpuFault>(runtime.gpu_fault());
                    if (fault == wsm::runtime::GpuFault::DeviceLost) {
                        const std::string lostf = wsm_root + "\\runtime\\config\\gpu-lost";
                        const auto loss = wsm::runtime::count_gpu_loss(read_file_text(lostf),
                            static_cast<long long>(time(nullptr)), runtime.status().pid);
                        const bool is27 = runtime.is_macos27();
                        auto action = wsm::runtime::gpu_action(fault, loss.losses, is27);
                        // AMD integrated GPUs lost the device again after every restart in every report
                        // (#169 #184 #218): switch at the first loss instead of minutes more of black windows.
                        static const auto host_gpu = wsm::core::probe_primary_gpu();
                        if (!is27 && host_gpu.vendor_id == 0x1002 && host_gpu.vulkan_integrated)
                            action = wsm::runtime::GpuAction::UseCompatible;
                        static int stop_failed = 0;
                        if (loss.counted) {
                            stop_failed = 0;
                            std::ofstream(lostf, std::ios::trunc) << wsm::runtime::gpu_losses_text(loss);
                            wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "graphics")
                                << "graphics: the GPU lost its device (" << loss.losses << " in a day)\n";
                        }
                        // Over SSH first, like Settings > Shut down: the power button alone waits on an
                        // unsaved-document dialog, which nobody can see on a lost GPU, and QEMU was then
                        // ended by force while macOS wrote its disk (#225).
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        const bool stopped = runtime.shutdown(e);
                        if (!stopped) {
                            if (is27 || ++stop_failed < 3) continue;   // ask again at the next check
                            // macOS hangs: set_graphics ends it by force, before memory runs out.
                            action = wsm::runtime::GpuAction::UseCompatible;
                        }
                        if (action == wsm::runtime::GpuAction::RestartOnGpu) {
                            runtime.ensure_running(e);
                            continue;
                        }
                        if (action == wsm::runtime::GpuAction::UseCompatible && runtime.set_graphics("vmware-svga", e)) {
                            runtime.record_graphics_fallback("device-lost");
                            runtime.ensure_running(e);
                            continue;
                        }
                        // Not left running on a lost device, whose memory only grows (#225): the
                        // next app opened starts macOS again.
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "graphics")
                            << "graphics: macOS shut down: the GPU keeps losing its device\n";
                        continue;
                    }
                }
            }
            {
                // QEMU's own memory growing without end (the GPU library after a device loss, #225):
                // shut macOS down cleanly while it still can, instead of Windows ending QEMU when
                // memory runs out, which damaged the macOS disk, after paging it all to the SSD (#234).
                static int over = 0;
                static int64_t mem_checked = 0;
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (st == wsm::runtime::RtState::Running && tnow - mem_checked > 15000) {
                    mem_checked = tnow;
                    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
                    GlobalMemoryStatusEx(&ms);
                    const auto rs = runtime.status();
                    over = wsm::runtime::qemu_memory_runaway(rs.private_mb, ms.ullTotalPhys >> 20) ? over + 1 : 0;
                    if (over >= 2 && !installer.busy() && !provisioner.busy() && !macos27_builder.busy()) {
                        over = 0;
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "runtime")
                            << "runtime: QEMU uses " << rs.private_mb << " MB of its own memory; macOS shut down before Windows runs out\n";
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        continue;
                    }
                } else if (st != wsm::runtime::RtState::Running) {
                    over = 0;
                }
            }
            {
                // A runtime trying the virtio disk profile: keep it once macOS is up on it, or put
                // SATA back if it isn't up after 12 minutes (a hard disk boot can take 5).
                static int64_t trial_since = 0;
                int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (st == wsm::runtime::RtState::Running && runtime.profile_state() == "2-trial") {
                    if (trial_since == 0) trial_since = tnow;
                    if (streamer.watching()) { runtime.confirm_disk_profile(true); trial_since = 0; }
                    else if (tnow - trial_since > 12 * 60 * 1000) { runtime.confirm_disk_profile(false); trial_since = 0; }
                } else {
                    trial_since = 0;
                }
            }
            int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // Idle = no app window, no install or setup, nothing sent to the runtime for a while
            // (a launch or install step in flight counts as activity). A file switches it off.
            // Open Mac windows do not block the pause once nobody has typed into them for 10 minutes, none is focused and QEMU is
            // quiet (< 1 core: a build or download keeps it above that and is never frozen).
            DWORD fg_pid_idle = 0; GetWindowThreadProcessId(GetForegroundWindow(), &fg_pid_idle);
            // qemu itself costs ~1-1.8 host cores with a nearly idle guest (the display timer, exits), so "quiet" is
            // well below what every vCPU busy would be: 80 % of the VM's vCPUs (never under 1 core).
            int vm_cpus = 4; uint64_t vm_mib = 0; runtime.resources(vm_cpus, vm_mib);
            const double quiet_cores_limit = std::max(1.0, 0.8 * vm_cpus);
            const bool quiet_windows = streamer.window_count() > 0 && streamer.input_quiet_ms() >= 10 * 60 * 1000 &&
                                       qemu_cores_now.load() < quiet_cores_limit && fg_pid_idle != GetCurrentProcessId();
            bool idle = wsm::runtime::runtime_idle_ready(st == wsm::runtime::RtState::Running,
                        streamer.desktop_ready(), quiet_windows ? 0 : streamer.window_count(),
                        installer.busy() || provisioner.busy() || macos27_builder.busy() || app_scan_busy.load() || streamer.launching() || wake_proxy.busy_within(10 * 60 * 1000) ||
                            leased(),
                        quiet_windows ? INT64_MAX / 2 : now - streamer.last_activity_ms()) &&
                        std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json") &&
                        !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running") &&
                        !std::filesystem::exists(wsm_root + "\\runtime\\config\\no-autopause") &&
                        !streamer.full_session() &&          // a full session has no app windows by design: never pause it as idle
                        ![&] { std::lock_guard<std::mutex> l(provision.mutex); return provision.running; }();
            if (!idle) { idle_since = 0; continue; }
            if (idle_since == 0) idle_since = now;
            if (now - idle_since > 3 * 60 * 1000) {
                idle_since = 0;
                // No window doesn't mean nothing to do: ask once, and keep running if a build is going (or if the Mac
                // is too busy to answer).
                std::string working;
                if (streamer.watching() && (streamer.quick(wsm::runtime::kGuestWorkingCommand, &working, 20000, false) != 0 ||
                                            working.find_first_of("0123456789") != std::string::npos))
                    continue;
                const std::string pending = wsm_root + "\\runtime\\config\\compact-pending";
                bool requested = wsm::runtime::compact_requested(read_file_text(pending));
                if (requested && snaps.image_has_points()) {   // compacting would drop the restore points: never do it behind their back
                    std::error_code rec; std::filesystem::remove(pending, rec);
                    requested = false;
                }
                static int compact_tries = 0;
                if (requested && ++compact_tries > 3) {
                    std::error_code rec;   // didn't work 3 times: stop trying, keep the runtime as is
                    std::filesystem::remove(pending, rec);
                }
                if (requested && std::filesystem::exists(pending)) {
                    const auto activity = foreground_requests.load();
                    // Explicit Settings request: give the disk's free space back. Zero the
                    // free space only when QEMU stores zero writes as nothing (else the image would
                    // grow to its full size), then shut down, rewrite the image, start again.
                    std::string qb;
                    bool zeroes = runtime.qmp("{\"execute\":\"query-block\"}", qb, 5000) &&
                                  (qb.find("\"detect_zeroes\": \"on\"") != std::string::npos ||
                                   qb.find("\"detect_zeroes\":\"on\"") != std::string::npos);
                    if (zeroes) streamer.run_guest_tool(wsm::runtime::guesttool::kShrink, "", nullptr, 40 * 60 * 1000);
                    if (wsm::runtime::maintenance_can_shutdown(activity, foreground_requests.load(),
                            streamer.desktop_ready(), streamer.window_count(), installer.busy() || provisioner.busy() || streamer.launching() || leased())) {
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        uint64_t b0 = 0, b1 = 0;
                        if (zeroes && runtime.compact(e, &b0, &b1)) {
                            std::error_code rec;
                            std::filesystem::remove(pending, rec);
                            std::ofstream(wsm_root + "\\runtime\\config\\compact-last")
                                << (b0 >> 20) << " MB -> " << (b1 >> 20) << " MB\n";
                        }
                        runtime.ensure_running(e);   // also applies WSM's QEMU options first
                    }
                    continue;
                }
                if (runtime.pause(e)) { idle_paused_at = static_cast<int64_t>(GetTickCount64()); paused_with_windows = quiet_windows; }
            }
        }
    }).detach();

    // Apps that appear in macOS without WSM installing them (App Store downloads, an installer
    // run inside macOS) join the library, Start menu and Desktop by themselves. Apps the user
    // took off the library (hidden-apps.txt) stay off.
    std::thread([&] {
        const std::string hidden_file = wsm_root + "\\runtime\\config\\hidden-apps.txt";
        for (;;) {
            Sleep(20000);
            if (!streamer.watching() || streamer.full_session() || streamer.setup_active() || installer.busy() ||
                !std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json"))
                continue;
            {
                bool checking;
                { std::lock_guard<std::mutex> l(macos27_job().m); checking = macos27_job().busy; }
                if (!checking) macos27_builder.bring_apps_if_due();
            }
            struct ScanActivity {
                std::atomic<bool>& busy;
                explicit ScanActivity(std::atomic<bool>& b) : busy(b) { busy.store(true); }
                ~ScanActivity() { busy.store(false); }
            } scan_activity(app_scan_busy);
            std::string out;
            if (streamer.quick("(setopt null_glob; for a in /Applications/*.app /Applications/*/*.app; do [ -L \"$a\" ] && continue; "
                               "i=$(defaults read \"$a/Contents/Info\" CFBundleIdentifier 2>/dev/null) && echo \"APP|$i|$a\"; "
                               "done) 2>/dev/null; true", &out, 30000, false) != 0)
                continue;
            std::set<std::string> hidden;
            {
                std::ifstream in(hidden_file);
                for (std::string l; std::getline(in, l);) if (!l.empty()) hidden.insert(l);
            }
            {
                // Hidden entries of apps no longer in macOS (removal finished) are dropped, so a
                // later App Store download of the same app shows up again. Apple's stay hidden.
                std::set<std::string> present, keep;
                std::istringstream ls(out);
                for (std::string l; std::getline(ls, l);) {
                    size_t bar = l.rfind("APP|", 0) == 0 ? l.find('|', 4) : std::string::npos;
                    if (bar != std::string::npos) present.insert(l.substr(4, bar - 4));
                }
                for (auto& h : hidden) if (h.rfind("com.apple.", 0) == 0 || present.count(h)) keep.insert(h);
                if (keep.size() != hidden.size()) {
                    std::ofstream o(hidden_file, std::ios::trunc);
                    for (auto& h : keep) o << h << "\n";
                    hidden.swap(keep);
                }
            }
            // Seed built-in apps, including the manager's System Apps folder. Respect removals;
            // the regular installer imports their real icons and creates the normal shortcuts.
            out = "APP|com.apple.Safari|/Applications/Safari.app\n"
                  "APP|com.apple.AppStore|/System/Applications/App Store.app\n" + out;
            out += "APP|com.apple.finder|/System/Library/CoreServices/Finder.app\n"
                   "APP|com.apple.systempreferences|/System/Applications/System Settings.app\n"
                   "APP|com.apple.Console|/System/Applications/Utilities/Console.app\n"
                   "APP|com.apple.DiskUtility|/System/Applications/Utilities/Disk Utility.app\n";
            std::istringstream lines(out);
            for (std::string l; std::getline(lines, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind("APP|", 0) != 0) continue;
                size_t bar = l.find('|', 4);
                if (bar == std::string::npos) continue;
                std::string id = l.substr(4, bar - 4), path = l.substr(bar + 1);
                if (id.empty() || hidden.count(id)) continue;
                wsm::runtime::AppBundleInfo known;
                bool have;
                { std::lock_guard<std::mutex> lk(apps_mu); have = apps.find(id, known); }
                if (have) continue;
                if (installer.start_builtin(path, false)) break;   // one at a time; the rest next round
            }
        }
    }).detach();

    // Keep the macOS runtime invisible: hide any window QEMU or the GPU library opens.
    // The moment a runtime window is created or shown (an event hook), so macOS's screen never
    // flashes up while it boots; the poll stays as a safety net.
    std::thread([] {
        auto proc = [](HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG, DWORD, DWORD) {
            if (obj != OBJID_WINDOW || !h || GetAncestor(h, GA_ROOT) != h) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!ph) return;
            wchar_t img[MAX_PATH] = {};
            DWORD n = MAX_PATH;
            bool qemu = QueryFullProcessImageNameW(ph, 0, img, &n) && n > 22 &&
                        _wcsicmp(img + n - 22, L"qemu-system-x86_64.exe") == 0;
            CloseHandle(ph);
            if (qemu) hide_runtime_windows_once();
        };
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr, proc, 0, 0,
                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }).detach();
    std::thread([] { for (;;) { hide_runtime_windows_once(); Sleep(400); } }).detach();

    // Windows shutting down or restarting: shut macOS down properly first. Killing it mid-flight
    // marks its disk dirty, and the next start then spends many minutes checking the disk.
    std::thread([&] {
        static WindowStreamerHook hook{&streamer, &runtime};
        g_end_hook = &hook;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = end_session_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmSessionWatcher";
        RegisterClassExW(&wc);
        // A hidden top-level window: only those receive WM_QUERYENDSESSION.
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"WSM", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        (void)h;
        SetProcessShutdownParameters(0x3FF, 0);   // be asked early, while the network is still up
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    }).detach();

    if (audio.initialize(48000, 2)) {
        std::cout << "[wsmd] WASAPI audio bridge ready on " << audio.device_name() << "\n";
    }

    {
        std::string sf_err;
        shared_folders.add_mapping({"default", wsm::core::resolve_wsm_root() + "\\runtime\\shared", "/Volumes/WSM-Shared", false}, sf_err);
    }

    SOCKET listen_sock = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (listen_sock == INVALID_SOCKET) {
        std::cerr << "[wsmd] Failed to create listen socket\n";
        return 1;
    }

    // Prevent child processes (QEMU, reims-ctl, 7z) from inheriting the HTTP listen socket!
    SetHandleInformation(reinterpret_cast<HANDLE>(listen_sock), HANDLE_FLAG_INHERIT, 0);
    int excl = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << "[wsmd] Failed to bind 127.0.0.1:17421\n";
        closesocket(listen_sock);
        return 1;
    }

    // The API token (wsm/api_auth.hpp): new on every start, readable only by this user. Written once this wsmd owns
    // the port (a second wsmd that fails to bind must not replace it) and before it listens (a client that connects
    // finds the new token on disk, never the last run's). Without one every private request gets 401 with the
    // reason, rather than wsmd answering anyone.
    std::string api_token = wsm::api_auth::make_token();
    std::string api_token_error;
    if (api_token.empty()) api_token_error = "Windows gave no random bytes for the API token.";
    else if (!wsm::api_auth::write_token(api_token, api_token_error)) api_token.clear();
    if (!api_token_error.empty()) std::cerr << "[wsmd] API token: " << api_token_error << "\n";

    if (listen(listen_sock, SOMAXCONN) != 0) {
        std::cerr << "[wsmd] Failed to listen on 127.0.0.1:17421\n";
        closesocket(listen_sock);
        return 1;
    }

    std::cout << "[wsmd] WSM Runtime Daemon listening on http://127.0.0.1:17421\n";

    std::atomic<int> tray_request{-1};
    wsm::runtime::TrayIcon tray;
    tray.set_mac_app_action([&](const std::string& bundle, wsm::runtime::macapps::Verb verb) { integ.mac_command(verb, bundle); });
    tray.start([&](wsm::runtime::TrayAction action) { tray_request.store(static_cast<int>(action)); });
    // The "Mac apps" taskbar button for windowless Mac apps (docs/mac-apps-mirroring.md); off when
    // runtime\config\mac-taskbar-off exists.
    wsm::runtime::MacAppsTaskbar mac_taskbar(wsm_root, wsm_bin_dir,
        [&] { return integ.tray_section(steady_now_ms()); },
        [&](const std::string& bundle, wsm::runtime::macapps::Verb verb) { integ.mac_command(verb, bundle); });
    if (!std::filesystem::exists(wsm_root + "\\runtime\\config\\mac-taskbar-off")) mac_taskbar.start();

    // ---- Mac Desktop mode (docs/desktop-mode.md): API, hotkey, tray entry
    const std::string desktop_options_file = wsm_root + "\\runtime\\config\\desktop-options.json";
    const std::string desktop_hotkey_file = wsm_root + "\\runtime\\config\\desktop-hotkey";
    std::mutex desktop_cfg_mu;
    wsm::runtime::desktop::Request desktop_last;           // settings of the last explicit open: used by the hotkey and the tray
    {
        std::string saved = read_file_text(desktop_options_file), perr;
        if (!saved.empty() && !wsm::runtime::desktop::parse_request(saved, desktop_last, perr)) desktop_last = {};
        desktop_last.action = "open";
    }
    auto json_text = [](std::string s) { for (char& c : s) if (c == '"' || c == '\\' || c == '\n' || c == '\r') c = ' '; return s; };
    auto desktop_apply = [&](wsm::runtime::desktop::Request r, bool remember, std::string& err) -> bool {
        std::string action = r.action;
        if (action == "toggle") action = streamer.desktop_active() ? "close" : "open";
        if (action == "close") { streamer.desktop_close(); return true; }
        if (remember) {
            std::lock_guard<std::mutex> lk(desktop_cfg_mu);
            desktop_last = r;
            std::ofstream(desktop_options_file, std::ios::trunc)
                << "{\"monitor\":" << (r.monitor ? std::to_string(*r.monitor) : std::string("null")) << ",\"scale\":\"" << r.scale
                << "\",\"borderless\":" << (r.borderless ? "true" : "false") << ",\"modifiers\":\"" << r.modifiers
                << "\",\"capture_keys\":" << (r.capture_keys ? "true" : "false") << ",\"guest_cursor\":" << (r.guest_cursor ? "true" : "false")
                << ",\"match_resolution\":" << (r.match_resolution ? "true" : "false") << ",\"filter\":\"" << r.filter
                << "\",\"sharpen\":" << r.sharpen << ",\"span\":\"" << r.span << "\",\"toolbar\":" << (r.toolbar ? "true" : "false")
                << ",\"exclusive\":" << (r.exclusive ? "true" : "false") << "}\n";
        }
        wsm::runtime::WindowStreamer::DesktopOptions o;
        o.monitor = r.monitor ? *r.monitor : -1; o.scale = r.scale; o.borderless = r.borderless; o.modifiers = r.modifiers;
        o.capture_keys = r.capture_keys; o.guest_cursor = r.guest_cursor; o.match_resolution = r.match_resolution;
        o.filter = r.filter; o.sharpen = r.sharpen; o.span = r.span; o.toolbar = r.toolbar; o.exclusive = r.exclusive; o.extra_displays = r.extra_displays;
        return streamer.desktop_open(o, err);
    };
    // One entry for the API, the hotkey, the tray and the CLI. With resource profiles on, a desktop that needs
    // more resources than the running macOS has is NEVER started by a silent restart: the caller gets
    // kind == RestartRequired and decides (API: restart_for_profile, hotkey/tray: a Yes/No box).
    struct DeskOutcome {
        enum Kind { Done, RestartRequired, Restarting, Failed, Busy } kind = Done;
        std::string err;
        rp::Size from{}, to{};
        std::string from_name, to_name = "desktop";
    };
    auto rp_run_desktop_job = [&](wsm::runtime::desktop::Request r) {
        if (rp_job.busy.exchange(true)) return false;
        std::thread([&, r] {
            auto set_state = [&](const char* st, const std::string& err = {}) { std::lock_guard<std::mutex> jl(rp_job.mu); rp_job.state = st; rp_job.error = err; };
            auto fail = [&](const std::string& why) {
                rp_want_desktop.store(false);
                set_state("failed", why);
                wsm::core::LogTo(wsm_root, "window-stream.log") << "resource profile restart failed: " << why << "\n";
                rp_job.busy.store(false);
            };
            set_state("idle");
            rp_want_desktop.store(true);                      // every cold start from now on uses the desktop size
            if (runtime.status().pid) {
                set_state("shutting_down");
                // The same clean path as the Manager's "Shut down": a real OS shutdown first, then reims-ctl stop. Never a kill.
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string e;
                if (!runtime.shutdown(e)) return fail(e.empty() ? "macOS did not shut down cleanly" : e);
                for (int i = 0; i < 180 && runtime.status().pid; ++i) Sleep(1000);
                if (runtime.status().pid) return fail("macOS is still shutting down; nothing was forced");
            }
            set_state("starting");
            std::string e;
            const bool started = runtime.ensure_running(e);
            rp_want_desktop.store(false);                     // later cold starts go back to the lean size
            if (!started) return fail(e.empty() ? "macOS did not start" : e);
            set_state("waiting_ready");
            for (int i = 0; i < 600 && !streamer.watching(); ++i) Sleep(1000);
            if (!streamer.watching()) return fail("macOS did not become ready in time");
            set_state("opening_desktop");
            std::string derr;
            if (!desktop_apply(r, true, derr)) return fail(derr);
            set_state("done");
            rp_job.busy.store(false);
        }).detach();
        return true;
    };
    auto desktop_request = [&](wsm::runtime::desktop::Request r, bool remember, bool restart_ok, DeskOutcome& o) {
        o = {};
        std::string action = r.action;
        if (action == "toggle") action = streamer.desktop_active() ? "close" : "open";
        if (action == "close") { streamer.desktop_close(); return; }
        r.action = "open";
        bool enabled = false;
        rp::Config eff;
        { std::lock_guard<std::mutex> lk(rp_mu); enabled = rp_cfg.enabled; eff = rp_effective(); }
        if (enabled && runtime.status().state != wsm::runtime::RtState::NotInstalled) {
            if (rp_job.busy.load()) { o.kind = DeskOutcome::Busy; o.err = "profile_restart_in_progress"; return; }
            rp::Size act{};
            std::string act_name;
            bool running;
            { std::lock_guard<std::mutex> lk(rp_mu); running = rp_active(act, act_name); }
            if (running && !rp::at_least(act, eff.desktop)) {
                o.from = act; o.from_name = act_name; o.to = eff.desktop;
                if (!restart_ok) { o.kind = DeskOutcome::RestartRequired; o.err = "restart_required"; return; }
            } else if (running) {
                // Big enough already: open normally below.
                std::string err;
                if (!desktop_apply(r, remember, err)) { o.kind = DeskOutcome::Failed; o.err = err; }
                return;
            }
            // Restart needed and allowed, or macOS is off (it boots with the desktop size; nothing to close).
            if (remember) {
                std::string ignore;
                std::lock_guard<std::mutex> lk(desktop_cfg_mu);
                desktop_last = r;
            }
            if (!rp_run_desktop_job(r)) { o.kind = DeskOutcome::Busy; o.err = "profile_restart_in_progress"; return; }
            o.kind = DeskOutcome::Restarting;
            return;
        }
        std::string err;
        if (!desktop_apply(r, remember, err)) { o.kind = DeskOutcome::Failed; o.err = err; }
    };
    auto desktop_toggle_saved = [&] {                      // hotkey / tray: toggle with the last settings, off the caller's thread
        std::thread([&] {
            wsm::runtime::desktop::Request r;
            { std::lock_guard<std::mutex> lk(desktop_cfg_mu); r = desktop_last; }
            r.action = "toggle";
            DeskOutcome o;
            desktop_request(r, false, false, o);
            if (o.kind == DeskOutcome::RestartRequired) {
                const std::string text = "Restart macOS with more resources?\n\nOpen Mac apps will close. (" + rp::describe(o.from) + " -> " +
                                         rp::describe(o.to) + ")\n\nmacOS shuts down cleanly and starts again, then the Mac desktop opens.";
                const std::wstring wide(text.begin(), text.end());
                if (MessageBoxW(nullptr, wide.c_str(), L"WSM - Mac desktop", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES)
                    desktop_request(r, false, true, o);
            }
            if (o.kind == DeskOutcome::Failed || o.kind == DeskOutcome::Busy)
                wsm::core::LogTo(wsm_root, "window-stream.log") << "desktop mode: " << o.err << "\n";
        }).detach();
    };
    wsm::runtime::DesktopHotkey desktop_hotkey;
    std::string desktop_hotkey_text = [&] {
        std::string t = read_file_text(desktop_hotkey_file);
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
        if (const char* env = std::getenv("WSM_DESKTOP_HOTKEY")) t = env;
        return t.empty() ? std::string("Ctrl+Alt+M") : t;
    }();
    desktop_hotkey.start(desktop_toggle_saved);
    { std::string herr; if (!desktop_hotkey.set(desktop_hotkey_text, herr)) { desktop_hotkey_text = "Ctrl+Alt+M"; desktop_hotkey.set(desktop_hotkey_text, herr); } }

    // ---- Taskbar / Alt+Tab thumbnails drawn by WSM (docs/shell-integration.md); off unless this marker exists.
    const std::string iconic_file = wsm_root + "\\runtime\\config\\iconic-thumbnails";
    compositor.set_iconic_thumbnails(std::filesystem::exists(iconic_file));
    const std::string native_file = wsm_root + "\\runtime\\config\\native-resample";   // marker: sharper scaling at fractional DPI
    compositor.set_native_resample(std::filesystem::exists(native_file));

    // ---- Global hotkeys (docs/hotkeys.md): show/hide all Mac windows, quick launcher, pause/resume.
    namespace hk = wsm::runtime::hotkeys;
    const std::string hotkeys_file = wsm_root + "\\runtime\\config\\hotkeys.json";
    std::mutex hotkeys_mu;
    hk::Config hotkeys_cfg = hk::from_json(read_file_text(hotkeys_file), hk::default_config(desktop_hotkey_text));
    hotkeys_cfg.find(hk::Action::DesktopToggle)->text = desktop_hotkey_text;     // owned by desktop-hotkey
    hk::HotkeyManager hotkey_mgr;
    {
        hk::HotkeyManager::Callbacks cb;
        cb.on_action = [&](hk::Action a) {
            if (a == hk::Action::ShowHide) compositor.toggle_all_minimized();
            else if (a == hk::Action::PauseResume) std::thread([&] {
                std::string e;
                if (runtime.status().state == wsm::runtime::RtState::Paused) runtime.resume(e); else runtime.pause(e);
            }).detach();
        };
        cb.list_apps = [&] {
            std::vector<hk::AppEntry> v;
            for (auto& a : apps.list()) v.push_back({a.id, a.name});
            return v;
        };
        cb.launch_app = [&](const std::string& id) {
            std::thread([id] {     // the same path as the Manager's Open: POST /api/apps/launch
                SOCKET sk = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in ad{}; ad.sin_family = AF_INET; ad.sin_port = htons(17421); inet_pton(AF_INET, "127.0.0.1", &ad.sin_addr);
                if (sk == INVALID_SOCKET) return;
                if (connect(sk, reinterpret_cast<sockaddr*>(&ad), sizeof(ad)) == 0) {
                    const std::string rq = "POST /api/apps/launch HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nConnection: close\r\n" +
                                           wsm::api_auth::header_line(wsm::api_auth::read_token()) + "Content-Length: " +
                                           std::to_string(id.size()) + "\r\n\r\n" + id;
                    send(sk, rq.c_str(), static_cast<int>(rq.size()), 0);
                    char buf[512]; while (recv(sk, buf, sizeof(buf), 0) > 0) {}
                }
                closesocket(sk);
            }).detach();
        };
        hotkey_mgr.start(std::move(cb));
        for (auto a : {hk::Action::ShowHide, hk::Action::Launcher, hk::Action::PauseResume}) hotkey_mgr.set(a, hotkeys_cfg.find(a)->text);
    }
    auto hotkeys_status = [&](hk::Action a) { return a == hk::Action::DesktopToggle ? desktop_hotkey.status() : hotkey_mgr.status(a); };
    auto hotkeys_json = [&] {
        std::lock_guard<std::mutex> lk(hotkeys_mu);
        const auto defs = hk::default_config();
        std::string j = "{\"hotkeys\":[";
        bool first = true;
        for (auto& b : hotkeys_cfg.bindings) {
            if (!first) j += ","; first = false;
            j += std::string("{\"action\":\"") + hk::action_key(b.action) + "\",\"label\":\"" + hk::action_label(b.action) + "\",\"chord\":\"" +
                 json_text(b.text) + "\",\"default\":\"" + defs.find(b.action)->text + "\",\"status\":\"" + json_text(hotkeys_status(b.action)) + "\"}";
        }
        j += "],\"conflicts\":[";
        first = true;
        for (auto& c : hk::find_conflicts(hotkeys_cfg)) {
            if (!first) j += ","; first = false;
            j += std::string("{\"a\":\"") + hk::action_key(c.a) + "\",\"b\":\"" + hk::action_key(c.b) + "\",\"chord\":\"" + c.chord + "\"}";
        }
        return j + "]}";
    };

    // ---- Full macOS session (docs/full-session.md): a dedicated macOS account and the whole Mac login
    namespace fs = wsm::runtime::fullsession;
    wsm::runtime::fullsession::Hooks fs_hooks;
    fs_hooks.ensure_vm = [&](bool desktop_profile, bool restart_ok, std::string& err) -> fs::Hooks::Vm {
        bool enabled = false;
        rp::Config eff;
        { std::lock_guard<std::mutex> lk(rp_mu); enabled = rp_cfg.enabled; eff = rp_effective(); }
        const bool use_desktop = desktop_profile && enabled;
        std::string e;
        if (runtime.status().pid && use_desktop) {
            rp::Size act{}; std::string act_name; bool running;
            { std::lock_guard<std::mutex> lk(rp_mu); running = rp_active(act, act_name); }
            if (running && !rp::at_least(act, eff.desktop)) {
                if (!restart_ok) return fs::Hooks::Vm::RestartRequired;
                // A real OS shutdown first, then the same clean path as the Manager's "Shut down". Never a kill.
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                if (!runtime.shutdown(e)) { err = e.empty() ? "macOS did not shut down cleanly" : e; return fs::Hooks::Vm::Failed; }
                for (int i = 0; i < 180 && runtime.status().pid; ++i) Sleep(1000);
                if (runtime.status().pid) { err = "macOS is still shutting down; nothing was forced"; return fs::Hooks::Vm::Failed; }
            }
        }
        rp_want_desktop.store(use_desktop && !runtime.status().pid);
        const bool started = runtime.ensure_running(e);
        rp_want_desktop.store(false);
        if (!started) { err = e.empty() ? "macOS did not start" : e; return fs::Hooks::Vm::Failed; }
        // Wait until the rootless account is on the console (boot finished, auto login done): only then is it safe to swap.
        for (int i = 0; i < 300; ++i) {
            std::string out;
            if (streamer.guest_exec("stat -f %Su /dev/console", &out, 15000) == 0 && fs::classify_console(out, "") == fs::Console::Rootless) return fs::Hooks::Vm::Ready;
            Sleep(2000);
        }
        err = "macOS did not finish starting in time";
        return fs::Hooks::Vm::Failed;
    };
    fs_hooks.guest_script = [&](const std::string& s, std::string* out, uint32_t ms) { return wsm::runtime::run_guest_script_stdin(wsm_root, s, out, ms); };
    fs_hooks.guest_exec = [&](const std::string& c, std::string* out, uint32_t ms) { return streamer.guest_exec(c, out, ms); };
    fs_hooks.type_text = [&](const std::string& t) { return wsm::core::QmpUnixClient(runtime.qmp_socket()).type_ascii_text(t, 30, 25); };
    fs_hooks.press = [&](const std::string& k) { return wsm::core::QmpUnixClient(runtime.qmp_socket()).send_key_qcode(k); };
    fs_hooks.rootless_suspend = [&](bool on) { streamer.set_full_session(on); };
    fs_hooks.open_desktop = [&](std::string& err) {
        wsm::runtime::WindowStreamer::DesktopOptions o;
        { std::lock_guard<std::mutex> lk(desktop_cfg_mu);
          const auto& r = desktop_last;
          o.monitor = r.monitor ? *r.monitor : -1; o.scale = r.scale; o.modifiers = r.modifiers; o.capture_keys = r.capture_keys;
          o.guest_cursor = r.guest_cursor; o.filter = r.filter; o.sharpen = r.sharpen; o.span = r.span; o.toolbar = r.toolbar; }
        o.borderless = true;                 // a full session is a whole screen
        o.full_session = true;
        return streamer.desktop_open(o, err);
    };
    fs_hooks.close_desktop = [&] { streamer.desktop_close(); };
    fs_hooks.vm_running = [&] { return runtime.status().pid != 0; };
    fs_hooks.rootless_password = [&](std::string& pw) { std::string e; return wsm::runtime::read_runtime_password(wsm_root, pw, e); };
    fs_hooks.log = [&](const std::string& l) { wsm::core::LogTo(wsm_root, "window-stream.log") << l << "\n"; };
    fs::FullSessionController full_session(wsm_root, fs_hooks);
    if (full_session.suspended()) streamer.set_full_session(true);   // the session was up when the daemon last ran: keep the rootless side quiet
    full_session.recover();
    auto fs_restart_info = [&]() -> std::string {
        rp::Size act{}; std::string nm; bool running = false; rp::Config eff;
        { std::lock_guard<std::mutex> lk(rp_mu); running = rp_active(act, nm); eff = rp_effective(); }
        return "\"from\":" + rp_named(act, nm) + ",\"to\":" + rp_named(eff.desktop, "desktop") + ",\"message\":\"" + json_text("Restart macOS with more resources? Open Mac apps will close. (" +
               rp::describe(act) + " -> " + rp::describe(eff.desktop) + ")") + "\"" + (running ? "" : "");
    };
    // One entry for the API, the tray, the Start menu shortcut and the CLI. Returns the HTTP answer.
    auto fs_start = [&](bool restart_ok) -> std::string {
        std::string err, code;
        if (full_session.start(restart_ok, err, code)) return http_response(202, "Accepted", "{\"ok\":true,\"status\":" + full_session.status_json() + "}");
        return http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_text(err) + "\",\"code\":\"" + code + "\"}");
    };
    auto fs_toggle_tray = [&] {
        std::thread([&] {
            const auto st = full_session.state();
            std::string err, code;
            if (st == fs::State::Off || st == fs::State::Failed) full_session.start(false, err, code);
            else if (st == fs::State::Active || st == fs::State::LoginScreen || st == fs::State::SigningIn) {
                if (!streamer.desktop_active()) full_session.show(err); else full_session.stop(err);
            }
        }).detach();
    };
    {   // The Start menu entry, created once; removing it by hand sticks.
        const std::string marker = wsm_root + "\\runtime\\config\\full-session-shortcut";
        if (!std::filesystem::exists(marker)) {
            wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::string lnk, ico = std::filesystem::path(exe).parent_path().string() + "\\wsm.ico";
            wsm::runtime::create_full_session_shortcut(ico, lnk);
            std::ofstream(marker) << "created\n";
        }
    }

    std::atomic<uint32_t> qemu_pid_cache{0};
    std::atomic<bool> qmp_reachable_cache{false};   // the tray thread's last QMP answer (memory status shows it)
    std::atomic<int> vm_state_cache{static_cast<int>(wsm::runtime::TrayVm::Stopped)};   // refreshed every 2 s; endpoints use it instead of asking QMP
    // Tray menu state: a small thread so a slow QMP answer never stalls the menu or the HTTP loop.
    std::thread([&] {
        while (g_running.load()) {
            wsm::runtime::TrayState ts;
            const auto rt = runtime.status();
            switch (rt.state) {
            case wsm::runtime::RtState::NotInstalled: ts.vm = wsm::runtime::TrayVm::NotInstalled; break;
            case wsm::runtime::RtState::Off: ts.vm = wsm::runtime::TrayVm::Stopped; break;
            case wsm::runtime::RtState::Starting: ts.vm = wsm::runtime::TrayVm::Starting; break;
            case wsm::runtime::RtState::Running: ts.vm = wsm::runtime::TrayVm::Running; break;
            case wsm::runtime::RtState::Paused: ts.vm = wsm::runtime::TrayVm::Paused; break;
            case wsm::runtime::RtState::Stopping: ts.vm = wsm::runtime::TrayVm::Stopping; break;
            }
            ts.open_apps = static_cast<int>(streamer.window_count());
            ts.desktop_open = streamer.desktop_active();
            const auto fst = full_session.state();
            ts.session_active = fst != fs::State::Off && fst != fs::State::Failed;
            qemu_pid_cache.store(rt.pid);
            qmp_reachable_cache.store(rt.qmp_reachable);
            vm_state_cache.store(static_cast<int>(ts.vm));
            tray.set_state(ts);
            for (int i = 0; i < 20 && g_running.load(); ++i) Sleep(100);
        }
    }).detach();

    // ---- Guest payload (docs/guest-bundle.md): the bundle shipped in <root>\guest is what the Mac runs.
    // Checked and, when different, installed ~30 s after each connect (an install can compile for
    // minutes, so AsyncUpdater runs it on its own thread). Off when runtime\config\guest-auto-update-off exists.
    namespace gb = wsm::runtime::guestbundle;
    const std::string guest_auto_update_off_file = wsm_root + "\\runtime\\config\\guest-auto-update-off";
    const auto wall_now_ms = [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    };
    gb::Io guest_io;
    guest_io.exec = [&](const std::string& script, std::string* out) {
        return wsm::runtime::run_guest_script_stdin(wsm_root, script, out, 20 * 60 * 1000);
    };
    guest_io.copy = [&](const std::string& local, const std::string& remote_rel) { return streamer.copy_to_guest(local, remote_rel); };
    gb::AsyncUpdater guest_updater(wsm_root + "\\guest", wsm::kWsmVersion);

    // ---- Mac apps + Companion: connection, window counts, tray section, W snapshots, auto-update.
    std::thread([&] {
        wsm::runtime::companion_host::SnapshotBuilder snap;
        int64_t connected_at = -1, last_snapshot = -1;
        bool updated_this_connect = false;
        while (g_running.load() && !integ.stopping()) {
            const int64_t now = steady_now_ms();
            const bool up = streamer.watching();
            integ.on_connection(up, now);
            if (!up) { connected_at = -1; updated_this_connect = false; }
            else if (connected_at < 0) connected_at = now;

            std::vector<wsm::runtime::macapps::HostWindow> hw;
            for (const auto& [bundle, wid] : streamer.window_bundles()) hw.push_back({bundle, wid});
            integ.set_host_windows(hw);
            for (const auto& b : integ.badge_changes(now)) streamer.set_window_badge(b.wid, b.text, b.description);
            for (const auto& c : integ.progress_changes(now))
                streamer.set_window_progress(c.wid, c.bar.state == wsm::runtime::macprogress::State::Normal ? 2 : c.bar.state == wsm::runtime::macprogress::State::Indeterminate ? 1 : 0, c.bar.permille);
            tray.set_mac_apps(integ.tray_section(now));
            mac_taskbar.update(integ.taskbar_entries(now));

            if (up && (last_snapshot < 0 || now - last_snapshot >= 5000)) {
                last_snapshot = now;
                const bool share_on = share_started && share.enabled();
                share_on_cache.store(share_on);
                const auto drives = wsm::runtime::companion_host::shared_drive_letters();
                integ.set_share("/Users/wsm/Windows", drives, share_on);
                wsm::runtime::companion_host::HostFacts facts;
                switch (static_cast<wsm::runtime::TrayVm>(vm_state_cache.load())) {
                case wsm::runtime::TrayVm::Running: facts.vm_state = "running"; break;
                case wsm::runtime::TrayVm::Paused: facts.vm_state = "paused"; break;
                case wsm::runtime::TrayVm::Starting: facts.vm_state = "starting"; break;
                case wsm::runtime::TrayVm::Stopping: facts.vm_state = "stopping"; break;
                default: facts.vm_state = "stopped"; break;
                }
                int cpus = 0; uint64_t mib = 0; runtime.resources(cpus, mib);
                facts.guest_cpus = cpus; facts.guest_ram_mb = static_cast<int>(mib);
                integ.set_snapshot(snap.build(facts, "/Users/wsm/Windows", now));
            } else if (!up) {
                last_snapshot = -1;
            }

            if (up && !updated_this_connect && now - connected_at >= 30000 && !provisioner.busy() &&
                !std::filesystem::exists(guest_auto_update_off_file)) {
                updated_this_connect = guest_updater.start(guest_io, gb::AsyncUpdater::Job::Update, wall_now_ms());
            }
            for (int i = 0; i < 10 && g_running.load(); ++i) Sleep(100);
        }
    }).detach();

    // ---- Dedicated USB devices (docs/virtual-devices.md, "USB and Bluetooth"): give a whole device to macOS and get
    // it back; remembered choices; everything returns to Windows when macOS stops. Own thread: QMP can take seconds.
    const std::string usb_choices_file = wsm_root + "\\runtime\\config\\usb-choices.json";
    const bool wsm_root_on_usb = probe_storage(wsm_root).bus == "usb";
    wsm::runtime::WinUsbBackend usb_backend(
        wsm_root, [&] { return runtime.qmp_socket(); },
        [&] { return vm_state_cache.load() == static_cast<int>(wsm::runtime::TrayVm::Running); },
        [wsm_root_on_usb] { return wsm_root_on_usb; });
    wsm::devices::usb::DedicatedUsb usb_dedicated(
        usb_backend, wsm::devices::usb::load_choices(read_file_text(usb_choices_file)),
        [usb_choices_file](const std::string& json) { std::ofstream(usb_choices_file, std::ios::trunc) << json << "\n"; });
    // ---- Virtual devices over the WSM bus (docs/virtual-devices.md): audio, camera, input, host status. Off unless
    // enabled in runtime\config\devices.json (Manager > Devices, or the Wsmfile's [devices]).
    const std::string devices_file = wsm_root + "\\runtime\\config\\devices.json";
    std::mutex devices_mu;
    wsm::devices::DeviceSettings device_settings;
    if (std::filesystem::exists(devices_file)) {
        const std::string problem = wsm::devices::merge_json(device_settings, read_file_text(devices_file));
        if (!problem.empty()) std::cerr << "[wsmd] devices.json ignored: " << problem << "\n";
    }
    wsm::devices::DeviceHost device_host(wsm_root, "wsm-default");
    device_host.set_settings(device_settings);
    // ---- Adaptive memory (docs/adaptive-memory.md): what the PC tells wsm-memd in the Mac (on/off, a limit) and what
    // the Mac reports back, through the WSM bus header. runtime\config\memory.json.
    const std::string memory_file = wsm_root + "\\runtime\\config\\memory.json";
    std::mutex memory_mu;
    wsm::bus::mem::Settings memory_settings;
    if (std::filesystem::exists(memory_file)) {
        const std::string problem = wsm::bus::mem::merge_settings(memory_settings, read_file_text(memory_file));
        if (!problem.empty()) std::cerr << "[wsmd] memory.json ignored: " << problem << "\n";
    }
    std::atomic<bool> build_hold{false};
    const auto apply_memory = [&] {   // the user's settings, minus adaptive memory while a build runs (memory_mu held)
        wsm::bus::mem::Settings s = memory_settings;
        if (build_hold.load()) s.adaptive = false;
        device_host.set_memory_settings(s);
    };
    apply_memory();
    device_host.set_qemu_pid_provider([&runtime] { return runtime.memory_qemu_pid(); });   // the release check reads QEMU's memory
    device_host.set_bus_name_provider([&runtime] { return runtime.bus_device_name(); });  // the name= QEMU's bus really has
    runtime.set_devices_args_provider([&] {
        std::vector<std::string> skipped;
        std::string args = device_host.qemu_args(&skipped);
        for (auto& s : skipped) wsm::core::LogTo(wsm_root, "runtime.log") << "virtual devices: left out " << s << "\n";
        return args;
    });
    // The release guard (meminfo.hpp release_guard): QEMU's log since wsmd looked last, and whether this QEMU's bus ever
    // opened. A balloon error or a bus that never opens turns release off by itself (memory.json off_reason).
    struct LogFollow {
        std::string path;
        std::streamoff at = -1;   // -1: start at the end (what was there before wsmd ran is not this run's)
        std::string read_new() {
            std::ifstream f(path, std::ios::binary | std::ios::ate);
            if (!f) return {};
            const std::streamoff end = f.tellg();
            if (at < 0 || end < at) at = at < 0 ? end : 0;   // first look, or QEMU started a new log
            if (end <= at) return {};
            const std::streamoff from = end - at > 65536 ? end - 65536 : at;
            f.seekg(from);
            std::string text(static_cast<size_t>(end - from), '\0');
            f.read(text.data(), static_cast<std::streamsize>(text.size()));
            at = end;
            return text;
        }
    };
    LogFollow guard_logs[2] = {{runtime.vm_dir() + "\\qemu.log"}, {runtime.vm_dir() + "\\logs\\qemu.log"}};
    uint32_t guard_pid = 0;
    bool guard_bus_seen = false;
    ULONGLONG guard_since = 0;
    const auto release_guard_tick = [&] {
        const uint32_t pid = qemu_pid_cache.load();
        if (pid != guard_pid) { guard_pid = pid; guard_bus_seen = false; guard_since = GetTickCount64(); }
        if (device_host.status().bus_open) guard_bus_seen = true;
        wsm::bus::mem::GuardInput in;
        in.started_release = device_host.started_release();
        for (auto& l : guard_logs) in.new_log += l.read_new();
        in.qemu_running = pid != 0;
        in.bus_ever_open = guard_bus_seen;
        in.running_ms = pid ? GetTickCount64() - guard_since : 0;
        const std::string why = wsm::bus::mem::release_guard(in);
        if (why.empty()) return;
        std::lock_guard<std::mutex> lk(memory_mu);
        if (memory_settings.release == "off") return;   // already off (the user's choice, or an earlier turn)
        memory_settings.release = "off";
        memory_settings.off_reason = why;
        std::ofstream(memory_file, std::ios::trunc) << wsm::bus::mem::settings_json(memory_settings) << "\n";
        apply_memory();
        wsm::core::LogTo(wsm_root, "runtime.log")
            << "adaptive memory: release turned off: " << why << " (wsm memory release auto to try again)\n";
    };
    std::thread([&] {
        for (int tick = 0; g_running.load(); ++tick) {
            if (tick % 50 == 0) release_guard_tick();   // every 5 s
            if (tick % 20 == 0) {   // every 2 s: macOS up or down
                const bool running = usb_backend.vm_running();
                usb_dedicated.vm_state(running);       // stopped: every given USB device is Windows' again
                // The bus follows QEMU's process, not QMP: a QMP socket wsmd cannot reach (reims-ctl's moved to
                // %TEMP%) once kept macOS "starting" and the bus unwatched for good (qmp_locate.hpp).
                device_host.vm_running(running || qemu_pid_cache.load() != 0);   // stopped: every virtual device closed
                if (running && tick % 60 == 0) usb_dedicated.refresh();   // plugged-in devices with a "mac" choice
            }
            DWORD fg_pid = 0;                          // the Mac's windows live in this process
            GetWindowThreadProcessId(GetForegroundWindow(), &fg_pid);
            device_host.set_vm_focused(fg_pid == GetCurrentProcessId());
            Sleep(100);
        }
    }).detach();

    // While a build runs, the balloon is let out; it goes back two minutes after the last compiler. Not when Windows
    // itself is short of memory.
    std::thread([&] {
        int quiet = 0, tick = 0;
        while (g_running.load()) {
            Sleep(2000);   // a lease (wsm build / wsm exec) holds the balloon off within 2 s; compilers are looked for every 10 s
            const bool probe = (++tick % 5) == 0;
            bool hold = build_hold.load();
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            const bool pc_low = GlobalMemoryStatusEx(&ms) && wsm::bus::mem::host_low(ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20);
            if (runtime.status().state != wsm::runtime::RtState::Running || pc_low) {
                hold = false;
            } else if (leased()) {
                hold = true; quiet = 0;   // a build or a command is attached: do not wait for the first compiler to show up
            } else if (probe && streamer.watching()) {
                std::string found;
                if (streamer.quick(wsm::runtime::kGuestBuildingCommand, &found, 8000, false) == 0) {
                    if (found.find_first_of("0123456789") != std::string::npos) { hold = true; quiet = 0; }
                    else if (hold && ++quiet >= 12) hold = false;
                }   // no answer (a very busy Mac): leave it as it is
            }
            if (hold == build_hold.load()) continue;
            std::lock_guard<std::mutex> lk(memory_mu);
            build_hold.store(hold);
            apply_memory();
            wsm::core::LogTo(wsm_root, "runtime.log")
                << (hold ? "adaptive memory: held off while the Mac builds\n" : "adaptive memory: back after the build\n");
        }
    }).detach();

    // ---- Host resource usage (docs/host-resources.md): live CPU cap / priority / EcoQoS on QEMU, no restart.
    namespace hr = wsm::runtime::hostres;
    const std::string host_usage_file = wsm_root + "\\runtime\\config\\host-usage";
    struct HostUsage { std::mutex mu; hr::Mode mode = hr::Mode::Balanced; hr::Plan plan; bool background = false, cap_ok = false, attached = false; double cores = 0; int vcpus = 0; } host_usage;
    { hr::Mode m; if (hr::parse_mode(read_file_text(host_usage_file), m)) host_usage.mode = m; }
    std::thread([&] {
        hr::ProcessLimiter limiter; hr::Governor governor; hr::Startup startup;
        hr::Plan last; bool have_last = false; DWORD last_pid = 0; hr::Mode last_mode = host_usage.mode;
        while (g_running.load()) {
            for (int i = 0; i < 20 && g_running.load(); ++i) Sleep(100);
            const DWORD pid = qemu_pid_cache.load();
            hr::Mode mode; { std::lock_guard<std::mutex> lk(host_usage.mu); mode = host_usage.mode; }
            int cpus = 4; uint64_t mib = 0; runtime.resources(cpus, mib);
            if (!pid) { std::lock_guard<std::mutex> lk(host_usage.mu); host_usage.attached = false; host_usage.cores = 0; have_last = false; last_pid = 0; limiter.apply(0, {}, cpus); continue; }
            if (pid != last_pid) { have_last = false; last_pid = pid; startup.reset(); }
            const bool starting = startup.starting(static_cast<int64_t>(GetTickCount64()), streamer.watching());
            DWORD fg_pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &fg_pid);
            const bool focused = fg_pid == GetCurrentProcessId();      // the compositor's (and Mac Desktop's) windows live in this process
            const double usage = limiter.cpu_cores();
            qemu_cores_now.store(usage);
            const double bg_cap_cores = hr::plan_for(mode, true).cap_pct_of_vcpus / 100.0 * cpus;
            // Not "focused" while the user's own Mac Desktop / window is the foreground; otherwise 90 s without input = background.
            // A held keep-awake lease (wsm build / exec / shell) means real work is running: never drop to below-normal
            // priority + EcoQoS then (measured: a tink build took 35-40 min in that state vs 22-25 min at normal priority,
            // because Balanced has no cap for the governor's "VM wants more" exit to compare against).
            const bool bg = mode == hr::Mode::Unlimited ? false
                          : leased() ? (governor.tick(true, usage, bg_cap_cores, streamer.input_quiet_ms()), false)
                          : governor.tick(focused, usage, bg_cap_cores, streamer.input_quiet_ms());
            const hr::Plan plan = hr::plan_for(starting ? hr::Mode::Unlimited : mode, bg);
            if (!have_last || !(plan == last) || mode != last_mode) { limiter.apply(pid, plan, cpus); last = plan; last_mode = mode; have_last = true; }
            std::lock_guard<std::mutex> lk(host_usage.mu);
            host_usage.plan = plan; host_usage.background = bg; host_usage.cap_ok = limiter.cpu_cap_ok(); host_usage.attached = limiter.attached(); host_usage.cores = usage; host_usage.vcpus = cpus;
        }
    }).detach();
    auto host_usage_json = [&] {
        std::lock_guard<std::mutex> lk(host_usage.mu);
        char b[512];
        snprintf(b, sizeof(b), "{\"mode\":\"%s\",\"background\":%s,\"attached\":%s,\"cpu_cap_supported\":%s,\"cap_pct_of_vcpus\":%d,\"priority\":\"%s\",\"eco_qos\":%s,"
                 "\"qemu_cpu_cores\":%.2f,\"vcpus\":%d,\"host_logical\":%d}", hr::mode_name(host_usage.mode), host_usage.background ? "true" : "false", host_usage.attached ? "true" : "false",
                 host_usage.cap_ok ? "true" : "false", host_usage.plan.cap_pct_of_vcpus,
                 host_usage.plan.priority == hr::Priority::Idle ? "idle" : host_usage.plan.priority == hr::Priority::BelowNormal ? "below_normal" : "normal",
                 host_usage.plan.eco_qos ? "true" : "false", host_usage.cores, host_usage.vcpus, hr::ProcessLimiter::host_logical());
        return std::string(b);
    };

    // ---- Manager cards (docs/feature-roadmap-ui.md): Mac Files, Terminal, Developer tools (read-only), Clipboard status.
    // Nothing here starts or changes the VM: developer tools are read over ssh only while macOS is already Running.
    struct DevCache { std::mutex mu; std::string json; int64_t at_ms = 0; bool refreshing = false; bool have = false; } dev_cache;
    auto now_epoch_ms = [] { return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    auto mac_running = [&] { return vm_state_cache.load() == static_cast<int>(wsm::runtime::TrayVm::Running) && streamer.watching(); };
    auto dev_refresh = [&] {
        { std::lock_guard<std::mutex> lk(dev_cache.mu); if (dev_cache.refreshing) return; dev_cache.refreshing = true; }
        std::thread([&] {
            std::string out;
            const int rc = streamer.quick(wsm::runtime::devtools::guest_script(), &out, 45000, false);     // false: does not count as activity (no wake, no idle reset)
            std::lock_guard<std::mutex> lk(dev_cache.mu);
            if (rc == 0 && out.find("##END") != std::string::npos) { dev_cache.json = wsm::runtime::devtools::report_json(wsm::runtime::devtools::parse_report(out)); dev_cache.at_ms = now_epoch_ms(); dev_cache.have = true; }
            dev_cache.refreshing = false;
        }).detach();
    };
    const std::string wsmfs_exe = [&] { wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768); return (std::filesystem::path(self).parent_path() / "wsmfs.exe").string(); }();
    auto mac_files_dir = [] { const char* up = std::getenv("USERPROFILE"); return std::filesystem::path(up ? up : ".") / "WSM-Mac"; };
    auto files_status_json = [&] {
        HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\WSMFS-Mount");
        const bool running = m != nullptr; if (m) CloseHandle(m);
        std::string counters = "null";
        if (const char* la = std::getenv("LOCALAPPDATA")) {
            std::string s = read_file_text((std::filesystem::path(la) / "WSM-Files" / "status.json").string());
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
            if (running && !s.empty() && s.front() == '{' && s.back() == '}') counters = s;
        }
        return std::string("{\"running\":") + (running ? "true" : "false") + ",\"path\":\"" + json_escape_str(mac_files_dir().string()) + "\",\"installed\":" +
               (std::filesystem::exists(wsmfs_exe) ? "true" : "false") + ",\"mac_running\":" + (mac_running() ? "true" : "false") + ",\"counters\":" + counters + "}";
    };
    auto run_hidden = [](const std::wstring& exe, const std::wstring& args, bool wait, DWORD wait_ms) {
        std::wstring cmd = L"\"" + exe + L"\" " + args;
        STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) return false;
        if (wait) WaitForSingleObject(pi.hProcess, wait_ms);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return true;
    };

    std::mutex api_mutex;

    // ---- HTTP: one thread per connection; handlers that wait on macOS never hold up the rest ----
    // Before: one thread accepted, read and answered every request in turn, under api_mutex. Under load (Xcode
    // starting, host CPU at 100 %) one request that waits on the guest (POST /api/apps/launch runs Xcode's first-launch
    // step and `open` over SSH with a 300 s timeout; /api/apps/check runs a guest tool for up to 30 s) stopped every
    // other request, /api/vm/status included, for tens of seconds: the Manager saw "wsmd unreachable" while wsmd and
    // QEMU were fine. Now:
    //   - each connection is read and answered on its own thread (at most kMaxInFlight at once, then 503);
    //   - GET /api/vm/status answers from a snapshot a worker refreshes every second (its QMP query-status waits up
    //     to 1.5 s under load), with "status_age_ms";
    //   - the fast lane (no api_mutex): /api/vm/status, /api/windows, /api/provision/status, POST /api/apps/launch
    //     (answers at once, opens on a worker), POST /api/apps/check and POST /api/dialog/pick-app;
    //   - every other handler still runs one at a time under api_mutex, as before;
    //   - GET /api/events pushes the state (status, setup, windows) as it changes, with pings: the Manager's
    //     status comes from there instead of polling (wsm/api_events.hpp);
    //   - every request but GET /api/health, app icons and OPTIONS needs the API token (wsm/api_auth.hpp).
    constexpr int kMaxInFlight = 48;
    std::atomic<int> in_flight{0};

    struct VmSnapshot { std::mutex mu; std::string live, fixed; uint64_t at = 0; } vm_snap;
    // Fields that read objects the locked handlers change (the legacy VmManager, the device host, configuration):
    // taken under api_mutex when it is free, else the last ones stay. The live part needs no lock.
    auto vm_status_fixed = [&] {
        auto st = vm.status(guest_bridge.is_connected());
        std::ostringstream body;
        body << "\"legacy_state\":\"" << vm_state_to_string(st.state)
             << "\",\"exit_code\":" << st.last_exit_code
             << ",\"uptime_ms\":" << st.uptime_ms
             << ",\"last_error\":\"" << json_escape_str(st.last_error) << "\""
             << ",\"qemu_log_tail\":\"" << json_escape_str(vm.read_qemu_log_tail(25)) << "\""
             << ",\"vcpus\":" << runtime_size().first
             << ",\"ram_mb\":" << runtime_size().second
             << ",\"adaptive_memory\":" << device_host.memory_json()
             << ",\"headless\":" << (vm_cfg.headless ? "true" : "false")
             << ",\"reims_vgpu\":" << (vm_cfg.enable_reims_vgpu ? "true" : "false")
             << ",\"compositor_gpu\":\"" << json_escape_str(compositor.gpu_adapter_name())
             << "\",\"audio_device\":\"" << json_escape_str(audio.device_name()) << "\"";
        return body.str();
    };
    auto vm_status_live = [&] {
        auto rt = runtime.status();
        // Runtime state comes from the single runtime owner (reims-ctl); "ready" additionally
        // requires the in-guest helper to be connected.
        std::string state = wsm::runtime::rt_state_name(rt.state);
        if (rt.state == wsm::runtime::RtState::Running && !streamer.desktop_ready()) state = "waiting_for_guest";
        if (rt.state == wsm::runtime::RtState::Running && streamer.setup_active() && streamer.setup_needs_attention()) state = "setup_attention";
        std::ostringstream body;
        body << "\"state\":\"" << state << "\",\"working_set_mb\":" << rt.working_set_mb
             << ",\"pid\":" << rt.pid
             << ",\"qmp_reachable\":" << (rt.qmp_reachable ? "true" : "false")
             << ",\"qmp_socket\":\"" << json_escape_str(rt.qmp_socket) << "\""
             << ",\"qmp_from\":\"" << json_escape_str(rt.qmp_from) << "\""
             << ",\"guest_connected\":" << (streamer.watching() ? "true" : "false")
             << ",\"open_windows\":" << streamer.window_count()
             << ",\"sip\":" << macos_sip.event_json()   // restart_needed: the Manager says "fully shut down and start macOS"
             // the Mac's watchdog (G lines, docs/guest-watchdog.md): level, one-line summary, age; null until it reports
             << ",\"watchdog\":" << integ.watchdog_json(steady_now_ms());
        return body.str();
    };
    auto refresh_vm_snapshot = [&] {
        std::string fixed;
        {
            std::unique_lock<std::mutex> l(api_mutex, std::try_to_lock);
            bool empty; { std::lock_guard<std::mutex> g(vm_snap.mu); empty = vm_snap.fixed.empty(); }
            if (l.owns_lock() || empty) fixed = vm_status_fixed();
        }
        std::string live = vm_status_live();
        std::lock_guard<std::mutex> g(vm_snap.mu);
        vm_snap.live = std::move(live);
        if (!fixed.empty()) vm_snap.fixed = std::move(fixed);
        vm_snap.at = GetTickCount64();
    };
    auto vm_status_json = [&] {
        { std::lock_guard<std::mutex> g(vm_snap.mu); if (vm_snap.at == 0) {} else
            return "{" + vm_snap.live + "," + vm_snap.fixed + ",\"status_age_ms\":" + std::to_string(GetTickCount64() - vm_snap.at) + "}"; }
        refresh_vm_snapshot();                                              // the first request, before the worker's first pass
        std::lock_guard<std::mutex> g(vm_snap.mu);
        return "{" + vm_snap.live + "," + vm_snap.fixed + ",\"status_age_ms\":0}";
    };
    // GET /api/windows and the event stream's "windows".
    auto windows_json = [&] {
        auto wins = compositor.list_windows();
        std::ostringstream body;
        body << "[";
        for (size_t i = 0; i < wins.size(); ++i) {
            body << "{\"id\":" << wins[i].window_id
                 << ",\"pid\":" << wins[i].pid
                 << ",\"title\":\"" << json_escape_str(wins[i].title) << "\""
                 << ",\"width\":" << wins[i].width
                 << ",\"height\":" << wins[i].height
                 << ",\"frames\":" << wins[i].frames_presented << "}"
                 << (i + 1 < wins.size() ? "," : "");
        }
        body << "]";
        return body.str();
    };
    // GET /api/events (wsm/api_events.hpp): the worker publishes {vm, setup, windows} after every refresh; each stream
    // waits on the hub and sends it when it changes, or a ping with the snapshot's age. Streams never take api_mutex.
    wsm::api_events::Hub events;
    constexpr int kMaxStreams = 8;
    struct Kick { std::mutex mu; std::condition_variable cv; bool due = false; } kick;
    // After a change request (start, stop, a setting): look again now rather than within the second.
    auto kick_worker = [&] { { std::lock_guard<std::mutex> g(kick.mu); kick.due = true; } kick.cv.notify_one(); };
    netsvc.set_loopback_changed(kick_worker);      // a tunnel opened or closed: push it on /api/events now
    auto publish_state = [&] {
        std::string vm_json;
        {
            std::lock_guard<std::mutex> g(vm_snap.mu);
            vm_json = "{" + vm_snap.live + (vm_snap.fixed.empty() ? "" : "," + vm_snap.fixed) + "}";
        }
        events.publish(wsm::api_events::state_json(vm_json, provision.to_json(), windows_json(), netsvc.loopback_json()));
    };
    std::thread([&] {
        for (;;) {
            refresh_vm_snapshot();
            publish_state();
            std::unique_lock<std::mutex> l(kick.mu);
            kick.cv.wait_for(l, std::chrono::milliseconds(1000), [&] { return kick.due; });
            kick.due = false;
        }
    }).detach();

    auto fast_lane = [&](const std::string& method, const std::string& path, const std::string& req) -> std::optional<std::string> {
        if (method == "GET" && path == "/api/vm/status") return http_response(200, "OK", vm_status_json());
        if (method == "GET" && path == "/api/provision/status") return http_response(200, "OK", provision.to_json());
        if (method == "GET" && path == "/api/windows") return http_response(200, "OK", windows_json());
        if (path == "/api/settings/macos" && (method == "GET" || method == "POST")) {
            // SIP and visual effects in macOS (wsm/macos_sip.hpp, wsm/macos_glass.hpp). With the other /api/settings/* in
            // spirit, but here: it waits on the guest (up to a minute while OpenCore is edited), which must not hold the
            // API lock. Each controller runs one guest operation at a time itself; a POST goes to the one its key names.
            std::string js;
            const int code = wsm::runtime::glass::handle_settings(method, method == "POST" ? extract_http_body(req) : std::string(),
                                                                  macos_sip, macos_glass, js);
            return http_response(code, code == 200 ? "OK" : "Bad Request", js);
        }
        if (method == "POST" && path == "/api/dialog/pick-app") {
            // The Open dialog stays up as long as the user wants: never under the API lock.
            std::string picked = pick_macos_file_dialog();
            if (picked.empty()) return http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
            return http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(picked) + "\"}");
        }
        if (method == "POST" && path == "/api/apps/launch") {
            ++foreground_requests;
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            bool found; { std::lock_guard<std::mutex> lk(apps_mu); found = apps.find(app_id, info); }
            if (!found) return http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            // Opens the app inside the runtime on a worker; its windows then appear on the Windows desktop. A paused
            // runtime resumes, a cold one boots, and the open is retried until macOS answers. The request answers at
            // once: opening Xcode the first time takes minutes (xcodebuild -runFirstLaunch), and under load any
            // command in the guest can take tens of seconds.
            std::thread([&, id = info.id, name = info.name, bundle = info.bundle_path] {
                std::string start_err;
                const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                runtime.ensure_running(start_err);
                // Reconnect the window watcher only after a resume/boot. Doing it on every launch
                // dropped and re-created every open window (flicker) and slowed the launch.
                if (!was_running || !streamer.watching()) streamer.kick();
                if (!start_err.empty())
                    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Error, "runtime", "macOS didn't start for " + name + ": " + start_err);
                std::string e;
                for (int i = 0; i < 60; ++i) {
                    if (streamer.launch_app(id, e, bundle)) return;
                    if (i == 0)
                        wsm::core::log_event(wsm_root, wsm::core::LogLevel::Warn, "apps", name + " (" + id + ") didn't open at once, trying again: " + e);
                    Sleep(3000);
                }
                wsm::core::log_event(wsm_root, wsm::core::LogLevel::Error, "apps", name + " (" + id + ") didn't open: " + e);
            }).detach();
            // Xcode with the default 5 GB: macOS runs out of memory while it indexes or builds
            // and Xcode quits. Point at Settings > Resources.
            std::string hint;
            if (info.id == "com.apple.dt.Xcode") {
                int cpus = 4; uint64_t mib = 5120;
                runtime.resources(cpus, mib);
                if (mib < 8192) hint = ",\"hint\":\"Xcode works best with at least 8 GB of memory for macOS. You can change this in Settings > Resources.\"";
            }
            return http_response(200, "OK", std::string("{\"ok\":true") + hint + ",\"dispatched\":\"pending\"}");
        }
        if (method == "POST" && path == "/api/apps/check") {
            // The app was opened but no window came (#155): why, in words the user can act on.
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            bool found; { std::lock_guard<std::mutex> lk(apps_mu); found = apps.find(app_id, info); }
            if (!found) return http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            const std::string r = streamer.check_app(info.bundle_path);
            const std::string reason = r.substr(0, r.find(' '));
            const std::string detail = r.find(' ') == std::string::npos ? "" : r.substr(r.find(' ') + 1);
            std::string msg;
            if (reason == "running") msg = detail == "menu-bar" ? info.name + " is running in the macOS menu bar (it has no window)." : "";
            else if (reason == "arm64") msg = info.name + " is built only for Apple silicon Macs and can't run in WSM's macOS. "
                                                    "Download its Intel or Universal version instead (for Visual Studio Code: \"Intel chip\" or \"Universal\" on its download page).";
            else if (reason == "needs-macos") msg = info.name + " needs a newer macOS (" + detail.substr(0, detail.find(' ')) + ") than WSM's runtime has.";
            else if (reason == "crashed") msg = info.name + " quit while starting (" + detail + "). It may need hardware or a macOS feature WSM's runtime doesn't have.";
            else if (reason == "damaged") msg = info.name + " looks damaged (" + detail + "). Try adding it again from a fresh download.";
            else if (reason == "missing")
                msg = macos27_builder.busy() && runtime.is_macos27()
                    ? info.name + " isn't in macOS 27 yet. WSM is bringing your apps over from macOS 26; Settings > macOS 27 shows how far it is."
                    : info.name + " is no longer installed in macOS. Add it again.";
            else if (reason == "unknown") msg = info.name + " didn't open a window. It may still be starting; try opening it again.";
            if (!msg.empty() && reason != "running")
                wsm::core::log_event(wsm_root, wsm::core::LogLevel::Warn, "apps", reason + ": " + msg + (detail.empty() ? "" : " [" + detail + "]"));
            return http_response(200, "OK", "{\"ok\":true,\"reason\":\"" + json_escape_str(reason) + "\",\"message\":\"" + json_escape_str(msg) + "\"}");
        }
        return std::nullopt;
    };

    // change: set for anything but GET/OPTIONS, so the worker refreshes the state at once afterwards.
    auto handle_client = [&](SOCKET client, bool& change) {
            std::string req = read_full_http_request(client);
            if (req.empty()) {
                closesocket(client);
                return;
            }
            std::istringstream iss(req);
            std::string method, path, query;
            iss >> method >> path;
            change = method != "GET" && method != "OPTIONS";
            if (!wsm::http::request_is_local(req)) {
                change = false;
                const std::string refused = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"Not allowed from a web page.\"}");
                send(client, refused.c_str(), static_cast<int>(refused.size()), 0);
                closesocket(client);
                return;
            }
            // The token (wsm/api_auth.hpp) before anything else, the wsm.toml and library routes included.
            if (!wsm::api_auth::allowed(method, path.substr(0, path.find('?')), req, api_token)) {
                change = false;
                const std::string body = api_token_error.empty() ? wsm::api_auth::unauthorized_body()
                    : "{\"ok\":false,\"code\":\"auth\",\"error\":\"" + json_escape_str("WSM couldn't make its access token: " + api_token_error) + "\"}";
                const std::string denied = http_response(401, "Unauthorized", body);
                send(client, denied.c_str(), static_cast<int>(denied.size()), 0);
                closesocket(client);
                return;
            }
            if (method == "GET" && path == "/api/events") {
                if (!events.join(kMaxStreams)) {
                    const std::string busy = http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"Too many event streams.\"}");
                    send(client, busy.c_str(), static_cast<int>(busy.size()), 0);
                    closesocket(client);
                    return;
                }
                // A client that stops reading must not hold this thread forever: sends give up after 15 s.
                DWORD send_timeout = 15000;
                setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout), sizeof(send_timeout));
                auto send_all = [&](const std::string& d) {
                    for (size_t off = 0; off < d.size();) {
                        const int n = send(client, d.data() + off, static_cast<int>(d.size() - off), 0);
                        if (n <= 0) return false;
                        off += static_cast<size_t>(n);
                    }
                    return true;
                };
                bool open = send_all(wsm::api_events::head());
                uint64_t seen = 0;
                while (open) {
                    const auto next = events.wait(seen, std::chrono::seconds(2));
                    if (next.changed) { seen = next.version; open = send_all(wsm::api_events::message("state", next.state, next.version)); }
                    else open = send_all(wsm::api_events::ping(events.age_ms()));
                }
                events.leave();
                closesocket(client);
                return;
            }
            // wsm.toml requests call this daemon's own endpoints: served on their own thread (docs/wsmfile.md).
            if (wsm::runtime::wsmfile_service::take(client, req, method, path.substr(0, path.find('?')), wsm_root)) return;
            if (library.take(client, req, method, path)) return;   // /api/library/*, /api/guest/config, /api/guest/settings: their own threads too
            if (auto q = path.find('?'); q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }
            // The fast lane runs without the API lock: status from the snapshot, and the requests that wait on macOS.
            if (auto fast = fast_lane(method, path, req)) {
                send(client, fast->c_str(), static_cast<int>(fast->size()), 0);
                closesocket(client);
                return;
            }
            std::unique_lock<std::mutex> apps_lock(apps_mu);

            std::string resp;
            std::lock_guard<std::mutex> lock(api_mutex);
            int na_code = 0; std::string na_json;
            const bool na = wsm::runtime::handle_notify_api(method, path, extract_http_body(req), notify_svc, link_svc, na_code, na_json);

            // /api/guest/* (payload updater), /api/mac/* (running Mac apps), /api/companion/*.
            const auto status_text = [](int c) {
                return c == 200 ? "OK" : c == 202 ? "Accepted" : c == 400 ? "Bad Request" : c == 404 ? "Not Found" :
                       c == 405 ? "Method Not Allowed" : c == 409 ? "Conflict" : c == 503 ? "Service Unavailable" : "Error";
            };
            std::optional<std::pair<int, std::string>> gx;
            if (method != "OPTIONS" && !na) {
                if (path.rfind("/api/guest/", 0) == 0) {
                    if (auto r = guest_updater.handle_api(method, path, extract_http_body(req), guest_io, wall_now_ms())) gx.emplace(r->status, r->json);
                } else if (auto r = integ.handle_api(method, path, extract_http_body(req), steady_now_ms())) {
                    gx.emplace(r->status, r->json);
                }
            }

            if (method == "OPTIONS") {
                resp = http_response(204, "No Content", "");
            } else if (na) {
                resp = http_response(na_code, na_code == 200 ? "OK" : "Error", na_json);
            } else if (gx) {
                resp = http_response(gx->first, status_text(gx->first), gx->second);
            } else if (path == "/api/vm/guest-display" || path == "/api/settings/guest-display") {
                // Settings > Mac display (docs/window-mode-resize.md); applies at the next start of macOS.
                std::string toml;
                { std::ifstream f(runtime.vm_dir() + "\\vm.toml", std::ios::binary); std::stringstream ss; ss << f.rdbuf(); toml = ss.str(); }
                int c = 0; std::string j;
                wsm::runtime::gd::handle_api(method, path, extract_http_body(req), wsm_root, toml, wsm::runtime::gd::windows_monitors(), c, j);
                resp = http_response(c, status_text(c), j);
            } else if (path == "/api/settings/second-display") {
                // Real extra Mac displays for Desktop mode (docs/multi-display.md), off by default. The VNC servers of heads 2 and 3 and the
                // head sizes need the VM started again (restart_needed).
                int c = 0; std::string j;
                wsm::runtime::sd::handle_api(method, path, extract_http_body(req), wsm_root,
                    [](int port) { return wsm::runtime::canvas_vnc_listening(port); },
                    [] { return wsm::runtime::gd::windows_monitors(); },
                    [&streamer] { return streamer.multi_state_json(); }, c, j);
                resp = http_response(c, status_text(c), j);
            } else if (path == "/api/settings/canvas-display") {
                // Window mode's canvas display (docs/canvas-display.md), on (auto) by default. The streamer picks the file up
                // within 2 s; the head-1 VNC server needs the VM started again (restart_needed).
                int c = 0; std::string j;
                wsm::runtime::canvas::handle_api(method, path, extract_http_body(req), wsm_root,
                    [] { return wsm::runtime::canvas_vnc_listening(wsm::runtime::canvas::kVncPortHead1); },
                    [&streamer] { return streamer.canvas_state_json(); }, c, j);
                resp = http_response(c, status_text(c), j);
            } else if (method == "GET" && path == "/api/window-stats") {
                // Window mode pipeline statistics (docs/window-mode-resize.md): collection runs for `?keep=` seconds (default 30).
                int keep = 30;
                if (auto k = query.find("keep="); k != std::string::npos) keep = std::atoi(query.c_str() + k + 5);
                resp = http_response(200, "OK", streamer.window_stats_json(keep > 0 ? keep : 30));
            } else if (path == "/api/settings/devices" && (method == "GET" || method == "POST")) {
                std::lock_guard<std::mutex> lk(devices_mu);
                std::string problem;
                if (method == "POST") {
                    const std::string body = extract_http_body(req);
                    wsm::devices::DeviceSettings next = device_settings;
                    wsm::runtime::mj::Value v;
                    std::map<std::string, wsm::devices::usb::Choice> remember;
                    bool has_remember = false;
                    if (!wsm::runtime::mj::parse(body, v) || !v.is_obj()) problem = "expected a JSON object";
                    for (const auto& [k, val] : v.o) {
                        if (!problem.empty()) break;
                        if (k == "usb_remember") {   // [{device, choice}], replaces the remembered list
                            has_remember = true;
                            if (!val.is_arr()) { problem = "usb_remember must be an array"; break; }
                            for (const auto& e : val.a) {
                                wsm::devices::usb::Choice c;
                                if (!e.is_obj() || e.str("device").empty() || e.str("device").size() > 160 || !wsm::devices::usb::parse_choice(e.str("choice"), c)) {
                                    problem = "usb_remember entries are {\"device\": \"vvvv:pppp@port\", \"choice\": \"mac\"|\"windows\"|\"ask\"}";
                                    break;
                                }
                                remember[e.str("device")] = c;
                            }
                        }
                    }
                    if (problem.empty()) problem = wsm::devices::merge_json(next, body);   // skips usb_remember
                    if (problem.empty()) {
                        device_settings = next;
                        std::ofstream(devices_file, std::ios::trunc) << wsm::devices::to_json(device_settings) << "\n";
                        device_host.set_settings(device_settings);
                        if (has_remember) usb_dedicated.set_choices(remember);
                    }
                }
                if (!problem.empty()) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":" + wsm::runtime::mj::quote(problem) + "}");
                } else {
                    const auto st = device_host.status();
                    std::string js = wsm::devices::to_json(device_settings);
                    js.pop_back();
                    js = "{\"ok\":true," + js.substr(1) + ",\"usb_remember\":" + wsm::devices::usb_remember_json(usb_dedicated.choices()) +
                         ",\"status\":{\"bus_open\":" + (st.bus_open ? "true" : "false") + ",\"session\":" + (st.session ? "true" : "false") +
                         ",\"last_error\":" + wsm::runtime::mj::quote(st.last_error) + ",\"devices\":[";
                    for (size_t i = 0; i < st.devices.size(); ++i) js += (i ? "," : "") + wsm::runtime::mj::quote(st.devices[i]);
                    resp = http_response(200, "OK", js + "]}}");
                }
            } else if (path == "/api/settings/memory" && (method == "GET" || method == "POST")) {
                // {"adaptive": bool, "limit_mib": n} + the live state (docs/adaptive-memory.md). Takes effect in the Mac
                // within a second while the bus is open; it needs the bus ([devices] bus = true) and wsm-memd in the Mac.
                std::lock_guard<std::mutex> lk(memory_mu);
                std::string problem, note;
                if (method == "POST") {
                    wsm::bus::mem::Settings next = memory_settings;
                    problem = wsm::bus::mem::merge_settings(next, extract_http_body(req));
                    if (problem.empty() && next.release != memory_settings.release)
                        note = ",\"note\":\"release applies at the next start of macOS (it is a QEMU device setting in vm.toml)\"";
                    if (problem.empty()) {
                        memory_settings = next;
                        std::ofstream(memory_file, std::ios::trunc) << wsm::bus::mem::settings_json(memory_settings) << "\n";
                        apply_memory();
                    }
                }
                if (!problem.empty()) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":" + wsm::runtime::mj::quote(problem) + "}");
                } else {
                    std::string js = wsm::bus::mem::settings_json(memory_settings);
                    js.pop_back();
                    // QMP is QEMU's control socket: when wsmd cannot reach it the bus still opens (it follows QEMU's
                    // process), but this says where wsmd looked, so a "bus not open" can be told apart from a lost QMP.
                    std::string qmp_from;
                    const std::string qmp_sock = wsm::runtime::locate_qmp_socket(runtime.vm_dir(), &qmp_from);
                    const std::string qmp = ",\"qmp\":{\"socket\":" + wsm::runtime::mj::quote(qmp_sock) + ",\"from\":" +
                                            wsm::runtime::mj::quote(qmp_from) + ",\"reachable\":" +
                                            (qmp_reachable_cache.load() ? "true" : "false") + ",\"qemu_pid\":" +
                                            std::to_string(qemu_pid_cache.load()) + "}";
                    resp = http_response(200, "OK", "{\"ok\":true," + js.substr(1) + note + qmp + ",\"state\":" + device_host.memory_json() + "}");
                }
            } else if (method == "GET" && path == "/api/devices/endpoints") {
                resp = http_response(200, "OK", wsm::devices::DeviceHost::endpoints_json());
            } else if (path == "/api/devices/usb" || path.rfind("/api/devices/usb/", 0) == 0) {
                auto [code, body] = usb_dedicated.handle(method, path, extract_http_body(req));
                resp = http_response(code, code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" :
                                           code == 405 ? "Method Not Allowed" : code == 409 ? "Conflict" : code == 412 ? "Precondition Failed" :
                                           code == 403 ? "Forbidden" : "Bad Gateway", body);
            } else if ((method == "GET" && path == "/api/usb/devices") ||
                       (method == "POST" && (path == "/api/usb/attach" || path == "/api/usb/detach"))) {
                // usb_bridge.hpp: iPhones and iPads connect by themselves; Bluetooth adapters and cameras
                // (?video=1 lists them) only here.
                if (method == "GET") {
                    const std::string list = usb_bridge.list_json(query.find("video=1") != std::string::npos);
                    resp = list.empty() ? http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"USB support is unavailable in this runtime.\"}")
                                        : http_response(200, "OK", list);
                } else {
                    unsigned bus = 0, address = 0, product = 0, vendor = 0x05ac; std::string extra, error;
                    std::istringstream body(extract_http_body(req));
                    bool valid = bool(body >> bus >> address >> product) && bus <= 255 && address <= 255 && product <= 65535;
                    if (valid && (body >> vendor)) valid = vendor <= 65535 && !(body >> extra);
                    if (!valid) {
                        resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Device unavailable. Refresh the list and start macOS.\"}");
                    } else if (usb_bridge.change(path == "/api/usb/attach", bus, address, product, vendor, error)) {
                        resp = http_response(200, "OK", "{\"ok\":true}");
                    } else {
                        std::cerr << "[wsmd] USB change failed: " << error << "\n";
                        resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
                    }
                }
            } else if (method == "GET" && path == "/api/setup/plan") {
                auto p = provisioner.plan();
                const auto storage_utf8 = wsm::runtime::runtime_storage_path(wsm_root).u8string();
                std::ostringstream o;
                o << "{\"reuse_installer\":" << (p.reuse_installer ? "true" : "false")
                  << ",\"whpx_ready\":" << (p.whpx_ready ? "true" : "false")
                  << ",\"whpx_problem\":\"" << json_escape_str(p.whpx_problem) << "\""
                  << ",\"emulated\":" << (p.emulated ? "true" : "false")
                  << ",\"macos_name\":\"" << json_escape_str(p.macos_name) << "\""
                  << ",\"download_bytes\":" << p.download_bytes
                  << ",\"disk_needed_bytes\":" << p.disk_needed_bytes
                  << ",\"free_bytes\":" << p.free_bytes
                  << ",\"drive\":\"" << json_escape_str(p.drive) << "\""
                  << ",\"drive_kind\":\"" << p.drive_kind << "\""
                  << ",\"fast_drive\":\"" << json_escape_str(p.fast_drive) << "\""
                  << ",\"fast_drive_kind\":\"" << p.fast_drive_kind << "\""
                  << ",\"fast_drive_free\":" << p.fast_drive_free
                  << ",\"storage_path\":\"" << json_escape_str(std::string(reinterpret_cast<const char*>(storage_utf8.data()), storage_utf8.size())) << "\""
                  << ",\"storage_custom\":" << (std::filesystem::exists(std::filesystem::path(wsm_root) / "runtime" / "config" / "storage-path.txt") ? "true" : "false")
                  << ",\"storage_notice\":\"" << json_escape_str(storage_notice) << "\""
                  << ",\"minutes\":" << p.minutes << "}";
                resp = http_response(200, "OK", o.str());
            } else if (method == "POST" && path == "/api/setup/storage") {
                std::string error;
                if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                    error = "Stop setup before changing its storage location.";
                } else {
                    const auto selected = pick_storage_folder();
                    if (selected.empty()) {
                        resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                    } else if (wsm::runtime::select_runtime_storage(wsm_root, std::filesystem::u8path(selected) / "WSM-Runtime", error)) {
                        resp = http_response(200, "OK", "{\"ok\":true}");
                    }
                }
                if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "POST" && path == "/api/setup/open-existing") {
                // Setup > "Open an existing runtime…" (#235): a runtime WSM made before, instead of installing.
                std::string error, opened;
                if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                    error = "Stop setup before opening another runtime.";
                } else {
                    const auto selected = pick_storage_folder(L"Choose the folder of an existing WSM macOS runtime (or the WSM folder it came from)");
                    if (selected.empty()) {
                        resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                    } else if (wsm::runtime::open_existing_runtime(wsm_root, std::filesystem::u8path(selected), error, opened)) {
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Info, "setup") << "Opened the existing runtime at " << opened << "\n";
                        // Start it now: the dashboard shows it like an installed runtime.
                        std::thread([&runtime] { std::string e; runtime.ensure_running(e); }).detach();
                        resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(opened) + "\"}");
                    }
                }
                if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "POST" && path == "/api/setup/installer") {
                std::string error;
                if (provisioner.busy() || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                    error = "Stop setup before choosing another installer.";
                } else {
                    const auto selected = pick_installer_file();
                    std::error_code ec;
                    const auto file = std::filesystem::u8path(selected);
                    if (selected.empty()) {
                        resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                    } else if (!wsm::runtime::usable_installer_name([&] { const auto u = file.filename().u8string(); return std::string(u.begin(), u.end()); }())) {
                        error = "That isn't a macOS offline installer made by WSM (its name looks like macOS-Tahoe-26.7.3-25G342-offline-installer.img).";
                    } else if (std::filesystem::file_size(file, ec) <= 10ull * 1000 * 1000 * 1000 || ec) {
                        error = "That installer is incomplete (a whole one is 13-20 GB).";
                    } else if ([&] { try { (void)file.string(); return false; } catch (...) { return true; } }()) {
                        // Saved, it threw in every later setup plan; the runtime tools can't open it either.
                        error = "WSM can't use a file whose folder names have characters Windows doesn't support for older programs. "
                                "Move the installer to a folder with a plain name, such as C:\\WSM-Installers, and choose it there.";
                    } else {
                        std::ofstream(wsm_root + "\\runtime\\config\\installer-path.txt", std::ios::binary | std::ios::trunc) << selected << "\n";
                        resp = http_response(200, "OK", "{\"ok\":true}");
                    }
                }
                if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "POST" && path == "/api/setup/storage/reset") {
                std::string error;
                if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running"))
                    error = "Stop setup before changing its storage location.";
                else if (wsm::runtime::reset_runtime_storage(wsm_root, error))
                    resp = http_response(200, "OK", "{\"ok\":true}");
                if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "GET" && path == "/api/setup/progress") {
                resp = http_response(200, "OK", provisioner.to_json());
            } else if (method == "POST" && path == "/api/setup/begin") {
                std::string body = extract_http_body(req);
                bool accepted = body.find("\"license_accepted\":true") != std::string::npos;
                std::string err;
                if (provisioner.begin(accepted, err)) resp = http_response(200, "OK", "{\"ok\":true}");
                else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
            } else if (method == "POST" && path == "/api/setup/repair") {
                // Re-runs macOS's first-boot setup for WSM (account, key, auto-login, sudo) on an
                // installed runtime. Body: "<vm> <ssh port>" (default "wsm-default 2222"); another
                // VM is for testing the step on a copy. Progress: GET /api/setup/progress.
                std::string body = extract_http_body(req), vm_name = "wsm-default";
                int port = 2222;
                {
                    std::istringstream in(body);
                    std::string v; int p = 0;
                    if (in >> v) vm_name = v;
                    if (in >> p && p > 0 && p < 65536) port = p;
                }
                bool safe = !vm_name.empty() && vm_name.size() < 40;
                for (char c : vm_name) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) safe = false;
                std::string err = safe ? "" : "Bad runtime name.";
                // A restore point first when the Mac is off (it is usually running for a repair: then it is skipped and said so).
                std::string rp_result = (safe && vm_name == "wsm-default") ? snaps.auto_point("repair", "Before repair") : "skipped_other_vm";
                if (safe && provisioner.repair_first_boot(vm_name, port, err)) resp = http_response(200, "OK", "{\"ok\":true,\"restore_point\":\"" + json_escape_str(rp_result) + "\"}");
                else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
            } else if (method == "GET" && path == "/api/apps/icon") {
                std::string id = query.rfind("id=", 0) == 0 ? url_decode(query.substr(3, query.find('&') == std::string::npos ? std::string::npos : query.find('&') - 3)) : "";
                // &size=<css px * devicePixelRatio>: the Manager asks for what it will draw.
                int want_px = 256;
                if (auto sp = query.find("&size="); sp != std::string::npos) want_px = std::clamp(std::atoi(query.c_str() + sp + 6), 16, 256);
                wsm::runtime::AppBundleInfo info;
                std::string png;
                if (!id.empty() && apps.find(id, info)) png = icon_png_cached(wsm_root, info, want_px);
                // Apps that ship with macOS have icons before they are added (#141).
                bool safe_id = !id.empty() && id.size() < 200;
                for (char c : id) safe_id &= std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
                if (png.empty() && safe_id) png = read_file_text(wsm_root + "\\runtime\\apps\\icons\\system\\" + id + ".png");
                resp = png.empty() ? http_response(404, "Not Found", "", "text/plain")
                                   : http_response(200, "OK", png, "image/png");
            } else if (method == "POST" && path == "/api/diagnostics/export") {
                std::string out;
                bool ok = export_diagnostics(wsm_root, out);
                wsm::core::log_event(wsm_root, ok ? wsm::core::LogLevel::Info : wsm::core::LogLevel::Warn, "wsm",
                                     ok ? "diagnostic report saved: " + out : "the diagnostic report couldn't be saved");
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") +
                                     ",\"path\":\"" + json_escape_str(out) + "\"}");
            } else if (method == "GET" && path == "/api/desktop") {
                std::string st = streamer.desktop_state_json();
                st.pop_back();
                st += ",\"hotkey\":\"" + json_text(desktop_hotkey_text) + "\",\"hotkey_status\":\"" + json_text(desktop_hotkey.status()) + "\"}";
                resp = http_response(200, "OK", st);
            } else if (method == "POST" && path == "/api/desktop") {
                wsm::runtime::desktop::Request r;
                std::string err;
                if (!wsm::runtime::desktop::parse_request(extract_http_body(req), r, err)) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_text(err) + "\"}");
                } else {
                    DeskOutcome o;
                    desktop_request(r, r.action == "open", r.restart_for_profile, o);
                    if (o.kind == DeskOutcome::Done)
                        resp = http_response(200, "OK", "{\"ok\":true,\"state\":" + streamer.desktop_state_json() + "}");
                    else if (o.kind == DeskOutcome::Restarting)
                        resp = http_response(202, "Accepted", "{\"ok\":true,\"restarting\":true,\"profile\":\"desktop\",\"to\":" + rp_named(o.to, "desktop") + "}");
                    else if (o.kind == DeskOutcome::RestartRequired)
                        resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"restart_required\",\"profile\":\"desktop\",\"from\":" + rp_named(o.from, o.from_name) +
                                             ",\"to\":" + rp_named(o.to, "desktop") + ",\"message\":\"" + json_text("Restart macOS with more resources? Open Mac apps will close. (" +
                                             rp::describe(o.from) + " -> " + rp::describe(o.to) + ")") + "\"}");
                    else
                        resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_text(o.err) + "\"}");
                }
            } else if ((method == "GET" && (path == "/api/settings/resource-profiles" || path == "/api/vm/profile"))) {
                resp = http_response(200, "OK", rp_status_json());
            } else if (method == "POST" && path == "/api/settings/resource-profiles") {
                // Partial JSON: {"enabled":true,"lean":{"cpus":3,"memory_mib":6144},"desktop":{...}}. Sizes are limited to this PC.
                std::string perr;
                bool adjusted = false;
                {
                    std::lock_guard<std::mutex> lk(rp_mu);
                    rp::Config next = rp_cfg;
                    if (!rp::merge_json(extract_http_body(req), next, perr)) {
                        resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_text(perr) + "\"}");
                    } else {
                        const auto lim = rp_host_limits();
                        const rp::Size lean = rp::clamp(next.lean, lim), desk = rp::clamp(next.desktop, lim);
                        adjusted = lean != next.lean || desk != next.desktop;
                        next.lean = lean; next.desktop = desk;
                        if (next.desktop.cpus < next.lean.cpus) { next.desktop.cpus = next.lean.cpus; adjusted = true; }
                        if (next.desktop.memory_mib < next.lean.memory_mib) { next.desktop.memory_mib = next.lean.memory_mib; adjusted = true; }
                        if (next.enabled && !rp_cfg.enabled && !next.has_original) { next.has_original = true; next.original = rp_current_toml(); }   // keep the user's own values
                        rp_cfg = next;
                        rp_save();
                        resp.clear();
                    }
                }
                if (resp.empty()) resp = http_response(200, "OK", std::string("{\"ok\":true,\"adjusted\":") + (adjusted ? "true" : "false") + ",\"status\":" + rp_status_json() + "}");
            } else if (method == "GET" && path == "/api/settings/desktop-hotkey") {
                resp = http_response(200, "OK", "{\"hotkey\":\"" + json_text(desktop_hotkey_text) + "\",\"status\":\"" + json_text(desktop_hotkey.status()) + "\"}");
            } else if (path == "/api/settings/audio-input") {
                // The microphone card applies at the next cold start of macOS (never restarted here). Also reports whether Windows lets desktop apps
                // use the microphone: DirectSound capture in QEMU is subject to "Let desktop apps access your microphone".
                if (method == "POST") {
                    const std::string v = extract_http_body(req);
                    std::error_code ec;
                    if (v == "on") { std::filesystem::create_directories(std::filesystem::path(audio_input_file).parent_path(), ec); std::ofstream(audio_input_file) << "on"; }
                    else if (v == "off") std::filesystem::remove(audio_input_file, ec);
                }
                auto reg = [](const std::wstring& sub) {
                    wchar_t buf[32]{}; DWORD n = sizeof(buf) - sizeof(wchar_t);
                    const std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone" + sub;
                    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buf, &n) != ERROR_SUCCESS) return std::string();
                    return std::string(buf, buf + wcslen(buf));
                };
                const std::string qemu = wsm_root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe";
                const std::string app_key = wsm::runtime::audio::nonpackaged_key(qemu);
                const auto consent = wsm::runtime::audio::combine(wsm::runtime::audio::parse_consent(reg(L"")),
                    wsm::runtime::audio::parse_consent(reg(L"\\NonPackaged\\" + std::wstring(app_key.begin(), app_key.end()))));
                resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(audio_input_file) ? "true" : "false") +
                    ",\"windows_consent\":\"" + wsm::runtime::audio::consent_name(consent) + "\",\"applies\":\"next macOS start\"}");
            } else if (path == "/api/settings/native-resample") {
                if (method == "POST") {
                    const std::string v = extract_http_body(req);
                    std::error_code ec;
                    if (v == "on") { std::filesystem::create_directories(std::filesystem::path(native_file).parent_path(), ec); std::ofstream(native_file) << "on"; compositor.set_native_resample(true); }
                    else if (v == "off") { std::filesystem::remove(native_file, ec); compositor.set_native_resample(false); }
                }
                resp = http_response(200, "OK", std::string("{\"enabled\":") + (compositor.native_resample() ? "true" : "false") + "}");
            } else if (path == "/api/settings/iconic-thumbnails") {
                if (method == "POST") {
                    const std::string v = extract_http_body(req);
                    std::error_code ec;
                    if (v == "on") { std::filesystem::create_directories(std::filesystem::path(iconic_file).parent_path(), ec); std::ofstream(iconic_file) << "on"; compositor.set_iconic_thumbnails(true); }
                    else if (v == "off") { std::filesystem::remove(iconic_file, ec); compositor.set_iconic_thumbnails(false); }
                }
                resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(iconic_file) ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/settings/host-usage") {
                resp = http_response(200, "OK", host_usage_json());
            } else if (method == "POST" && path == "/api/settings/host-usage") {
                wsm::runtime::hostres::Mode m;
                if (!wsm::runtime::hostres::parse_mode(extract_http_body(req), m)) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"mode must be balanced, low or unlimited\"}");
                } else {
                    { std::lock_guard<std::mutex> lk(host_usage.mu); host_usage.mode = m; }
                    std::ofstream(host_usage_file, std::ios::trunc) << wsm::runtime::hostres::mode_name(m) << "\n";
                    resp = http_response(200, "OK", host_usage_json());
                }
            } else if (method == "GET" && path == "/api/files/status") {
                resp = http_response(200, "OK", files_status_json());
            } else if (method == "POST" && (path == "/api/files/open" || path == "/api/files/start" || path == "/api/files/stop")) {
                if (path == "/api/files/open") {
                    const auto dir = mac_files_dir();
                    std::error_code ec; std::filesystem::create_directories(dir, ec);
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", dir.wstring().c_str(), nullptr, SW_SHOWNORMAL);
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else if (!std::filesystem::exists(wsmfs_exe)) {
                    resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"wsmfs.exe is not installed next to WSM.\"}");
                } else if (path == "/api/files/start") {
                    if (!mac_running()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"macOS isn't running. Start it first; WSM does not start it for this.\"}");
                    else {
                        const bool already = files_status_json().find("\"running\":true") != std::string::npos;
                        if (!already) run_hidden(std::filesystem::path(wsmfs_exe).wstring(), L"mount", false, 0);
                        for (int i = 0; i < 30 && !already; ++i) { Sleep(100); if (files_status_json().find("\"running\":true") != std::string::npos) break; }
                        resp = http_response(200, "OK", files_status_json());
                    }
                } else {
                    run_hidden(std::filesystem::path(wsmfs_exe).wstring(), L"unmount", true, 5000);
                    for (int i = 0; i < 30; ++i) { if (files_status_json().find("\"running\":false") != std::string::npos) break; Sleep(100); }
                    resp = http_response(200, "OK", files_status_json());
                }
            } else if (method == "POST" && path == "/api/terminal/open") {
                const char* up = std::getenv("USERPROFILE");
                const std::string cfg = up ? read_file_text((std::filesystem::path(up) / ".ssh" / "config").string()) : std::string();
                const std::string ssh = wsm::runtime::devtools::terminal_ssh_args(wsm::runtime::devtools::config_has_wsm_alias(cfg),
                    wsm_root + "\\runtime\\config\\guest\\id_ed25519", wsm::runtime::runtime_ssh_port(wsm_root));
                const std::wstring wssh(ssh.begin(), ssh.end());
                std::string via = "powershell";
                const char* la = std::getenv("LOCALAPPDATA");
                const auto wt = std::filesystem::path(la ? la : ".") / "Microsoft" / "WindowsApps" / "wt.exe";
                if (std::filesystem::exists(wt)) { via = "wt"; ShellExecuteW(nullptr, L"open", wt.wstring().c_str(), wssh.c_str(), nullptr, SW_SHOWNORMAL); }
                else ShellExecuteW(nullptr, L"open", L"powershell.exe", (L"-NoExit -Command " + wssh).c_str(), nullptr, SW_SHOWNORMAL);
                resp = http_response(200, "OK", "{\"ok\":true,\"via\":\"" + via + "\"}");
            } else if (method == "GET" && path == "/api/dev/status") {
                const bool up = mac_running();
                bool stale; { std::lock_guard<std::mutex> lk(dev_cache.mu); stale = !dev_cache.have || now_epoch_ms() - dev_cache.at_ms > 60000; }
                if (up && stale) dev_refresh();
                std::lock_guard<std::mutex> lk(dev_cache.mu);
                std::string body = std::string("{\"mac\":\"") + (up ? "running" : "off") + "\",\"refreshing\":" + (dev_cache.refreshing ? "true" : "false") +
                    ",\"checked_ms_ago\":" + (dev_cache.have ? std::to_string(now_epoch_ms() - dev_cache.at_ms) : std::string("-1"));
                if (dev_cache.have) body += ",\"report\":" + dev_cache.json;   // the last report stays visible, marked by checked_ms_ago, while macOS is off
                resp = http_response(200, "OK", body + "}");
            } else if (method == "POST" && path == "/api/dev/refresh") {
                if (!mac_running()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Mac is off\"}");
                else { dev_refresh(); resp = http_response(202, "Accepted", "{\"ok\":true}"); }
            } else if (method == "GET" && path == "/api/clipboard") {
                const int64_t to_mac = streamer.clipboard_to_mac_ms(), from_mac = streamer.clipboard_from_mac_ms(), now = now_epoch_ms();
                resp = http_response(200, "OK", std::string("{\"shared\":true,\"mac\":\"") + (mac_running() ? "running" : "off") + "\",\"to_mac_ms_ago\":" + (to_mac ? std::to_string(now - to_mac) : std::string("-1")) +
                    ",\"from_mac_ms_ago\":" + (from_mac ? std::to_string(now - from_mac) : std::string("-1")) + "}");
            } else if (method == "GET" && path == "/api/settings/hotkeys") {
                resp = http_response(200, "OK", hotkeys_json());
            } else if (method == "POST" && path == "/api/settings/hotkeys") {
                // {"action":"launcher","chord":"Ctrl+Alt+Space"}; an empty chord turns it off, "default" resets it.
                const std::string body = extract_http_body(req);
                auto field = [&](const std::string& key) {
                    const size_t k = body.find("\"" + key + "\""); if (k == std::string::npos) return std::string();
                    const size_t a = body.find('"', body.find(':', k)); if (a == std::string::npos) return std::string();
                    const size_t b = body.find('"', a + 1); return b == std::string::npos ? std::string() : body.substr(a + 1, b - a - 1);
                };
                hk::Action act{}; std::string chord = field("chord"), why;
                if (!hk::action_from_key(field("action"), act)) why = "unknown action";
                else if (chord == "default") chord = hk::default_config().find(act)->text;
                else if (!chord.empty() && hk::normalize(chord).empty()) why = "not a hotkey (use for example Ctrl+Alt+H)";
                else chord = hk::normalize(chord);
                if (why.empty()) {
                    std::lock_guard<std::mutex> lk(hotkeys_mu);
                    hk::Config trial = hotkeys_cfg; trial.find(act)->text = chord;
                    for (auto& c : hk::find_conflicts(trial))
                        if (c.a == act || c.b == act) { why = c.chord + " is already used by " + hk::action_label(c.a == act ? c.b : c.a); break; }
                    if (why.empty()) {
                        if (act == hk::Action::DesktopToggle) { std::string herr; if (!desktop_hotkey.set(chord, herr)) why = herr;
                            else { desktop_hotkey_text = chord; std::ofstream(desktop_hotkey_file, std::ios::trunc) << chord << "\n"; } }
                        else hotkey_mgr.set(act, chord);
                        if (why.empty()) { hotkeys_cfg = trial; std::ofstream(hotkeys_file, std::ios::trunc) << hk::to_json(hotkeys_cfg) << "\n"; }
                    }
                }
                resp = why.empty() ? http_response(200, "OK", hotkeys_json()) : http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_text(why) + "\"}");
            } else if (method == "POST" && path == "/api/settings/desktop-hotkey") {
                std::string value = extract_http_body(req), herr;      // "Ctrl+Alt+M"; empty turns the hotkey off
                while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' ')) value.pop_back();
                if (desktop_hotkey.set(value, herr)) {
                    desktop_hotkey_text = value;
                    std::ofstream(desktop_hotkey_file, std::ios::trunc) << value << "\n";
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_text(herr) + "\"}");
                }
            } else if (path.rfind("/api/agent/", 0) == 0) {
                // AI agents (docs/agents.md): what `wsm mcp` may do, what agents did, and the Terminal profile.
                // Local pages only, GET included: the log holds command lines, and the switches decide what agents may do.
                namespace ag = wsm::runtime::agent;
                namespace term = wsm::runtime::terminal;
                const std::filesystem::path root_p(wsm_root);
                const auto pol_file = root_p / "runtime" / "config" / "agent.json";
                const auto log_file = root_p / "runtime" / "logs" / "agent-activity.jsonl";
                const auto wsm_exe = exe_dir / L"wsm.exe";
                auto settings_json = [&] {
                    const ag::Policy p = ag::load_policy(pol_file);
                    std::string perms;
                    for (const auto& d : ag::permissions())
                        perms += std::string(perms.empty() ? "" : ",") + "{\"key\":" + wsm::runtime::mj::quote(d.key) + ",\"title\":" + wsm::runtime::mj::quote(d.title) +
                                 ",\"detail\":" + wsm::runtime::mj::quote(d.detail) + ",\"on\":" + (p.get(d.key) ? "true" : "false") +
                                 ",\"default\":" + (d.on_by_default ? "true" : "false") + "}";
                    std::error_code ec;
                    const std::string exe8 = term::utf8(wsm_exe.wstring());
                    return "{\"ok\":true,\"policy\":" + ag::policy_json(p) + ",\"permissions\":[" + perms + "],\"mcp_command\":" +
                           wsm::runtime::mj::quote(ag::mcp_add_command(exe8)) + ",\"wsm_exe\":" + wsm::runtime::mj::quote(exe8) +
                           ",\"terminal\":\"" + term::state(wsm_exe) + "\",\"terminal_off\":" +
                           (std::filesystem::exists(term::optout_path(root_p), ec) ? "true" : "false") + "}";
                };
                const std::string body = extract_http_body(req);
                if (!local_origin(req)) {
                    resp = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"Not allowed from another web page.\"}");
                } else if (method == "GET" && path == "/api/agent/settings") {
                    resp = http_response(200, "OK", settings_json());
                } else if (method == "POST" && path == "/api/agent/settings") {
                    ag::Policy p = ag::load_policy(pol_file);
                    if (!ag::apply_update(p, body)) resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Send switches as {\\\"name\\\": true|false}.\"}");
                    else if (!ag::save_policy(pol_file, p)) resp = http_response(500, "Internal Server Error", "{\"ok\":false,\"error\":\"Could not save agent.json.\"}");
                    else resp = http_response(200, "OK", settings_json());
                } else if (method == "GET" && path == "/api/agent/activity") {
                    size_t n = 50;
                    if (auto np = query.find("n="); np != std::string::npos && (np == 0 || query[np - 1] == '&'))
                        n = static_cast<size_t>(std::clamp(std::atoi(query.c_str() + np + 2), 1, 500));
                    resp = http_response(200, "OK", "{\"ok\":true,\"items\":" + ag::activity_json(ag::recent_activity(log_file, n)) + "}");
                } else if (method == "POST" && path == "/api/agent/terminal") {
                    const std::string action = body.find("\"remove\"") != std::string::npos ? "remove" : body.find("\"install\"") != std::string::npos ? "install" : "";
                    std::string e;
                    std::error_code ec;
                    bool ok = false;
                    if (action == "install") {
                        ok = term::install(wsm_exe, e);
                        if (ok) std::filesystem::remove(term::optout_path(root_p), ec);
                    } else if (action == "remove") {
                        ok = term::remove(e);
                        if (ok) {
                            std::filesystem::create_directories(term::optout_path(root_p).parent_path(), ec);
                            std::ofstream(term::optout_path(root_p)) << "removed from the Manager\n";
                        }
                    } else {
                        e = "action is install or remove";
                    }
                    resp = ok ? http_response(200, "OK", settings_json())
                              : http_response(action.empty() ? 400 : 500, action.empty() ? "Bad Request" : "Internal Server Error",
                                              "{\"ok\":false,\"error\":" + wsm::runtime::mj::quote(e) + "}");
                } else {
                    resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"Unknown agent request.\"}");
                }
            } else if (path == "/api/snapshots" || path.rfind("/api/snapshots/", 0) == 0 || path == "/api/vms" ||
                       path == "/api/vm/clone" || path == "/api/vm/activate") {
                // Restore points, clones, Mac switch (docs/snapshots.md). Changes need the page that asked to be local:
                // a browser tab on another site can reach 127.0.0.1 too, so any foreign Origin is refused.
                using wsm::runtime::SnapshotManager;
                namespace rpl = wsm::runtime::rp;
                auto fail = [&](int code, const char* st, const std::string& msg) {
                    return http_response(code, st, "{\"ok\":false,\"error\":\"" + json_escape_str(msg) + "\"}");
                };
                std::string origin;
                {
                    const std::string head = req.substr(0, req.find("\r\n\r\n"));
                    std::string lower = head;
                    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (auto o = lower.find("\r\norigin:"); o != std::string::npos) {
                        auto e2 = head.find("\r\n", o + 2);
                        origin = head.substr(o + 9, e2 == std::string::npos ? std::string::npos : e2 - o - 9);
                        origin.erase(0, origin.find_first_not_of(" \t"));
                    }
                }
                const bool origin_ok = origin.empty() || origin == "null" || origin.rfind("http://127.0.0.1", 0) == 0 ||
                                       origin.rfind("http://localhost", 0) == 0 || origin.rfind("https://127.0.0.1", 0) == 0 ||
                                       origin.rfind("http://[::1]", 0) == 0;
                const std::string body = extract_http_body(req);
                auto jflag = [&](const char* key, bool dflt) {
                    const std::string k = std::string("\"") + key + "\"";
                    auto p0 = body.find(k);
                    if (p0 == std::string::npos) return dflt;
                    p0 = body.find(':', p0);
                    if (p0 == std::string::npos) return dflt;
                    while (++p0 < body.size() && body[p0] == ' ') {}
                    if (body.compare(p0, 4, "true") == 0) return true;
                    if (body.compare(p0, 5, "false") == 0) return false;
                    return dflt;
                };
                auto jint = [&](const char* key, long long dflt) {
                    const std::string k = std::string("\"") + key + "\"";
                    auto p0 = body.find(k);
                    if (p0 == std::string::npos) return dflt;
                    p0 = body.find(':', p0);
                    return p0 == std::string::npos ? dflt : std::atoll(body.c_str() + p0 + 1);
                };
                auto job_json = [&] {
                    const auto j = snaps.job();
                    char pc[32]; std::snprintf(pc, sizeof(pc), "%.1f", j.percent);
                    return "{\"op\":\"" + json_escape_str(j.op) + "\",\"state\":\"" + j.state + "\",\"message\":\"" + json_escape_str(j.message) +
                           "\",\"error\":\"" + json_escape_str(j.error) + "\",\"percent\":" + pc + ",\"started\":" + std::to_string(j.started) +
                           ",\"finished\":" + std::to_string(j.finished) + "}";
                };
                auto settings_json = [&] {
                    const auto st = snaps.settings();
                    return "{\"max_auto\":" + std::to_string(st.max_auto) + ",\"reserve_gb\":" + std::to_string(st.reserve_gb) +
                           ",\"auto_update\":" + (st.auto_update ? "true" : "false") + ",\"auto_repair\":" + (st.auto_repair ? "true" : "false") +
                           ",\"safety_before_restore\":" + (st.safety_before_restore ? "true" : "false") + "}";
                };
                auto running_now = [&] { return runtime.status().pid != 0; };
                // Runs `fn` as the single background job; refuses early when the Mac runs and no shutdown was asked for.
                auto begin_job = [&](const std::string& op, bool shutdown_first, std::function<bool(std::string&)> fn) {
                    std::string e;
                    if (!shutdown_first && (running_now() || provisioner.busy()))
                        return fail(409, "Conflict", "Shut the Mac down first: restore points and clones are made while it is off.");
                    if (provisioner.busy()) return fail(409, "Conflict", "macOS is still being set up.");
                    if (!snaps.start_job(op, shutdown_first, std::move(fn), e)) return fail(409, "Conflict", e);
                    return http_response(202, "Accepted", "{\"ok\":true,\"job\":" + job_json() + "}");
                };
                if (method == "GET" && path == "/api/snapshots") {
                    std::vector<SnapshotManager::PointView> pts; std::string e;
                    const bool ok = snaps.list(pts, e);
                    std::string j = "{\"ok\":true,\"vm_running\":" + std::string(running_now() ? "true" : "false") +
                                    ",\"installed\":" + (std::filesystem::exists(wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2") ? "true" : "false") +
                                    ",\"journal_pending\":" + (snaps.journal_pending() ? "true" : "false") +
                                    ",\"error\":\"" + json_escape_str(ok ? "" : e) + "\",\"settings\":" + settings_json() + ",\"job\":" + job_json() + ",\"points\":[";
                    for (size_t i = 0; i < pts.size(); ++i) {
                        const auto& p = pts[i].p;
                        j += std::string(i ? "," : "") + "{\"seq\":" + std::to_string(p.seq) + ",\"name\":\"" + json_escape_str(p.name) + "\",\"notes\":\"" +
                             json_escape_str(p.notes) + "\",\"kind\":\"" + rpl::kind_name(p.kind) + "\",\"reason\":\"" + json_escape_str(p.reason) +
                             "\",\"created\":" + std::to_string(p.created) + ",\"disk_bytes\":" + std::to_string(p.disk_bytes) +
                             ",\"grown_bytes\":" + std::to_string(pts[i].grown_bytes) + ",\"in_image\":" + (p.in_image ? "true" : "false") + "}";
                    }
                    resp = http_response(200, "OK", j + "]}");
                } else if (method == "GET" && path == "/api/snapshots/space") {
                    const auto sp = snaps.space();
                    resp = http_response(200, "OK", "{\"ok\":true,\"disk_file_bytes\":" + std::to_string(sp.disk_file_bytes) +
                        ",\"disk_virtual_bytes\":" + std::to_string(sp.disk_virtual_bytes) + ",\"free_bytes\":" + std::to_string(sp.free_bytes) +
                        ",\"reserve_bytes\":" + std::to_string(sp.reserve_bytes) + ",\"sidecar_bytes\":" + std::to_string(sp.sidecar_bytes) +
                        ",\"clone_need_bytes\":" + std::to_string(sp.clone_need_bytes) + ",\"points_estimate_bytes\":" + std::to_string(sp.points_estimate_bytes) +
                        ",\"can_create\":" + (sp.can_create ? "true" : "false") + ",\"can_clone\":" + (sp.can_clone ? "true" : "false") +
                        ",\"create_blocked_reason\":\"" + json_escape_str(sp.can_create ? "" : sp.create_blocked_reason) +
                        "\",\"clone_blocked_reason\":\"" + json_escape_str(sp.can_clone ? "" : sp.clone_blocked_reason) + "\"}");
                } else if (method == "GET" && path == "/api/vms") {
                    std::string j = "{\"ok\":true,\"vms\":[";
                    bool first = true;
                    for (const auto& v : snaps.vms()) {
                        j += std::string(first ? "" : ",") + "{\"dir\":\"" + json_escape_str(v.dir) + "\",\"label\":\"" + json_escape_str(v.label) + "\",\"active\":" +
                             (v.active ? "true" : "false") + ",\"disk_bytes\":" + std::to_string(v.disk_bytes) + ",\"ssh_port\":" + std::to_string(v.ssh_port) +
                             ",\"mac\":\"" + json_escape_str(v.mac) + "\",\"created\":" + std::to_string(v.created) + ",\"source\":\"" + json_escape_str(v.source) + "\"}";
                        first = false;
                    }
                    resp = http_response(200, "OK", j + "],\"job\":" + job_json() + "}");
                } else if (method != "POST") {
                    resp = fail(405, "Method Not Allowed", "Use GET or POST.");
                } else if (!origin_ok) {
                    resp = fail(403, "Forbidden", "Not allowed from another web page.");
                } else if (path == "/api/snapshots") {
                    const std::string action = rpl::json_string(body, "action");
                    const bool sd = jflag("shutdown_first", false);
                    const uint32_t seq = static_cast<uint32_t>(jint("seq", 0));
                    if (action == "create") {
                        const std::string name = rpl::json_string(body, "name"), notes = rpl::json_string(body, "notes");
                        resp = begin_job("create", sd, [&snaps, name, notes](std::string& e) { return snaps.create(name, notes, rpl::Kind::Manual, "manual", e); });
                    } else if (action == "restore" && seq) {
                        const bool skip = jflag("skip_safety", false);
                        resp = begin_job("restore", sd, [&snaps, seq, skip](std::string& e) { return snaps.restore(seq, skip, e); });
                    } else if (action == "delete" && seq) {
                        resp = begin_job("delete", sd, [&snaps, seq](std::string& e) { return snaps.remove(seq, e); });
                    } else if (action == "export" && seq) {
                        const std::string dest = rpl::json_string(body, "dest");
                        const bool compress = jflag("compress", true);
                        resp = begin_job("export", sd, [&snaps, seq, dest, compress](std::string& e) { return snaps.export_point(seq, dest, compress, e); });
                    } else if (action == "import") {
                        const std::string dir = rpl::json_string(body, "dir"), label = rpl::json_string(body, "label");
                        resp = begin_job("import", sd, [&snaps, dir, label](std::string& e) { return snaps.import_backup(dir, label, e); });
                    } else if (action == "rename" && seq) {
                        std::string e;
                        resp = snaps.rename(seq, rpl::json_string(body, "name"), rpl::json_string(body, "notes"), e) ? http_response(200, "OK", "{\"ok\":true}") : fail(500, "Internal Server Error", e);
                    } else if (action == "settings") {
                        auto st = snaps.settings();
                        st.max_auto = static_cast<int>(jint("max_auto", st.max_auto));
                        st.reserve_gb = static_cast<int>(jint("reserve_gb", st.reserve_gb));
                        st.auto_update = jflag("auto_update", st.auto_update);
                        st.auto_repair = jflag("auto_repair", st.auto_repair);
                        st.safety_before_restore = jflag("safety_before_restore", st.safety_before_restore);
                        std::string e;
                        resp = snaps.set_settings(st, e) ? http_response(200, "OK", "{\"ok\":true,\"settings\":" + settings_json() + "}") : fail(500, "Internal Server Error", e);
                    } else if (action == "recover") {
                        std::string note; snaps.recover(note);
                        resp = http_response(200, "OK", "{\"ok\":true,\"pending\":" + std::string(snaps.journal_pending() ? "true" : "false") + ",\"note\":\"" + json_escape_str(note) + "\"}");
                    } else {
                        resp = fail(400, "Bad Request", "Unknown action.");
                    }
                } else if (path == "/api/vm/clone") {
                    const std::string label = rpl::json_string(body, "label");
                    const uint32_t from = static_cast<uint32_t>(jint("from_seq", 0));
                    const bool compress = jflag("compress", true);
                    resp = begin_job("clone", jflag("shutdown_first", false), [&snaps, label, from, compress](std::string& e) { return snaps.clone(label, from, compress, e); });
                } else if (path == "/api/vm/activate") {
                    const std::string dir = rpl::json_string(body, "dir");
                    if (!rpl::valid_vm_dir_name(dir) || dir == "wsm-default") resp = fail(400, "Bad Request", "Pick one of the clones.");
                    else resp = begin_job("activate", jflag("shutdown_first", false), [&snaps, dir](std::string& e) { return snaps.activate(dir, e); });
                } else {
                    resp = fail(404, "Not Found", "Unknown endpoint.");
                }
            } else if (method == "GET" && path == "/api/session") {
                std::string st = full_session.status_json();
                st.pop_back();
                st += ",\"desktop_open\":" + std::string(streamer.desktop_active() ? "true" : "false") +
                      ",\"vm_running\":" + (runtime.status().pid ? "true" : "false") +
                      ",\"shortcut\":" + (wsm::runtime::full_session_shortcut_exists() ? "true" : "false") + "}";
                resp = http_response(200, "OK", st);
            } else if (method == "POST" && path == "/api/session/start") {
                const std::string body = extract_http_body(req);
                const bool restart_ok = body.find("\"restart_for_profile\":true") != std::string::npos || body.find("\"restart_for_profile\": true") != std::string::npos;
                bool needs_restart = false;
                if (!restart_ok && full_session.settings().desktop_profile && runtime.status().pid && !full_session.suspended()) {
                    // Resource profiles on and the running macOS smaller than the desktop size: never a silent restart.
                    bool enabled = false; rp::Config eff; rp::Size act{}; std::string nm; bool running = false;
                    { std::lock_guard<std::mutex> lk(rp_mu); enabled = rp_cfg.enabled; eff = rp_effective(); running = rp_active(act, nm); }
                    needs_restart = enabled && running && !rp::at_least(act, eff.desktop);
                }
                resp = needs_restart ? http_response(409, "Conflict", "{\"ok\":false,\"error\":\"restart_required\",\"profile\":\"desktop\"," + fs_restart_info() + "}")
                                     : fs_start(restart_ok);
            } else if (method == "POST" && path == "/api/session/stop") {
                std::string err;
                resp = full_session.stop(err) ? http_response(202, "Accepted", "{\"ok\":true,\"status\":" + full_session.status_json() + "}")
                                              : http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_text(err) + "\"}");
            } else if (method == "POST" && path == "/api/session/show") {
                std::string err;
                resp = full_session.show(err) ? http_response(200, "OK", "{\"ok\":true}") : http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_text(err) + "\"}");
            } else if (method == "GET" && path == "/api/session/settings") {
                resp = http_response(200, "OK", wsm::runtime::fullsession::settings_json(full_session.settings()));
            } else if (method == "POST" && path == "/api/session/settings") {
                std::string err;
                resp = full_session.set_settings(extract_http_body(req), err)
                           ? http_response(200, "OK", "{\"ok\":true,\"settings\":" + wsm::runtime::fullsession::settings_json(full_session.settings()) + "}")
                           : http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_text(err) + "\"}");
            } else if (method == "POST" && path == "/api/session/shortcut") {
                const bool want = extract_http_body(req).find("false") == std::string::npos;
                std::string lnk;
                if (want) {
                    wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
                    wsm::runtime::create_full_session_shortcut(std::filesystem::path(exe).parent_path().string() + "\\wsm.ico", lnk);
                } else wsm::runtime::remove_full_session_shortcut();
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"shortcut\":") + (wsm::runtime::full_session_shortcut_exists() ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/net/status") {
                resp = http_response(200, "OK", netsvc.status_json());
            } else if (method == "POST" && path == "/api/net/mode") {
                const std::string body = extract_http_body(req);
                std::string mode, adapter, e;
                wsm::runtime::net::detail::str_field(body, "mode", 0, body.size(), mode);
                wsm::runtime::net::detail::str_field(body, "adapter", 0, body.size(), adapter);
                const bool ok = netsvc.set_mode(mode, adapter, e);
                resp = ok ? http_response(200, "OK", netsvc.status_json())
                          : http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
            } else if (method == "POST" && (path == "/api/net/forward" || path == "/api/net/forward/remove")) {
                const std::string body = extract_http_body(req);
                namespace nd = wsm::runtime::net::detail;
                std::string e; bool ok = false;
                if (path == "/api/net/forward") {
                    wsm::runtime::net::Forward f; std::string spec;
                    if (nd::str_field(body, "spec", 0, body.size(), spec)) ok = wsm::runtime::net::parse_forward_spec(spec, f, e);
                    else {
                        int h = 0, g = 0; std::string t;
                        ok = nd::int_field(body, "host", 0, body.size(), h) && nd::int_field(body, "guest", 0, body.size(), g);
                        if (!ok) e = "Give a PC port and a Mac port.";
                        f.host_port = h; f.guest_port = g;
                        if (nd::str_field(body, "proto", 0, body.size(), t)) f.proto = t;
                        if (nd::str_field(body, "bind", 0, body.size(), t)) f.bind = t;
                    }
                    nd::str_field(body, "label", 0, body.size(), f.label);
                    if (f.label.size() > 40) f.label.resize(40);
                    if (ok) ok = netsvc.add_forward(f, e);
                } else {
                    std::string proto = "tcp"; int h = 0;
                    nd::str_field(body, "proto", 0, body.size(), proto);
                    ok = nd::int_field(body, "host", 0, body.size(), h) && netsvc.remove_forward(proto, h, e);
                    if (!ok && e.empty()) e = "No such forward.";
                }
                resp = ok ? http_response(200, "OK", netsvc.status_json())
                          : http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
            } else if (method == "POST" && path == "/api/net/replay") {
                const std::string body = extract_http_body(req);
                std::string url, msg;
                wsm::runtime::net::detail::str_field(body, "url", 0, body.size(), url);
                const bool ok = netsvc.replay_url(url, msg);
                resp = http_response(ok ? 200 : 400, ok ? "OK" : "Bad Request",
                                     std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"" + (ok ? "message" : "error") + "\":\"" + json_escape_str(msg) + "\"}");
            } else if (method == "POST" && path == "/api/net/test") {
                resp = http_response(200, "OK", netsvc.test_json());
            } else if (method == "GET" && path == "/api/health") {
                resp = http_response(200, "OK", std::string("{\"status\":\"ok\",\"version\":\"") + wsm::kWsmVersion + "\",\"service\":\"wsmd\"}");
            } else if (method == "GET" && path == "/api/share") {
                resp = http_response(200, "OK", std::string("{\"enabled\":") + (share.enabled() ? "true" : "false") +
                                     ",\"mac_path\":\"~/Windows\"}");
            } else if (method == "POST" && path == "/api/share") {
                // Body "on" / "off": the Windows drives in Mac apps.
                bool on = extract_http_body(req).find("on") != std::string::npos;
                std::error_code rec;
                if (on) std::filesystem::remove(share_off_file, rec);
                else std::ofstream(share_off_file) << "off\n";
                share.set_enabled(on);
                streamer.set_share(share.guest_url(), on);
                share_on_cache.store(share_started && on);
                integ.set_share("/Users/wsm/Windows", wsm::runtime::companion_host::shared_drive_letters(), share_started && on);
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"enabled\":") + (on ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/system/storage") {
                // Follow links: the runtime's disk may live on another drive than WSM itself.
                std::string where = wsm_root;
                HANDLE fh = CreateFileA((wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2").c_str(), 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                if (fh != INVALID_HANDLE_VALUE) {
                    char fin[MAX_PATH * 2] = {};
                    DWORD fl = GetFinalPathNameByHandleA(fh, fin, sizeof(fin), FILE_NAME_NORMALIZED);
                    if (fl > 6 && fl < sizeof(fin)) where = std::string(fin).substr(std::string(fin).rfind("\\\\?\\", 0) == 0 ? 4 : 0);   // drop the \\?\ prefix
                    CloseHandle(fh);
                }
                auto st = probe_storage(where);
                bool slow = st.spinning;   // a USB SSD is fine; a spinning disk is what hurts
                resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(where.substr(0, 2)) + "\",\"bus\":\"" + st.bus +
                                     "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/system") {
                auto rep = wsm::core::probe_host_system(wsm_root);
                resp = http_response(200, "OK", wsm::core::host_report_to_json(rep));
            // GET /api/vm/status: the fast lane (fast_lane above).
            } else if (method == "GET" && path == "/api/vm/log") {
                resp = http_response(200, "OK", "{\"log\":\"" + json_escape_str(vm.read_qemu_log_tail(100)) + "\"}");
            } else if (method == "POST" && path == "/api/vm/start") {
                ++foreground_requests;
                std::string start_err;
                uint64_t ms = 0;
                if (runtime.ensure_running(start_err, &ms)) {
                    resp = http_response(200, "OK", "{\"ok\":true,\"state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\",\"ms\":" + std::to_string(ms) + "}");
                } else {
                    resp = http_response(500, "Internal Server Error",
                                         "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
                }
            } else if (path == "/api/vm/busy" && (method == "GET" || method == "POST")) {
                // Keep-awake leases (docs/wsm-build.md). POST {"id":"build-42","reason":"wsm build notes","ttl_s":120}
                // takes or renews one; ttl_s 0 releases it. Both answer the lease list.
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                std::string problem;
                if (method == "POST") {
                    const std::string body = extract_http_body(req);
                    wsm::runtime::mj::Value v;
                    if (!wsm::runtime::mj::parse(body, v) || !v.is_obj()) problem = "expected a JSON object";
                    else if (!busy_leases.renew(v.str("id"), v.str("reason"), static_cast<int64_t>(v.num("ttl_s", 120) * 1000), tnow))
                        problem = "bad id (letters, digits, . _ -; at most 64) or too many leases";
                }
                if (!problem.empty()) resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(problem) + "\"}");
                else {
                    // memory_hold: adaptive memory is held off while the Mac builds (wsm build reports it).
                    std::string j = busy_leases.json(tnow);
                    if (j.size() > 1 && j.back() == '}') j.insert(j.size() - 1, std::string(j.find(':') != std::string::npos ? "," : "") + "\"memory_hold\":" + (build_hold.load() ? "true" : "false"));
                    resp = http_response(200, "OK", j);
                }
            } else if (method == "POST" && path == "/api/vm/sleep") {
                // Pause: no CPU use, apps open again in seconds.
                std::string e; bool ok = runtime.pause(e);
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/vm/stop") {
                // A real OS shutdown first: macOS's normal "quit apps" shutdown waits forever on an
                // unsaved-document dialog nobody can see, and then the runtime gets powered off.
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string e; bool ok = runtime.shutdown(e);
                if (ok) netsvc.stopped();
                resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true,\"state\":\"stopped\"}" : "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
            } else if (method == "GET" && path == "/api/settings/auto-start") {
                resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(auto_start_file) ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/settings/auto-start") {
                const std::string value = extract_http_body(req);
                if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
                else {
                    const bool enabled = value == "on";
                    std::error_code ec;
                    if (enabled) { std::filesystem::create_directories(std::filesystem::path(auto_start_file).parent_path(), ec); }
                    bool ok = !ec && configure_startup(enabled);
                    if (ok && enabled) { std::ofstream f(auto_start_file); ok = static_cast<bool>(f); }
                    else if (ok) { std::filesystem::remove(auto_start_file, ec); ok = !ec; }
                    if (!ok && enabled) configure_startup(false);
                    resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true}" : "{\"ok\":false}");
                }
            } else if (method == "GET" && path == "/api/settings/ui-scale") {
                resp = http_response(200, "OK", "{\"setting\":\"" + ui_scale_setting() + "\",\"scale\":" +
                                     std::to_string(static_cast<int>(std::lround(compositor.ui_scale() * 100))) +
                                     ",\"windows\":" + std::to_string(static_cast<int>(std::lround(GetDpiForSystem() * 100.0 / 96))) + "}");
            } else if (method == "POST" && path == "/api/settings/ui-scale") {
                std::string value = extract_http_body(req);
                const int pct = std::atoi(value.c_str());
                if (value == "auto" || (pct >= 100 && pct <= 300 && pct % 25 == 0)) {
                    std::error_code uec;
                    std::filesystem::create_directories(wsm_root + "\\runtime\\config", uec);
                    std::ofstream(wsm_root + "\\runtime\\config\\ui-scale") << (value == "auto" ? "auto" : std::to_string(pct)) << "\n";
                    apply_ui_scale();
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false}");
                }
            } else if (method == "GET" && path == "/api/wake") {
                const int64_t wn = wake_now_ms();
                std::string j = "{\"requests\":[";
                const auto rq = wake_policy.requests();
                for (size_t i = 0; i < rq.size(); ++i) {
                    const auto& q = rq[rq.size() - 1 - i];
                    j += std::string(i ? "," : "") + "{\"id\":" + std::to_string(q.id) + ",\"port\":" + std::to_string(q.port) + ",\"who\":\"" + json_escape_str(q.who) +
                         "\",\"app\":\"" + json_escape_str(q.app) + "\",\"state\":\"" + q.state + "\",\"count\":" + std::to_string(q.count) +
                         ",\"ago_s\":" + std::to_string((wn - q.last_ms) / 1000) + "}";
                }
                j += "],\"rules\":[";
                const auto rl = wake_policy.rules(wn);
                for (size_t i = 0; i < rl.size(); ++i)
                    j += std::string(i ? "," : "") + "{\"allow\":" + (rl[i].allow ? "true" : "false") + ",\"port\":" + std::to_string(rl[i].port) + ",\"who\":\"" +
                         json_escape_str(rl[i].who) + "\",\"once\":" + (rl[i].expires_ms ? "true" : "false") + "}";
                j += "],\"pending\":" + std::to_string(wake_policy.pending_count()) + ",\"enabled\":" + "true" + "}";
                resp = http_response(200, "OK", j);
            } else if (method == "POST" && path == "/api/wake/decide") {
                // Body: "<id> allow-once|allow|deny"
                std::istringstream bs(extract_http_body(req)); int id = 0; std::string mode; bs >> id >> mode;
                const bool ok = wake_policy.decide(id, mode, wake_now_ms());
                if (ok) { std::ofstream(wake_policy_file, std::ios::trunc) << wake_policy.serialize(); }
                resp = ok ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
            } else if (method == "POST" && path == "/api/wake/rule") {
                // Body: "allow|deny <port> <who>" adds a rule, "remove <port> <who>" removes it.
                std::istringstream bs(extract_http_body(req)); std::string verb, who; int port = 0; bs >> verb >> port >> who;
                bool ok = false;
                if (verb == "remove") ok = wake_policy.remove(port, who);
                else if (verb == "allow" || verb == "deny") ok = wake_policy.add_rule(verb == "allow", port, who);
                if (ok) { std::ofstream(wake_policy_file, std::ios::trunc) << wake_policy.serialize(); }
                resp = ok ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
            } else if (method == "GET" && path == "/api/settings/idle-shutdown") {
                MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
                GlobalMemoryStatusEx(&ms);
                resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                     (std::filesystem::exists(wsm_root + "\\runtime\\config\\idle-shutdown") ? "true" : "false") +
                                     ",\"minutes\":" + std::to_string(idle_shutdown_minutes(wsm_root)) +
                                     ",\"host_mib\":" + std::to_string(ms.ullTotalPhys >> 20) + "}");
            } else if (method == "POST" && path == "/api/settings/idle-shutdown") {
                const std::string value = extract_http_body(req);
                std::error_code iec;
                const std::string marker = wsm_root + "\\runtime\\config\\idle-shutdown";
                // Body: "on", "off", "on <minutes>" or "minutes <n>" (1..1440): how long a paused Mac sits idle before it shuts down.
                std::string word; int mins = 0;
                { std::istringstream vs(value); vs >> word >> mins; }
                const bool has_mins = mins >= 1 && mins <= 1440;
                const bool ok = (word == "off") || (word == "on" && (value.find(' ') == std::string::npos || has_mins)) || (word == "minutes" && has_mins);
                // The marker is the on/off switch: "minutes" changes the time of an existing one and never turns shutdown on.
                // Read the old minutes before the ofstream truncates the file ("on" alone keeps them).
                const int keep = has_mins ? mins : idle_shutdown_minutes(wsm_root);
                if (ok && word == "minutes" && !std::filesystem::exists(marker, iec)) {
                } else if (ok && word != "off") {
                    std::filesystem::create_directories(wsm_root + "\\runtime\\config", iec);
                    std::ofstream(marker) << "on " << keep << "\n";
                } else if (ok) std::filesystem::remove(marker, iec);
                resp = ok ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
            } else if (method == "GET" && path == "/api/settings/resources") {
                int cpus = 4; uint64_t mib = 5120;
                runtime.resources(cpus, mib);
                MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
                GlobalMemoryStatusEx(&ms);
                const uint64_t host_mib = ms.ullTotalPhys >> 20;
                const int host_cpus = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
                // Leave Windows at least 4 GB (or a third of a small PC's memory); macOS needs 4 GB.
                const uint64_t max_mib = std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)) / 1024 * 1024;
                const int max_cpus = std::max(2, std::min(host_cpus, 16));
                resp = http_response(200, "OK", "{\"cpus\":" + std::to_string(cpus) + ",\"memory_mib\":" + std::to_string(mib) +
                                     ",\"host_cpus\":" + std::to_string(host_cpus) + ",\"host_mib\":" + std::to_string(host_mib) +
                                     ",\"max_cpus\":" + std::to_string(max_cpus) + ",\"max_mib\":" + std::to_string(max_mib) +
                                     ",\"running\":" + (runtime.status().pid ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/settings/resources") {
                // Body: "<cpus> <memory MiB>". Checked against this PC; applied at the next start.
                bool managed = false;
                { std::lock_guard<std::mutex> lk(rp_mu); managed = rp_cfg.enabled; if (!managed && rp_cfg.has_original) { rp_cfg.has_original = false; rp_save(); } }
                if (managed) {
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Resource profiles are on. Change the sizes under Resource profiles instead.\"}");
                } else {
                std::istringstream in(extract_http_body(req));
                long long cpus = 0, mib = 0;
                in >> cpus >> mib;
                MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
                GlobalMemoryStatusEx(&ms);
                const uint64_t host_mib = ms.ullTotalPhys >> 20;
                const long long host_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
                const long long max_mib = static_cast<long long>(std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)));
                std::string res_err;
                if (cpus < 2 || cpus > std::min<long long>(16, std::max<long long>(2, host_cpus))) res_err = "Choose between 2 and " + std::to_string(std::min<long long>(16, std::max<long long>(2, host_cpus))) + " CPU cores.";
                else if (mib < 4096 || mib > max_mib) res_err = "Choose between 4 GB and " + std::to_string(max_mib / 1024) + " GB of memory.";
                if (res_err.empty() && runtime.set_resources(static_cast<int>(cpus), static_cast<uint64_t>(mib / 256 * 256), res_err)) {
                    const bool running = runtime.status().pid != 0;
                    resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(res_err) + "\"}");
                }
                }
            } else if (method == "GET" && path == "/api/settings/gpu") {
                // Experimental: which graphics adapter the Mac's virtual GPU uses. "" = Auto. AMD may render incorrectly.
                const std::string sel = runtime.gpu_select();
                std::string adapters;   // DXGI only: never a Vulkan driver in this process
                for (const auto& g : wsm::core::list_gpu_adapters()) {
                    const wsm::runtime::gpu::PciId id{static_cast<uint16_t>(g.vendor_id), static_cast<uint16_t>(g.device_id)};
                    if (!adapters.empty()) adapters += ",";
                    adapters += "{\"name\":\"" + json_escape_str(g.name) + "\",\"id\":\"" + wsm::runtime::gpu::format_vendor_device(id) +
                                "\",\"vram_mb\":" + std::to_string(g.dedicated_vram_bytes >> 20) +
                                ",\"experimental\":" + (wsm::runtime::gpu::experimental(id) ? "true" : "false") + "}";
                }
                resp = http_response(200, "OK", "{\"selected\":\"" + json_escape_str(sel) + "\",\"active\":\"" + json_escape_str(compositor.gpu_adapter_name()) +
                                     "\",\"adapters\":[" + adapters + "],\"experimental\":true,\"running\":" + (runtime.status().pid ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/settings/gpu") {
                // Body: "auto" or "vendor:device". Applied at the next start.
                std::string gpu_err;
                if (runtime.set_gpu_select(extract_http_body(req), gpu_err)) {
                    resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (runtime.status().pid ? "true" : "false") + "}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(gpu_err) + "\"}");
                }
            } else if (method == "GET" && path == "/api/settings/start-menu-folder") {
                resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                     (wsm::runtime::start_menu_folder_enabled() ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/settings/start-menu-folder") {
                // Mac apps at the Start menu's top level (default) or in a "WSM Apps" folder (#183):
                // every app's shortcut moves now (as `wsm relink-shortcuts` does).
                const std::string value = extract_http_body(req);
                std::error_code sec;
                const std::string marker = wsm_root + "\\runtime\\config\\start-menu-folder";
                if (value == "on") { std::filesystem::create_directories(wsm_root + "\\runtime\\config", sec); std::ofstream(marker) << "on\n"; }
                else if (value == "off") std::filesystem::remove(marker, sec);
                if (value == "on" || value == "off") {
                    std::vector<wsm::runtime::AppBundleInfo> list;
                    list = apps.list();   // apps_mu is held for the whole request (apps_lock); locking it again throws
                    std::thread([list, wsm_root] {
                        for (const auto& a : list) {
                            wsm::runtime::remove_app_shortcuts(a.name, a.id);
                            const std::string ico = wsm_root + "\\runtime\\apps\\icons\\" + a.id + ".ico";
                            std::string lnk;
                            wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, std::filesystem::exists(ico) ? ico : std::string(), lnk);
                        }
                    }).detach();
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else resp = http_response(400, "Bad Request", "{\"ok\":false}");
            } else if (method == "GET" && path == "/api/settings/graphics") {
                // GPU acceleration or compatible graphics (graphics_fallback.hpp), why WSM switched,
                // and what helps a GPU that keeps losing its device.
                static const wsm::core::GpuAdapterInfo gpu = wsm::core::probe_primary_gpu();
                std::string fallback = read_file_text(wsm_root + "\\runtime\\config\\graphics-fallback.json");
                while (!fallback.empty() && (fallback.back() == '\n' || fallback.back() == '\r')) fallback.pop_back();
                long long losses = 0;
                { std::istringstream in(read_file_text(wsm_root + "\\runtime\\config\\gpu-lost")); in >> losses; }
                const bool installed = std::filesystem::exists(runtime.vm_dir() + "\\vm.toml");
                resp = http_response(200, "OK",
                    "{\"installed\":" + std::string(installed ? "true" : "false") +
                    ",\"mode\":\"" + json_escape_str(installed ? runtime.graphics() : std::string("reims-vgpu")) + "\"" +
                    ",\"macos27\":" + (installed && runtime.is_macos27() ? "true" : "false") +
                    ",\"fallback\":" + (fallback.empty() ? "null" : fallback) +
                    ",\"gpu_lost\":" + std::to_string(losses) +
                    ",\"gpu\":\"" + json_escape_str(gpu.name) + "\"" +
                    ",\"vram_mb\":" + std::to_string(gpu.dedicated_vram_bytes >> 20) +
                    ",\"hint\":\"" + json_escape_str(wsm::runtime::gpu_memory_hint(gpu.vendor_id, gpu.dedicated_vram_bytes)) + "\"}");
            } else if (method == "POST" && path == "/api/settings/graphics") {
                const std::string body = extract_http_body(req);
                const std::string want = body.find("vmware-svga") != std::string::npos ? "vmware-svga"
                                       : body.find("reims-vgpu") != std::string::npos ? "reims-vgpu" : "";
                std::string gfx_err;
                if (want.empty()) gfx_err = "Choose GPU acceleration or compatible graphics.";
                const bool was_running = runtime.status().pid != 0;
                const auto ask_macos = [&] { if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000); };
                if (gfx_err.empty() && runtime.set_graphics(want, gfx_err, ask_macos)) {
                    if (want == "reims-vgpu") {
                        std::error_code rec;
                        std::filesystem::remove(wsm_root + "\\runtime\\config\\gpu-lost", rec);
                    }
                    if (was_running) std::thread([&runtime] { std::string e; runtime.ensure_running(e); }).detach();
                    resp = http_response(200, "OK", "{\"ok\":true,\"mode\":\"" + want + "\"}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(gfx_err) + "\"}");
                }
            } else if (method == "GET" && path == "/api/update/status") {
                resp = http_response(200, "OK", updater.state_json());
            } else if (method == "POST" && path == "/api/update/check") {
                updater.check_async();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else if (method == "POST" && path == "/api/update/auto") {
                const std::string value = extract_http_body(req);
                if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
                else { updater.set_automatic(value == "on"); resp = http_response(200, "OK", "{\"ok\":true}"); }
            } else if (method == "POST" && path == "/api/update/install") {
                // The installer replaces WSM's programs only while macOS is stopped: shut it down
                // the same way Settings > Shut down does, then hand over to the installer.
                std::string upd_err;
                if (provisioner.busy() || installer.busy()) upd_err = "Wait until setup or the app installation has finished.";
                else if (macos27_builder.busy()) upd_err = "WSM is still working on macOS 27. Try again when it has finished.";
                if (upd_err.empty() && runtime.status().pid) {
                    if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                    if (!runtime.shutdown(upd_err) && upd_err.empty()) upd_err = "macOS didn't shut down.";
                }
                if (upd_err.empty()) {   // a restore point first (the Mac is off now); never blocks the update
                    const std::string rpres = snaps.auto_point("update", "Before WSM update");
                    wsm::core::LogTo(wsm_root, "runtime.log") << "restore point before update: " << rpres << "\n";
                }
                if (upd_err.empty() && updater.install(upd_err)) resp = http_response(200, "OK", "{\"ok\":true}");
                else resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(upd_err) + "\"}");
            } else if (method == "GET" && path == "/api/macos27/status") {
                std::string saved = read_file_text(wsm_root + "\\runtime\\config\\macos27.json");
                while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) saved.pop_back();
                std::lock_guard<std::mutex> l(macos27_job().m);
                resp = http_response(200, "OK", "{\"busy\":" + std::string(macos27_job().busy ? "true" : "false") +
                                     ",\"phase\":\"" + macos27_job().phase + "\",\"last\":" + (saved.empty() ? "null" : saved) + "}");
            } else if (method == "POST" && (path == "/api/macos27/check" || path == "/api/macos27/remove-26")) {
                // check: a dry run inside macOS (lists 26's volumes). remove-26: deletes them, keeps
                // 26's Recovery, then schedules the disk compaction that gives the space to Windows.
                const bool apply = path == "/api/macos27/remove-26";
                const std::string vm_dir = wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default";
                std::string error;
                if (!streamer.watching()) error = "Start macOS first.";
                else if (macos27_builder.busy()) error = "WSM is still working on macOS 27. Try again when it has finished.";
                else if (apply && extract_http_body(req).find("\"confirm\":true") == std::string::npos) error = "Confirm the removal first.";
                else if (apply && snaps.image_has_points())
                    // Removing 26 ends in a disk compaction, which would discard the restore points.
                    error = "Removing macOS 26 rewrites the disk and would discard your restore points. Delete them first (Settings > Snapshots & backups).";
                else if (apply && wsm::runtime::kept_opencore(vm_dir, "26").empty())
                    // Without 26's OpenCore configuration WSM couldn't start Recovery any more, and
                    // Recovery is how it repairs a runtime it can't sign in to.
                    error = "This runtime has no Recovery start-up file (" + std::string(wsm::runtime::kRecoveryOpenCore) + "), so macOS 26 stays.";
                if (error.empty()) {
                    std::lock_guard<std::mutex> l(macos27_job().m);
                    if (macos27_job().busy) error = "macOS 27 is already being checked or changed.";
                    else { macos27_job().busy = true; macos27_job().phase = apply ? "removing" : "checking"; }
                }
                if (!error.empty()) {
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
                } else {
                    std::thread([&streamer, wsm_root, vm_dir, apply] {
                        std::string version, out;
                        wsm::runtime::Remove26Report r;
                        streamer.guest_exec("sw_vers -productVersion", &version, 30000);
                        while (!version.empty() && (version.back() == '\n' || version.back() == '\r' || version.back() == ' ')) version.pop_back();
                        const bool is27 = wsm::runtime::is_macos27_or_later(version);
                        if (!is27) {
                            r.nothing = true; r.ok = true;
                        } else {
                            // `wsmg macos27 remove-26` runs the payload's wsm27-remove-26.sh as root. Deleting
                            // 60 GB of volumes takes ~4 minutes on a settled system, ~20 while macOS is still starting.
                            if (streamer.guest_exec(wsm::runtime::macos27_probe_command(), nullptr, 60000) != 0) {
                                r.error = "The WSM tools in macOS (wsmg) are missing or too old. Update them in Settings > General > WSM tools in macOS, then try again.";
                            } else {
                                streamer.guest_exec(wsm::runtime::macos27_wsmg_command(apply ? "remove-26 --apply" : "remove-26"),
                                                    &out, (apply ? 60 : 5) * 60 * 1000);
                                r = wsm::runtime::parse_remove26_output(out);
                            }
                            if (apply && r.ok && !r.nothing)
                                std::ofstream(wsm_root + "\\runtime\\config\\compact-pending") << "asked\n";   // compact_requested() accepts only this
                        }
                        std::ofstream(wsm_root + "\\runtime\\config\\macos27.json", std::ios::trunc)
                            << macos27_report_json(is27, version, r, apply,
                                                   !wsm::runtime::kept_opencore(vm_dir, "26").empty()) << "\n";
                        std::lock_guard<std::mutex> l(macos27_job().m);
                        macos27_job().busy = false; macos27_job().phase.clear();
                    }).detach();
                    resp = http_response(202, "Accepted", "{\"ok\":true}");
                }
            } else if (method == "POST" && path == "/api/macos27/license") {
                // A fixed address, nothing from the request: Liberator's license on its official page.
                ShellExecuteW(nullptr, L"open", L"https://github.com/nullmoth/liberator/blob/main/LICENSE", nullptr, nullptr, SW_SHOWNORMAL);
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else if (method == "GET" && path == "/api/macos27/build") {
                resp = http_response(200, "OK", macos27_builder.status_json());
            } else if (method == "POST" && (path == "/api/macos27/switch" || path == "/api/macos27/apps")) {
                // switch: {"confirm":true,"to":"26"|"27"}, which macOS this runtime starts (Settings > macOS 27 or
                // `wsm macos27 switch`). apps: copies 26's apps into 27 again (WSM does it once by itself).
                const std::string body = extract_http_body(req);
                const bool apps_job = path == "/api/macos27/apps", to26 = body.find("\"to\":\"26\"") != std::string::npos;
                std::string error;
                if (!apps_job && (body.find("\"confirm\":true") == std::string::npos || (!to26 && body.find("\"to\":\"27\"") == std::string::npos)))
                    error = "Confirm which macOS to start first.";
                else if (provisioner.busy() || installer.busy() || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running"))
                    error = "Wait until setup or the app installation has finished.";
                else {
                    std::lock_guard<std::mutex> l(macos27_job().m);
                    if (macos27_job().busy) error = "Wait until the macOS 27 check has finished.";
                }
                if (error.empty() && (apps_job ? macos27_builder.start_apps(error) : macos27_builder.start_switch(to26, error)))
                    resp = http_response(202, "Accepted", "{\"ok\":true}");
                else
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "POST" && path == "/api/macos27/build") {
                // Settings > macOS 27 or `wsm macos27 build`, after the user read what it does and accepted
                // Liberator's license (PolyForm Noncommercial; WSM downloads it from its official release).
                const std::string body = extract_http_body(req);
                std::string error;
                if (body.find("\"confirm\":true") == std::string::npos || body.find("\"license\":true") == std::string::npos)
                    error = "Confirm the build and accept Liberator's license first.";
                else if (provisioner.busy() || installer.busy() || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running"))
                    error = "Wait until setup or the app installation has finished.";
                else if (macos27_job().busy)
                    error = "Wait until the macOS 27 check has finished.";
                if (error.empty() && macos27_builder.start(error))
                    resp = http_response(202, "Accepted", "{\"ok\":true}");
                else
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else if (method == "POST" && path == "/api/vm/compact") {
                // Settings > Free up space: done the next time no Mac app is open for a few minutes.
                if (snaps.image_has_points()) {
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Free up space rewrites the disk and would discard your restore points. Delete them first (Settings > Snapshots & backups).\"}");
                } else {
                std::ofstream(wsm_root + "\\runtime\\config\\compact-pending") << "asked\n";
                resp = http_response(200, "OK", "{\"ok\":true,\"scheduled\":true}");
                }
            } else if (method == "GET" && path == "/api/vm/cmdline") {
                std::string cmd = vm.build_qemu_command(vm_cfg);
                std::string escaped;
                for (char c : cmd) {
                    if (c == '\\') escaped += "\\\\";
                    else if (c == '"') escaped += "\\\"";
                    else escaped.push_back(c);
                }
                resp = http_response(200, "OK", "{\"cmdline\":\"" + escaped + "\"}");
            } else if (method == "POST" && path == "/api/compositor/test-window") {
                wsm::proto::WindowDescriptor desc{};
                desc.window_id = 9001;
                desc.pid = GetCurrentProcessId();
                desc.bounds = {160, 140, 560, 340};
                desc.visible = 1;
                compositor.create_or_update_window(desc, "WSM Hardware Surface (RTX 3060 Ti)");
                Sleep(120);
                std::vector<uint8_t> px(560u * 340u * 4u, 255);
                for (uint32_t y = 0; y < 340; ++y) {
                    for (uint32_t x = 0; x < 560; ++x) {
                        size_t i = (y * 560u + x) * 4u;
                        px[i + 0] = static_cast<uint8_t>(40 + (x * 160) / 560);
                        px[i + 1] = static_cast<uint8_t>(32 + (y * 140) / 340);
                        px[i + 2] = 28;
                        px[i + 3] = 255;
                    }
                }
                bool ok = compositor.present_bgra_frame(9001, 560, 340, 560 * 4, px.data());
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/compositor/close-test") {
                compositor.destroy_window(9001);
                resp = http_response(200, "OK", "{\"ok\":true}");
            // GET /api/provision/status: the fast lane (fast_lane above).
            } else if (method == "POST" && path == "/api/provision/start") {
                // Retired: it made a runtime without WSM's setup (no account, no auto-login, no SSH).
                // Setup is POST /api/setup/begin (the wizard), repairs POST /api/setup/repair.
                resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/begin.\"}");
            } else if (method == "POST" && path == "/api/provision/delete") {
                std::string cmd =
                    "powershell.exe -NoProfile -Command \""
                    "$env:XDG_DATA_HOME='" + wsm_root + "\\runtime'; $env:XDG_CACHE_HOME='" + wsm_root + "\\cache'; "
                    "Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; "
                    "Start-Sleep -Milliseconds 400; "
                    "& '" + wsm_root + "\\cache\\cargo\\bin\\reims-ctl.exe' delete wsm-default --yes 2>&1; "
                    "$vmDir='" + wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default'; "
                    "if (Test-Path $vmDir) { Remove-Item -Recurse -Force $vmDir }; "
                    "Write-Host 'Deleted wsm-default cleanly (cached installers preserved).'\"";
                bool ok = provision.start_command(cmd, "Stopping QEMU and removing wsm-default via reims-ctl delete...");
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/setup/frame") {
                wsm::core::QmpUnixClient qmp;
                std::string ppm_path = wsm::core::resolve_wsm_root() + "\\cache\\tmp\\wsm_setup_frame.ppm";
                std::string qerr;
                std::vector<uint8_t> bmp;
                if (qmp.capture_screendump_ppm(ppm_path, qerr) && wsm::core::ppm_file_to_bmp_bytes(ppm_path, bmp)) {
                    std::string body(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                    resp = http_response(200, "OK", body, "image/bmp");
                } else {
                    resp = http_response(503, "Service Unavailable", "{\"error\":\"" + json_escape_str(qerr) + "\"}");
                }
            } else if (method == "POST" && path == "/api/setup/click") {
                std::string body = extract_http_body(req);
                int x = 0, y = 0;
                auto comma = body.find(',');
                if (comma != std::string::npos) {
                    x = std::atoi(body.substr(0, comma).c_str());
                    y = std::atoi(body.substr(comma + 1).c_str());
                }
                wsm::core::QmpUnixClient qmp;
                bool ok = qmp.send_mouse_click(x, y, "left");
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/setup/key") {
                std::string qcode = extract_http_body(req);
                wsm::core::QmpUnixClient qmp;
                bool ok = !qcode.empty() && qmp.send_key_qcode(qcode);
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "GET" && path == "/api/setup/telemetry") {
                uint64_t disk_bytes = 0;
                std::error_code ec;
                auto disk_p = std::filesystem::path(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2");
                if (std::filesystem::exists(disk_p, ec)) disk_bytes = std::filesystem::file_size(disk_p, ec);
                bool has_template = std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\templates\\macos-base.qcow2", ec);
                MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
                std::ostringstream oss;
                oss << "{\"disk_mb\":" << (disk_bytes / (1024ULL * 1024ULL))
                    << ",\"host_free_ram_mb\":" << (ms.ullAvailPhys / (1024ULL * 1024ULL))
                    << ",\"has_template\":" << (has_template ? "true" : "false") << "}";
                resp = http_response(200, "OK", oss.str());
            } else if (method == "POST" && path == "/api/template/save") {
                std::error_code dir_ec;
                std::filesystem::create_directories(wsm::core::resolve_wsm_root() + "\\runtime\\templates", dir_ec);
                std::string cmd = "powershell.exe -NoProfile -Command \"Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\macos-base.qcow2' -Force; Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\OVMF_VARS.fd' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\OVMF_VARS.fd' -Force; Write-Host 'Reusable runtime template saved to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates'\"";
                bool ok = provision.start_command(cmd, "Saving reusable macOS runtime template to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates...");
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/provision/stop") {
                provision.cancel();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else if (method == "POST" && path == "/api/provision/deploy-agent") {
                std::string user = extract_http_body(req);
                if (user.empty()) user = "user";
                std::string cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + wsm::core::resolve_wsm_root() + "\\scripts\\provision-guest.ps1\" -DeployAgent -GuestUser \"" + user + "\"";
                bool ok = provision.start_command(cmd, "Deploying WSM Guest Agent over SSH...");
                resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/fs/open") {
                // Finder at the Windows drives inside macOS (~/Windows/C, ~/Windows/D ...).
                std::string start_err;
                if (!share.enabled()) {
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Turn on Windows drives in macOS first.\"}");
                } else if (!runtime.ensure_running(start_err)) {
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
                } else {
                    std::thread([&streamer] {
                        for (int i = 0; i < 60 && !streamer.watching(); ++i) Sleep(1000);
                        if (streamer.watching()) streamer.reveal_windows_drives();
                    }).detach();
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            // POST /api/dialog/pick-app: the fast lane (fast_lane above).
            } else if (method == "GET" && path == "/api/apps") {
                resp = http_response(200, "OK", apps.to_json());
            } else if (method == "POST" && path == "/api/apps/import") {
                std::string app_path = extract_http_body(req);
                wsm::runtime::AppBundleInfo info;
                std::string imp_err;
                if (apps.register_app(app_path, info, imp_err)) {
                    std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
                    if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
                    std::string lnk;
                    wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
                    resp = http_response(200, "OK", "{\"ok\":true,\"id\":\"" + json_escape_str(info.id) + "\",\"name\":\"" + json_escape_str(info.name) + "\"}");
                } else {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(imp_err) + "\"}");
                }
            // POST /api/apps/launch: the fast lane (fast_lane above).
            // POST /api/apps/check: the fast lane (fast_lane above).
            } else if (method == "POST" && path == "/api/apps/remove") {
                std::string app_id = extract_http_body(req);
                wsm::runtime::AppBundleInfo gone;
                if (apps.find(app_id, gone)) {
                    wsm::runtime::remove_app_shortcuts(gone.name, gone.id);
                    // Remove the app from the runtime too (only bundles WSM installed in /Applications).
                    // Apps that ship with macOS (Safari, …) are only taken off the library.
                    if (gone.id.rfind("com.apple.", 0) != 0 &&
                        gone.bundle_path.rfind("/Applications/", 0) == 0 && gone.bundle_path.find("..") == std::string::npos &&
                        gone.bundle_path.size() > 18 && gone.bundle_path.find('\'') == std::string::npos) {
                        std::string b = gone.bundle_path;
                        std::thread([&streamer, b] {
                            streamer.quick("pkill -f '" + b + "/Contents/MacOS/'; sudo rm -rf '" + b + "'", nullptr, 60000);
                        }).detach();
                    }
                    std::error_code rec;
                    std::filesystem::remove(wsm_root + "\\runtime\\apps\\icons\\" + gone.id + ".ico", rec);
                    std::filesystem::remove(wsm_root + "\\runtime\\apps\\icons\\" + gone.id + ".png", rec);
                }
                bool removed = apps.remove_app(app_id);
                // Taken off on purpose: the app sync mustn't bring it back (Apple's apps stay in macOS;
                // others until their removal there has finished).
                if (removed) std::ofstream(wsm_root + "\\runtime\\config\\hidden-apps.txt", std::ios::app) << app_id << "\n";
                resp = http_response(200, "OK", std::string("{\"ok\":") + (removed ? "true" : "false") + "}");
            } else if (method == "POST" && path == "/api/apps/install") {
                std::string file = extract_http_body(req);
                uint64_t job = installer.start(file, true);
                resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                     job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                         : std::string("{\"ok\":false,\"error\":\"Another app is being installed. Try again when it finishes.\"}"));
            } else if (method == "POST" && path == "/api/apps/add-builtin") {
                // Body: path of an app that ships with macOS, e.g. /Applications/Safari.app.
                std::string app = extract_http_body(req);
                while (!app.empty() && (app.back() == '\r' || app.back() == '\n' || app.back() == ' ')) app.pop_back();
                uint64_t job = installer.start_builtin(app, true);
                resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                     job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                         : std::string("{\"ok\":false,\"error\":\"WSM is busy adding another app. Try again when it finishes.\"}"));
            } else if (method == "GET" && path == "/api/apps/install/status") {
                resp = http_response(200, "OK", installer.status_json());
            } else if (method == "GET" && path == "/api/stream/status") {
                resp = http_response(200, "OK", std::string("{\"watching\":") + (streamer.watching() ? "true" : "false") +
                                     ",\"launching\":" + (streamer.launching() ? "true" : "false") +
                                     ",\"setup_active\":" + (streamer.setup_active() ? "true" : "false") +
                                     ",\"setup_needs_attention\":" + (streamer.setup_needs_attention() ? "true" : "false") +
                                     ",\"windows\":" + std::to_string(streamer.window_count()) +
                                     ",\"frames\":" + std::to_string(streamer.frames_presented()) +
                                     ",\"transport\":\"" + (streamer.vnc_live() ? "vnc" : "screendump") + "\"}");
            } else if (method == "GET" && path == "/api/stream/latency") {
                resp = http_response(200, "OK", streamer.latency_json());
            } else if (method == "POST" && path == "/api/stream/key") {
                // Diagnostics: body = QEMU qcode ("a", "ret"); pressed through the same path as a real key.
                streamer.debug_key(extract_http_body(req));
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else if (method == "GET" && path == "/api/stream/windows") {
                resp = http_response(200, "OK", streamer.debug_json());
            } else if (method == "POST" && path == "/api/stream/dump") {
                // Body: runtime window id. Saves the frame last presented for it (diagnostics).
                std::string body = extract_http_body(req);
                std::string out = wsm_root + "\\cache\\tmp\\frame-" + std::to_string(std::strtoul(body.c_str(), nullptr, 10)) + ".bmp";
                bool ok = streamer.debug_dump_frame(static_cast<uint32_t>(std::strtoul(body.c_str(), nullptr, 10)), out);
                resp = http_response(ok ? 200 : 404, ok ? "OK" : "Not Found", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            // GET /api/windows: the fast lane (fast_lane above).
            } else {
                resp = http_response(404, "Not Found", "{\"error\":\"not_found\"}");
            }

            send(client, resp.c_str(), static_cast<int>(resp.size()), 0);
            closesocket(client);
    };

    while (g_running.load()) {
        const auto tray_action = tray_request.exchange(-1);
        using TA = wsm::runtime::TrayAction;
        if (tray_action == static_cast<int>(TA::PauseRuntime) || tray_action == static_cast<int>(TA::ResumeRuntime) ||
            tray_action == static_cast<int>(TA::StartRuntime)) {
            const int which = tray_action;
            std::thread([&, which] {                 // QMP / boot can take seconds: never on the HTTP loop
                std::string e;
                if (which == static_cast<int>(TA::PauseRuntime)) runtime.pause(e);
                else if (which == static_cast<int>(TA::ResumeRuntime)) runtime.resume(e);
                else runtime.ensure_running(e);
            }).detach();
        }
        if (tray_action == static_cast<int>(TA::OpenFiles)) {
            if (const char* up = std::getenv("USERPROFILE")) {
                const std::filesystem::path dir = std::filesystem::path(up) / "WSM-Mac";
                std::error_code ec; std::filesystem::create_directories(dir, ec);
                ShellExecuteW(nullptr, L"open", L"explorer.exe", dir.wstring().c_str(), nullptr, SW_SHOWNORMAL);
            }
        }
        if (tray_action == static_cast<int>(TA::Snapshots)) {
            wchar_t executable[32768]{}; GetModuleFileNameW(nullptr, executable, 32768);
            const auto manager = std::filesystem::path(executable).parent_path() / "WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), L"--snapshots", manager.parent_path().c_str(), SW_SHOWNORMAL);
        }
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Desktop)) desktop_toggle_saved();
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::FullSession)) fs_toggle_tray();
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Open)) {
            wchar_t executable[32768]{}; GetModuleFileNameW(nullptr, executable, 32768);
            const auto manager = std::filesystem::path(executable).parent_path() / "WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::StopRuntime)) {
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Quit)) {
            // Finish normal guest shutdown when possible. During setup stop only our
            // supervised children; the image, partial downloads and disk stay on disk.
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
            wsm::runtime::stop_child_processes();
            // A VM can predate this daemon (hot-swap). Its verified QMP endpoint is
            // installation-local; never terminate QEMU processes by their name.
            if (runtime.status().pid) {
                std::string reply;
                wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
            }
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
            wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
            // The Manager: WsmManager.exe (it closes its WinUI app when asked) and the app itself, started directly.
            const auto manager = std::filesystem::path(self).parent_path() / "WsmManager.exe";
            const auto manager_app = std::filesystem::path(self).parent_path() / "winui" / "WsmManagerWinUI.exe";
            if (snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry)) do {
                const bool is_launcher = _wcsicmp(entry.szExeFile, L"WsmManager.exe") == 0;
                if (!is_launcher && _wcsicmp(entry.szExeFile, L"WsmManagerWinUI.exe") != 0) continue;
                const auto& image = is_launcher ? manager : manager_app;
                if (!wsm::runtime::process_runs_executable(entry.th32ProcessID, image)) continue;
                HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
                if (!process) continue;
                EnumWindows([](HWND window, LPARAM pid) -> BOOL {
                    DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
                    if (owner == static_cast<DWORD>(pid)) PostMessageW(window, WM_CLOSE, 0, 0);
                    return TRUE;
                }, entry.th32ProcessID);
                if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT &&
                    wsm::runtime::process_runs_executable(entry.th32ProcessID, image)) TerminateProcess(process, 0);
                CloseHandle(process);
            } while (Process32NextW(snapshot, &entry));
            if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
            tray.stop(); closesocket(listen_sock);
            // Setup workers may be unwinding after their child process exits. Exit as
            // one process rather than destroy objects still captured by those workers.
            ExitProcess(0);
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_sock, &fds);
        timeval tv{0, 250000};
        if (select(0, &fds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET client = accept(listen_sock, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0);
        if (in_flight.load() >= kMaxInFlight) {
            const std::string busy = http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"WSM is busy. Try again in a moment.\"}");
            send(client, busy.c_str(), static_cast<int>(busy.size()), 0);
            closesocket(client);
            continue;
        }
        ++in_flight;
        std::thread([&, client] {
            bool change = false;
            handle_client(client, change);
            --in_flight;
            if (change) kick_worker();
        }).detach();
    }

    closesocket(listen_sock);
    integ.stop();
    mac_taskbar.stop();
    guest_updater.wait();
    guest_bridge.stop();
    audio.shutdown();
    clip_transfer.stop();
    clipboard.stop();
    compositor.stop();
    WSACleanup();
    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Info, "wsm", "WSM stopped");
    return 0;
}
