#include "wsm/runtime_host.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/manager_window.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/paths.hpp"
#include "wsm/api_auth.hpp"
#include "wsm/restore_points.hpp"
#include "wsm/net_config.hpp"
#include "wsm/storage_disk.hpp"

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include "wsm_cli_extra.hpp"
#include "wsm_config_cli.hpp"
#include "agent_cli.hpp"
#include "wsm/version.hpp"
#include "wsm/bus/memory_cli.hpp"
#include "wsm/macos_sip.hpp"
#include "wsm/macos_glass.hpp"
#include "wsm/macos27_cli.hpp"
#include "wsm/mac_apps_model.hpp"

static void print_usage() {
    std::cout << "WSM — Windows Subsystem for macOS (CLI v" << wsm::kWsmVersion << ")\n"
              << "Usage:\n"
              << "  wsm doctor              Probe WHPX, Vulkan/GPU, storage, and host readiness\n"
              << "  wsm vm-cmd              Print the configured QEMU WHPX + reims-vgpu command\n"
              << "  wsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
              << "  wsm apps                List registered macOS applications\n"
              << "  wsm import <path>       Import a macOS .app/.dmg/.pkg and create Start Menu shortcut\n"
              << "  wsm open <path>         Handle double-clicked .dmg/.pkg/.app from Windows Explorer\n"
              << "  wsm launch <bundle_id>  Auto-start WSM runtime and launch a registered macOS app\n"
              << "  wsm notify <status|on|off|--test \"title\" \"body\"|mute|unmute <bundle>>   Mac notifications on Windows\n"
              << "  wsm open-url <url> [--mac]   Open a link on the Mac;  wsm links ...  Which links go to the Mac\n"
              << "  wsm config validate|show|diff|apply [--dry-run]|export|init|rollback [file]   wsm.toml: all settings in one file\n"
              << "  wsm usb list|attach <n>|detach <n>   Hand a USB device (iPhone, Bluetooth, webcam) to the Mac (experimental)\n"
              << "  wsm mac-app list [--json]|activate|hide|quit <bundle id>|sync   The apps running on the Mac\n"
              << "  wsm usb devices|give <n>|return <n>|remember <n> ask|mac|windows   Any USB device, with guard rails\n"
              << "  wsm memory [status|verify|release off|trim|trim-reset|on|off|limit <MiB>]   Adaptive memory (docs/adaptive-memory.md)\n"
              << "  wsm sip [status|on|off] [--json]   System Integrity Protection in macOS (applies at the next full shut down and start)\n"
              << "  wsm glass [status|on|off] [--json]   Visual effects in macOS: Liquid Glass and transparency (on) or reduced (off)\n"
              << "  wsm macos27 [status|build --accept-license|watch|switch 26|27|apps|check|remove-26 --yes|license]   Build macOS 27 from macOS 26 (experimental, hours) and choose which one starts (docs/macos27.md)\n"
              << "  wsm register-shell      Register .dmg, .pkg, .app double-click handlers in Windows\n"
              << "  wsm desktop [options]   Show the whole macOS desktop in one Windows window (toggle with Ctrl+Alt+M)\n"
              << "                          --monitor N  --scale fit|fill|integer|native  --windowed  --close  --toggle\n"
              << "                          --modifiers windows|mac  --no-capture  --guest-cursor  --match-resolution  --status\n"
              << "                          --filter auto|nearest|bilinear|bicubic|lanczos  --sharpen 0..1  --span [all|0,2]\n"
              << "                          --single  One Mac display even when extra displays are on (wsm display)\n"
              << "                          --exclusive (a.k.a. --mac-mode)  Full-screen independent-flip present, not composed by DWM (Mac Mode)\n"
              << "  wsm snapshot list|create|restore|delete   Restore points (the Mac must be shut down; see docs/snapshots.md)\n"
              << "                          create [--name N] [--notes T]   restore <id> [--no-safety]   delete <id>   (add --shutdown to stop the Mac first)\n"
              << "  wsm clone <name> [--from <id>] [--no-compress] [--shutdown]   Copy the Mac to a second VM (wsm-clone-<name>)\n"
              << "  wsm vms                 List the Macs (active one and clones);  wsm vm activate <dir>  makes a clone the active Mac\n"
              << "  wsm session start|stop|show|status|settings [json]   Full macOS session: its own account, whole Mac login (start --restart-for-profile)\n"
              << "  wsm net status|adapters|mode nat|bridged [--adapter NAME]|forward list|add|remove|test\n"
              << "                          Mac networking: NAT (default) or a LAN address; see docs/networking.md\n"
              << "  wsm storage create|attach|detach|format|status|cold-args  [path] [--size GiB] [--format raw|qcow2|vhdx]\n"
              << "                          Native dev disk the Mac mounts as a local APFS volume (experimental; docs/native-storage.md)\n"
              << "  wsm window-stats [--watch] [--keep S]   Window mode per-stage timings: fps, capture, transfer, present, resize round trip\n"
              << "  wsm display [status|off|auto|on] [--count 1|2] [--main N] [--monitors a,b] [--size1 WxH] [--size2 WxH]   One real Mac display per Windows monitor in Desktop mode\n"
              << "  wsm guest-display [auto|device|1080p|1440p|4k|hidpi|WxH]   The Mac's screen size for window mode (next macOS start)\n"
              << "  wsm bench               Measure real DirectComposition full-frame & dirty-rect latency\n"
              << "  wsm compositor-verify   Verify hardware DirectComposition rootless surface\n"
              << "  wsm audio-verify        Verify WASAPI low-latency audio endpoint\n"
              << wsm::agentcli::usage_text();
}


// One request to wsmd; returns the HTTP status (0: wsmd isn't running) and the body.
static int daemon_call(const std::string& method, const std::string& path, const std::string& body, std::string& out) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return 0;
    const std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n" +
                            wsm::api_auth::header_line(wsm::api_auth::read_token()) + "Content-Length: " +
                            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp; char buf[4096]; int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
    closesocket(s);
    const auto p = resp.find("\r\n\r\n");
    out = p == std::string::npos ? resp : resp.substr(p + 4);
    return resp.size() > 12 ? std::atoi(resp.c_str() + 9) : 0;
}
static std::string jstr(const std::string& j, const char* k, size_t from = 0) {
    std::string v; wsm::runtime::net::detail::str_field(j, k, from, j.size(), v); return v;
}
static bool jbool(const std::string& j, const char* k) { const auto p = j.find(std::string("\"") + k + "\":"); return p != std::string::npos && j.compare(p + std::strlen(k) + 3, 4, "true") == 0; }

