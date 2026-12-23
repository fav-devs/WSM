#include "wsm/event_log.hpp"
#include "wsm/network_service.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/loopback_forward.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"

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
    // A Mac that was already running when the daemon (re)started never triggers after_start: attach to it here.
    std::thread([this] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (!lb_active_ && runtime_.status().state == RtState::Running) start_loopback_watch();
        }
    }).detach();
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
                wsm::core::LogTo(root_, "runtime.log") << "port forward " << net::hostfwd_rule(f) << " not applied: " << msg << "\n";
        }
        if (c.applied == "bridged") start_bridge(c, adapters());
        else stop_bridge();
        start_loopback_watch();
    }).detach();
}

void NetworkService::stopped() {
    stop_loopback_watch();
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

// ---------------------------------------------------------------- loopback tunnels
// The Mac's loopback-only listeners are invisible to QEMU's NAT forwards. The Mac pushes them (wsm_netwatch) and the daemon opens
// `ssh -L 127.0.0.1:P:<loopback>:P` for each new one. Off when runtime\config\network-loopback-off exists.
namespace {
// True when something on this PC already listens on the port on ANY address (0.0.0.0, a LAN or tailnet IP, 127.0.0.1).
// A tunnel bound to 127.0.0.1 would win over a wildcard listener for "localhost:<port>" and hide that program (found with T3 Code,
// which listens on 0.0.0.0:3773 here and in the Mac).
bool host_listens_on(int port) {
    ULONG size = 0;
    GetTcpTable(nullptr, &size, FALSE);
    std::vector<char> buf(size + 4096);
    auto* t = reinterpret_cast<MIB_TCPTABLE*>(buf.data());
    size = static_cast<ULONG>(buf.size());
    if (GetTcpTable(t, &size, FALSE) != NO_ERROR) return false;
    for (DWORD i = 0; i < t->dwNumEntries; ++i)
        if (t->table[i].dwState == MIB_TCP_STATE_LISTEN && ntohs(static_cast<u_short>(t->table[i].dwLocalPort)) == port) return true;
    return false;
}
bool can_bind_local(int port, std::string& why) {
    if (host_listens_on(port)) { why = "This PC already has a program listening on this port (any address), so the Mac's one is not tunnelled; it would hide it. Reach the Mac's with \"wsm net replay\" or change one port."; return false; }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return true;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(port)); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    const bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    const int e = ok ? 0 : WSAGetLastError();
    closesocket(s);
    if (ok) return true;
    why = e == WSAEACCES ? "Windows reserves this port number (excluded port range), so nothing on this PC can listen on it. "
                           "Use \"wsm net replay <url>\" to deliver a redirect to it from inside the Mac."
                         : "Another program on this PC is already using this port.";
    return false;
}
} // namespace

// ssh tunnels outlive a killed daemon; remember their pids so the next daemon can end them before opening its own.
static void kill_stale_tunnels(const std::string& list_path) {
    std::ifstream in(list_path);
    for (unsigned long pid; in >> pid;) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (!h) continue;
        char img[MAX_PATH]{}; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameA(h, 0, img, &n)) {
            std::string s(img, n);
            for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (s.size() >= 7 && s.compare(s.size() - 7, 7, "ssh.exe") == 0) TerminateProcess(h, 0);
        }
        CloseHandle(h);
    }
    std::ofstream(list_path, std::ios::trunc);
}

void NetworkService::stop_loopback_watch() {
    ++lb_gen_;
    lb_active_ = false;
    std::lock_guard<std::mutex> l(lb_mu_);
    if (nw_proc_) { TerminateProcess(static_cast<HANDLE>(nw_proc_), 0); }         // the reader thread sees EOF and ends
    for (auto& [p, t] : tunnels_) if (t.proc) { TerminateProcess(static_cast<HANDLE>(t.proc), 0); CloseHandle(static_cast<HANDLE>(t.proc)); }
    const bool had = !tunnels_.empty();
    tunnels_.clear();
    if (had && lb_changed_) lb_changed_();
}

