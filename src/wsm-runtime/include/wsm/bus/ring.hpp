#pragma once
// SPSC frame ring of the WSM bus, host side (C++ twin of src/wsm-guest-agent/bus/wsm_bus_ring.c; same wire format, see
// wsm_bus_proto.h). Pure: no Windows API, no allocation. Everything read from shared memory is validated: the guest is
// untrusted, a corrupt ring makes calls return E_IO and the owner closes the channel.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>

#include "wsm_bus_proto.h"

namespace wsm::bus {

namespace detail {
template <class T> inline T load_acq(const volatile T& v) { return std::atomic_ref<T>(const_cast<T&>(v)).load(std::memory_order_acquire); }
template <class T> inline T load_rlx(const volatile T& v) { return std::atomic_ref<T>(const_cast<T&>(v)).load(std::memory_order_relaxed); }
template <class T> inline void store_rel(volatile T& v, T x) { std::atomic_ref<T>(const_cast<T&>(v)).store(x, std::memory_order_release); }
template <class T> inline void store_rlx(volatile T& v, T x) { std::atomic_ref<T>(const_cast<T&>(v)).store(x, std::memory_order_relaxed); }
template <class T> inline T exchange(volatile T& v, T x) { return std::atomic_ref<T>(const_cast<T&>(v)).exchange(x, std::memory_order_acq_rel); }
template <class T> inline T fetch_or(volatile T& v, T x) { return std::atomic_ref<T>(const_cast<T&>(v)).fetch_or(x, std::memory_order_acq_rel); }
inline void full_fence() { std::atomic_thread_fence(std::memory_order_seq_cst); }
} // namespace detail

constexpr uint32_t kFrameHdr = sizeof(wsmbus_frame);
constexpr uint32_t frame_bytes(uint32_t len) {
    return static_cast<uint32_t>((uint64_t{kFrameHdr} + len + WSMBUS_FRAME_ALIGN - 1) & ~uint64_t{WSMBUS_FRAME_ALIGN - 1});
}
constexpr uint32_t ring_bytes(uint32_t data_size) { return WSMBUS_RING_HDR + data_size; }
constexpr bool is_pow2(uint32_t x) { return x && !(x & (x - 1)); }

// A POD as the bytes of a frame payload.
template <class T> std::span<const uint8_t> as_bytes(const T& v) { return {reinterpret_cast<const uint8_t*>(&v), sizeof(T)}; }

struct Frame {
    wsmbus_frame hdr{};
    const uint8_t* payload = nullptr;   // points into the ring; valid until consume()
    std::span<const uint8_t> bytes() const { return {payload, hdr.len}; }
};

class Ring {
public:
    // Write a fresh header (host formats every ring). total = WSMBUS_RING_HDR + data, data a power of two >= 4096.
    static int format(void* mem, uint32_t total, uint32_t max_payload = 0) {
        if (!mem || total <= WSMBUS_RING_HDR) return WSMBUS_E_INVAL;
        uint32_t data = total - WSMBUS_RING_HDR;
        if (!is_pow2(data) || data < 4096) return WSMBUS_E_INVAL;
        if (max_payload == 0 || max_payload > data / 2 - kFrameHdr) max_payload = data / 2 - kFrameHdr;
        auto* r = static_cast<wsmbus_ring*>(mem);
        std::memset(mem, 0, WSMBUS_RING_HDR);
        r->data_size = data;
        r->max_payload = max_payload;
        r->credit = data;
        detail::store_rel(r->magic, WSMBUS_RING_MAGIC);
        return 0;
    }
    static void reset(void* mem) {
        auto* r = static_cast<wsmbus_ring*>(mem);
        detail::store_rlx(r->head, uint64_t{0});
        detail::store_rlx(r->tail, uint64_t{0});
        detail::store_rlx(r->frames, uint64_t{0});
        detail::store_rlx(r->dropped, uint64_t{0});
        detail::store_rlx(r->prod_wait, 0u);
        detail::store_rlx(r->cons_wait, 0u);
        detail::store_rel(r->credit, uint64_t{r->data_size});
    }

