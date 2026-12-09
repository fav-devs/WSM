#pragma once
// Layer-2 translation for WSM's optional LAN ("bridged") network card.
//
// The Mac's second network card is wired to wsm-netbridge, a small user-space forwarder that
// puts the card's frames on a real Windows adapter through Npcap. Two cases:
//
//   * Ethernet (transparent): the Mac keeps its own MAC and appears on the LAN as its own host.
//   * Wi-Fi (MAC-NAT): an access point only accepts frames from the one station that is
//     associated, so every frame leaves with the PC adapter's MAC, and frames coming back for
//     the Mac's IP get the Mac's MAC again. This is what VirtualBox does for Wi-Fi bridging.
//     IPv4 and ARP only: IPv6 neighbour discovery can't be translated this way, so it is
//     dropped (the Mac uses IPv4 on the LAN).
//
// Pure functions on frames: no I/O, so it is unit-tested (tests/wsm_net_tests.cpp).
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace wsm::runtime::l2 {

using Mac = std::array<uint8_t, 6>;
using Frame = std::vector<uint8_t>;

struct Stats {
    uint64_t to_wire = 0, to_guest = 0, dropped_wire = 0, dropped_guest = 0;
};

class Bridge {
public:
    // translate=false: Ethernet, frames pass unchanged apart from loop protection.
    Bridge(Mac host, Mac guest, bool translate) : host_(host), guest_(guest), translate_(translate) {}

    // Frame the Mac sent. True: send the (possibly rewritten) frame to the adapter.
    bool to_wire(Frame& f) {
        const bool ok = translate_ ? wire_translate(f) : wire_transparent(f);
        ok ? ++stats_.to_wire : ++stats_.dropped_wire;
        return ok;
    }
    // Frame the adapter received. True: deliver the (possibly rewritten) frame to the Mac.
    bool to_guest(Frame& f) {
        const bool ok = translate_ ? guest_translate(f) : guest_transparent(f);
        ok ? ++stats_.to_guest : ++stats_.dropped_guest;
        return ok;
    }

    uint32_t guest_ip() const { return guest_ip_; }          // network order bytes read as big-endian value
    const Stats& stats() const { return stats_; }
    bool translating() const { return translate_; }

private:
    // ---- helpers
    static uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
    static uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
    static bool is_bcast(const uint8_t* m) { return m[0] == 0xff && m[1] == 0xff && m[2] == 0xff && m[3] == 0xff && m[4] == 0xff && m[5] == 0xff; }
    static bool is_mcast(const uint8_t* m) { return (m[0] & 1) != 0; }   // includes broadcast
    bool eq(const uint8_t* p, const Mac& m) const { return std::memcmp(p, m.data(), 6) == 0; }
    void put(uint8_t* p, const Mac& m) const { std::memcpy(p, m.data(), 6); }

    struct Ip { size_t l3 = 0, l4 = 0, len = 0; uint8_t proto = 0; };
    static bool parse_ip(const Frame& f, Ip& ip) {
        if (f.size() < 14 + 20 || be16(&f[12]) != 0x0800) return false;
        const size_t ihl = size_t(f[14] & 0x0f) * 4;
        if ((f[14] >> 4) != 4 || ihl < 20 || f.size() < 14 + ihl) return false;
        ip.l3 = 14; ip.l4 = 14 + ihl; ip.proto = f[14 + 9];
        ip.len = f.size();
        return true;
    }
    // A DHCP message inside UDP 67<->68: returns the offset of the BOOTP header, or 0.
    static size_t dhcp_at(const Frame& f, const Ip& ip, bool from_client) {
        if (ip.proto != 17 || f.size() < ip.l4 + 8 + 240) return 0;
        const uint16_t sp = be16(&f[ip.l4]), dp = be16(&f[ip.l4 + 2]);
        if (from_client ? !(sp == 68 && dp == 67) : !(sp == 67 && dp == 68)) return 0;
        const size_t b = ip.l4 + 8;
        if (be32(&f[b + 236]) != 0x63825363) return 0;           // magic cookie
        return b;
    }
    // DHCP message type (option 53) or 0.
    static uint8_t dhcp_type(const Frame& f, size_t bootp) {
        size_t i = bootp + 240;
        while (i < f.size()) {
            const uint8_t code = f[i];
            if (code == 255) break;
            if (code == 0) { ++i; continue; }
            if (i + 1 >= f.size()) break;
            const size_t n = f[i + 1];
            if (i + 2 + n > f.size()) break;
            if (code == 53 && n == 1) return f[i + 2];
            i += 2 + n;
        }
        return 0;
    }
    void learn(const uint8_t* ip4) {
        const uint32_t v = be32(ip4);
        if (v != 0 && v != 0xffffffffu) guest_ip_ = v;
    }

    // ---- Ethernet
    bool wire_transparent(Frame& f) const { return f.size() >= 14 && eq(&f[6], guest_); }
    bool guest_transparent(Frame& f) const {
        if (f.size() < 14) return false;
        if (eq(&f[6], guest_) || eq(&f[6], host_)) return false;          // our own frames coming back
        return eq(&f[0], guest_) || is_mcast(&f[0]);
    }

    // ---- MAC-NAT
    bool wire_translate(Frame& f) {
        if (f.size() < 14 || !eq(&f[6], guest_)) return false;
        const uint16_t type = be16(&f[12]);
        if (type == 0x0806) {                                              // ARP
            if (f.size() < 42) return false;
            learn(&f[28]);
            put(&f[22], host_);                                            // sender hardware address
            put(&f[6], host_);
            return true;
        }
        Ip ip;
        if (type == 0x0800 && parse_ip(f, ip)) {
            learn(&f[14 + 12]);
            if (const size_t b = dhcp_at(f, ip, true)) {
                f[b + 10] |= 0x80;                                         // ask for a broadcast reply
                f[ip.l4 + 6] = f[ip.l4 + 7] = 0;                           // UDP checksum: none
            }
            put(&f[6], host_);
            return true;
        }
        return false;                                                      // IPv6 and the rest
    }

    bool guest_translate(Frame& f) {
        if (f.size() < 14 || eq(&f[6], host_) || eq(&f[6], guest_)) return false;
        const uint16_t type = be16(&f[12]);
        const bool to_me = eq(&f[0], host_);
        const bool multicast = is_mcast(&f[0]);
        if (!to_me && !multicast) return false;
        if (type == 0x0806) {
            if (f.size() < 42) return false;
            const uint32_t target = be32(&f[38]);
            if (guest_ip_ != 0 && target == guest_ip_) {
                if (to_me) { put(&f[0], guest_); put(&f[32], guest_); }    // a reply to the Mac
                return true;
            }
            return multicast;                                              // neighbours announcing themselves
        }
        Ip ip;
        if (type != 0x0800 || !parse_ip(f, ip)) return false;
        if (const size_t b = dhcp_at(f, ip, false)) {
            if (std::memcmp(&f[b + 28], guest_.data(), 6) != 0) return false;   // someone else's lease
            if (dhcp_type(f, b) == 5) learn(&f[b + 16]);                   // ACK: yiaddr is the Mac's address
            put(&f[0], guest_);
            return true;
        }
        const uint32_t dst = be32(&f[14 + 16]);
        if (guest_ip_ != 0 && dst == guest_ip_) { put(&f[0], guest_); return true; }
        if (multicast && ((dst >> 28) == 0xe || dst == 0xffffffffu || is_bcast(&f[0]))) return true;  // mDNS, SSDP, broadcasts
        return false;                                                      // meant for the PC itself
    }

    Mac host_, guest_;
    bool translate_;
    uint32_t guest_ip_ = 0;
    Stats stats_;
};

} // namespace wsm::runtime::l2
