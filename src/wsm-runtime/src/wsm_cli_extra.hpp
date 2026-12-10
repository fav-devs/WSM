#pragma once
// `wsm notify`, `wsm open-url`, `wsm links`, `wsm usb` (docs/notifications.md, docs/link-handoff.md, docs/camera-mic.md).
// Kept out of wsm_cli.cpp; main() only forwards the command and its daemon_call helper.
#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/notify_api.hpp"
#include "wsm/notify_service.hpp"

namespace wsm::cli_extra {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;

inline std::string exe_dir() {
    wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH);
    return std::filesystem::path(me).parent_path().string();
}
inline std::string root_dir() {
    const char* la = std::getenv("LOCALAPPDATA");
    return la ? std::string(la) + "\\Programs\\WSM" : std::string();
}

inline int need_daemon(int code, const std::string& out) {
    if (code == 0) { std::cerr << "WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n"; return 1; }
    if (code != 200) {
        runtime::mj::Value v;
        std::cerr << (runtime::mj::parse(out, v) && !v.str("error").empty() ? v.str("error") : "request failed") << "\n";
        return 1;
    }
    return 0;
}

inline int notify_command(int argc, char** argv, const DaemonCall& call) {
    const std::string sub = argc >= 3 ? argv[2] : "status";
    std::string out;
    if (sub == "--test" || sub == "test") {
        // Works with no Mac and no daemon: raises the toast from this process.
        std::string title = argc >= 4 ? argv[3] : "WSM test notification";
        std::string body = argc >= 5 ? argv[4] : "If you can read this, Mac notifications can reach Windows.";
        std::string bundle = argc >= 6 ? argv[5] : "";
        if (!bundle.empty() && !runtime::nt::valid_bundle_id(bundle)) { std::cerr << "bad bundle id\n"; return 2; }
        runtime::NotifyService svc(root_dir(), exe_dir());
        std::string err;
        if (!svc.test_toast(title, body, bundle, err)) { std::cerr << "wsm notify: " << err << "\n"; return 1; }
        std::cout << "Toast sent. If you do not see it: Focus Assist / Do Not Disturb may be on, or Settings > System > Notifications has \"WSM Mac notifications\" turned off.\n";
        return 0;
    }
    if (sub == "on" || sub == "off") {
        if (int rc = need_daemon(call("POST", "/api/settings/notifications", sub, out), out)) return rc;
        std::cout << "Mac notifications are " << sub << ".\n"; return 0;
    }
    if (sub == "mute" || sub == "unmute" || sub == "silent") {
        if (argc < 4) { std::cerr << "usage: wsm notify mute|silent|unmute <bundle-id>\n"; return 2; }
        const std::string bundle = argv[3];
        if (!runtime::nt::valid_bundle_id(bundle)) { std::cerr << "bad bundle id\n"; return 2; }
        if (int rc = need_daemon(call("GET", "/api/settings/notifications", "", out), out)) return rc;
        runtime::nt::Settings s;
        runtime::nt::settings_from_json(out, s, s);
        std::erase_if(s.apps, [&](const runtime::nt::AppRule& r) { return r.bundle == bundle; });
        if (sub != "unmute") s.apps.push_back({bundle, sub == "mute" ? runtime::nt::AppMode::Mute : runtime::nt::AppMode::Silent});
        if (int rc = need_daemon(call("POST", "/api/settings/notifications", runtime::nt::settings_to_json(s), out), out)) return rc;
        std::cout << bundle << ": " << sub << "\n"; return 0;
    }
    if (sub == "status") {
        if (int rc = need_daemon(call("GET", "/api/settings/notifications", "", out), out)) return rc;
        runtime::nt::Settings s; runtime::nt::settings_from_json(out, s, s);
        std::cout << "Mac notifications: " << (s.enabled ? "on" : "off") << "   Focus Assist respected: " << (s.respect_focus_assist ? "yes" : "no")
                  << "   show text: " << (s.show_body ? "yes" : "no") << "\n";
        for (auto& r : s.apps) std::cout << "  " << r.bundle << "  " << runtime::nt::mode_name(r.mode) << "\n";
        return 0;
    }
    std::cerr << "usage: wsm notify status | on | off | --test [\"title\" [\"body\" [bundle]]] | mute|silent|unmute <bundle-id>\n";
    return 2;
}

