#pragma once
// Daemon side of Settings > Network (docs/networking.md): adapters, mode, port forwards, the
// wsm-netbridge process and the connection test. Pure rules live in net_config.hpp.
#include "wsm/net_config.hpp"
#include "wsm/runtime_host.hpp"

#include <functional>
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

    std::string root_, cfg_path_, status_path_;
    RuntimeHost& runtime_;
    GuestExec exec_;
    mutable std::mutex mu_;
    void* bridge_proc_ = nullptr;           // HANDLE
    std::string guest_cache_;
    unsigned long long guest_cache_at_ = 0;
};

} // namespace wsm::runtime
