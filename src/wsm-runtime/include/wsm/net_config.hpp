#pragma once
// WSM networking settings: NAT (default) or NAT + a LAN card, port forwards, QEMU arguments.
//
// The Mac always keeps its user-mode NAT card (vm.toml [network], QEMU "net0"): WSM's SSH, agent
// and file sharing run through it, and it needs no administrator rights. "Bridged" adds a second
// card ("lan0", PCI slot 9) wired to wsm-netbridge, which puts it on a real PC adapter, so the Mac
// gets its own address on the LAN. Nothing about the NAT card changes in either mode.
//
// Pure logic (no I/O except load/save helpers): unit-tested in tests/wsm_net_tests.cpp.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime::net {

enum class Mode { Nat, Bridged };
inline const char* mode_name(Mode m) { return m == Mode::Bridged ? "bridged" : "nat"; }
inline bool parse_mode(const std::string& s, Mode& out) {
    if (s == "nat") { out = Mode::Nat; return true; }
    if (s == "bridged") { out = Mode::Bridged; return true; }
    return false;
}

// ---------------------------------------------------------------- port forwards (NAT card)
struct Forward {
    std::string proto = "tcp";   // tcp | udp
    std::string bind = "127.0.0.1";   // 127.0.0.1: this PC only; 0.0.0.0: the whole LAN
    int host_port = 0;
    int guest_port = 0;
    std::string label;
    bool operator==(const Forward& o) const { return proto == o.proto && bind == o.bind && host_port == o.host_port && guest_port == o.guest_port; }
};

inline bool valid_ipv4(const std::string& s) {
    int parts = 0; size_t i = 0;
    while (i <= s.size()) {
        size_t j = i; int v = 0;
        while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) { v = v * 10 + (s[j] - '0'); if (v > 255) return false; ++j; }
        if (j == i || j - i > 3) return false;
        ++parts;
        if (j == s.size()) break;
        if (s[j] != '.') return false;
        i = j + 1;
    }
    return parts == 4;
}

// Ports WSM itself uses on this PC: never offered to a forward.
inline bool reserved_host_port(int port, int ssh_port) {
    return port == ssh_port || port == 17421 /*wsmd*/ || port == 17422 /*webdav*/ || port == 15900 + 15 /*vnc :15*/ || port == 4445 /*agent*/;
}

// Empty string when the forward is acceptable, else a sentence for the user.
inline std::string validate_forward(const Forward& f, const std::vector<Forward>& existing, int ssh_port) {
    if (f.proto != "tcp" && f.proto != "udp") return "The protocol must be tcp or udp.";
    if (!valid_ipv4(f.bind)) return "The address must be 127.0.0.1 (this PC only) or 0.0.0.0 (your whole network).";
    if (f.bind != "127.0.0.1" && f.bind != "0.0.0.0") return "The address must be 127.0.0.1 (this PC only) or 0.0.0.0 (your whole network).";
    if (f.host_port < 1 || f.host_port > 65535) return "The PC port must be between 1 and 65535.";
    if (f.guest_port < 1 || f.guest_port > 65535) return "The Mac port must be between 1 and 65535.";
    if (reserved_host_port(f.host_port, ssh_port)) return "That PC port is used by WSM itself. Pick another one.";
    for (const auto& e : existing)
        if (e.proto == f.proto && e.host_port == f.host_port &&
            (e.bind == f.bind || e.bind == "0.0.0.0" || f.bind == "0.0.0.0"))
            return "A forward from that PC port already exists.";
    return "";
}