inline int open_url_command(int argc, char** argv, const DaemonCall& call) {
    std::string url; bool mac = false;
    for (int i = 2; i < argc; ++i) { std::string a = argv[i]; if (a == "--mac") mac = true; else if (url.empty()) url = a; }
    if (url.empty()) { std::cerr << "usage: wsm open-url <http(s)/mailto/tel URL> [--mac]   (opens on the Mac, or on Windows if your link rules say so)\n"; return 2; }
    std::string out;
    if (int rc = need_daemon(call("POST", "/api/open-url", "{\"url\":" + runtime::mj::quote(url) + ",\"mac\":" + (mac ? "true" : "false") + "}", out), out)) return rc;
    std::cout << "Sent.\n";
    return 0;
}

inline int links_command(int argc, char** argv, const DaemonCall& call) {
    const std::string sub = argc >= 3 ? argv[2] : "list";
    std::string out;
    if (int rc = need_daemon(call("GET", "/api/settings/links", "", out), out)) return rc;
    runtime::lk::LinkSettings s; runtime::lk::link_settings_from_json(out, s, s);
    bool changed = false;
    if (sub == "list") {
        std::cout << "Links from the Mac to Windows: " << (s.mac_to_windows ? "on" : "off") << "   default: " << runtime::lk::target_name(s.def) << "\n";
        for (auto& r : s.rules) std::cout << "  " << r.match << " -> " << runtime::lk::target_name(r.target) << "\n";
        for (auto& h : s.ask_first) std::cout << "  ask first: " << h << "\n";
        return 0;
    }
    if (sub == "add" && argc >= 5) {
        std::string t = argv[4];
        if (t != "mac" && t != "windows") { std::cerr << "target is mac or windows\n"; return 2; }
        std::erase_if(s.rules, [&](const runtime::lk::LinkRule& r) { return r.match == argv[3]; });
        s.rules.push_back({argv[3], t == "mac" ? runtime::lk::Target::Mac : runtime::lk::Target::Windows}); changed = true;
    } else if (sub == "remove" && argc >= 4) {
        std::erase_if(s.rules, [&](const runtime::lk::LinkRule& r) { return r.match == argv[3]; }); changed = true;
    } else if (sub == "default" && argc >= 4) {
        s.def = std::string(argv[3]) == "mac" ? runtime::lk::Target::Mac : runtime::lk::Target::Windows; changed = true;
    } else if ((sub == "mac-to-windows") && argc >= 4) {
        s.mac_to_windows = std::string(argv[3]) == "on"; changed = true;
    } else if (sub == "ask" && argc >= 4) {
        s.ask_first.push_back(argv[3]); changed = true;
    }
    if (!changed) { std::cerr << "usage: wsm links list | add <host> mac|windows | remove <host> | default mac|windows | mac-to-windows on|off | ask <host>\n"; return 2; }
    return need_daemon(call("POST", "/api/settings/links", runtime::lk::link_settings_to_json(s), out), out);
}