    int attach(void* mem, uint32_t total) {
        *this = Ring{};
        if (!mem || total <= WSMBUS_RING_HDR) return WSMBUS_E_INVAL;
        auto* r = static_cast<wsmbus_ring*>(mem);
        if (detail::load_acq(r->magic) != WSMBUS_RING_MAGIC) return WSMBUS_E_IO;
        uint32_t data = r->data_size, maxp = r->max_payload;
        if (!is_pow2(data) || data < 4096 || data != total - WSMBUS_RING_HDR) return WSMBUS_E_IO;
        if (maxp == 0 || maxp > data / 2 - kFrameHdr) return WSMBUS_E_IO;
        r_ = r;
        data_ = static_cast<uint8_t*>(mem) + WSMBUS_RING_HDR;
        size_ = data;
        max_payload_ = maxp;
        return 0;
    }
    bool attached() const { return r_ != nullptr; }
    uint32_t data_size() const { return size_; }
    uint32_t max_payload() const { return max_payload_; }
    uint64_t dropped() const { return r_ ? detail::load_rlx(r_->dropped) : 0; }
    uint64_t frames() const { return r_ ? detail::load_rlx(r_->frames) : 0; }

    // ---- producer ----
    // Bytes the producer may still queue (space and credit), frame headers and padding included.
    uint64_t free_bytes() const { return room(detail::load_rlx(r_->head)); }
    uint32_t writable() const {
        uint64_t head = detail::load_rlx(r_->head), avail = room(head);
        uint32_t pos = static_cast<uint32_t>(head & (size_ - 1)), to_end = size_ - pos;
        uint64_t best = avail < to_end ? avail : to_end;
        if (avail > to_end && avail - to_end > best) best = avail - to_end;
        if (best < kFrameHdr) return 0;
        best = (best - kFrameHdr) & ~uint64_t{WSMBUS_FRAME_ALIGN - 1};
        return best > max_payload_ ? max_payload_ : static_cast<uint32_t>(best);
    }
    int write(uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns, std::span<const uint8_t> a,
              std::span<const uint8_t> b = {}) {
        if (a.size() > max_payload_ || b.size() > max_payload_ || a.size() + b.size() > max_payload_) return WSMBUS_E_TOOBIG;
        if (type == WSMBUS_FT_PAD) return WSMBUS_E_INVAL;
        uint32_t len = static_cast<uint32_t>(a.size() + b.size()), skip = 0;
        uint64_t head = detail::load_rlx(r_->head);
        uint64_t need = need_bytes(head, len, skip);
        if (room(head) < need) return WSMBUS_E_AGAIN;
        if (skip >= kFrameHdr) {
            wsmbus_frame pad{};
            pad.len = skip - kFrameHdr;
            pad.type = WSMBUS_FT_PAD;
            std::memcpy(data_ + (head & (size_ - 1)), &pad, kFrameHdr);
        }
        head += skip;
        uint32_t pos = static_cast<uint32_t>(head & (size_ - 1));
        uint64_t frames = detail::load_rlx(r_->frames);
        wsmbus_frame h{};
        h.len = len;
        h.type = type;
        h.flags = flags;
        h.seq = static_cast<uint32_t>(frames);
        h.aux = aux;
        h.ts_ns = ts_ns;
        std::memcpy(data_ + pos, &h, kFrameHdr);
        if (!a.empty()) std::memcpy(data_ + pos + kFrameHdr, a.data(), a.size());
        if (!b.empty()) std::memcpy(data_ + pos + kFrameHdr + a.size(), b.data(), b.size());
        detail::store_rlx(r_->frames, frames + 1);
        detail::store_rel(r_->head, head + frame_bytes(len));
        return 0;
    }
    // 0 written, 1 dropped (counted), < 0 error.
    int write_or_drop(uint16_t type, uint16_t flags, uint32_t aux, uint64_t ts_ns, std::span<const uint8_t> a) {
        int rc = write(type, flags, aux, ts_ns, a);
        if (rc == WSMBUS_E_AGAIN) {
            detail::store_rlx(r_->dropped, detail::load_rlx(r_->dropped) + 1);
            detail::store_rlx(r_->frames, detail::load_rlx(r_->frames) + 1);
            return 1;
        }
        return rc;
    }
    bool take_consumer_wake() {
        detail::full_fence();
        return detail::load_rlx(r_->cons_wait) && detail::exchange(r_->cons_wait, 0u);
    }
    bool producer_prepare_wait(uint32_t len) {
        uint32_t skip = 0;
        uint64_t head = detail::load_rlx(r_->head);
        detail::store_rlx(r_->prod_wait, 1u);
        detail::full_fence();
        if (room(head) >= need_bytes(head, len, skip)) {
            detail::store_rlx(r_->prod_wait, 0u);
            return false;
        }
        return true;
    }