// "tcp:127.0.0.1:8080-:80" (QEMU hostfwd syntax, without the leading "hostfwd=")
inline std::string hostfwd_rule(const Forward& f) {
    return f.proto + ":" + f.bind + ":" + std::to_string(f.host_port) + "-:" + std::to_string(f.guest_port);
}
inline std::string hostfwd_key(const Forward& f) {     // what hostfwd_remove takes
    return f.proto + ":" + f.bind + ":" + std::to_string(f.host_port);
}
inline bool parse_hostfwd_rule(const std::string& rule, Forward& out) {
    // proto:bind:hostport-:guestport  (bind may be empty = all)
    const auto c1 = rule.find(':');
    if (c1 == std::string::npos) return false;
    Forward f; f.proto = rule.substr(0, c1);
    const auto dash = rule.find("-:", c1);
    if (dash == std::string::npos) return false;
    const std::string mid = rule.substr(c1 + 1, dash - c1 - 1);       // bind:hostport
    const auto c2 = mid.rfind(':');
    if (c2 == std::string::npos) return false;
    f.bind = mid.substr(0, c2); if (f.bind.empty()) f.bind = "0.0.0.0";
    f.host_port = std::atoi(mid.c_str() + c2 + 1);
    f.guest_port = std::atoi(rule.c_str() + dash + 2);
    out = f;
    return validate_forward(f, {}, -1).empty();
}
// A quick form: "8080:80", "udp/5353:5353", "lan:3000:3000", "tcp/0.0.0.0:8000:8000".
inline bool parse_forward_spec(std::string spec, Forward& out, std::string& err) {
    Forward f;
    if (spec.rfind("lan:", 0) == 0) { f.bind = "0.0.0.0"; spec = spec.substr(4); }
    const auto slash = spec.find('/');
    if (slash != std::string::npos) { f.proto = spec.substr(0, slash); spec = spec.substr(slash + 1); }
    std::vector<std::string> parts; std::stringstream ss(spec); std::string p;
    while (std::getline(ss, p, ':')) parts.push_back(p);
    auto num = [](const std::string& s, int& v) { if (s.empty() || s.size() > 5) return false; for (char c : s) if (!std::isdigit(static_cast<unsigned char>(c))) return false; v = std::atoi(s.c_str()); return true; };
    bool ok = false;
    if (parts.size() == 1) { ok = num(parts[0], f.host_port); f.guest_port = f.host_port; }
    else if (parts.size() == 2) ok = num(parts[0], f.host_port) && num(parts[1], f.guest_port);
    else if (parts.size() == 3) { f.bind = parts[0]; ok = num(parts[1], f.host_port) && num(parts[2], f.guest_port); }
    if (!ok) { err = "Use HOSTPORT:MACPORT, for example 8080:80 (add 'lan:' in front to open it to your network, or 'udp/' for UDP)."; return false; }
    out = f;
    return true;
}

// QMP commands for a live change of the NAT card ("net0").
inline std::string qmp_hostfwd_add(const Forward& f) {
    return "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 " + hostfwd_rule(f) + "\"}}";
}
inline std::string qmp_hostfwd_remove(const Forward& f) {
    return "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_remove net0 " + hostfwd_key(f) + "\"}}";
}
// human-monitor-command returns its text in "return": empty means success.
inline bool hmp_ok(const std::string& qmp_reply, std::string* message = nullptr) {
    const auto r = qmp_reply.find("\"return\"");
    if (r == std::string::npos) { if (message) *message = "The runtime didn't answer."; return false; }
    const auto q = qmp_reply.find('"', qmp_reply.find(':', r) + 1);
    if (q == std::string::npos) return true;                           // "return": {}
    const auto e = qmp_reply.find('"', q + 1);
    const std::string text = e == std::string::npos ? "" : qmp_reply.substr(q + 1, e - q - 1);
    if (text.empty() || text == "\\r\\n" || text == "\\n") return true;
    if (message) *message = text;
    return false;
}

