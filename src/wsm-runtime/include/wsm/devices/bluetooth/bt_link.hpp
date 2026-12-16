#pragma once
// bt_link.hpp - wsmd's side of the HCI link to QEMU's wsm-bt dongle (wsm_bt_link.h): consumer of h2c (commands and ACL
// from macOS), producer of c2h (events and ACL to macOS). Pure C++20, no Windows APIs: unit-tested on Linux against the
// C helpers QEMU uses (tests/bus/wsm_bt_guest_tests.cpp). The C helpers use GCC/Clang atomics, which MSVC cannot
// compile, so this does the same with std::atomic_ref on the same fields with the same orderings.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "wsm_bt_link.h"

namespace wsm::devices::bt {

class LinkView {
public:
    LinkView() = default;
    LinkView(void* base, uint64_t size) { attach(base, size); }

    // Lays out a fresh link (wsmd, before QEMU starts). `base` must hold wsmbt_total_bytes(ring_bytes).
    static void init(void* base, uint32_t ring_bytes, const uint8_t bd_addr[6]) {
        auto* h = static_cast<wsmbt_hdr*>(base);
        std::memset(base, 0, static_cast<size_t>(wsmbt_total_bytes(ring_bytes)));
        h->version = WSMBT_VERSION;
        h->ring_bytes = ring_bytes;
        std::memcpy(h->bd_addr, bd_addr, 6);
        std::atomic_ref<uint32_t>(h->magic).store(WSMBT_MAGIC, std::memory_order_release);
    }

    // BtHost::create(): take a freshly mapped section (`region`: its size as VirtualQuery reports it) as the link.
    // `existed`: the section was already there, i.e. QEMU still holds it after a wsmd restart: a valid link is kept as it
    // is, never re-initialized under QEMU. Anything else is initialized (with `ring_bytes` rings, `bd_addr`).
    enum class Opened { Failed, Initialized, Kept };
    Opened open_section(void* view, uint64_t region, bool existed, const uint8_t bd_addr[6], uint32_t ring_bytes = WSMBT_RING_BYTES) {
        base_ = nullptr;
        if (!view || region < wsmbt_total_bytes(ring_bytes)) return Opened::Failed;
        if (existed && attach(view, region)) return Opened::Kept;
        init(view, ring_bytes, bd_addr);
        return attach(view, region) ? Opened::Initialized : Opened::Failed;
    }

    // True if the section holds a valid link of this size.
    bool attach(void* base, uint64_t size) {
        base_ = nullptr;
        if (!base || size < WSMBT_HDR) return false;
        auto* h = static_cast<wsmbt_hdr*>(base);
        if (std::atomic_ref<uint32_t>(h->magic).load(std::memory_order_acquire) != WSMBT_MAGIC || h->version != WSMBT_VERSION) return false;
        const uint32_t rb = h->ring_bytes;
        if (rb < 4096u || (rb & (rb - 1u)) || wsmbt_total_bytes(rb) > size) return false;
        base_ = static_cast<uint8_t*>(base);
        rb_ = rb;
        return true;
    }
    bool valid() const { return base_ != nullptr; }
    wsmbt_hdr* hdr() const { return reinterpret_cast<wsmbt_hdr*>(base_); }

    // c2h producer. false = no room now (the caller keeps the packet and retries).
    bool push(uint8_t type, const uint8_t* data, uint32_t len) {
        wsmbt_ring_idx& r = hdr()->ring[WSMBT_C2H];
        uint32_t head = std::atomic_ref<uint32_t>(r.head).load(std::memory_order_relaxed);
        const uint32_t tail = std::atomic_ref<uint32_t>(r.tail).load(std::memory_order_acquire);
        const uint32_t need = wsmbt_record_bytes(len), used = head - tail;
        uint32_t off = head & (rb_ - 1u);
        const uint32_t to_end = rb_ - off;
        uint8_t* d = wsmbt_ring_data(base_, rb_, WSMBT_C2H);
        if (type == WSMBT_PAD || len == 0 || len > WSMBT_MAX_PACKET || used > rb_) return false;
        if (to_end < need) {
            if (rb_ - used < to_end + need) return false;
            const uint32_t pad = 0;
            std::memcpy(d + off, &pad, 4);
            head += to_end;
            off = 0;
        } else if (rb_ - used < need) {
            return false;
        }
        const uint32_t word = len | static_cast<uint32_t>(type) << 16;
        std::memcpy(d + off, &word, 4);
        std::memcpy(d + off + 4, data, len);
        std::atomic_ref<uint32_t>(r.head).store(head + need, std::memory_order_release);
        return true;
    }

    // h2c consumer: >0 = a packet of that length in `out`, 0 = empty, -1 = the ring was corrupt (skipped) or the
    // packet was too large (dropped).
    int32_t pop(uint8_t& type, std::vector<uint8_t>& out) {
        wsmbt_ring_idx& r = hdr()->ring[WSMBT_H2C];
        std::atomic_ref<uint32_t> tail_ref(r.tail);
        uint32_t tail = tail_ref.load(std::memory_order_relaxed);
        const uint32_t head = std::atomic_ref<uint32_t>(r.head).load(std::memory_order_acquire);
        const uint8_t* d = wsmbt_ring_data(base_, rb_, WSMBT_H2C);
        for (;;) {
            const uint32_t avail = head - tail, off = tail & (rb_ - 1u);
            if (avail == 0) return 0;
            if (avail > rb_ || (off & 3u) || avail < 4u) {
                tail_ref.store(head, std::memory_order_release);
                return -1;
            }
            uint32_t word;
            std::memcpy(&word, d + off, 4);
            const uint32_t len = word & 0xFFFFu, t = (word >> 16) & 0xFFu;
            if (t == WSMBT_PAD) {
                if (rb_ - off > avail) {
                    tail_ref.store(head, std::memory_order_release);
                    return -1;
                }
                tail += rb_ - off;
                continue;
            }
            const uint32_t rec = wsmbt_record_bytes(len);
            if (len == 0 || len > WSMBT_MAX_PACKET || rec > rb_ - off || rec > avail) {
                tail_ref.store(head, std::memory_order_release);
                return -1;
            }
            out.assign(d + off + 4, d + off + 4 + len);
            type = static_cast<uint8_t>(t);
            tail_ref.store(tail + rec, std::memory_order_release);
            return static_cast<int32_t>(len);
        }
    }

    uint32_t load(uint32_t wsmbt_hdr::*field) const {
        return std::atomic_ref<uint32_t>(hdr()->*field).load(std::memory_order_acquire);
    }
    // last_stall[i], the setup packet of the last control request QEMU refused
    uint32_t load_stall(int i) const {
        return std::atomic_ref<uint32_t>(hdr()->last_stall[i & 1]).load(std::memory_order_acquire);
    }
    void bump(uint32_t wsmbt_hdr::*field) { std::atomic_ref<uint32_t>(hdr()->*field).fetch_add(1, std::memory_order_acq_rel); }

private:
    uint8_t* base_ = nullptr;
    uint32_t rb_ = 0;
};

} // namespace wsm::devices::bt