// wsm net ... (docs/networking.md)
static int net_command(int argc, char** argv) {
    const std::string sub = argc >= 3 ? argv[2] : "status";
    bool json = false;
    for (int i = 2; i < argc; ++i) if (std::string(argv[i]) == "--json") json = true;
    std::string out;
    auto call = [&](const std::string& m, const std::string& path, const std::string& body) {
        const int code = daemon_call(m, path, body, out);
        if (code == 0) { std::cerr << "wsm net: WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n"; return false; }
        if (code != 200) { std::cerr << "wsm net: " << (jstr(out, "error").empty() ? "request failed" : jstr(out, "error")) << "\n"; return false; }
        return true;
    };
    auto print_status = [&] {
        const std::string mode = jstr(out, "mode"), eff = jstr(out, "effective");
        std::cout << "Mode:      " << (mode == "bridged" ? "Bridged (LAN address)" : "NAT (default)") << "\n";
        if (mode != eff) std::cout << "Next start: " << (eff == "nat" ? "NAT" : "Bridged") << " - " << jstr(out, "problem") << "\n";
        if (jbool(out, "restart_pending")) std::cout << "Restart the Mac to apply the new mode.\n";
        std::cout << "NAT card:  " << jstr(out, "nat_mac") << "   LAN card: " << jstr(out, "lan_mac") << "\n";
        const auto g = out.find("\"guest\":");
        if (g != std::string::npos && out.compare(g + 8, 4, "null") != 0) {
            const auto lan = out.find("\"lan\":", g);
            std::cout << "Guest NAT: " << jstr(out, "ip", out.find("\"nat\":", g)) << "\n";
            if (lan != std::string::npos && !jstr(out, "ip", lan).empty()) std::cout << "Guest LAN: " << jstr(out, "ip", lan) << "  " << jstr(out, "mac", lan) << "\n";
            std::cout << "Gateway:   " << jstr(out, "gateway", g) << "  DNS: " << jstr(out, "dns", g) << "\n";
        } else std::cout << "Guest:     (the Mac isn't running)\n";
        const auto f = out.find("\"forwards\":[");
        std::cout << "Forwards:  " << (out.compare(f + 12, 1, "]") == 0 ? "none" : "see 'wsm net forward list'") << "\n";
    };
    if (sub == "status") {
        if (!call("GET", "/api/net/status", "")) return 1;
        if (json) std::cout << out << "\n"; else print_status();
        return 0;
    }
    if (sub == "adapters") {
        if (!call("GET", "/api/net/status", "")) return 1;
        if (json) { std::cout << out << "\n"; return 0; }
        for (size_t p = out.find("{\"id\":", out.find("\"adapters\"")); p != std::string::npos && p < out.find("\"forwards\""); p = out.find("{\"id\":", p + 1))
            std::cout << jstr(out, "name", p) << "  [" << jstr(out, "kind", p) << ", " << (jbool(out.substr(p, 400), "up") ? "up" : "down") << ", bridge: " << jstr(out, "bridge", p) << "]  " << jstr(out, "ipv4", p) << "\n";
        return 0;
    }
    if (sub == "mode") {
        if (argc < 4) { std::cerr << "usage: wsm net mode nat|bridged [--adapter NAME]\n"; return 2; }
        std::string adapter;
        for (int i = 4; i + 1 < argc; ++i) if (std::string(argv[i]) == "--adapter") adapter = argv[i + 1];
        if (!call("POST", "/api/net/mode", "{\"mode\":\"" + wsm::runtime::net::json_escape(argv[3]) + "\",\"adapter\":\"" + wsm::runtime::net::json_escape(adapter) + "\"}")) return 1;
        print_status();
        return 0;
    }
    if (sub == "forward") {
        const std::string act = argc >= 4 ? argv[3] : "list";
        if (act == "list") {
            if (!call("GET", "/api/net/status", "")) return 1;
            if (json) { std::cout << out << "\n"; return 0; }
            const auto start = out.find("\"forwards\":[");
            const auto end = out.find("],\"bridge\"");
            size_t n = 0;
            for (size_t p = out.find("{\"proto\"", start); p != std::string::npos && p < end; p = out.find("{\"proto\"", p + 1), ++n) {
                const std::string bind = jstr(out, "bind", p);
                const auto h = out.find("\"host\":", p), g = out.find("\"guest\":", p);
                std::cout << jstr(out, "proto", p) << "  " << (bind == "0.0.0.0" ? "LAN " : "PC  ") << std::atoi(out.c_str() + h + 7) << " -> Mac " << std::atoi(out.c_str() + g + 8)
                          << (jstr(out, "label", p).empty() ? "" : "   " + jstr(out, "label", p)) << "\n";
            }
            if (!n) std::cout << "No forwards. Add one: wsm net forward add 8080:80   (lan:8080:80 opens it to your network)\n";
            return 0;
        }
        if (act == "add" && argc >= 5) {
            std::string label;
            for (int i = 5; i + 1 < argc; ++i) if (std::string(argv[i]) == "--label") label = argv[i + 1];
            if (!call("POST", "/api/net/forward", "{\"spec\":\"" + wsm::runtime::net::json_escape(argv[4]) + "\",\"label\":\"" + wsm::runtime::net::json_escape(label) + "\"}")) return 1;
            std::cout << "Forward added.\n";
            return 0;
        }
        if (act == "remove" && argc >= 5) {
            const std::string proto = argc >= 6 ? argv[5] : "tcp";
            if (!call("POST", "/api/net/forward/remove", "{\"proto\":\"" + wsm::runtime::net::json_escape(proto) + "\",\"host\":" + std::to_string(std::atoi(argv[4])) + "}")) return 1;
            std::cout << "Forward removed.\n";
            return 0;
        }
        std::cerr << "usage: wsm net forward list | add HOSTPORT:MACPORT [--label NAME] | remove HOSTPORT [udp]\n"
                     "       prefix the spec with lan: to open it to your whole network, or udp/ for UDP\n";
        return 2;
    }
    if (sub == "replay") {
        if (argc < 4) { std::cerr << "usage: wsm net replay <url>   (deliver a browser redirect like http://localhost:49626/auth/callback?code=... to the Mac)\n"; return 2; }
        if (!call("POST", "/api/net/replay", "{\"url\":\"" + wsm::runtime::net::json_escape(argv[3]) + "\"}")) return 1;
        std::cout << jstr(out, "message") << "\n";
        return 0;
    }
    if (sub == "loopback") {
        if (!call("GET", "/api/net/status", "")) return 1;
        const auto s = out.find("\"loopback\":["), e = out.find("],\"bridge\"");
        size_t n = 0;
        for (size_t p = out.find("{\"port\"", s); s != std::string::npos && p != std::string::npos && p < e; p = out.find("{\"port\"", p + 1), ++n)
            std::cout << std::atoi(out.c_str() + p + 8) << "  " << jstr(out, "state", p) << "  " << jstr(out, "note", p) << "\n";
        if (!n) std::cout << "No loopback listeners on the Mac are forwarded right now.\n";
        return 0;
    }
    if (sub == "test") {
        if (!call("POST", "/api/net/test", "")) return 1;
        if (json) { std::cout << out << "\n"; return 0; }
        if (!jbool(out, "ok")) { std::cerr << "wsm net: " << jstr(out, "error") << "\n"; return 1; }
        bool all = true;
        for (size_t p = out.find("{\"id\""); p != std::string::npos; p = out.find("{\"id\"", p + 1)) {
            const bool ok = jbool(out.substr(p, 200), "ok"); all = all && ok;
            std::cout << (ok ? "  ok    " : "  FAIL  ") << jstr(out, "label", p) << "\n";
        }
        return all ? 0 : 1;
    }
    std::cerr << "usage: wsm net status|adapters|mode|forward|loopback|replay|test   (docs/networking.md)\n";
    return 2;
}

