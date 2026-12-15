#include "wsm/network_service.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

std::string read_text(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}
std::string esc(const std::string& s) { return net::json_escape(s); }
std::string wide_to_utf8(const wchar_t* w) {
    if (!w) return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 1 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
std::string mac_text(const BYTE* p, ULONG n) {
    if (n != 6) return "";
    char b[18]; std::snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", p[0], p[1], p[2], p[3], p[4], p[5]);
    return b;
}
std::string self_dir() {
    wchar_t p[MAX_PATH]{};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return fs::path(p).parent_path().string();
}
// "key=value" lines -> value of key
std::string kv(const std::string& text, const std::string& key) {
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return "";
}
bool safe_token(const std::string& s) {      // values we put into shell text
    for (char c : s) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == ':' || c == '-')) return false;
    return true;
}

} // namespace

NetworkService::NetworkService(std::string root, RuntimeHost& runtime, GuestExec exec)
    : root_(std::move(root)), runtime_(runtime), exec_(std::move(exec)) {
    cfg_path_ = root_ + "\\runtime\\config\\network.json";
    status_path_ = root_ + "\\runtime\\config\\network-bridge-status.json";
}

bool NetworkService::npcap_installed() {
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    return GetFileAttributesW((std::wstring(sys) + L"\\Npcap\\wpcap.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::vector<net::Adapter> NetworkService::adapters() const {
    std::vector<net::Adapter> out;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG size = 0;
    GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &size);
    std::string buf(size, '\0');
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size) != NO_ERROR) return out;
    for (auto* a = list; a; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->PhysicalAddressLength != 6) continue;
        net::Adapter x;
        x.id = a->AdapterName ? a->AdapterName : "";
        x.name = wide_to_utf8(a->FriendlyName);
        x.description = wide_to_utf8(a->Description);
        x.mac = mac_text(a->PhysicalAddress, a->PhysicalAddressLength);
        x.up = a->OperStatus == IfOperStatusUp;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                char ip[32]{}; inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, ip, sizeof ip);
                x.ipv4 = ip; break;
            }
        }
        for (auto* g = a->FirstGatewayAddress; g; g = g->Next) {
            if (g->Address.lpSockaddr && g->Address.lpSockaddr->sa_family == AF_INET) {
                char ip[32]{}; inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(g->Address.lpSockaddr)->sin_addr, ip, sizeof ip);
                x.gateway = ip; break;
            }
        }
        net::classify_adapter(x, a->IfType);
        out.push_back(std::move(x));
    }
    return out;
}

net::Config NetworkService::load() const { return net::from_json(read_text(cfg_path_), ssh_port()); }
void NetworkService::save(const net::Config& c) const {
    std::error_code ec; fs::create_directories(fs::path(cfg_path_).parent_path(), ec);
    std::ofstream(cfg_path_, std::ios::trunc) << net::to_json(c) << "\n";
}

std::string NetworkService::nat_mac() const {
    const std::string t = read_text(runtime_.vm_dir() + "\\vm.toml");
    const auto p = t.find("mac = \"");
    if (p == std::string::npos) return "";
    return t.substr(p + 7, 17);
}
int NetworkService::ssh_port() const {
    const std::string t = read_text(runtime_.vm_dir() + "\\vm.toml");
    const auto p = t.find("ssh_port");
    if (p == std::string::npos) return 2222;
    const auto e = t.find('=', p);
    const int v = e == std::string::npos ? 0 : std::atoi(t.c_str() + e + 1);
    return v > 0 && v < 65536 ? v : 2222;
}

// ---------------------------------------------------------------- start / stop hooks
std::string NetworkService::lan_args() {
    std::lock_guard<std::mutex> l(mu_);
    net::Config c = load();
    const auto ads = adapters();
    const net::Mode eff = net::effective_mode(c, ads, npcap_installed());
    net::on_vm_started(c, eff);
    save(c);
    net::Config use = c; use.mode = eff;
    return net::lan_card_args(use, nat_mac());
}

