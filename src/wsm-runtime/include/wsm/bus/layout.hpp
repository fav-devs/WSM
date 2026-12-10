#pragma once
// Host-side formatting of the WSM bus shared memory (BAR1) and the channel-region allocator. Pure: works on any byte
// buffer (the Windows section mapped by WinBusTransport, or a std::vector in the loopback tests).
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include "ring.hpp"
#include "wsm_bus_proto.h"

namespace wsm::bus {

inline wsmbus_shm_hdr* shm_hdr(uint8_t* shm) { return reinterpret_cast<wsmbus_shm_hdr*>(shm); }
inline wsmbus_chan_desc* chan_desc(uint8_t* shm, uint32_t chan) {
    return reinterpret_cast<wsmbus_chan_desc*>(shm + WSMBUS_TABLE_OFF) + chan;
}

inline uint32_t round_pow2(uint32_t x) {
    uint32_t p = 4096;
    while (p < x && p < (1u << 30)) p <<= 1;
    return p;
}

class Layout {
public:
    // Formats `shm` (size bytes, >= 1 MiB) for a new host epoch: clears the table, allocates the control channel and
    // publishes host_state = READY last. Returns 0 or WSMBUS_E_INVAL.
    int format(uint8_t* shm, uint64_t size, uint32_t epoch, uint64_t now_ns = 0) {
        if (!shm || size < (1u << 20) || size > (1ull << 32) || epoch == 0) return WSMBUS_E_INVAL;
        shm_ = shm;
        size_ = size;
        auto* h = shm_hdr(shm);
        detail::store_rel(h->host_state, static_cast<uint32_t>(WSMBUS_PEER_ABSENT));
        detail::store_rel(h->magic, 0u);
        std::memset(shm + WSMBUS_TABLE_OFF, 0, WSMBUS_MAX_CHANNELS * sizeof(wsmbus_chan_desc));
        h->layout_version = WSMBUS_LAYOUT_VERSION;
        h->hdr_size = sizeof(wsmbus_shm_hdr);
        h->shm_size = size;
        h->nchannels = WSMBUS_MAX_CHANNELS;
        h->table_off = WSMBUS_TABLE_OFF;
        h->heap_off = WSMBUS_HEAP_OFF;
        h->heap_size = size - WSMBUS_HEAP_OFF;
        h->host_clock_ns_at_format = now_ns;
        detail::store_rlx(h->h2g_pending, uint64_t{0});
        detail::store_rlx(h->g2h_pending, uint64_t{0});
        detail::store_rlx(h->host_want_doorbell, 0u);
        pages_.assign(static_cast<size_t>((size - WSMBUS_HEAP_OFF) / WSMBUS_PAGE), false);
        int rc = alloc(WSMBUS_CONTROL_CHAN, WSMBUS_CONTROL_RING, WSMBUS_CONTROL_RING, WSMBUS_CLASS_CONTROL, 0, 0, "control");
        if (rc < 0) return rc;
        detail::store_rel(h->host_epoch, epoch);
        detail::store_rel(h->magic, WSMBUS_SHM_MAGIC);
        detail::store_rel(h->host_state, static_cast<uint32_t>(WSMBUS_PEER_READY));
        return 0;
    }

    // First free channel index >= 1, or -1.
    int free_channel() const {
        for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++)
            if (detail::load_rlx(chan_desc(shm_, c)->state) == WSMBUS_CH_FREE && !reserved_[c]) return static_cast<int>(c);
        return -1;
    }

