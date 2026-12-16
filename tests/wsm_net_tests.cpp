#include "wsm/net_config.hpp"
#include "wsm/loopback_forward.hpp"
#include "wsm/wake_proxy.hpp"
#include "wsm/wake_policy.hpp"
#include "wsm/l2_macnat.hpp"
#include <iostream>

using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// ---- frame builders
static const l2::Mac HOST{0x00, 0x11, 0x22, 0x33, 0x44, 0x55}, GUEST{0x52, 0x54, 0x00, 0x30, 0x70, 0x2d};
static const l2::Mac ROUTER{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01}, BCAST{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, MDNS{0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb};
static void be16(l2::Frame& f, uint16_t v) { f.push_back(v >> 8); f.push_back(v & 255); }
static void mac(l2::Frame& f, const l2::Mac& m) { f.insert(f.end(), m.begin(), m.end()); }
static void ip4(l2::Frame& f, uint32_t v) { f.push_back(uint8_t(v >> 24)); f.push_back(uint8_t(v >> 16)); f.push_back(uint8_t(v >> 8)); f.push_back(uint8_t(v)); }
static const uint32_t G_IP = 0xc0a8010a /*192.168.1.10*/, R_IP = 0xc0a80101, PC_IP = 0xc0a80105;

static l2::Frame arp(const l2::Mac& eth_dst, const l2::Mac& eth_src, uint16_t op, const l2::Mac& sha, uint32_t spa, const l2::Mac& tha, uint32_t tpa) {
    l2::Frame f; mac(f, eth_dst); mac(f, eth_src); be16(f, 0x0806); be16(f, 1); be16(f, 0x0800); f.push_back(6); f.push_back(4); be16(f, op);
    mac(f, sha); ip4(f, spa); mac(f, tha); ip4(f, tpa); return f;
}
static l2::Frame udp_ip(const l2::Mac& dst, const l2::Mac& src, uint32_t sip, uint32_t dip, uint16_t sp, uint16_t dp, const l2::Frame& payload) {
    l2::Frame f; mac(f, dst); mac(f, src); be16(f, 0x0800);
    f.push_back(0x45); f.push_back(0); be16(f, uint16_t(20 + 8 + payload.size())); be16(f, 0); be16(f, 0); f.push_back(64); f.push_back(17); be16(f, 0); ip4(f, sip); ip4(f, dip);
    be16(f, sp); be16(f, dp); be16(f, uint16_t(8 + payload.size())); be16(f, 0xbeef);
    f.insert(f.end(), payload.begin(), payload.end()); return f;
}
static l2::Frame dhcp(uint8_t op, uint8_t type, uint32_t yiaddr, const l2::Mac& chaddr) {
    l2::Frame p(240, 0); p[0] = op; p[1] = 1; p[2] = 6;
    p[16] = uint8_t(yiaddr >> 24); p[17] = uint8_t(yiaddr >> 16); p[18] = uint8_t(yiaddr >> 8); p[19] = uint8_t(yiaddr);
    for (int i = 0; i < 6; ++i) p[28 + i] = chaddr[i];
    p[236] = 0x63; p[237] = 0x82; p[238] = 0x53; p[239] = 0x63;
    p.push_back(53); p.push_back(1); p.push_back(type); p.push_back(255); return p;
}
static l2::Frame icmp(const l2::Mac& dst, const l2::Mac& src, uint32_t sip, uint32_t dip) {
    l2::Frame f; mac(f, dst); mac(f, src); be16(f, 0x0800);
    f.push_back(0x45); f.push_back(0); be16(f, 28); be16(f, 0); be16(f, 0); f.push_back(64); f.push_back(1); be16(f, 0); ip4(f, sip); ip4(f, dip);
    for (int i = 0; i < 8; ++i) f.push_back(0); return f;
}
static bool is_mac(const l2::Frame& f, size_t at, const l2::Mac& m) { return std::equal(m.begin(), m.end(), f.begin() + at); }

static void test_macnat() {
    l2::Bridge b(HOST, GUEST, true);
    // DHCP discover: the PC's MAC goes out, a broadcast reply is requested, UDP checksum cleared
    auto disc = udp_ip(BCAST, GUEST, 0, 0xffffffff, 68, 67, dhcp(1, 1, 0, GUEST));
    CHECK(b.to_wire(disc));
    CHECK(is_mac(disc, 6, HOST) && (disc[14 + 20 + 8 + 10] & 0x80) && disc[14 + 20 + 6] == 0 && disc[14 + 20 + 7] == 0);
    CHECK(is_mac(disc, 14 + 20 + 8 + 28, GUEST));                         // chaddr untouched: the server sees the Mac
    CHECK(b.guest_ip() == 0);
    // someone else's DHCP reply is not delivered; ours is, and the lease is learned from the ACK
    auto other = udp_ip(BCAST, ROUTER, R_IP, 0xffffffff, 67, 68, dhcp(2, 5, 0xc0a8010b, l2::Mac{1, 2, 3, 4, 5, 6}));
    CHECK(!b.to_guest(other));
    auto offer = udp_ip(BCAST, ROUTER, R_IP, 0xffffffff, 67, 68, dhcp(2, 2, G_IP, GUEST));
    CHECK(b.to_guest(offer) && b.guest_ip() == 0);                         // an offer is not a lease yet
    auto ack = udp_ip(BCAST, ROUTER, R_IP, 0xffffffff, 67, 68, dhcp(2, 5, G_IP, GUEST));
    CHECK(b.to_guest(ack) && is_mac(ack, 0, GUEST) && b.guest_ip() == G_IP);
    // a server that ignores the broadcast flag unicasts to the PC's MAC: still delivered to the Mac
    l2::Bridge b2(HOST, GUEST, true);
    auto uni = udp_ip(HOST, ROUTER, R_IP, G_IP, 67, 68, dhcp(2, 5, G_IP, GUEST));
    CHECK(b2.to_guest(uni) && is_mac(uni, 0, GUEST) && b2.guest_ip() == G_IP);

    // ARP out: sender hardware address and Ethernet source become the PC's
    auto who = arp(BCAST, GUEST, 1, GUEST, G_IP, l2::Mac{}, R_IP);
    CHECK(b.to_wire(who) && is_mac(who, 6, HOST) && is_mac(who, 22, HOST) && is_mac(who, 32, l2::Mac{}));
    // ARP reply from the router to the PC's MAC for the Mac's IP: re-addressed to the Mac
    auto rep = arp(HOST, ROUTER, 2, ROUTER, R_IP, HOST, G_IP);
    CHECK(b.to_guest(rep) && is_mac(rep, 0, GUEST) && is_mac(rep, 32, GUEST));
    // someone asking "who has <Mac's IP>": delivered as is (the Mac answers, the answer leaves with the PC's MAC)
    auto ask = arp(BCAST, ROUTER, 1, ROUTER, R_IP, l2::Mac{}, G_IP);
    CHECK(b.to_guest(ask) && is_mac(ask, 0, BCAST));
    // someone asking for the PC itself or a unicast ARP not for the Mac: not for the Mac
    auto askpc = arp(HOST, ROUTER, 1, ROUTER, R_IP, l2::Mac{}, PC_IP);
    CHECK(!b.to_guest(askpc));
    // neighbours announcing themselves (broadcast) reach the Mac
    auto neigh = arp(BCAST, ROUTER, 1, ROUTER, R_IP, l2::Mac{}, PC_IP);
    CHECK(b.to_guest(neigh));

    // IPv4 unicast: out with the PC's MAC; in only when addressed to the Mac's IP
    auto ping_out = icmp(ROUTER, GUEST, G_IP, 0x08080808);
    CHECK(b.to_wire(ping_out) && is_mac(ping_out, 6, HOST));
    auto ping_in = icmp(HOST, ROUTER, 0x08080808, G_IP);
    CHECK(b.to_guest(ping_in) && is_mac(ping_in, 0, GUEST));
    auto for_pc = icmp(HOST, ROUTER, R_IP, PC_IP);
    CHECK(!b.to_guest(for_pc));                                            // meant for Windows itself
    // multicast (mDNS) both ways
    auto mdns_out = udp_ip(MDNS, GUEST, G_IP, 0xe00000fb, 5353, 5353, l2::Frame(12, 0));
    CHECK(b.to_wire(mdns_out) && is_mac(mdns_out, 6, HOST));
    auto mdns_in = udp_ip(MDNS, ROUTER, R_IP, 0xe00000fb, 5353, 5353, l2::Frame(12, 0));
    CHECK(b.to_guest(mdns_in) && is_mac(mdns_in, 0, MDNS));
    // frames from the PC's own MAC are never reflected back into the Mac
    auto echo = icmp(BCAST, HOST, PC_IP, 0xffffffff);
    CHECK(!b.to_guest(echo));
    // IPv6 and unknown protocols: dropped (cannot be translated)
    l2::Frame v6; mac(v6, BCAST); mac(v6, GUEST); be16(v6, 0x86dd); v6.resize(60, 0);
    CHECK(!b.to_wire(v6));
    // a frame that isn't from the Mac's card is never forwarded; runts are dropped
    auto spoof = icmp(ROUTER, l2::Mac{9, 9, 9, 9, 9, 9}, G_IP, R_IP);
    CHECK(!b.to_wire(spoof));
    l2::Frame runt(10, 0); CHECK(!b.to_wire(runt) && !b.to_guest(runt));
    CHECK(b.stats().to_wire >= 4 && b.stats().dropped_guest >= 3);
}

static void test_transparent() {
    l2::Bridge b(HOST, GUEST, false);
    auto out = icmp(ROUTER, GUEST, G_IP, R_IP);
    CHECK(b.to_wire(out) && is_mac(out, 6, GUEST));                        // MAC kept: its own host on the LAN
    auto v6 = out; v6[12] = 0x86; v6[13] = 0xdd;
    CHECK(b.to_wire(v6));                                                  // IPv6 passes on Ethernet
    auto in = icmp(GUEST, ROUTER, R_IP, G_IP); CHECK(b.to_guest(in));
    auto bc = icmp(BCAST, ROUTER, R_IP, 0xffffffff); CHECK(b.to_guest(bc));
    auto stray = icmp(HOST, ROUTER, R_IP, PC_IP); CHECK(!b.to_guest(stray));   // unicast for another MAC
    auto echo = icmp(BCAST, GUEST, G_IP, 0xffffffff); CHECK(!b.to_guest(echo)); // our own frame coming back
    auto spoof = icmp(ROUTER, HOST, PC_IP, R_IP); CHECK(!b.to_wire(spoof));
}

static void test_forwards() {
    using namespace net;
    Forward f; std::string err;
    CHECK(parse_forward_spec("8080:80", f, err) && f.host_port == 8080 && f.guest_port == 80 && f.bind == "127.0.0.1" && f.proto == "tcp");
    CHECK(parse_forward_spec("3000", f, err) && f.host_port == 3000 && f.guest_port == 3000);
    CHECK(parse_forward_spec("lan:8000:8001", f, err) && f.bind == "0.0.0.0" && f.guest_port == 8001);
    CHECK(parse_forward_spec("udp/5353:5353", f, err) && f.proto == "udp");
    CHECK(parse_forward_spec("0.0.0.0:9000:90", f, err) && f.bind == "0.0.0.0");
    CHECK(!parse_forward_spec("", f, err) && !err.empty());
    CHECK(!parse_forward_spec("abc:80", f, err));
    CHECK(!parse_forward_spec("1:2:3:4", f, err));
    Forward a; a.host_port = 8080; a.guest_port = 80;
    CHECK(hostfwd_rule(a) == "tcp:127.0.0.1:8080-:80" && hostfwd_key(a) == "tcp:127.0.0.1:8080");
    CHECK(qmp_hostfwd_add(a) == "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:8080-:80\"}}");
    CHECK(qmp_hostfwd_remove(a).find("hostfwd_remove net0 tcp:127.0.0.1:8080\"") != std::string::npos);
    Forward p; CHECK(parse_hostfwd_rule("udp::5353-:5353", p) && p.bind == "0.0.0.0" && p.proto == "udp" && p.host_port == 5353);
    CHECK(parse_hostfwd_rule("tcp:127.0.0.1:2222-:22", p) && p.guest_port == 22);
    CHECK(!parse_hostfwd_rule("garbage", p) && !parse_hostfwd_rule("tcp:127.0.0.1:99999-:22", p));
    // validation
    CHECK(validate_forward(a, {}, 2222).empty());
    Forward bad = a; bad.host_port = 0; CHECK(!validate_forward(bad, {}, 2222).empty());
    bad = a; bad.guest_port = 70000; CHECK(!validate_forward(bad, {}, 2222).empty());
    bad = a; bad.proto = "icmp"; CHECK(!validate_forward(bad, {}, 2222).empty());
    bad = a; bad.bind = "10.0.0.5"; CHECK(!validate_forward(bad, {}, 2222).empty());
    bad = a; bad.bind = "999.1.1.1"; CHECK(!validate_forward(bad, {}, 2222).empty());
    bad = a; bad.host_port = 2222; CHECK(!validate_forward(bad, {}, 2222).empty());   // the SSH forward
    bad = a; bad.host_port = 17421; CHECK(!validate_forward(bad, {}, 2222).empty());  // wsmd
    CHECK(!validate_forward(a, {a}, 2222).empty());                                   // duplicate
    Forward lan = a; lan.bind = "0.0.0.0";
    CHECK(!validate_forward(lan, {a}, 2222).empty());                                  // overlaps the loopback one
    Forward u = a; u.proto = "udp"; CHECK(validate_forward(u, {a}, 2222).empty());     // other protocol is fine
    // human monitor answers
    std::string m;
    CHECK(hmp_ok("{\"return\": \"\"}"));
    CHECK(hmp_ok("{\"return\": \"\\r\\n\"}"));
    CHECK(!hmp_ok("{\"return\": \"invalid host forwarding rule 'x'\\r\\n\"}", &m) && m.find("invalid") != std::string::npos);
    CHECK(!hmp_ok("{\"error\":{\"desc\":\"x\"}}", &m));
    // replies recorded from QEMU 11.1 (hostfwd_add twice on the same rule)
    CHECK(hmp_ok("{\"return\": \"\"}") && !hmp_ok("{\"return\": \"Could not set up host forwarding rule 'tcp:127.0.0.1:28080-:80'\\r\\n\"}", &m) && m.find("Could not set up") != std::string::npos);
}

static net::Adapter adapter(const char* id, const char* name, const char* desc, unsigned type, bool up) {
    net::Adapter a; a.id = id; a.name = name; a.description = desc; a.up = up; net::classify_adapter(a, type); return a;
}
static void test_adapters_and_modes() {
    using namespace net;
    // the owner's PC
    std::vector<Adapter> ads = {
        adapter("{W}", "Wi-Fi", "Intel(R) Dual Band Wireless-AC 8260", 71, true),
        adapter("{E}", "Ethernet 2", "Intel(R) Ethernet Connection (7) I219-V", 6, false),
        adapter("{H}", "vEthernet (Default Switch)", "Hyper-V Virtual Ethernet Adapter", 6, true),
        adapter("{V}", "Ethernet 3", "VirtualBox Host-Only Ethernet Adapter", 6, true),
        adapter("{T}", "Tailscale", "Tailscale Tunnel", 131, true),
        adapter("{B}", "Bluetooth Network Connection", "Bluetooth Device (Personal Area Network)", 6, false),
    };
    CHECK(ads[0].kind == AdapterKind::Wifi && ads[0].bridge == Bridge::MacNat);
    CHECK(ads[1].kind == AdapterKind::Ethernet && ads[1].bridge == Bridge::Transparent && !ads[1].note.empty());   // cable out
    CHECK(ads[2].kind == AdapterKind::Virtual && ads[2].bridge == Bridge::No);
    CHECK(ads[3].kind == AdapterKind::Virtual && ads[3].bridge == Bridge::No);
    CHECK(ads[4].kind == AdapterKind::Tunnel && ads[4].bridge == Bridge::No);
    CHECK(ads[5].kind == AdapterKind::Virtual);

    // MAC for the LAN card
    CHECK(lan_mac_for("52:54:00:30:70:2c") == "52:54:00:30:70:2d");
    CHECK(lan_mac_for("52:54:00:30:70:ff") == "52:54:00:30:70:00");
    CHECK(lan_mac_for("nonsense") == "52:54:00:30:70:2d");
    CHECK(valid_mac("52:54:00:30:70:2d") && !valid_mac("52:54:00:30:70") && !valid_mac("zz:54:00:30:70:2d"));

    // state machine
    Config c;
    CHECK(c.mode == Mode::Nat && lan_card_args(c, "52:54:00:30:70:2c").empty());
    // NAT -> bridged needs an adapter that can bridge
    auto t = set_mode(c, Mode::Bridged, "", "", ads, true, true);
    CHECK(!t.ok && c.mode == Mode::Nat);
    t = set_mode(c, Mode::Bridged, "{H}", "x", ads, true, true);
    CHECK(!t.ok && c.mode == Mode::Nat && c.adapter_id.empty());           // virtual adapter refused, nothing saved
    t = set_mode(c, Mode::Bridged, "{NOPE}", "x", ads, true, true);
    CHECK(!t.ok);
    c.applied = "nat";                                                      // the Mac is running on NAT
    t = set_mode(c, Mode::Bridged, "{W}", "Wi-Fi", ads, true, true);
    CHECK(t.ok && t.restart_needed && c.mode == Mode::Bridged && c.adapter_id == "{W}");
    CHECK(restart_pending(c, effective_mode(c, ads, true), true));
    CHECK(!restart_pending(c, effective_mode(c, ads, true), false));       // not running: nothing pending
    auto args = lan_card_args(c, "52:54:00:30:70:2c");
    CHECK(args.find("-netdev dgram,id=lan0") == 0 && args.find("local.port=17431") != std::string::npos && args.find("remote.port=17432") != std::string::npos &&
          args.find("mac=52:54:00:30:70:2d") != std::string::npos && args.find("addr=0x9") != std::string::npos);
    CHECK(has_lan_card(args) && !has_lan_card("-netdev user,id=net0"));
    // without Npcap the choice is kept but the next start stays on NAT, with the reason
    Check why{};
    CHECK(effective_mode(c, ads, false, &why) == Mode::Nat && why == Check::NpcapMissing);
    CHECK(effective_mode(c, ads, true, &why) == Mode::Bridged && why == Check::Ok);
    // started on bridged, then back to NAT: restart pending until it stops
    on_vm_started(c, Mode::Bridged);
    CHECK(c.applied == "bridged" && !restart_pending(c, Mode::Bridged, true));
    t = set_mode(c, Mode::Nat, "", "", ads, true, true);
    CHECK(t.ok && t.restart_needed && c.mode == Mode::Nat && c.adapter_id == "{W}");   // adapter choice is remembered
    on_vm_stopped(c);
    CHECK(c.applied.empty() && !restart_pending(c, Mode::Nat, false));
    // vanished adapter: bridged can't start, falls back to NAT
    c.mode = Mode::Bridged; c.adapter_id = "{GONE}";
    CHECK(effective_mode(c, ads, true, &why) == Mode::Nat && why == Check::UnknownAdapter);
    CHECK(std::string(check_message(Check::NpcapMissing)).find("Npcap") != std::string::npos);
}

static void test_json() {
    using namespace net;
    Config c; c.mode = Mode::Bridged; c.adapter_id = "{AB-12}"; c.adapter_name = "Wi-Fi \"main\""; c.applied = "nat";
    Forward a; a.host_port = 8080; a.guest_port = 80; a.label = "web";
    Forward b; b.proto = "udp"; b.bind = "0.0.0.0"; b.host_port = 5353; b.guest_port = 5353;
    c.forwards = {a, b};
    const std::string j = to_json(c);
    Config d = from_json(j);
    CHECK(d.mode == Mode::Bridged && d.adapter_id == "{AB-12}" && d.adapter_name == "Wi-Fi \"main\"" && d.applied == "nat");
    CHECK(d.forwards.size() == 2 && d.forwards[0] == a && d.forwards[0].label == "web" && d.forwards[1] == b);
    CHECK(d.qemu_port == 17431 && d.bridge_port == 17432);
    // empty / garbage / partial files: defaults
    CHECK(from_json("").mode == Mode::Nat && from_json("not json").forwards.empty());
    CHECK(from_json("{\"mode\":\"weird\"}").mode == Mode::Nat);
    CHECK(from_json("{\"mode\":\"bridged\"}").mode == Mode::Bridged);
    // bad forwards are dropped, good ones kept; the SSH port is protected
    Config e = from_json("{\"mode\":\"nat\",\"forwards\":[{\"proto\":\"tcp\",\"bind\":\"127.0.0.1\",\"host\":0,\"guest\":80},"
                         "{\"proto\":\"tcp\",\"bind\":\"127.0.0.1\",\"host\":2222,\"guest\":80},"
                         "{\"proto\":\"tcp\",\"bind\":\"127.0.0.1\",\"host\":3000,\"guest\":3000},"
                         "{\"proto\":\"tcp\",\"bind\":\"127.0.0.1\",\"host\":3000,\"guest\":3001}]}", 2222);
    CHECK(e.forwards.size() == 1 && e.forwards[0].host_port == 3000);
    // port sanity
    Config f = from_json("{\"qemu_port\":80,\"bridge_port\":80}");
    CHECK(f.qemu_port == 17431 && f.bridge_port == 17432);
    Config g = from_json("{\"qemu_port\":20000,\"bridge_port\":20000}");
    CHECK(g.qemu_port == 20000 && g.bridge_port == 20001);
}

static void test_loopback() {
    const std::string lsof = "p1\nn*:22\nn127.0.0.1:4180\nn[::1]:49706\nn127.0.0.1:5000\nn[::1]:5000\nn10.0.2.15:8080\nnbad:abc\n";
    const auto l = loopback::parse_lsof(lsof);
    CHECK(l.size() == 3);
    CHECK(l[0].port == 4180 && !l[0].v6);
    CHECK(l[1].port == 5000 && !l[1].v6);          // IPv4 wins when both are bound
    CHECK(l[2].port == 49706 && l[2].v6);
    CHECK(loopback::port_allowed(49706, 2222) && !loopback::port_allowed(22, 2222) && !loopback::port_allowed(2222, 2222) && !loopback::port_allowed(17421, 2222));
    { const auto r = wsm::runtime::parse_wake_routes("# comment\n3776:3775\n 4000 : 4001 \n3776:3999\n80:81\nabc:1234\n5000:5000\n6000:6001 # x\r\n");
      CHECK(r.size() == 3 && r[0].listen == 3776 && r[0].target == 3775 && r[1].listen == 4000 && r[2].listen == 6000 && r[2].target == 6001);
      CHECK(wsm::runtime::parse_wake_routes("").empty());
      { using namespace wsm::runtime; WakePolicy p; bool made = false;
        CHECK(p.check(3776, "local", "", 0) == WakeDecision::Allow);
        CHECK(p.check(3776, "a@b.c", "T3", 1000, &made) == WakeDecision::Pending && made);
        CHECK(p.check(3776, "a@b.c", "T3", 2000, &made) == WakeDecision::Pending && !made && p.requests().size() == 1 && p.requests()[0].count == 2);
        CHECK(p.pending_count() == 1);
        CHECK(p.decide(1, "allow-once", 3000) && p.check(3776, "a@b.c", "T3", 4000) == WakeDecision::Allow);
        CHECK(p.check(3776, "a@b.c", "T3", 3000 + WakePolicy::kOnceMs + 1) == WakeDecision::Pending);        // once expires
        CHECK(p.check(3776, "x@y.z", "T3", 5000, &made) == WakeDecision::Pending && made);
        CHECK(p.decide(3, "allow", 6000) && p.check(3776, "x@y.z", "T3", 7000 + WakePolicy::kOnceMs * 9) == WakeDecision::Allow);
        CHECK(p.decide(2, "deny", 8000) && p.check(3776, "a@b.c", "T3", 9000) == WakeDecision::Deny);
        CHECK(p.check(4000, "a@b.c", "", 9000) == WakeDecision::Pending);                                   // rules are per port
        const std::string f = p.serialize(); WakePolicy q; q.load(f);
        CHECK(q.check(3776, "x@y.z", "", 1) == WakeDecision::Allow && q.check(3776, "a@b.c", "", 1) == WakeDecision::Deny);
        CHECK(p.add_rule(true, 5000, "*") && p.check(5000, "anyone", "", 1) == WakeDecision::Allow && !p.add_rule(true, 80, "*"));
        CHECK(p.remove(5000, "*") && !p.remove(5000, "*") && !p.decide(99, "allow", 1) && !p.decide(1, "maybe", 1));
        CHECK(wake_clean_who("a b<c>\"d") == "abcd" && wake_clean_who("") == "unknown");
        CHECK(tailscale_login("GET / HTTP/1.1\r\nHost: x\r\nTailscale-User-Login: Me@Mail.com\r\nTailscale-User-Name: Me\r\n\r\n") == "Me@Mail.com");
        CHECK(tailscale_login("GET / HTTP/1.1\r\nX-Tailscale-User-Login: spoof\r\n\r\n").empty() && tailscale_login("GET / HTTP/1.1\r\n\r\n").empty());
        using wsm::runtime::wake_caller;
        CHECK(wake_caller("GET / HTTP/1.1\r\nHost: x\r\n\r\n") == "local" && wake_caller("GET / HTTP/1.1\r\nTailscale-User-Login: a@b\r\n\r\n") == "a@b");
        CHECK(wake_caller("GET / HTTP/1.1\r\nHost: x\r\nX-Forwarded-For: 100.64.0.9\r\n\r\n") == "100.64.0.9");   // tagged node or Funnel: no login
        CHECK(wake_caller("GET / HTTP/1.1\r\nCookie: cut off") == "unknown" && wake_caller("") == "unknown");
        // A name in the body is the caller's own text, never an identity; and no header makes a remote caller "local".
        CHECK(wake_caller("POST / HTTP/1.1\r\nX-Forwarded-For: 1.2.3.4\r\nContent-Length: 40\r\n\r\nx\nTailscale-User-Login: owner@x.com\r\n") == "1.2.3.4");
        CHECK(wake_caller("POST / HTTP/1.1\r\nX-Forwarded-For: 1.2.3.4\r\n\r\n\nTailscale-User-Login: local\r\n") == "1.2.3.4");
        CHECK(wake_caller("GET / HTTP/1.1\r\nTailscale-User-Login: lo cal\r\n\r\n") == "unknown");
        CHECK(wake_caller("GET / HTTP/1.1\r\nX-Forwarded-For: local\r\n\r\n") == "unknown");
        CHECK(wake_caller("GET /?q=\ntailscale-user-login:x HTTP/1.1\r\nTailscale-User-Login: a@b\r\n\r\n") != "local"); }
      { const auto q = wsm::runtime::parse_wake_routes("3776:3775 T3 Code (Beta)\n3777:3778 bad'app\n"); CHECK(q.size() == 1 && q[0].target == 3775 && q[0].app == "T3 Code (Beta)"); }
      CHECK(wsm::runtime::looks_like_http("GET / HTTP/1.1", 14) && wsm::runtime::looks_like_http("POST /x", 7) && !wsm::runtime::looks_like_http("\x16\x03\x01", 3) && !wsm::runtime::looks_like_http("GE", 2));
      CHECK(wsm::runtime::waking_page().find("503") != std::string::npos && wsm::runtime::waking_page().find("refresh") != std::string::npos); }
    CHECK(loopback::wildcard_allowed("T3")); CHECK(loopback::wildcard_allowed("node") && loopback::wildcard_allowed("python3"));
    CHECK(!loopback::wildcard_allowed("ControlCenter") && !loopback::wildcard_allowed("rapportd") && !loopback::wildcard_allowed("wsm-memd") && !loopback::wildcard_allowed("?") && !loopback::wildcard_allowed(""));
    loopback::CallbackUrl c; std::string e;
    CHECK(loopback::parse_callback_url("http://10.0.2.15:49626/auth/callback?code=82a9ef85-f848&state=N-KHq_7", c, e));
    CHECK(c.port == 49626 && c.path_query == "/auth/callback?code=82a9ef85-f848&state=N-KHq_7");
    CHECK(loopback::parse_callback_url(" http://localhost:8080 ", c, e) && c.path_query == "/");
    CHECK(loopback::parse_callback_url("http://[::1]:9000/x", c, e) && c.port == 9000);
    CHECK(!loopback::parse_callback_url("https://localhost:9000/x", c, e));
    CHECK(!loopback::parse_callback_url("http://example.com:9000/x", c, e));
    CHECK(!loopback::parse_callback_url("http://localhost/x", c, e));
    CHECK(!loopback::parse_callback_url("http://localhost:99999/x", c, e));
    CHECK(!loopback::parse_callback_url("http://localhost:80/x'; rm -rf ~ #", c, e));
    CHECK(!loopback::parse_callback_url("http://localhost:80/x\"$(id)", c, e));
}

int main() {
    test_loopback();
    test_macnat();
    test_transparent();
    test_forwards();
    test_adapters_and_modes();
    test_json();
    if (failures) { std::cerr << failures << " check(s) failed\n"; return 1; }
    std::cout << "wsm_net_tests: ok\n";
    return 0;
}