void NetworkService::after_start() {
    std::thread([this] {
        // QEMU's monitor needs a moment after reims-ctl returns.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        std::lock_guard<std::mutex> l(mu_);
        const net::Config c = load();
        for (const auto& f : c.forwards) {
            std::string reply, msg;
            if (!runtime_.qmp(net::qmp_hostfwd_add(f), reply, 4000) || !net::hmp_ok(reply, &msg))
                std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app) << "port forward " << net::hostfwd_rule(f) << " not applied: " << msg << "\n";
        }
        if (c.applied == "bridged") start_bridge(c, adapters());
        else stop_bridge();
    }).detach();
}

void NetworkService::stopped() {
    std::lock_guard<std::mutex> l(mu_);
    stop_bridge();
    net::Config c = load();
    if (!c.applied.empty()) { net::on_vm_stopped(c); save(c); }
}

void NetworkService::stop_bridge() {
    if (bridge_proc_) { TerminateProcess(static_cast<HANDLE>(bridge_proc_), 0); CloseHandle(static_cast<HANDLE>(bridge_proc_)); bridge_proc_ = nullptr; }
}

void NetworkService::start_bridge(const net::Config& c, const std::vector<net::Adapter>& ads) {
    stop_bridge();
    const net::Adapter* a = nullptr;
    for (const auto& x : ads) if (x.id == c.adapter_id) a = &x;
    const std::string exe = self_dir() + "\\wsm-netbridge.exe";
    if (!a || !fs::exists(exe)) return;
    std::string cmd = "\"" + exe + "\" --adapter " + a->id + " --guest-mac " + net::lan_mac_for(nat_mac()) +
                      " --listen " + std::to_string(c.bridge_port) + " --qemu " + std::to_string(c.qemu_port) +
                      " --status \"" + status_path_ + "\" --parent " + std::to_string(GetCurrentProcessId()) +
                      " --qemu-pid " + std::to_string(runtime_.status().pid) + (a->bridge == net::Bridge::MacNat ? " --wifi" : "");
    STARTUPINFOA si{}; si.cb = sizeof si; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::ofstream(status_path_, std::ios::trunc) << "{\"running\":false,\"starting\":true}";
    if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        bridge_proc_ = pi.hProcess;
    }
}

std::string NetworkService::bridge_status_text() const {
    std::string t = read_text(status_path_);
    return t.empty() ? "{\"running\":false}" : t;
}

// ---------------------------------------------------------------- settings
bool NetworkService::set_mode(const std::string& mode, const std::string& adapter_id, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    net::Mode m;
    if (!net::parse_mode(mode, m)) { err = "Unknown mode."; return false; }
    net::Config c = load();
    const auto ads = adapters();
    std::string name, id = adapter_id;
    for (const auto& a : ads) if (net::lower(a.id) == net::lower(id) || (!id.empty() && net::lower(a.name) == net::lower(id))) { id = a.id; name = a.name; }
    const bool running = runtime_.status().pid != 0;
    const auto t = net::set_mode(c, m, id, name, ads, npcap_installed(), running);
    if (!t.ok) { err = t.error; return false; }
    save(c);
    return true;
}

bool NetworkService::add_forward(const net::Forward& f, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    net::Config c = load();
    err = net::validate_forward(f, c.forwards, ssh_port());
    if (!err.empty()) return false;
    if (c.forwards.size() >= 64) { err = "That's enough forwards (64)."; return false; }
    if (runtime_.status().pid) {
        std::string reply, msg;
        if (!runtime_.qmp(net::qmp_hostfwd_add(f), reply, 4000)) { err = "The macOS runtime didn't answer. Try again in a moment."; return false; }
        if (!net::hmp_ok(reply, &msg)) {
            err = "Couldn't open that port on this PC. Another program may be using it.";
            return false;
        }
    }
    c.forwards.push_back(f);
    save(c);
    return true;
}