// ---------------------------------------------------------------- adapters
enum class AdapterKind { Ethernet, Wifi, Virtual, Tunnel, Other };
enum class Bridge { Transparent, MacNat, No };
struct Adapter {
    std::string id;            // Windows adapter GUID, e.g. {1A2B...}
    std::string name;          // "Wi-Fi"
    std::string description;
    std::string mac;           // aa:bb:cc:dd:ee:ff
    std::string ipv4;
    std::string gateway;
    AdapterKind kind = AdapterKind::Other;
    bool up = false;
    Bridge bridge = Bridge::No;
    std::string note;          // why it can't be bridged, or a caveat
};
inline const char* kind_name(AdapterKind k) {
    switch (k) { case AdapterKind::Ethernet: return "ethernet"; case AdapterKind::Wifi: return "wifi"; case AdapterKind::Virtual: return "virtual";
                 case AdapterKind::Tunnel: return "tunnel"; default: return "other"; }
}
inline const char* bridge_name(Bridge b) { return b == Bridge::Transparent ? "transparent" : b == Bridge::MacNat ? "macnat" : "no"; }
inline std::string lower(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }

// ifType: IANA (6 ethernet, 71 IEEE 802.11, 131 tunnel, 24 loopback, 53 virtual, 243/244 WWAN)
inline void classify_adapter(Adapter& a, unsigned if_type) {
    const std::string d = lower(a.description + " " + a.name);
    auto has = [&](const char* s) { return d.find(s) != std::string::npos; };
    if (if_type == 71) a.kind = AdapterKind::Wifi;
    else if (if_type == 131 || has("tailscale") || has("wireguard") || has("vpn") || has("tunnel")) a.kind = AdapterKind::Tunnel;
    else if (has("hyper-v") || has("virtualbox") || has("vmware") || has("vethernet") || has("wsl") || has("tap-windows") || has("npcap") ||
             has("bluetooth") || has("loopback") || has("docker") || has("virtual")) a.kind = AdapterKind::Virtual;
    else if (if_type == 6) a.kind = AdapterKind::Ethernet;
    else a.kind = AdapterKind::Other;
    switch (a.kind) {
    case AdapterKind::Ethernet:
        a.bridge = Bridge::Transparent;
        a.note = a.up ? "" : "Not connected right now. Plug in the cable first.";
        break;
    case AdapterKind::Wifi:
        a.bridge = Bridge::MacNat;
        a.note = "Wi-Fi can't carry a second MAC address. WSM shares this PC's address for the Mac (IPv4 only); it usually works, but some routers and access points with client isolation won't pass it.";
        break;
    case AdapterKind::Virtual: a.note = "A virtual adapter (Hyper-V, VPN, Bluetooth, VM host-only...). It isn't connected to your real network."; break;
    case AdapterKind::Tunnel: a.note = "A VPN or tunnel carries IP packets only, not Ethernet frames."; break;
    default: a.note = "This adapter type can't be bridged."; break;
    }
}

// ---------------------------------------------------------------- settings and the mode state machine
struct Config {
    Mode mode = Mode::Nat;                   // what the user asked for
    std::string adapter_id, adapter_name;    // bridged: which PC adapter
    std::string applied;                     // "", "nat" or "bridged": what the running Mac started with
    int qemu_port = 17431, bridge_port = 17432;   // UDP on 127.0.0.1 between QEMU and wsm-netbridge
    std::vector<Forward> forwards;           // NAT card forwards beyond the SSH one
};

// Locally administered MAC for the LAN card: the NAT card's with its last byte one higher.
inline std::string lan_mac_for(const std::string& nat_mac) {
    std::string m = nat_mac;
    if (m.size() != 17) return "52:54:00:30:70:2d";
    int last = static_cast<int>(std::strtol(m.c_str() + 15, nullptr, 16));
    last = (last + 1) & 0xff;
    static const char* hex = "0123456789abcdef";
    m[15] = hex[last >> 4]; m[16] = hex[last & 15];
    return m;
}

inline bool valid_mac(const std::string& m) {
    if (m.size() != 17) return false;
    for (size_t i = 0; i < 17; ++i) {
        if (i % 3 == 2) { if (m[i] != ':') return false; }
        else if (!std::isxdigit(static_cast<unsigned char>(m[i]))) return false;
    }
    return true;
}