// wsm usb list | attach <n> | detach <n>: a thin wrapper over the experimental /api/usb/* endpoints (docs/camera-mic.md).
// <n> is the number printed by `wsm usb list`. Cameras are included; attaching one takes it away from Windows
// until it is detached or macOS stops, and needs a libusb-usable driver (WinUSB or UsbDk) on Windows.
// `wsm usb devices | give <n> [--force] | return <n> | remember <n> ask|mac|windows`: any USB device, with guard rails
// and remembered choices (docs/virtual-devices.md, "USB and Bluetooth").
inline int usb_dedicated_command(int argc, char** argv, const DaemonCall& call) {
    const std::string sub = argv[2];
    std::string out;
    if (int rc = need_daemon(call("GET", "/api/devices/usb", "", out), out)) return rc;
    runtime::mj::Value v;
    if (!runtime::mj::parse(out, v) || !v.get("devices") || !v.get("devices")->is_arr()) { std::cerr << "unexpected answer from WSM\n"; return 1; }
    const auto& devs = v.get("devices")->a;
    if (sub == "devices") {
        if (devs.empty()) std::cout << "No USB devices found (UsbDk / QEMU runtime missing?).\n";
        int n = 1;
        for (auto& d : devs) {
            std::cout << n++ << "  " << d.str("id") << "  " << d.str("name") << "  port " << d.str("port") << "  [" << d.str("owner") << "]"
                      << (d.str("choice") != "ask" ? "  remembered: " + d.str("choice") : "") << "\n";
            if (auto* w = d.get("warnings"))
                for (auto& x : w->a) std::cout << "     " << x.str("level") << ": " << x.str("text") << "\n";
            if (!d.str("error").empty()) std::cout << "     last error: " << d.str("error") << "\n";
        }
        return 0;
    }
    if (argc < 4) { std::cerr << "usage: wsm usb give|return|remember <n> ...\n"; return 2; }
    const int n = std::atoi(argv[3]);
    if (n < 1 || n > static_cast<int>(devs.size())) { std::cerr << "no such device; run `wsm usb devices`\n"; return 2; }
    const std::string key = devs[static_cast<size_t>(n - 1)].str("key");
    std::string path, body = "{\"key\":" + runtime::mj::quote(key);
    if (sub == "give") {
        path = "/api/devices/usb/give";
        body += std::string(",\"force\":") + (argc >= 5 && std::string(argv[4]) == "--force" ? "true" : "false");
    } else if (sub == "return") {
        path = "/api/devices/usb/return";
    } else {
        if (argc < 5) { std::cerr << "usage: wsm usb remember <n> ask|mac|windows\n"; return 2; }
        path = "/api/devices/usb/choice";
        body += ",\"choice\":" + runtime::mj::quote(argv[4]);
    }
    body += "}";
    int rc = call("POST", path, body, out);
    runtime::mj::Value r;
    if (runtime::mj::parse(out, r) && r.is_obj() && !r.boolean("ok", false)) {
        std::cerr << r.str("error") << (r.boolean("needs_confirmation", false) ? "\nRun again with --force to give it anyway.\n" : "\n");
        return 1;
    }
    if (int e = need_daemon(rc, out)) return e;
    std::cout << (sub == "give" ? "Given to macOS. It comes back when you return it or macOS stops.\n" : sub == "return" ? "Back to Windows.\n" : "Remembered.\n");
    return 0;
}

inline int usb_command(int argc, char** argv, const DaemonCall& call) {
    const std::string sub = argc >= 3 ? argv[2] : "list";
    if (sub == "devices" || sub == "give" || sub == "return" || sub == "remember") return usb_dedicated_command(argc, argv, call);
    std::string out;
    if (int rc = need_daemon(call("GET", "/api/usb/devices?video=1", "", out), out)) return rc;
    runtime::mj::Value v;
    if (!runtime::mj::parse(out, v) || !v.get("devices") || !v.get("devices")->is_arr()) { std::cerr << "unexpected answer from WSM\n"; return 1; }
    const auto& devs = v.get("devices")->a;
    if (sub == "list") {
        if (devs.empty()) std::cout << "No iPhone, iPad, USB Bluetooth adapter or camera found.\n";
        int n = 1;
        for (auto& d : devs) {
            char id[32]; std::snprintf(id, sizeof(id), "%04x:%04x", static_cast<unsigned>(d.num("vendor", 0)), static_cast<unsigned>(d.num("product", 0)));
            std::cout << n++ << "  " << id << "  " << d.str("kind") << "  bus " << static_cast<int>(d.num("bus", 0)) << " addr " << static_cast<int>(d.num("address", 0))
                      << (d.boolean("attached", false) ? "  [connected to macOS]" : "") << "\n";
        }
        return 0;
    }
    if ((sub == "attach" || sub == "detach") && argc >= 4) {
        const int n = std::atoi(argv[3]);
        if (n < 1 || n > static_cast<int>(devs.size())) { std::cerr << "no such device; run `wsm usb list`\n"; return 2; }
        auto& d = devs[static_cast<size_t>(n - 1)];
        const std::string body = std::to_string(static_cast<int>(d.num("bus", 0))) + " " + std::to_string(static_cast<int>(d.num("address", 0))) + " " +
                                 std::to_string(static_cast<int>(d.num("product", 0))) + " " + std::to_string(static_cast<int>(d.num("vendor", 0)));
        if (int rc = need_daemon(call("POST", std::string("/api/usb/") + sub + "?video=1", body, out), out)) return rc;
        std::cout << (sub == "attach" ? "Connected to macOS. Windows can't use it until you detach it.\n" : "Returned to Windows.\n");
        return 0;
    }
    std::cerr << "usage: wsm usb list | attach <n> | detach <n>   (experimental; macOS must be running)\n"
                 "       wsm usb devices | give <n> [--force] | return <n> | remember <n> ask|mac|windows\n";
    return 2;
}

}  // namespace wsm::cli_extra
