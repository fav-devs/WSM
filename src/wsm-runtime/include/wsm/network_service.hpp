#pragma once
// Daemon side of Settings > Network (docs/networking.md): adapters, mode, port forwards, the
// wsm-netbridge process and the connection test. Pure rules live in net_config.hpp.
#include "wsm/net_config.hpp"
#include "wsm/runtime_host.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace wsm::runtime {

class NetworkService {
public:
    // guest_exec: runs a shell command in the Mac over SSH (exit code; output in *out); -1 when unreachable.
    using GuestExec = std::function<int(const std::string& cmd, std::string* out, uint32_t timeout_ms)>;
    NetworkService(std::string wsm_root, RuntimeHost& runtime, GuestExec guest_exec);

    // GET /api/net/status
    std::string status_json();
    // POST /api/net/mode {"mode":"nat|bridged","adapter":"{GUID}"}; saved now, effective at the Mac's next start.
    bool set_mode(const std::string& mode, const std::string& adapter_id, std::string& err);
    // Forwards (NAT card). Applied to the running Mac at once, and again at every start.
    bool add_forward(const net::Forward& f, std::string& err);
    bool remove_forward(const std::string& proto, int host_port, std::string& err);
    // POST /api/net/test
    std::string test_json();
    // POST /api/net/replay {"url":"http://localhost:49626/auth/callback?code=..."}: makes that request from inside the
    // Mac, for browser redirects that were meant for a Mac-local listener but opened on this PC.
    bool replay_url(const std::string& url, std::string& message);
    // Loopback tunnels: JSON array of {"port","state","note"}; included in status_json as "loopback".
    std::string loopback_json();
    // Called (from any thread, lb_mu_ held: keep it short) whenever the tunnel list changes; wsmd pushes it on /api/events.
    void set_loopback_changed(std::function<void()> cb) { lb_changed_ = std::move(cb); }

    // RuntimeHost hooks
    std::string lan_args();         // extra QEMU args for this start (empty = NAT only); records what is applied
    void after_start();             // replay forwards, start wsm-netbridge
    void stopped();                 // the Mac is off: nothing applied any more

    static bool npcap_installed();
    std::vector<net::Adapter> adapters() const;

private:
    net::Config load() const;
    void save(const net::Config& c) const;
    std::string nat_mac() const;
    int ssh_port() const;
    void start_bridge(const net::Config& c, const std::vector<net::Adapter>& ads);
    void stop_bridge();
    std::string guest_info_json();
    std::string bridge_status_text() const;
    void start_loopback_watch();
    void stop_loopback_watch();
    void open_tunnel(int port, bool v6);       // lb_mu_ held
    void close_tunnel(int port);               // lb_mu_ held
    void* nw_proc_ = nullptr;                  // HANDLE of the ssh running wsm_netwatch
    struct Tunnel { void* proc = nullptr; bool v6 = false; std::string state, note; };   // proc: HANDLE
    std::map<int, Tunnel> tunnels_;
    mutable std::mutex lb_mu_;
    std::atomic<unsigned> lb_gen_{0};
    std::atomic<bool> lb_active_{false};
    std::function<void()> lb_changed_;

    std::string root_, cfg_path_, status_path_;
    RuntimeHost& runtime_;
    GuestExec exec_;
    mutable std::mutex mu_;
    void* bridge_proc_ = nullptr;           // HANDLE
    std::string guest_cache_;
    unsigned long long guest_cache_at_ = 0;
};

} // namespace wsm::runtime