// QEMU arguments that add the LAN card. Empty for NAT mode.
inline std::string lan_card_args(const Config& c, const std::string& nat_mac) {
    if (c.mode != Mode::Bridged) return "";
    return "-netdev dgram,id=lan0,local.type=inet,local.host=127.0.0.1,local.port=" + std::to_string(c.qemu_port) +
           ",remote.type=inet,remote.host=127.0.0.1,remote.port=" + std::to_string(c.bridge_port) +
           " -device virtio-net-pci,netdev=lan0,id=lan0,mac=" + lan_mac_for(nat_mac) + ",addr=0x9";
}
inline bool has_lan_card(const std::string& vm_toml_text) { return vm_toml_text.find("id=lan0") != std::string::npos; }

enum class Check { Ok, NeedAdapter, UnknownAdapter, AdapterCannotBridge, NpcapMissing };
// Can the Mac start in this configuration? (NAT always can.)
inline Check check_mode(const Config& c, const std::vector<Adapter>& adapters, bool npcap_installed) {
    if (c.mode == Mode::Nat) return Check::Ok;
    if (c.adapter_id.empty()) return Check::NeedAdapter;
    const Adapter* a = nullptr;
    for (const auto& x : adapters) if (x.id == c.adapter_id) a = &x;
    if (!a) return Check::UnknownAdapter;
    if (a->bridge == Bridge::No) return Check::AdapterCannotBridge;
    if (!npcap_installed) return Check::NpcapMissing;
    return Check::Ok;
}
inline const char* check_message(Check k) {
    switch (k) {
    case Check::Ok: return "";
    case Check::NeedAdapter: return "Pick the PC network adapter the Mac should share.";
    case Check::UnknownAdapter: return "That adapter isn't on this PC any more. Pick another one.";
    case Check::AdapterCannotBridge: return "That adapter can't carry the Mac's traffic. Pick your Ethernet or Wi-Fi adapter.";
    case Check::NpcapMissing: return "Bridging needs Npcap (a free, signed packet-capture driver). Run the one-time setup script from Settings > Network, then restart the Mac.";
    }
    return "";
}

// What the next start will use: bridged only when it can work; else NAT with the reason.
inline Mode effective_mode(const Config& c, const std::vector<Adapter>& adapters, bool npcap_installed, Check* why = nullptr) {
    const Check k = check_mode(c, adapters, npcap_installed);
    if (why) *why = k;
    return k == Check::Ok ? c.mode : Mode::Nat;
}

struct Transition { bool ok = true; bool restart_needed = false; std::string error; };
// The user picks a mode while the Mac is (or isn't) running. Never touches the running Mac.
inline Transition set_mode(Config& c, Mode wanted, const std::string& adapter_id, const std::string& adapter_name,
                           const std::vector<Adapter>& adapters, bool npcap_installed, bool vm_running) {
    Config next = c;
    next.mode = wanted;
    if (wanted == Mode::Bridged) { if (!adapter_id.empty()) { next.adapter_id = adapter_id; next.adapter_name = adapter_name; } }
    Transition t;
    // Saving "bridged" without Npcap is allowed (so the setup flow works); it just isn't effective yet.
    const Check k = check_mode(next, adapters, true);
    if (k != Check::Ok) { t.ok = false; t.error = check_message(k); return t; }
    (void)npcap_installed;
    c = next;
    const std::string eff = mode_name(effective_mode(c, adapters, npcap_installed));
    t.restart_needed = vm_running && !c.applied.empty() && c.applied != eff;
    return t;
}
inline void on_vm_started(Config& c, Mode effective) { c.applied = mode_name(effective); }
inline void on_vm_stopped(Config& c) { c.applied.clear(); }
inline bool restart_pending(const Config& c, Mode effective, bool vm_running) {
    return vm_running && !c.applied.empty() && c.applied != mode_name(effective);
}

