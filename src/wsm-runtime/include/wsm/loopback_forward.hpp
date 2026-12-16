#pragma once
// Auto-forwarding of the Mac's loopback-only listeners to this PC (docs/networking.md, "Loopback ports").
// Dev tools on the Mac (eas login, vite, OAuth callbacks) listen on 127.0.0.1 or [::1] only, so QEMU's
// NAT forwards (which reach the Mac's 10.0.2.15 address) can never see them. The Mac pushes them (wsm_netwatch) and
// the daemon opens `ssh -L` tunnels for them. This header is the pure part: parsing and rules, no I/O.
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace wsm::runtime::loopback {

struct Listener {
    int port = 0;
    bool v6 = false;              // true: bound to [::1] only; false: 127.0.0.1
    bool operator<(const Listener& o) const { return port != o.port ? port < o.port : v6 < o.v6; }
};

// Parses `lsof -nP -iTCP -sTCP:LISTEN -Fn` output ("n127.0.0.1:4180", "n[::1]:49706", "n*:22").
// Only loopback-bound listeners are returned; one entry per port (IPv4 wins when both are bound).
inline std::vector<Listener> parse_lsof(const std::string& text) {
    std::vector<Listener> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(pos, e - pos);
        pos = e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() < 4 || line[0] != 'n') continue;
        line.erase(0, 1);
        const size_t colon = line.rfind(':');
        if (colon == std::string::npos) continue;
        const std::string host = line.substr(0, colon);
        const std::string ps = line.substr(colon + 1);
        if (ps.empty() || !std::all_of(ps.begin(), ps.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) continue;
        const int port = std::atoi(ps.c_str());
        if (port <= 0 || port > 65535) continue;
        Listener l; l.port = port;
        if (host == "127.0.0.1") l.v6 = false;
        else if (host == "[::1]") l.v6 = true;
        else continue;                                    // wildcard/LAN listeners are NAT forward business
        auto same = std::find_if(out.begin(), out.end(), [&](const Listener& x) { return x.port == port; });
        if (same == out.end()) out.push_back(l);
        else if (!l.v6) same->v6 = false;
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Ports we never tunnel: privileged, WSM's own, or the Mac's own SSH.
inline bool port_allowed(int port, int ssh_port) {
    if (port < 1024) return false;
    if (port == ssh_port) return false;
    static const int own[] = {4445, 5900, 5901, 17421, 17422, 17423};
    return std::find(std::begin(own), std::end(own), port) == std::end(own);
}

// A wildcard (all-address) listener the Mac helper reports as scope "any": tunnel it like a loopback one, except for
// macOS's own network services (AirPlay, Sharing, Bonjour, Screen Sharing...), which nobody opens from the PC.
inline bool wildcard_allowed(const std::string& proc) {
    static const char* const system[] = {"ControlCenter", "rapportd", "sharingd", "identityservicesd", "mDNSResponder", "launchd",
        "remotepairingd", "remoted", "netbiosd", "smbd", "screensharingd", "ARDAgent", "sshd", "sshd-session", "AirPlayXPCHelper",
        "wsm_netwatch", "wsmg", "wsm-agent", "wsm-memd", "wsm_memd", "rpcbind", "cupsd", "apsd"};
    if (proc.empty() || proc == "?") return false;
    for (const char* n : system) if (proc == n) return false;
    return proc.rfind("wsm", 0) != 0;
}

// "http://[::1]:49626/auth/callback?code=..." (also localhost, 127.0.0.1 and the Mac's NAT address 10.0.2.15,
// which is what a browser shows when the redirect came from inside the Mac).
struct CallbackUrl {
    int port = 0;
    std::string path_query;       // starts with '/'
};
inline bool parse_callback_url(const std::string& url, CallbackUrl& out, std::string& err) {
    std::string u = url;
    while (!u.empty() && std::isspace(static_cast<unsigned char>(u.back()))) u.pop_back();
    while (!u.empty() && std::isspace(static_cast<unsigned char>(u.front()))) u.erase(0, 1);
    if (u.rfind("http://", 0) != 0) { err = "Give an http:// address (the one the browser could not open)."; return false; }
    u.erase(0, 7);
    const size_t slash = u.find('/');
    const std::string hostport = u.substr(0, slash);
    out.path_query = slash == std::string::npos ? "/" : u.substr(slash);
    const size_t colon = hostport.rfind(':');
    if (colon == std::string::npos) { err = "That address has no port."; return false; }
    std::string host = hostport.substr(0, colon);
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (host != "localhost" && host != "127.0.0.1" && host != "[::1]" && host != "10.0.2.15") {
        err = "Only addresses on this PC or the Mac (localhost, 127.0.0.1, [::1], 10.0.2.15) can be replayed.";
        return false;
    }
    const std::string ps = hostport.substr(colon + 1);
    if (ps.empty() || !std::all_of(ps.begin(), ps.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) { err = "That port isn't a number."; return false; }
    out.port = std::atoi(ps.c_str());
    if (out.port < 1 || out.port > 65535) { err = "That port is out of range."; return false; }
    for (unsigned char c : out.path_query)               // it goes into a shell word: only URL characters
        if (!(std::isalnum(c) || std::string("/?&=%-_.~:+,;@!*#").find(static_cast<char>(c)) != std::string::npos)) {
            err = "That address has characters WSM won't send to the Mac."; return false;
        }
    return true;
}

} // namespace wsm::runtime::loopback