// Open (or leave open) the tunnel for one loopback listener. lb_mu_ held.
void NetworkService::open_tunnel(int port, bool v6) {
    const std::string key = ssh_private_key_path(root_);
    auto it = tunnels_.find(port);
    if (it != tunnels_.end()) {
        const bool dead = it->second.proc && WaitForSingleObject(static_cast<HANDLE>(it->second.proc), 0) == WAIT_OBJECT_0;
        if (!dead && it->second.v6 == v6) return;
        if (it->second.proc) { TerminateProcess(static_cast<HANDLE>(it->second.proc), 0); CloseHandle(static_cast<HANDLE>(it->second.proc)); }
        tunnels_.erase(it);
    }
    if (tunnels_.size() >= 24 || key.empty()) return;
    Tunnel t; t.v6 = v6;
    std::string why;
    if (!can_bind_local(port, why)) { t.state = "blocked"; t.note = why; tunnels_[port] = t; if (lb_changed_) lb_changed_(); return; }
    const std::string cmd = ssh_tool_command("ssh") + " -N -T -i \"" + key + "\" -p " + std::to_string(ssh_port()) +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ExitOnForwardFailure=yes -o ServerAliveInterval=20 -L 127.0.0.1:" + std::to_string(port) + ":" +
        (v6 ? "[::1]" : "127.0.0.1") + ":" + std::to_string(port) + " wsm@127.0.0.1";
    STARTUPINFOA si{}; si.cb = sizeof si; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end()); line.push_back(0);
    if (create_owned_process_a(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        std::ofstream(root_ + "\\runtime\\config\\loopback-tunnels.txt", std::ios::app) << pi.dwProcessId << "\n";
        t.proc = pi.hProcess; t.state = "open";
        t.note = std::string("localhost:") + std::to_string(port) + " on this PC reaches the Mac's " + (v6 ? "[::1]" : "127.0.0.1") + ":" + std::to_string(port);
    } else { t.state = "blocked"; t.note = "Couldn't start the tunnel (ssh is missing)."; }
    tunnels_[port] = t;
    if (lb_changed_) lb_changed_();
}

void NetworkService::close_tunnel(int port) {
    auto it = tunnels_.find(port);
    if (it == tunnels_.end()) return;
    if (it->second.proc) { TerminateProcess(static_cast<HANDLE>(it->second.proc), 0); CloseHandle(static_cast<HANDLE>(it->second.proc)); }
    tunnels_.erase(it);
    if (lb_changed_) lb_changed_();
}