static std::string human(unsigned long long b) {
    char t[32];
    if (b >= (1ull << 30)) std::snprintf(t, sizeof(t), "%.1f GB", b / double(1ull << 30));
    else std::snprintf(t, sizeof(t), "%.0f MB", b / double(1ull << 20));
    return t;
}

// Follows the daemon's single background job until it ends. 0 = done, 1 = failed.
static int wait_for_job(const char* path) {
    int last = -2;
    for (;;) {
        Sleep(1000);
        std::string p;
        if (daemon_call("GET", path, "", p) != 200) { std::cerr << "wsmd stopped answering\n"; return 1; }
        const auto at = p.find("\"job\":");
        const std::string j = at == std::string::npos ? "" : p.substr(at);
        const std::string state = wsm::runtime::rp::json_string(j, "state");
        const std::string msg = wsm::runtime::rp::json_string(j, "message");
        const int pc = static_cast<int>(std::atof(j.c_str() + j.find("\"percent\":") + 10));
        if (pc != last) { last = pc; std::cerr << msg << (pc >= 0 ? " " + std::to_string(pc) + "%" : "") << "\n"; }
        if (state == "done") { std::cout << "Done.\n"; return 0; }
        if (state == "error") { std::cerr << "Failed: " << wsm::runtime::rp::json_string(j, "error") << "\n"; return 1; }
    }
}

static std::string jq(const std::string& s) {
    std::string o = "\"";
    for (char c : s) { if (c == '"' || c == '\\') o.push_back('\\'); if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c); }
    return o + "\"";
}

// Starts a job (POST), prints errors, then waits for it.
static int job_command(const std::string& path, const std::string& body, const char* status_path) {
    std::string out;
    const int code = daemon_call("POST", path, body, out);
    if (code == 0) { std::cerr << "WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n"; return 1; }
    if (code != 202) { std::cerr << wsm::runtime::rp::json_string(out, "error") << "\n"; return 1; }
    return wait_for_job(status_path);
}

// wsm storage ... (docs/native-storage.md). Experimental and explicit: never runs on its own.
static int storage_command(int argc, char** argv) {
    namespace st = wsm::runtime::storage;
    namespace fs = std::filesystem;
    const std::string sub = argc >= 3 ? argv[2] : "status";
    const std::string root = wsm::core::resolve_wsm_root();
    const fs::path state = fs::path(root) / "runtime" / "config" / "storage-dev.txt";   // line 1 image, 2 format, 3 size GiB
    st::DevDisk d;
    { std::ifstream in(state); std::string size; std::getline(in, d.image); std::getline(in, d.format); std::getline(in, size);
      if (d.format.empty()) d.format = "raw"; if (!size.empty()) d.size_gib = std::strtoull(size.c_str(), nullptr, 10); }
    std::string path_arg;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--size" && i + 1 < argc) d.size_gib = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--format" && i + 1 < argc) d.format = argv[++i];
        else if (a.rfind("--", 0) != 0) path_arg = a;
    }
    if (!st::valid_format(d.format) || d.size_gib == 0) { std::cerr << "wsm storage: --format raw|qcow2|vhdx and --size GiB > 0\n"; return 2; }
    const std::string qmp_sock = wsm::runtime::locate_qmp_socket(root + "\\runtime\\reims-ctl\\vms\\wsm-default");
    wsm::core::QmpUnixClient qmp(qmp_sock);
    auto run_all = [&](const std::vector<std::string>& cmds) {
        for (const auto& c : cmds) {
            std::string r;
            if (!qmp.execute(c, r, 10000) || !st::qmp_ok(r)) { std::cerr << "wsm storage: QEMU refused: " << r << "\n"; return false; }
        }
        return true;
    };
    auto save = [&] { fs::create_directories(state.parent_path()); std::ofstream(state) << d.image << "\n" << d.format << "\n" << d.size_gib << "\n"; };
    if (sub == "create") {
        if (path_arg.empty()) { std::cerr << "usage: wsm storage create <image path> [--size GiB] [--format raw|qcow2|vhdx]\n"; return 2; }
        d.image = fs::absolute(path_arg).string();
        if (fs::exists(d.image)) { std::cerr << "wsm storage: " << d.image << " already exists; refusing to overwrite\n"; return 1; }
        std::string cmd = "\"" + root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe\"";
        for (const auto& a : st::qemu_img_create_args(d)) cmd += " \"" + a + "\"";
        if (std::system(("\"" + cmd + "\"").c_str()) != 0) return 1;
        save();
        std::cout << "Created " << d.image << ". Next: wsm storage attach, then wsm storage format.\n";
        return 0;
    }
    if (d.image.empty()) { std::cerr << "wsm storage: no dev disk yet. Run: wsm storage create <path>\n"; return 1; }
    if (sub == "attach") {
        if (!run_all(st::attach_commands(d))) return 1;
        std::cout << "Attached to the running Mac (USB). Until you detach it, Windows must not open " << d.image << ".\n";
        return 0;
    }
    if (sub == "detach") {
        std::cout << "Eject it in the Mac first (diskutil eject), or macOS reports an unsafe removal.\n";
        if (!run_all(st::detach_commands(d))) return 1;
        std::cout << "Detached. The image now belongs to Windows.\n";
        return 0;
    }
    if (sub == "format") {
        const std::string label = path_arg.empty() ? "WSMDEV" : path_arg;
        std::string cmd = "ssh wsm \"" + st::guest_format_command(label) + "\"";
        return std::system(cmd.c_str()) == 0 ? 0 : 1;
    }
    if (sub == "cold-args") {
        for (const auto& a : st::cold_plug_extra_args(d)) std::cout << "    \"" << a << "\",\n";
        std::cout << "(add to extra_args in vm.toml; takes effect at the next Mac start)\n";
        return 0;
    }
    if (sub == "status") {
        std::string r; const bool up = qmp.execute("{\"execute\":\"query-block\"}", r, 5000);
        const bool attached = up && st::is_attached(r, d);
        std::cout << "Image:   " << d.image << " (" << d.format << ", " << d.size_gib << " GiB, " << (fs::exists(d.image) ? "exists" : "MISSING") << ")\n"
                  << "Mac:     " << (up ? "running" : "not running") << "\n"
                  << "Owner:   " << st::owner_name(st::owner(up, attached)) << (attached ? " (attached over USB)" : "") << "\n";
        return 0;
    }
    std::cerr << "usage: wsm storage create|attach|detach|format|status|cold-args\n";
    return 2;
}

