#pragma once
// Window pictures over the WSM bus (WSMBUS_CLASS_WINDOW, docs/window-bus.md): the host end of the pipe that carries the
// wsm_winshot serve protocol instead of the ssh tunnel. Portable C++ (no Windows API): tests/bus/ runs it against the
// guest relay's C core over real rings.
//
// Two users in one process (wsmd):
//   - DeviceHost, on the bus thread: attach() when the guest relay opens the channel, detach() when it closes,
//     on_data() when the guest rang for this channel (data for us, or room after we waited).
//   - WinshotClient, on its own thread: begin() a session, then read() the helper's bytes and write() commands, exactly
//     like the TCP socket it uses otherwise. A session ends when the relay says so (its connection to wsm_winshot
//     closed), when the channel closes, or when a newer session begins.
// The rings are only touched under mu_, so detach() never races a reader: after it returns nothing reads the region.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <span>
#include <string>

#include "wsm/bus/ring.hpp"
#include "wsm/bus/wsm_bus_devices.h"

namespace wsm::devices::window {

class Link {
public:
    struct Stats {
        uint64_t sessions = 0, bytes_in = 0, bytes_out = 0, frames_in = 0, stale = 0, ring_errors = 0;
    };

    // ---- bus thread ----
    // tx = host->guest ring, rx = guest->host ring (HostBus::tx/rx of the channel); notify rings the guest.
    void attach(bus::Ring* tx, bus::Ring* rx, std::function<void()> notify) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            tx_ = tx; rx_ = rx; notify_ = std::move(notify);
            session_ = 0; ended_ = true; off_ = 0;
            ++attach_gen_;
        }
        cv_.notify_all();
    }
    void detach() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            tx_ = rx_ = nullptr; notify_ = nullptr;
            ended_ = true; off_ = 0;
        }
        cv_.notify_all();
    }
    void on_data() {
        { std::lock_guard<std::mutex> lk(mu_); }
        cv_.notify_all();
    }

    // ---- client thread ----
    bool attached() const { std::lock_guard<std::mutex> lk(mu_); return tx_ != nullptr; }
    // Waits up to ms for the relay to open the channel.
    bool wait_attached(int ms) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return tx_ != nullptr; });
    }
    // Starts a session: tells the relay to drop any older connection to the helper. Returns the session id (never 0),
    // or 0 when the channel is not open or the reset could not be queued within timeout_ms.
    uint32_t begin(int timeout_ms = 1000) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!tx_) return 0;
        uint32_t s = next_session_++;
        if (next_session_ == 0) next_session_ = 1;
        session_ = s; ended_ = false; off_ = 0;
        if (!put(lk, WSMBUS_WIN_RESET, {}, timeout_ms, s)) { ended_ = true; return 0; }
        stats_.sessions++;
        return s;
    }
    // Reads the helper's bytes of `session`. >0: bytes copied; 0: nothing within timeout_ms; -1: the session is over.
    int read(uint32_t session, uint8_t* buf, size_t cap, int timeout_ms) {
        std::unique_lock<std::mutex> lk(mu_);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (!rx_ || session != session_ || ended_) return -1;
            size_t got = 0;
            bus::Frame f;
            int rc = 0;
            while (got < cap && (rc = rx_->peek(f)) == 1) {
                if (f.hdr.aux != session || (f.hdr.type != WSMBUS_WIN_BYTES && f.hdr.type != WSMBUS_WIN_RESET)) {
                    stats_.stale++; off_ = 0; consume();
                    continue;
                }
                if (f.hdr.type == WSMBUS_WIN_RESET) {      // the relay lost the helper: this session is over
                    consume();
                    ended_ = true;
                    return got ? static_cast<int>(got) : -1;
                }
                const size_t n = std::min<size_t>(cap - got, f.hdr.len - off_);
                if (n) std::memcpy(buf + got, f.payload + off_, n);
                got += n; off_ += static_cast<uint32_t>(n);
                if (off_ >= f.hdr.len) { off_ = 0; stats_.frames_in++; consume(); }
            }
            if (got) { stats_.bytes_in += got; return static_cast<int>(got > 0x7fffffff ? 0x7fffffff : got); }
            if (rc != 0) { stats_.ring_errors++; ended_ = true; return -1; }   // corrupt ring: DeviceHost closes it
            if (std::chrono::steady_clock::now() >= until) return 0;
            if (!rx_->consumer_prepare_wait()) continue;   // data arrived meanwhile
            // The guest rings when it writes (it saw cons_wait); the bus thread then calls on_data(). The short cap
            // only bounds the cost of a lost doorbell.
            cv_.wait_until(lk, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
        }
    }
    // Sends command bytes in `session`. False when the session is over or the guest did not make room within timeout_ms.
    bool write(uint32_t session, const void* p, size_t n, int timeout_ms = 1000) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!tx_ || session != session_ || ended_) return false;
        auto* b = static_cast<const uint8_t*>(p);
        while (n) {
            const uint32_t chunk = static_cast<uint32_t>(std::min<size_t>(n, max_chunk()));
            if (!put(lk, WSMBUS_WIN_BYTES, {b, chunk}, timeout_ms, session)) return false;
            stats_.bytes_out += chunk;
            b += chunk; n -= chunk;
        }
        return true;
    }
    Stats stats() const { std::lock_guard<std::mutex> lk(mu_); return stats_; }

    // The descriptor DeviceHost announces.
    static wsmbus_window_desc descriptor() {
        wsmbus_window_desc d{};
        d.version = 1;
        d.flags = WSMBUS_WIN_DESC_LZ4;
        d.max_chunk = 0;
        return d;
    }

private:
    uint32_t max_chunk() const { return std::min<uint32_t>(tx_->max_payload(), 64u * 1024u); }
    void consume() {
        rx_->consume();
        if (rx_->take_producer_wake() && notify_) notify_();
    }
    // One frame into tx_, waiting for room (mu_ held via lk). The session must still be `session` after any wait.
    bool put(std::unique_lock<std::mutex>& lk, uint16_t type, std::span<const uint8_t> a, int timeout_ms, uint32_t session) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        const uint64_t gen = attach_gen_;
        for (;;) {
            if (!tx_ || attach_gen_ != gen || session_ != session) return false;
            int rc = tx_->write(type, 0, session, 0, a);
            if (rc == 0) {
                if (notify_) notify_();   // commands are rare: always ring (notify is cheap when the guest polls)
                return true;
            }
            if (rc != WSMBUS_E_AGAIN) { stats_.ring_errors++; return false; }
            if (std::chrono::steady_clock::now() >= until) return false;
            if (!tx_->producer_prepare_wait(static_cast<uint32_t>(a.size()))) continue;
            if (notify_) notify_();       // make sure the guest is draining
            cv_.wait_until(lk, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
        }
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bus::Ring* tx_ = nullptr;
    bus::Ring* rx_ = nullptr;
    std::function<void()> notify_;
    uint64_t attach_gen_ = 0;
    uint32_t next_session_ = 1, session_ = 0;
    bool ended_ = true;
    uint32_t off_ = 0;   // bytes of the frame at rx_'s tail already handed out (a read smaller than a frame)
    Stats stats_;
};

// The one link of this process: DeviceHost and WinshotClient both live in wsmd and meet here.
inline Link& link() {
    static Link l;
    return l;
}

} // namespace wsm::devices::window