    // Allocate the region of `chan` (two rings with the given data sizes, rounded up to powers of two) and fill the table
    // entry with state ANNOUNCED (control channel: OPEN). gen is bumped. Returns 0 or an error.
    int alloc(uint32_t chan, uint32_t h2g_data, uint32_t g2h_data, uint32_t dev_class, uint32_t dev_id, uint32_t flags,
              std::string_view name) {
        if (!shm_ || chan >= WSMBUS_MAX_CHANNELS) return WSMBUS_E_INVAL;
        auto* d = chan_desc(shm_, chan);
        if (detail::load_rlx(d->state) != WSMBUS_CH_FREE) return WSMBUS_E_BUSY;
        uint32_t a = ring_bytes(round_pow2(h2g_data)), b = ring_bytes(round_pow2(g2h_data));
        uint64_t bytes = (uint64_t{a} + b + WSMBUS_PAGE - 1) / WSMBUS_PAGE * WSMBUS_PAGE;
        size_t npages = static_cast<size_t>(bytes / WSMBUS_PAGE);
        size_t first = find_run(npages);
        if (first == SIZE_MAX) return WSMBUS_E_AGAIN;
        for (size_t i = 0; i < npages; i++) pages_[first + i] = true;
        uint64_t off = WSMBUS_HEAP_OFF + uint64_t{first} * WSMBUS_PAGE;
        std::memset(shm_ + off, 0, static_cast<size_t>(bytes));
        Ring::format(shm_ + off, a);
        Ring::format(shm_ + off + a, b);
        uint32_t gen = d->gen + 1;
        std::memset(d, 0, sizeof(*d));
        d->gen = gen;
        d->dev_class = dev_class;
        d->dev_id = dev_id;
        d->region_off = off;
        d->region_size = static_cast<uint32_t>(bytes);
        d->h2g_size = a;
        d->g2h_size = b;
        d->flags = flags;
        size_t n = name.size() < sizeof(d->name) - 1 ? name.size() : sizeof(d->name) - 1;
        std::memcpy(d->name, name.data(), n);
        detail::store_rel(d->state, static_cast<uint32_t>(chan == WSMBUS_CONTROL_CHAN ? WSMBUS_CH_OPEN : WSMBUS_CH_ANNOUNCED));
        return 0;
    }

    // Give the region back and mark the entry FREE (gen is kept so the next announce gets a new one).
    void release(uint32_t chan) {
        if (!shm_ || chan == WSMBUS_CONTROL_CHAN || chan >= WSMBUS_MAX_CHANNELS) return;
        auto* d = chan_desc(shm_, chan);
        if (detail::load_rlx(d->state) == WSMBUS_CH_FREE) return;
        size_t first = static_cast<size_t>((d->region_off - WSMBUS_HEAP_OFF) / WSMBUS_PAGE), n = d->region_size / WSMBUS_PAGE;
        for (size_t i = 0; i < n && first + i < pages_.size(); i++) pages_[first + i] = false;
        detail::store_rel(d->state, static_cast<uint32_t>(WSMBUS_CH_FREE));
    }

    int rings(uint32_t chan, Ring& h2g, Ring& g2h) const {
        if (!shm_ || chan >= WSMBUS_MAX_CHANNELS) return WSMBUS_E_INVAL;
        auto* d = chan_desc(shm_, chan);
        int rc = h2g.attach(shm_ + d->region_off, d->h2g_size);
        return rc ? rc : g2h.attach(shm_ + d->region_off + d->h2g_size, d->g2h_size);
    }
    void reset_rings(uint32_t chan) const {
        auto* d = chan_desc(shm_, chan);
        Ring::reset(shm_ + d->region_off);
        Ring::reset(shm_ + d->region_off + d->h2g_size);
    }
    size_t free_pages() const {
        size_t n = 0;
        for (bool b : pages_) n += !b;
        return n;
    }
    uint8_t* shm() const { return shm_; }
    uint64_t size() const { return size_; }
    // A channel whose region must not be reused yet (removed while the guest may still have it mapped).
    void set_reserved(uint32_t chan, bool on) { if (chan < WSMBUS_MAX_CHANNELS) reserved_[chan] = on; }

private:
    size_t find_run(size_t n) const {
        size_t run = 0;
        for (size_t i = 0; i < pages_.size(); i++) {
            run = pages_[i] ? 0 : run + 1;
            if (run == n) return i + 1 - n;
        }
        return SIZE_MAX;
    }

    uint8_t* shm_ = nullptr;
    uint64_t size_ = 0;
    std::vector<bool> pages_;
    bool reserved_[WSMBUS_MAX_CHANNELS] = {};
};

} // namespace wsm::bus