    // ---- consumer ----
    void set_window(uint32_t window) {
        if (window == 0 || window > size_) window = size_;
        window_ = window;
        detail::store_rel(r_->credit, detail::load_rlx(r_->tail) + window);
    }
    uint32_t window() const { return window_ ? window_ : size_; }
    int peek(Frame& out) {
        uint64_t tail = detail::load_rlx(r_->tail);
        for (;;) {
            uint64_t head = detail::load_acq(r_->head);
            if (head == tail) {
                peek_next_ = 0;
                return 0;
            }
            if (head < tail || head - tail > size_ || (tail & (WSMBUS_FRAME_ALIGN - 1))) return WSMBUS_E_IO;
            uint32_t pos = static_cast<uint32_t>(tail & (size_ - 1)), to_end = size_ - pos;
            if (to_end < kFrameHdr) {
                tail += to_end;
                detail::store_rel(r_->tail, tail);
                continue;
            }
            std::memcpy(&out.hdr, data_ + pos, kFrameHdr);
            if (out.hdr.type == WSMBUS_FT_PAD) {
                if (out.hdr.len != to_end - kFrameHdr) return WSMBUS_E_IO;
                tail += to_end;
                detail::store_rel(r_->tail, tail);
                continue;
            }
            if (out.hdr.len > max_payload_) return WSMBUS_E_IO;
            uint32_t fb = frame_bytes(out.hdr.len);
            if (fb > to_end || tail + fb > head) return WSMBUS_E_IO;
            out.payload = data_ + pos + kFrameHdr;
            peek_next_ = tail + fb;
            return 1;
        }
    }
    void consume() {
        if (!peek_next_) return;
        uint64_t next = peek_next_;
        peek_next_ = 0;
        detail::store_rel(r_->tail, next);
        detail::store_rel(r_->credit, next + window());
    }
    uint64_t queued() const {
        uint64_t head = detail::load_acq(r_->head), tail = detail::load_rlx(r_->tail);
        return head >= tail ? head - tail : 0;
    }
    bool consumer_prepare_wait() {
        detail::store_rlx(r_->cons_wait, 1u);
        detail::full_fence();
        if (detail::load_acq(r_->head) != detail::load_rlx(r_->tail)) {
            detail::store_rlx(r_->cons_wait, 0u);
            return false;
        }
        return true;
    }
    bool take_producer_wake() {
        detail::full_fence();
        return detail::load_rlx(r_->prod_wait) && detail::exchange(r_->prod_wait, 0u);
    }

private:
    uint64_t need_bytes(uint64_t head, uint32_t len, uint32_t& skip) const {
        uint32_t pos = static_cast<uint32_t>(head & (size_ - 1)), to_end = size_ - pos, fb = frame_bytes(len);
        skip = fb > to_end ? to_end : 0;
        return uint64_t{skip} + fb;
    }
    uint64_t room(uint64_t head) const {
        uint64_t tail = detail::load_acq(r_->tail), credit = detail::load_acq(r_->credit);
        uint64_t lim = tail + size_;
        if (credit < lim) lim = credit;
        if (head > lim || head < tail) return 0;
        return lim - head;
    }

    wsmbus_ring* r_ = nullptr;
    uint8_t* data_ = nullptr;
    uint32_t size_ = 0, max_payload_ = 0, window_ = 0;
    uint64_t peek_next_ = 0;
};

} // namespace wsm::bus