bool NetworkService::remove_forward(const std::string& proto, int host_port, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    net::Config c = load();
    auto it = std::find_if(c.forwards.begin(), c.forwards.end(), [&](const net::Forward& f) { return f.proto == proto && f.host_port == host_port; });
    if (it == c.forwards.end()) { err = "No such forward."; return false; }
    if (runtime_.status().pid) {
        std::string reply, msg;
        runtime_.qmp(net::qmp_hostfwd_remove(*it), reply, 4000);     // gone already is fine: it's removed from the list either way
    }
    c.forwards.erase(it);
    save(c);
    return true;
}

// ---------------------------------------------------------------- status
std::string NetworkService::guest_info_json() {
    // en0 = the NAT card, en1 = the LAN card when the Mac started in bridged mode.
    const unsigned long long now = GetTickCount64();
    if (!guest_cache_.empty() && now - guest_cache_at_ < 4000) return guest_cache_;
    std::string out = "null";
    if (exec_ && runtime_.status().state == RtState::Running) {
        std::string text;
        const std::string cmd =
            "for i in en0 en1; do echo \"$i=$(ipconfig getifaddr $i 2>/dev/null) $(ifconfig $i 2>/dev/null | awk '/ether/{print $2; exit}') $(ifconfig $i 2>/dev/null | awk '/status:/{print $2; exit}')\"; done; "
            "echo \"gw=$(route -n get default 2>/dev/null | awk '/gateway:/{print $2} /interface:/{print $2}' | tr '\\n' ' ')\"; "
            "echo \"dns=$(scutil --dns 2>/dev/null | awk '/nameserver\\[0\\]/{print $3; exit}')\"; echo \"host=$(scutil --get LocalHostName 2>/dev/null)\"";
        if (exec_(cmd, &text, 6000) == 0) {
            auto card = [&](const char* name) {
                std::istringstream v(kv(text, name));
                std::string ip, mac, st; v >> ip >> mac >> st;
                return "{\"ip\":\"" + esc(ip) + "\",\"mac\":\"" + esc(mac) + "\",\"up\":" + (st == "active" ? "true" : "false") + "}";
            };
            std::istringstream g(kv(text, "gw")); std::string gw, gif; g >> gw >> gif;
            out = "{\"nat\":" + card("en0") + ",\"lan\":" + card("en1") + ",\"gateway\":\"" + esc(gw) + "\",\"gateway_if\":\"" + esc(gif) +
                  "\",\"dns\":\"" + esc(kv(text, "dns")) + "\",\"hostname\":\"" + esc(kv(text, "host")) + "\"}";
        }
    }
    guest_cache_ = out; guest_cache_at_ = now;
    return out;
}

std::string NetworkService::status_json() {
    net::Config c;
    std::vector<net::Adapter> ads;
    bool npcap;
    {
        std::lock_guard<std::mutex> l(mu_);
        c = load();
        ads = adapters();
        npcap = npcap_installed();
    }
    const auto rt = runtime_.status();
    const bool running = rt.pid != 0;
    net::Check why{};
    const net::Mode eff = net::effective_mode(c, ads, npcap, &why);
    std::ostringstream o;
    o << "{\"ok\":true,\"mode\":\"" << net::mode_name(c.mode) << "\",\"effective\":\"" << net::mode_name(eff) << "\",\"applied\":\"" << c.applied
      << "\",\"restart_pending\":" << (net::restart_pending(c, eff, running) ? "true" : "false")
      << ",\"running\":" << (running ? "true" : "false")
      << ",\"npcap\":" << (npcap ? "true" : "false")
      << ",\"problem\":\"" << esc(net::check_message(why)) << "\""
      << ",\"adapter\":\"" << esc(c.adapter_id) << "\",\"ssh_port\":" << ssh_port() << ",\"nat_mac\":\"" << esc(nat_mac()) << "\",\"lan_mac\":\"" << esc(net::lan_mac_for(nat_mac())) << "\""
      << ",\"adapters\":[";
    for (size_t i = 0; i < ads.size(); ++i) {
        const auto& a = ads[i];
        o << (i ? "," : "") << "{\"id\":\"" << esc(a.id) << "\",\"name\":\"" << esc(a.name) << "\",\"description\":\"" << esc(a.description)
          << "\",\"kind\":\"" << net::kind_name(a.kind) << "\",\"bridge\":\"" << net::bridge_name(a.bridge) << "\",\"up\":" << (a.up ? "true" : "false")
          << ",\"ipv4\":\"" << esc(a.ipv4) << "\",\"gateway\":\"" << esc(a.gateway) << "\",\"mac\":\"" << esc(a.mac) << "\",\"note\":\"" << esc(a.note) << "\"}";
    }
    o << "],\"forwards\":[";
    for (size_t i = 0; i < c.forwards.size(); ++i) {
        const auto& f = c.forwards[i];
        o << (i ? "," : "") << "{\"proto\":\"" << f.proto << "\",\"bind\":\"" << f.bind << "\",\"host\":" << f.host_port << ",\"guest\":" << f.guest_port << ",\"label\":\"" << esc(f.label) << "\"}";
    }
    o << "],\"bridge\":" << bridge_status_text() << ",\"guest\":";
    { std::lock_guard<std::mutex> l(mu_); o << guest_info_json(); }
    o << "}";
    return o.str();
}