// ---------------------------------------------------------------- persistence (runtime/config/network.json)
inline std::string json_escape(const std::string& s) {
    std::string o;
    for (char ch : s) { if (ch == '"' || ch == '\\') { o += '\\'; o += ch; } else if (static_cast<unsigned char>(ch) < 0x20) o += ' '; else o += ch; }
    return o;
}
inline std::string to_json(const Config& c) {
    std::ostringstream o;
    o << "{\"mode\":\"" << mode_name(c.mode) << "\",\"adapter_id\":\"" << json_escape(c.adapter_id) << "\",\"adapter_name\":\"" << json_escape(c.adapter_name)
      << "\",\"applied\":\"" << c.applied << "\",\"qemu_port\":" << c.qemu_port << ",\"bridge_port\":" << c.bridge_port << ",\"forwards\":[";
    for (size_t i = 0; i < c.forwards.size(); ++i) {
        const auto& f = c.forwards[i];
        o << (i ? "," : "") << "{\"proto\":\"" << f.proto << "\",\"bind\":\"" << f.bind << "\",\"host\":" << f.host_port << ",\"guest\":" << f.guest_port
          << ",\"label\":\"" << json_escape(f.label) << "\"}";
    }
    o << "]}";
    return o.str();
}

namespace detail {
inline bool str_field(const std::string& j, const std::string& key, size_t from, size_t to, std::string& out) {
    const std::string k = "\"" + key + "\"";
    size_t p = j.find(k, from);
    if (p == std::string::npos || p >= to) return false;
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return false;
    p = j.find('"', p);
    if (p == std::string::npos || p >= to) return false;
    std::string v;
    for (++p; p < to && j[p] != '"'; ++p) { if (j[p] == '\\' && p + 1 < to) ++p; v += j[p]; }
    out = v;
    return true;
}
inline bool int_field(const std::string& j, const std::string& key, size_t from, size_t to, int& out) {
    const std::string k = "\"" + key + "\"";
    size_t p = j.find(k, from);
    if (p == std::string::npos || p >= to) return false;
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return false;
    ++p; while (p < to && j[p] == ' ') ++p;
    if (p >= to || !std::isdigit(static_cast<unsigned char>(j[p]))) return false;
    out = std::atoi(j.c_str() + p);
    return true;
}
}

// Tolerant: unknown keys are ignored, bad values keep the default, bad forwards are skipped.
inline Config from_json(const std::string& j, int ssh_port = 2222) {
    Config c;
    const size_t arr = j.find("\"forwards\"");
    const size_t head_end = arr == std::string::npos ? j.size() : arr;
    std::string s;
    if (detail::str_field(j, "mode", 0, head_end, s)) { Mode m; if (parse_mode(s, m)) c.mode = m; }
    detail::str_field(j, "adapter_id", 0, head_end, c.adapter_id);
    detail::str_field(j, "adapter_name", 0, head_end, c.adapter_name);
    if (detail::str_field(j, "applied", 0, head_end, s) && (s == "nat" || s == "bridged")) c.applied = s;
    int v = 0;
    if (detail::int_field(j, "qemu_port", 0, head_end, v) && v > 1023 && v < 65536) c.qemu_port = v;
    if (detail::int_field(j, "bridge_port", 0, head_end, v) && v > 1023 && v < 65536) c.bridge_port = v;
    if (c.bridge_port == c.qemu_port) c.bridge_port = c.qemu_port + 1;
    for (size_t p = arr == std::string::npos ? j.size() : j.find('{', j.find('[', arr)); p != std::string::npos && p < j.size(); ) {
        const size_t e = j.find('}', p);
        if (e == std::string::npos) break;
        Forward f; int h = 0, g = 0;
        std::string t;
        if (detail::str_field(j, "proto", p, e, t)) f.proto = t;
        if (detail::str_field(j, "bind", p, e, t)) f.bind = t;
        detail::str_field(j, "label", p, e, f.label);
        if (detail::int_field(j, "host", p, e, h) && detail::int_field(j, "guest", p, e, g)) {
            f.host_port = h; f.guest_port = g;
            if (validate_forward(f, c.forwards, ssh_port).empty()) c.forwards.push_back(f);
        }
        p = j.find('{', e);
    }
    return c;
}

} // namespace wsm::runtime::net