// Push, not poll: `sudo -n ~/bin/wsm_netwatch` (src/wsm-guest-agent/wsm_netwatch.m) runs on the Mac over one SSH connection
// and prints LISTEN/UNLISTEN lines as the kernel reports sockets; this thread only reads that stream. When the connection
// drops (the Mac restarted, the helper is missing) it is reopened after a pause, and a missing helper falls back to one
// `lsof` listing per connection attempt.
void NetworkService::start_loopback_watch() {
    if (!exec_ || fs::exists(root_ + "\\runtime\\config\\network-loopback-off")) return;
    // after_start() and the constructor's poll can both get here for the same boot. A second watcher would orphan the first one's
    // ssh (blocked in ReadFile, its handle no longer in nw_proc_, so stop_loopback_watch() can't end it): one watcher at a time.
    bool idle = false;
    if (!lb_active_.compare_exchange_strong(idle, true)) return;
    const unsigned gen = ++lb_gen_;
    static std::once_flag stale_once;
    std::call_once(stale_once, [&] { kill_stale_tunnels(root_ + "\\runtime\\config\\loopback-tunnels.txt"); Sleep(300); });
    std::thread([this, gen] {
        struct Done { NetworkService* s; unsigned g; ~Done() { if (s->lb_gen_ == g) s->lb_active_ = false; } } done{this, gen};
        WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
        const int ssh = ssh_port();
        auto alive = [&] { return lb_gen_ == gen && runtime_.status().state == RtState::Running; };
        while (alive()) {
            const std::string key = ssh_private_key_path(root_);
            bool got_ready = false;
            if (!key.empty()) {
                SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
                HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
                if (CreatePipe(&in_r, &in_w, &sa, 0) && CreatePipe(&out_r, &out_w, &sa, 0)) {
                    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
                    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
                    const std::string cmd = ssh_tool_command("ssh") + " -T -i \"" + key + "\" -p " + std::to_string(ssh) +
                        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
                        " -o ConnectTimeout=8 -o ServerAliveInterval=15 wsm@127.0.0.1 \"~/bin/wsmg netwatch 2>/dev/null || sudo -n ~/bin/wsm_netwatch\"";
                    STARTUPINFOA si{}; si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
                    si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = out_w;
                    PROCESS_INFORMATION pi{};
                    std::vector<char> line(cmd.begin(), cmd.end()); line.push_back(0);
                    const BOOL started = create_owned_process_a(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
                    CloseHandle(in_r); in_r = nullptr; CloseHandle(out_w); out_w = nullptr;
                    if (started) {
                        CloseHandle(pi.hThread);
                        { std::lock_guard<std::mutex> l(lb_mu_); nw_proc_ = pi.hProcess; }
                        std::set<int> seen;                 // listeners reported before READY: anything else is stale after a reconnect
                        std::string buf; char chunk[1024]; DWORD n = 0;
                        while (ReadFile(out_r, chunk, sizeof chunk, &n, nullptr) && n) {
                            buf.append(chunk, n);
                            for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                                std::string ln = buf.substr(0, nl);
                                while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
                                std::istringstream w(ln); std::string verb; w >> verb;
                                std::lock_guard<std::mutex> l(lb_mu_);
                                if (lb_gen_ != gen) continue;
                                if (verb == "LISTEN") {
                                    int port = 0, fam = 0, pid = 0; std::string scope, proc; w >> port >> fam >> scope >> pid >> proc;
                                    if ((scope == "lo" || (scope == "any" && loopback::wildcard_allowed(proc))) && loopback::port_allowed(port, ssh)) { open_tunnel(port, fam == 6); if (!got_ready) seen.insert(port); }
                                } else if (verb == "UNLISTEN") {
                                    int port = 0, fam = 0; w >> port >> fam;
                                    const auto it = tunnels_.find(port);
                                    if (it != tunnels_.end() && it->second.v6 == (fam == 6)) close_tunnel(port);
                                } else if (verb == "READY") {
                                    got_ready = true;
                                    for (auto it = tunnels_.begin(); it != tunnels_.end();) { if (!seen.count(it->first)) { const int p = it->first; ++it; close_tunnel(p); } else ++it; }
                                }
                            }
                        }
                        { std::lock_guard<std::mutex> l(lb_mu_); nw_proc_ = nullptr; }
                        TerminateProcess(pi.hProcess, 0); CloseHandle(pi.hProcess);
                    }
                }
                for (HANDLE h : {in_r, in_w, out_r, out_w}) if (h) CloseHandle(h);
            }
            if (!got_ready && alive()) {
                // The helper isn't installed on the Mac (or sudo/NetworkStatistics refused): one listing now, nothing more until we reconnect.
                std::string text;
                if (exec_("lsof -nP -iTCP -sTCP:LISTEN -Fn 2>/dev/null", &text, 8000) == 0) {
                    std::lock_guard<std::mutex> l(lb_mu_);
                    for (const auto& li : loopback::parse_lsof(text)) if (loopback::port_allowed(li.port, ssh)) open_tunnel(li.port, li.v6);
                }
            }
            for (int i = 0; i < (got_ready ? 50 : 600) && alive(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // pause before reconnecting (a missing helper: once a minute)
        }
    }).detach();
}

std::string NetworkService::loopback_json() {
    std::lock_guard<std::mutex> l(lb_mu_);
    std::ostringstream o; o << "[";
    bool first = true;
    for (const auto& [port, t] : tunnels_) {
        o << (first ? "" : ",") << "{\"port\":" << port << ",\"state\":\"" << t.state << "\",\"note\":\"" << esc(t.note) << "\"}";
        first = false;
    }
    o << "]";
    return o.str();
}

bool NetworkService::replay_url(const std::string& url, std::string& message) {
    loopback::CallbackUrl cb;
    if (!loopback::parse_callback_url(url, cb, message)) return false;
    if (!exec_ || runtime_.status().state != RtState::Running) { message = "The Mac isn't running."; return false; }
    // Same request, made from inside the Mac. Listeners bound to IPv6 or IPv4 loopback only both get a try.
    const std::string port = std::to_string(cb.port), pq = cb.path_query;
    const std::string cmd =
        "res=000; for h in '[::1]' 127.0.0.1; do if [ \"$res\" = 000 ]; then res=$(curl -s -m 15 -o /dev/null -w '%{http_code}' \"http://$h:" + port + pq + "\" 2>/dev/null); fi; done; echo \"code=$res\"";
    std::string text;
    if (exec_(cmd, &text, 25000) != 0 && text.empty()) { message = "Couldn't reach the Mac over SSH."; return false; }
    const std::string code = kv(text, "code");
    if (code.empty() || code == "000") { message = "Nothing on the Mac is listening on port " + port + " any more (the sign-in may have timed out; start it again)."; return false; }
    message = "Delivered to the Mac (it answered " + code + ").";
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
    o << "],\"loopback\":" << loopback_json() << ",\"bridge\":" << bridge_status_text() << ",\"guest\":";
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