int main(int argc, char** argv) {
    { int vk_rc = 0; if (wsm::core::run_vulkan_probe_child(argc, argv, vk_rc)) return vk_rc; }
    // No verb opens a macOS shell, like wsl.exe; shell/exec/path/start/stop/status/mcp/ui/... (agent_cli.cpp).
    { int rc = 0; if (wsm::agentcli::dispatch(daemon_call, rc)) return rc; }
    if (argc >= 2 && (std::string(argv[1]) == "help" || std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
        print_usage();
        return 0;
    }
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string cmd = argv[1];

    if (cmd == "net") return net_command(argc, argv);
    if (cmd == "window-stats") {   // docs/window-mode-resize.md
        bool watch = false; int keep = 30;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--watch") watch = true;
            else if (a == "--keep" && i + 1 < argc) keep = std::atoi(argv[++i]);
        }
        for (int round = 0;; ++round) {
            std::string out;
            if (daemon_call("GET", "/api/window-stats?keep=" + std::to_string(keep > 0 ? keep : 30), "", out) != 200) {
                std::cerr << "wsmd is not running (or too old for window-stats)\n";
                return 1;
            }
            std::cout << out << "\n" << std::flush;
            if (!watch) {
                if (round == 0 && out.find("\"collecting") != std::string::npos) { Sleep(1500); continue; }
                return 0;
            }
            Sleep(1000);
        }
    }
    if (cmd == "guest-display") {   // docs/window-mode-resize.md
        std::string out, body;
        if (argc >= 3) {
            const std::string a = argv[2];
            int w = 0, h = 0;
            if (std::sscanf(a.c_str(), "%dx%d", &w, &h) == 2) body = "{\"mode\":\"custom\",\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) + "}";
            else body = "{\"mode\":\"" + a + "\"}";
        }
        const int code = daemon_call(body.empty() ? "GET" : "POST", "/api/vm/guest-display", body, out);
        std::cout << out << "\n";
        if (code == 200 && !body.empty()) std::cout << "Applies at the next start of macOS.\n";
        return code == 200 ? 0 : 1;
    }
    if (cmd == "display") {   // docs/multi-display.md: real extra Mac displays for Desktop mode
        // wsm display [status] | off | auto | on [--count 1|2] [--main N] [--monitors a,b] [--size1 WxH|auto] [--size2 WxH|auto]
        std::string body, out;
        std::string mode, mons, s1, s2, count, main_m;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "off" || a == "auto" || a == "on") mode = a;
            else if (a == "status") {}
            else if (a == "--count" && i + 1 < argc) count = argv[++i];
            else if (a == "--main" && i + 1 < argc) main_m = argv[++i];
            else if (a == "--monitors" && i + 1 < argc) mons = argv[++i];
            else if (a == "--size1" && i + 1 < argc) s1 = argv[++i];
            else if (a == "--size2" && i + 1 < argc) s2 = argv[++i];
            else { std::cerr << "wsm display: unknown option " << a << "\n"; return 2; }
        }
        auto size_json = [](const std::string& s, const std::string& mon) {
            int w = 0, h = 0;
            if (!s.empty() && s != "auto" && std::sscanf(s.c_str(), "%dx%d", &w, &h) != 2) return std::string();
            return "{\"monitor\":" + (mon.empty() ? std::string("-1") : mon) + ",\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) + "}";
        };
        std::string m1, m2;
        if (!mons.empty()) { const auto c = mons.find(','); m1 = mons.substr(0, c); if (c != std::string::npos) m2 = mons.substr(c + 1); }
        if (!mode.empty() || !count.empty() || !main_m.empty() || !mons.empty() || !s1.empty() || !s2.empty()) {
            body = "{";
            auto add = [&](const std::string& kv) { body += (body.size() > 1 ? "," : "") + kv; };
            if (!mode.empty()) add("\"mode\":\"" + mode + "\"");
            if (!count.empty()) add("\"count\":" + count);
            if (!main_m.empty()) add("\"main_monitor\":" + main_m);
            if (!mons.empty() || !s1.empty() || !s2.empty()) {
                const std::string e1 = size_json(s1, m1), e2 = size_json(s2, m2);
                if (e1.empty() || e2.empty()) { std::cerr << "wsm display: a size is WIDTHxHEIGHT in pixels or auto\n"; return 2; }
                add("\"displays\":[" + e1 + "," + e2 + "]");
            }
            body += "}";
        }
        const int code = daemon_call(body.empty() ? "GET" : "POST", "/api/settings/second-display", body, out);
        std::cout << out << "\n";
        if (code == 200 && !body.empty()) std::cout << "The VNC servers and sizes of the extra displays apply at the next start of macOS (see restart_needed).\n";
        return code == 200 ? 0 : 1;
    }
    if (cmd == "storage") return storage_command(argc, argv);
    if (cmd == "notify") return wsm::cli_extra::notify_command(argc, argv, daemon_call);
    if (cmd == "open-url") return wsm::cli_extra::open_url_command(argc, argv, daemon_call);
    if (cmd == "links") return wsm::cli_extra::links_command(argc, argv, daemon_call);
    if (cmd == "usb") return wsm::cli_extra::usb_command(argc, argv, daemon_call);
    if (cmd == "memory")
        return wsm::bus::mem::cli::memory_command(std::vector<std::string>(argv + 2, argv + argc), daemon_call, std::cout, std::cerr);
    if (cmd == "sip")   // GET/POST /api/settings/macos (wsm/macos_sip.hpp); on|off is the user's informed choice
        return wsm::runtime::sip::cli::sip_command(std::vector<std::string>(argv + 2, argv + argc), daemon_call, std::cout, std::cerr);
    if (cmd == "macos27")   // the macOS 27 build: start it, its stage and progress (wsm/macos27_cli.hpp, docs/macos27.md)
        return wsm::runtime::macos27_cli::macos27_command(std::vector<std::string>(argv + 2, argv + argc), daemon_call, std::cout, std::cerr);
    if (cmd == "glass")   // GET/POST /api/settings/macos "transparency" (wsm/macos_glass.hpp); on = full, off = reduced
        return wsm::runtime::glass::cli::glass_command(std::vector<std::string>(argv + 2, argv + argc), daemon_call, std::cout, std::cerr);
    if (cmd == "config") return wsm::config_cli::config_command(argc, argv, daemon_call);   // wsm.toml (docs/wsmfile.md)
    if (cmd == "mac-app") {   // docs/mac-apps-mirroring.md; the "WSM Mac" jump list runs these too
        std::vector<std::string> args(argv + 2, argv + argc);
        return wsm::runtime::macapps::cli_command(args, daemon_call, std::cout, std::cerr);
    }

    if (cmd == "desktop") {
        // Talks to wsmd (http://127.0.0.1:17421/api/desktop, see docs/desktop-mode.md).
        std::string action = "open", monitor = "null", scale = "fit", modifiers = "windows", filter = "auto", sharpen = "0", span;
        bool borderless = true, capture = true, guest_cursor = false, match = false, status = false, restart = false, exclusive = false, extra = true;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--monitor" && i + 1 < argc) monitor = argv[++i];
            else if (a == "--scale" && i + 1 < argc) scale = argv[++i];
            else if (a == "--modifiers" && i + 1 < argc) modifiers = argv[++i];
            else if (a == "--filter" && i + 1 < argc) filter = argv[++i];
            else if (a == "--sharpen" && i + 1 < argc) sharpen = argv[++i];
            else if (a == "--span") span = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : "all";
            else if (a == "--windowed") borderless = false;
            else if (a == "--close") action = "close";
            else if (a == "--toggle") action = "toggle";
            else if (a == "--no-capture") capture = false;
            else if (a == "--guest-cursor") guest_cursor = true;
            else if (a == "--match-resolution") match = true;
            else if (a == "--status") status = true;
            else if (a == "--single") extra = false;   // one Mac display even when extra displays are on (docs/multi-display.md)
            else if (a == "--restart-for-profile") restart = true;
            else if (a == "--exclusive" || a == "--mac-mode") { exclusive = true; match = true; }   // Mac Mode: independent-flip, and match the monitor's resolution
            else { std::cerr << "wsm desktop: unknown option " << a << "\n"; return 2; }
        }
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(17421);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::cerr << "wsm desktop: WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n";
            return 1;
        }
        std::string body;
        if (!status) body = "{\"action\":\"" + action + "\",\"monitor\":" + monitor + ",\"scale\":\"" + scale +
                            "\",\"borderless\":" + (borderless ? "true" : "false") + ",\"modifiers\":\"" + modifiers +
                            "\",\"capture_keys\":" + (capture ? "true" : "false") + ",\"guest_cursor\":" + (guest_cursor ? "true" : "false") +
                            ",\"match_resolution\":" + (match ? "true" : "false") + ",\"filter\":\"" + filter + "\",\"sharpen\":" + sharpen +
                            ",\"span\":\"" + span + "\",\"restart_for_profile\":" + (restart ? "true" : "false") +
                            ",\"exclusive\":" + (exclusive ? "true" : "false") + ",\"extra_displays\":" + (extra ? "true" : "false") + "}";
        const std::string req = std::string(status ? "GET" : "POST") + " /api/desktop HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n" +
                                wsm::api_auth::header_line(wsm::api_auth::read_token()) + "Content-Length: " +
                                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(s, req.data(), static_cast<int>(req.size()), 0);
        std::string resp; char buf[4096]; int n;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
        closesocket(s);
        const auto p = resp.find("\r\n\r\n");
        const std::string payload = p == std::string::npos ? resp : resp.substr(p + 4);
        std::cout << payload << "\n";
        if (payload.find("\"restart_required\"") != std::string::npos) {
            // Resource profiles are on and the running macOS is too small for the desktop. Never restarted silently.
            std::cerr << "\nThe Mac desktop needs more resources than macOS has now. Restarting closes the open Mac apps.\n"
                         "Run again with --restart-for-profile to shut macOS down cleanly, restart it and open the desktop.\n";
            return 3;
        }
        if (resp.find(" 202 ") != std::string::npos) {
            std::cerr << "\nmacOS is restarting with the desktop profile; the desktop opens when it is ready (wsm desktop --status).\n";
            return 0;
        }
        return resp.find(" 200 ") != std::string::npos ? 0 : 1;
    }

    if (cmd == "launch") {
        // wsm launch <bundle_id>: POST /api/apps/launch (the body is the bare bundle id), like the Manager's Open and
        // the Start menu shortcuts. wsmd wakes or boots macOS and opens the app; the call answers at once.
        if (argc < 3 || std::string(argv[2]).empty() || argv[2][0] == '-') { std::cerr << "usage: wsm launch <bundle_id>   (see: wsm apps)\n"; return 2; }
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(17421);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::cerr << "wsm launch: WSM is not running (wsmd does not answer on 127.0.0.1:17421). Start WSM first.\n";
            return 1;
        }
        DWORD to = 60000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        const std::string body = argv[2];
        const std::string req = "POST /api/apps/launch HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\n" +
                                wsm::api_auth::header_line(wsm::api_auth::read_token()) + "Content-Length: " +
                                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(s, req.data(), static_cast<int>(req.size()), 0);
        std::string resp; char buf[4096]; int n;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
        closesocket(s);
        const auto p = resp.find("\r\n\r\n");
        const std::string payload = p == std::string::npos ? resp : resp.substr(p + 4);
        std::cout << payload << "\n";
        if (resp.find(" 404 ") != std::string::npos) std::cerr << "wsm launch: no registered app with that bundle id (wsm apps lists them)\n";
        else if (resp.find(" 401 ") != std::string::npos) std::cerr << "wsm launch: wsmd refused the access token\n";
        return resp.find(" 200 ") != std::string::npos || resp.find(" 202 ") != std::string::npos ? 0 : 1;
    }

    if (cmd == "session") {
        // Full macOS session (docs/full-session.md): wsm session start|stop|status|show|settings [json]
        const std::string sub = argc >= 3 ? argv[2] : "status";
        std::string method = "GET", path = "/api/session", body;
        if (sub == "start") { method = "POST"; path = "/api/session/start"; body = "{}"; for (int i = 3; i < argc; ++i) if (std::string(argv[i]) == "--restart-for-profile") body = "{\"restart_for_profile\":true}"; }
        else if (sub == "stop") { method = "POST"; path = "/api/session/stop"; body = "{}"; }
        else if (sub == "show") { method = "POST"; path = "/api/session/show"; body = "{}"; }
        else if (sub == "settings") { path = "/api/session/settings"; if (argc >= 4) { method = "POST"; body = argv[3]; } }
        else if (sub != "status") { std::cerr << "usage: wsm session start [--restart-for-profile] | stop | show | status | settings [json]\n"; return 2; }
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(17421);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::cerr << "wsm session: WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n";
            return 1;
        }
        const std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n" +
                                wsm::api_auth::header_line(wsm::api_auth::read_token()) + "Content-Length: " +
                                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(s, req.data(), static_cast<int>(req.size()), 0);
        std::string resp; char buf[4096]; int n;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
        closesocket(s);
        const auto p = resp.find("\r\n\r\n");
        std::cout << (p == std::string::npos ? resp : resp.substr(p + 4)) << "\n";
        if (resp.find("restart_required") != std::string::npos) {
            std::cerr << "\nThe full session wants the desktop resource profile, which needs a macOS restart (open Mac apps close).\n"
                         "Run again with --restart-for-profile to shut macOS down cleanly, restart it and start the session.\n";
            return 3;
        }
        return resp.find(" 200 ") != std::string::npos || resp.find(" 202 ") != std::string::npos ? 0 : 1;
    }

    if (cmd == "snap-manager" && argc >= 3) {
        // Dev aid: captures the WSM Manager window (the WinUI app) to a BMP. For a PNG of one page without the
        // desktop around it: winui\WsmManagerWinUI.exe --page <name> --screenshot <file.png> (scripts/smoke-winui.ps1).
        HWND h = wsm::runtime::find_manager_window();
        if (!h) { std::cerr << "WSM window not found\n"; return 1; }
        ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); Sleep(500);
        RECT r{}; GetWindowRect(h, &r);
        int w = r.right - r.left, hh = r.bottom - r.top;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, hh);
        SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, hh, screen, r.left, r.top, SRCCOPY);
        BITMAPINFOHEADER bi{sizeof(bi), w, -hh, 1, 24, BI_RGB};
        int stride = ((w * 3 + 3) & ~3);
        std::vector<char> px(static_cast<size_t>(stride) * hh);
        GetDIBits(mem, bmp, 0, hh, px.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
        BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(sizeof(fh) + sizeof(bi) + px.size()), 0, 0, sizeof(fh) + sizeof(bi)};
        std::ofstream f(argv[2], std::ios::binary);
        f.write(reinterpret_cast<char*>(&fh), sizeof(fh)); f.write(reinterpret_cast<char*>(&bi), sizeof(bi)); f.write(px.data(), px.size());
        DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
        std::cout << w << "x" << hh << "\n";
        return 0;
    }

    if (cmd == "qmp" && argc >= 3) {
        // Dev aid: sends each argument as one raw QMP command on the runtime's socket.
        wsm::core::QmpUnixClient qmp;
        int rc = 0;
        for (int i = 2; i < argc; ++i) {
            std::string resp;
            bool ok = qmp.execute(argv[i], resp, 5000);
            std::cout << resp << "\n";
            if (!ok) rc = 1;
            Sleep(60);
        }
        return rc;
    }

    if (cmd == "qmp-reset-hold" && argc >= 4) {
        // Resets the runtime and keeps a key combination pressed through firmware start, e.g.
        // "meta_l+r" for OpenCore's Recovery hotkey. Usage: wsm qmp-reset-hold <combo> <seconds>
        wsm::core::QmpUnixClient qmp;
        std::string resp;
        std::string keys;
        std::string combo = argv[2];
        size_t start = 0;
        while (start <= combo.size()) {
            size_t plus = combo.find('+', start);
            std::string k = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
            keys += std::string(keys.empty() ? "" : ",") + "{\"type\":\"qcode\",\"data\":\"" + k + "\"}";
            if (plus == std::string::npos) break;
            start = plus + 1;
        }
        qmp.execute("{\"execute\":\"system_reset\"}", resp);
        DWORD until = GetTickCount() + static_cast<DWORD>(atof(argv[3]) * 1000);
        int sent = 0;
        while (GetTickCount() < until) {
            qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[" + keys + "],\"hold-time\":250}}", resp, 1500);
            ++sent;
        }
        std::cout << "reset, held " << combo << " (" << sent << " presses)\n";
        return 0;
    }

    if (cmd == "relink-shortcuts") {
        // Re-creates every installed app's Start menu and Desktop shortcuts (used after upgrades).
        wsm::runtime::AppRegistry reg;
        reg.load();
        for (const auto& a : reg.list()) {
            wsm::runtime::remove_app_shortcuts(a.name, a.id);
            std::string ico = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + a.id + ".ico";
            if (!std::filesystem::exists(ico) && !a.icon_path.empty()) wsm::runtime::convert_icns_to_ico(a.icon_path, ico);
            std::string lnk;
            bool ok = wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, ico, lnk);
            std::cout << (ok ? "linked  " : "FAILED  ") << a.name << "  " << lnk << "\n";
        }
        std::error_code ec;
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) {
            std::filesystem::path old = std::filesystem::path(p) / L"WSM Apps";
            if (std::filesystem::is_empty(old, ec)) std::filesystem::remove(old, ec);
        }
        CoTaskMemFree(p);
        return 0;
    }

    if (cmd == "hide-runtime-windows") {
        // The macOS runtime must never be visible to the user: hide any window owned by QEMU.
        std::vector<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe)) {
            do { if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID); }
            while (Process32NextW(snap, &pe));
        }
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        struct Ctx { std::vector<DWORD>* pids; int n; } ctx{&pids, 0};
        EnumWindows([](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
            // Hiding the window stalls reims-vgpu's presenter (no swapchain -> the guest display stops).
            // Instead keep it shown but off-screen, out of the taskbar and Alt+Tab, and click-through.
            for (DWORD p : *c->pids) if (p == pid) {
                wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
                if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
                LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
                SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
                RECT r{}; GetWindowRect(h, &r);
                SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
                c->n++;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        std::cout << "Hidden " << ctx.n << " runtime window(s) across " << pids.size() << " runtime process(es).\n";
        return 0;
    }

    if (cmd == "snapshot" || cmd == "snapshots") {
        const std::string sub = argc >= 3 ? argv[2] : "list";
        std::string name, notes, id, dest_dir; bool shutdown = false, no_safety = false, no_compress = false;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--name" && i + 1 < argc) name = argv[++i];
            else if (a == "--notes" && i + 1 < argc) notes = argv[++i];
            else if (a == "--shutdown") shutdown = true;
            else if (a == "--no-safety") no_safety = true;
            else if (a == "--no-compress") no_compress = true;
            else if (a[0] != '-' && id.empty()) id = a;
            else if (a[0] != '-' && dest_dir.empty()) dest_dir = a;
            else { std::cerr << "wsm snapshot: unknown option " << a << "\n"; return 2; }
        }
        const std::string sd = shutdown ? "true" : "false";
        if (sub == "list") {
            std::string out;
            const int code = daemon_call("GET", "/api/snapshots", "", out);
            if (code == 0) { std::cerr << "WSM is not running\n"; return 1; }
            if (code != 200) { std::cerr << out << "\n"; return 1; }
            std::string sp; daemon_call("GET", "/api/snapshots/space", "", sp);
            size_t pos = 0; int n = 0;
            while ((pos = out.find("{\"seq\":", pos)) != std::string::npos) {
                const std::string o = out.substr(pos, out.find('}', pos) - pos + 1);
                pos += 7;
                const auto t = static_cast<time_t>(wsm::runtime::rp::json_uint(o, "created"));
                char d[32] = "?"; tm lt{}; if (localtime_s(&lt, &t) == 0) strftime(d, sizeof(d), "%Y-%m-%d %H:%M", &lt);
                std::cout << "#" << wsm::runtime::rp::json_uint(o, "seq") << "  " << d << "  " << wsm::runtime::rp::json_string(o, "kind") << "  "
                          << wsm::runtime::rp::json_string(o, "name") << "  (+" << human(wsm::runtime::rp::json_uint(o, "grown_bytes")) << ")\n";
                ++n;
            }
            if (!n) std::cout << "No restore points.\n";
            std::cout << "Disk image " << human(wsm::runtime::rp::json_uint(sp, "disk_file_bytes")) << ", free on this drive "
                      << human(wsm::runtime::rp::json_uint(sp, "free_bytes")) << ".\n";
            return 0;
        }
        if (sub == "create") return job_command("/api/snapshots", "{\"action\":\"create\",\"name\":" + jq(name) + ",\"notes\":" + jq(notes) + ",\"shutdown_first\":" + sd + "}", "/api/snapshots");
        if ((sub == "restore" || sub == "delete") && !id.empty()) {
            if (id[0] == '#') id.erase(0, 1);
            return job_command("/api/snapshots", "{\"action\":\"" + sub + "\",\"seq\":" + std::to_string(std::atoi(id.c_str())) + ",\"skip_safety\":" + (no_safety ? "true" : "false") + ",\"shutdown_first\":" + sd + "}", "/api/snapshots");
        }
        if (sub == "export" && !id.empty() && !dest_dir.empty()) {
            if (id[0] == '#') id.erase(0, 1);
            return job_command("/api/snapshots", "{\"action\":\"export\",\"seq\":" + std::to_string(std::atoi(id.c_str())) + ",\"dest\":" + jq(dest_dir) + ",\"compress\":" + (no_compress ? "false" : "true") + ",\"shutdown_first\":" + sd + "}", "/api/snapshots");
        }
        if (sub == "import" && !id.empty()) return job_command("/api/snapshots", "{\"action\":\"import\",\"dir\":" + jq(id) + ",\"label\":" + jq(name) + ",\"shutdown_first\":" + sd + "}", "/api/snapshots");
        std::cerr << "usage: wsm snapshot list | create [--name N] [--notes T] | restore <id> | delete <id>   (--shutdown stops the Mac first)\n"
                  << "       wsm snapshot export <id> <folder> [--no-compress]   save a restore point to a USB drive or network share\n"
                  << "       wsm snapshot import <backup folder> [--name N]      make a new Mac from a backup (switch to it with `wsm vm activate`)\n";
        return 2;
    }

    if (cmd == "clone" && argc >= 3) {
        std::string from = "0"; bool compress = true, shutdown = false;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--from" && i + 1 < argc) from = argv[++i];
            else if (a == "--no-compress") compress = false;
            else if (a == "--shutdown") shutdown = true;
            else { std::cerr << "wsm clone: unknown option " << a << "\n"; return 2; }
        }
        return job_command("/api/vm/clone", "{\"label\":" + jq(argv[2]) + ",\"from_seq\":" + std::to_string(std::atoi(from.c_str())) + ",\"compress\":" + (compress ? "true" : "false") +
                                            ",\"shutdown_first\":" + (shutdown ? "true" : "false") + "}", "/api/vms");
    }

    if (cmd == "vms") {
        std::string out;
        if (daemon_call("GET", "/api/vms", "", out) != 200) { std::cerr << "WSM is not running\n"; return 1; }
        size_t pos = 0;
        while ((pos = out.find("{\"dir\":", pos)) != std::string::npos) {
            const std::string o = out.substr(pos, out.find('}', pos) - pos + 1);
            pos += 8;
            std::cout << (o.find("\"active\":true") != std::string::npos ? "* " : "  ") << wsm::runtime::rp::json_string(o, "dir") << "  \"" << wsm::runtime::rp::json_string(o, "label")
                      << "\"  " << human(wsm::runtime::rp::json_uint(o, "disk_bytes")) << "  ssh " << wsm::runtime::rp::json_uint(o, "ssh_port") << "\n";
        }
        return 0;
    }

    if (cmd == "vm" && argc >= 4 && std::string(argv[2]) == "activate") {
        const bool shutdown = argc >= 5 && std::string(argv[4]) == "--shutdown";
        return job_command("/api/vm/activate", "{\"dir\":" + jq(argv[3]) + ",\"shutdown_first\":" + (shutdown ? "true" : "false") + "}", "/api/vms");
    }

    if (cmd == "doctor") {
        auto report = wsm::core::probe_host_system(wsm::core::resolve_wsm_root() + "");
        std::cout << wsm::core::host_report_to_json(report) << "\n";
        return (report.whpx.partition_create_verified && report.primary_gpu.vulkan_supported) ? 0 : 1;
    }

    if (cmd == "vm-cmd") {
        wsm::core::VmManager vm;
        wsm::core::VmConfig cfg;
        std::cout << vm.build_qemu_command(cfg) << "\n";
        return 0;
    }

    if (cmd == "inspect" && argc >= 3) {
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!wsm::runtime::inspect_macos_app(argv[2], info, err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::cout << "Name:       " << info.name << "\n"
                  << "Bundle ID:  " << info.id << "\n"
                  << "Version:    " << info.version << "\n"
                  << "Min macOS:  " << info.min_macos << "\n"
                  << "Arch:       " << wsm::runtime::arch_to_string(info.arch) << "\n"
                  << "ARM64 JIT:  " << (info.requires_arm64_translation ? "required" : "native x86_64") << "\n"
                  << "Executable: " << info.executable_path << "\n";
        return 0;
    }

    if (cmd == "apps") {
        wsm::runtime::AppRegistry reg;
        reg.load();
        std::cout << reg.to_json();
        return 0;
    }

    if (cmd == "import" && argc >= 3) {
        wsm::runtime::AppRegistry reg;
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Import failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) {
            wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        }
        std::string lnk_path;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk_path);
        std::cout << "Imported: " << info.name << " (" << info.id << ") ["
                  << wsm::runtime::arch_to_string(info.arch) << "]\n"
                  << "Start Menu: " << lnk_path << "\n";
        return 0;
    }

    if (cmd == "open" && argc >= 3) {
        // Double-click handler for .dmg / .pkg / .app from Windows Explorer
        wsm::runtime::AppRegistry reg;
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Open failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        std::string lnk;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
        std::cout << "Registered & ready to launch: " << info.name << " (" << info.id << ")\n";
        return 0;
    }

    if (cmd == "register-shell") {
        std::string err;
        if (!wsm::runtime::register_windows_shell_associations(wsm::core::resolve_wsm_root() + "\\build\\native\\bin\\wsm.exe", err)) {
            std::cerr << "Shell registration failed: " << err << "\n";
            return 1;
        }
        std::cout << "Registered Windows Explorer double-click handlers for .dmg, .pkg, and .app (HKCU).\n";
        return 0;
    }

    if (cmd == "qmp-status") {
        wsm::core::QmpUnixClient qmp;
        std::string resp;
        if (!qmp.execute("{\"execute\":\"query-status\"}", resp)) {
            std::cerr << "QMP AF_UNIX query failed: " << resp << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        return 0;
    }

    if (cmd == "qmp-type" && argc >= 3) {
        wsm::core::QmpUnixClient qmp;
        // Send Ctrl+C first to clear any partial bash line
        std::string resp;
        qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"ctrl\"},{\"type\":\"qcode\",\"data\":\"c\"}],\"hold-time\":40}}", resp);
        Sleep(200);
        qmp.type_ascii_text(std::string(argv[2]) + "\n");
        std::cout << "Cleared prompt and typed command into guest via AF_UNIX QMP.\n";
        return 0;
    }

    if (cmd == "qmp-dump" && argc >= 3) {
        wsm::core::QmpUnixClient qmp;
        std::string ppm = wsm::core::resolve_wsm_root() + "\\cache\\tmp\\cli_screendump.ppm";
        std::string err;
        if (!qmp.capture_screendump_ppm(ppm, err)) {
            std::cerr << "QMP screendump failed: " << err << "\n";
            return 1;
        }
        std::vector<uint8_t> bmp;
        if (!wsm::core::ppm_file_to_bmp_bytes(ppm, bmp)) {
            std::cerr << "PPM -> BMP conversion failed\n";
            return 1;
        }
        std::ofstream f(argv[2], std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
        std::cout << "Captured headless setup frame to " << argv[2] << " (" << bmp.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "bench") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "Benchmarking DirectComposition on " << comp.gpu_adapter_name() << " (1920x1080, 120 frames)...\n";
        auto full = comp.benchmark_present(1920, 1080, 120, false);
        auto dirty = comp.benchmark_present(1920, 1080, 120, true);
        std::cout << "  Full-frame 1080p : avg=" << full.avg_us << " us, p50=" << full.p50_us
                  << " us, p99=" << full.p99_us << " us (" << full.fps << " FPS)\n"
                  << "  Dirty-rect 128x64: avg=" << dirty.avg_us << " us, p50=" << dirty.p50_us
                  << " us, p99=" << dirty.p99_us << " us (" << dirty.fps << " FPS)\n";
        comp.stop();
        return 0;
    }

    if (cmd == "compositor-verify") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "DirectComposition initialized on GPU: " << comp.gpu_adapter_name() << "\n";

        wsm::proto::WindowDescriptor desc{};
        desc.window_id = 1001;
        desc.pid = GetCurrentProcessId();
        desc.bounds = {120, 120, 640, 360};
        desc.visible = 1;
        comp.create_or_update_window(desc, "WSM DirectComposition Hardware Surface Check");
        Sleep(150);

        std::vector<uint8_t> pixels(640u * 360u * 4u, 0xFF);
        for (uint32_t y = 0; y < 360; ++y) {
            for (uint32_t x = 0; x < 640; ++x) {
                size_t idx = (y * 640u + x) * 4u;
                pixels[idx + 0] = static_cast<uint8_t>((x * 255) / 640); // B
                pixels[idx + 1] = static_cast<uint8_t>((y * 255) / 360); // G
                pixels[idx + 2] = 48;                                    // R
                pixels[idx + 3] = 255;                                   // A
            }
        }
        bool presented = comp.present_bgra_frame(1001, 640, 360, 640 * 4, pixels.data());
        auto wins = comp.list_windows();
        std::cout << "Presented hardware frame: " << (presented ? "OK" : "FAIL")
                  << " | Active windows: " << wins.size() << "\n";
        Sleep(250);
        comp.destroy_window(1001);
        Sleep(100);
        comp.stop();
        return presented ? 0 : 1;
    }

    if (cmd == "audio-verify") {
        wsm::services::WasapiAudioBridge audio;
        if (!audio.initialize(48000, 2)) {
            std::cerr << "WASAPI initialization failed.\n";
            return 1;
        }
        std::cout << "WASAPI initialized on endpoint: " << audio.device_name() << "\n";
        std::vector<float> silence(480 * 2, 0.0f);
        bool ok = audio.write_float_pcm(silence.data(), 480);
        std::cout << "PCM buffer submission: " << (ok ? "OK" : "FAIL") << "\n";
        audio.shutdown();
        return ok ? 0 : 1;
    }

    print_usage();
    return 1;
}