std::string NetworkService::test_json() {
    if (!exec_ || runtime_.status().state != RtState::Running)
        return "{\"ok\":false,\"error\":\"The Mac isn't running. Start it first.\"}";
    net::Config c = load();
    // Everything runs inside the Mac, over the SSH alias WSM manages; nothing is changed there.
    std::string gwscript = "gw=$(route -n get default 2>/dev/null | awk '/gateway:/{print $2}'); ";
    const std::string cmd = gwscript +
        "echo \"gateway=$gw\"; "
        "if [ -n \"$gw\" ] && ping -c1 -t3 \"$gw\" >/dev/null 2>&1; then echo ping_gateway=ok; else echo ping_gateway=fail; fi; "
        "if ping -c1 -t3 1.1.1.1 >/dev/null 2>&1; then echo ping_internet=ok; else echo ping_internet=fail; fi; "
        "if dscacheutil -q host -a name example.com 2>/dev/null | grep -q ip_address; then echo dns=ok; else echo dns=fail; fi; "
        "echo \"http=$(curl -sS -m 8 -o /dev/null -w '%{http_code}' https://example.com 2>/dev/null)\"; "
        "echo \"lan_ip=$(ipconfig getifaddr en1 2>/dev/null)\"";
    std::string text;
    if (exec_(cmd, &text, 30000) != 0 && text.empty()) return "{\"ok\":false,\"error\":\"Couldn't reach the Mac over SSH.\"}";
    auto b = [&](const char* k) { return kv(text, k) == "ok"; };
    const std::string http = kv(text, "http");
    const bool http_ok = http.size() == 3 && http[0] == '2';
    std::ostringstream o;
    o << "{\"ok\":true,\"gateway\":\"" << esc(kv(text, "gateway")) << "\",\"checks\":["
      << "{\"id\":\"gateway\",\"label\":\"Reach the router\",\"ok\":" << (b("ping_gateway") ? "true" : "false") << "},"
      << "{\"id\":\"internet\",\"label\":\"Reach the internet (1.1.1.1)\",\"ok\":" << (b("ping_internet") ? "true" : "false") << "},"
      << "{\"id\":\"dns\",\"label\":\"Look up a name (example.com)\",\"ok\":" << (b("dns") ? "true" : "false") << "},"
      << "{\"id\":\"http\",\"label\":\"Open a web page (HTTPS)\",\"ok\":" << (http_ok ? "true" : "false") << ",\"detail\":\"" << esc(http) << "\"}"
      << "],\"lan_ip\":\"" << esc(kv(text, "lan_ip")) << "\",\"mode\":\"" << net::mode_name(c.mode) << "\"}";
    return o.str();
}

} // namespace wsm::runtime
