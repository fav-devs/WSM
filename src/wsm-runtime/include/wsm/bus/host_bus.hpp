#pragma once
// Host endpoint of the WSM bus (docs/wsm-bus.md): formats the shared memory, speaks the control protocol on channel 0
// (HELLO, device announce/remove, open/close, ping/pong) and hands open channels to the device bridges (audio, camera,
// HID, status). Pure C++: no Windows API, the Transport hides the section and the events. Single-threaded by contract:
// one "bus thread" calls service()/run_once(); device threads only touch the Ring of a channel they own and call
// notify(), which is lock free.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "clock.hpp"
#include "layout.hpp"
#include "ring.hpp"
#include "transport.hpp"
#include "wsm_bus_proto.h"

namespace wsm::bus {

struct DeviceSpec {
    uint32_t dev_class = WSMBUS_CLASS_TEST;
    uint32_t dev_id = 0;
    uint32_t flags = WSMBUS_CHF_EXCLUSIVE;
    std::string name;
    std::vector<uint8_t> descriptor;     // class descriptor sent with DEV_ANNOUNCE (wsm_bus_devices.h)
    uint32_t h2g_bytes = 256 * 1024;     // ring data sizes (rounded up to powers of two)
    uint32_t g2h_bytes = 64 * 1024;
};

enum class ChanState { Free, Announced, Open, Closing };

class HostBus {
public:
    using Clock = std::function<uint64_t()>;
    struct Callbacks {
        std::function<int32_t(uint32_t chan, std::span<const uint8_t> params)> on_open;   // 0 = accept, else WSMBUS_E_*
        std::function<void(uint32_t chan, int32_t reason)> on_close;
        std::function<void(bool up)> on_session;
        std::function<void(uint32_t chan)> on_data;                                       // guest wrote to an open channel
    };

    HostBus(Transport& t, Clock now, Callbacks cb = {}) : t_(t), now_(std::move(now)), cb_(std::move(cb)) {}

    // Format the shared memory for a new epoch (must differ from the previous one; wsmd uses a counter it persists or the
    // time). Devices announced before stay registered and are announced again once the guest says HELLO.
    int attach(uint32_t epoch) {
        int rc = layout_.format(t_.shm(), t_.size(), epoch, now_());
        if (rc) return rc;
        rc = layout_.rings(WSMBUS_CONTROL_CHAN, ctl_tx_, ctl_rx_);
        if (rc) return rc;
        epoch_ = epoch;
        session_ = false;
        guest_epoch_ = 0;
        for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++) {
            auto& ch = ch_[c];
            if (ch.state == ChanState::Free) continue;
            if (ch.state != ChanState::Announced && cb_.on_close) cb_.on_close(c, WSMBUS_CLOSE_DEVICE_GONE);
            ch.state = ChanState::Free;
            if (ch.removing) { ch = Chan{}; continue; }
            if (layout_.alloc(c, ch.spec.h2g_bytes, ch.spec.g2h_bytes, ch.spec.dev_class, ch.spec.dev_id, ch.spec.flags, ch.spec.name) == 0) {
                ch.state = ChanState::Announced;
                ch.gen = chan_desc(t_.shm(), c)->gen;
            }
        }
        return 0;
    }
    void detach() {
        if (!epoch_) return;
        for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++)
            if ((ch_[c].state == ChanState::Open || ch_[c].state == ChanState::Closing) && cb_.on_close) cb_.on_close(c, WSMBUS_CLOSE_NORMAL);
        detail::store_rel(shm_hdr(t_.shm())->host_state, static_cast<uint32_t>(WSMBUS_PEER_GONE));
        t_.interrupt_guest();
        set_session(false);
        epoch_ = 0;
    }

    // Register a device; it is announced now if the guest is connected, else at its HELLO. Returns the channel (> 0) or < 0.
    int announce(DeviceSpec spec) {
        if (!epoch_) return WSMBUS_E_AGAIN;
        if (spec.descriptor.size() > 4096) return WSMBUS_E_TOOBIG;
        int c = layout_.free_channel();
        if (c < 0) return WSMBUS_E_AGAIN;
        int rc = layout_.alloc(static_cast<uint32_t>(c), spec.h2g_bytes, spec.g2h_bytes, spec.dev_class, spec.dev_id, spec.flags, spec.name);
        if (rc) return rc;
        auto& ch = ch_[c];
        ch = Chan{};
        ch.spec = std::move(spec);
        ch.state = ChanState::Announced;
        ch.gen = chan_desc(t_.shm(), static_cast<uint32_t>(c))->gen;
        if (session_) send_announce(static_cast<uint32_t>(c));
        return c;
    }
    // Device gone on Windows. An open channel is closed first; the region is reused only after the guest's CLOSE_ACK
    // (the guest kext revokes user mappings before it acknowledges).
    int remove(uint32_t chan) {
        if (!valid(chan)) return WSMBUS_E_NOENT;
        auto& ch = ch_[chan];
        if (ch.state == ChanState::Open || ch.state == ChanState::Closing) {
            ch.removing = true;
            if (ch.state == ChanState::Open) return close(chan, WSMBUS_CLOSE_DEVICE_GONE);
            return 0;
        }
        finish_remove(chan);
        return 0;
    }
    // Host-initiated close (device disabled in the Manager, Windows consent withdrawn...).
    int close(uint32_t chan, int32_t reason) {
        if (!valid(chan) || ch_[chan].state != ChanState::Open) return WSMBUS_E_NOENT;
        auto& ch = ch_[chan];
        ch.state = ChanState::Closing;
        ch.close_reason = reason;
        detail::store_rel(chan_desc(t_.shm(), chan)->state, static_cast<uint32_t>(WSMBUS_CH_CLOSING));
        if (cb_.on_close) cb_.on_close(chan, reason);
        if (!session_) {   // nobody to acknowledge
            closed(chan);
            return 0;
        }
        wsmbus_ctl_chan m{chan, ch.gen, reason, 0};
        return send(WSMBUS_CTL_CLOSE, as_bytes(m));
    }

    // Handle everything pending. Returns the number of control messages handled, or < 0 if the control ring is corrupt
    // (then the host re-formats with a new epoch: the guest notices and starts over).
    int service() {
        if (!epoch_) return 0;
        auto* h = shm_hdr(t_.shm());
        uint32_t gs = detail::load_acq(h->guest_state), ge = detail::load_acq(h->guest_epoch);
        if (session_ && (gs != WSMBUS_PEER_READY || ge != guest_epoch_)) guest_gone();
        uint64_t pending = detail::exchange(h->g2h_pending, uint64_t{0});
        int handled = 0;
        for (;;) {
            Frame f;
            int rc = ctl_rx_.peek(f);
            if (rc == 0) break;
            if (rc < 0) {
                errors_++;
                return WSMBUS_E_IO;
            }
            handle(f);
            ctl_rx_.consume();
            handled++;
        }
        if (ctl_rx_.take_producer_wake()) notify(WSMBUS_CONTROL_CHAN);
        for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++)
            if (((pending >> c) & 1) && ch_[c].state == ChanState::Open && cb_.on_data) cb_.on_data(c);
        return handled;
    }
    // Sleep until a doorbell (or timeout), then service. The usual bus-thread loop body.
    int run_once(uint32_t timeout_ms) {
        if (prepare_sleep()) t_.wait_doorbell(timeout_ms);
        return service();
    }

    // Rings of an open channel: tx = host->guest, rx = guest->host. nullptr if not open.
    // Also valid inside on_open for the channel being opened.
    Ring* tx(uint32_t chan) { return valid(chan) && (ch_[chan].state == ChanState::Open || chan == opening_) ? &ch_[chan].h2g : nullptr; }
    Ring* rx(uint32_t chan) { return valid(chan) && (ch_[chan].state == ChanState::Open || chan == opening_) ? &ch_[chan].g2h : nullptr; }

    // After writing to a ring: mark the channel pending and interrupt the guest if it is asleep. Lock free.
    void notify(uint32_t chan) {
        auto* h = shm_hdr(t_.shm());
        detail::fetch_or(h->h2g_pending, uint64_t{1} << (chan & 63));
        detail::full_fence();
        if (detail::load_rlx(h->guest_want_irq) && detail::exchange(h->guest_want_irq, 0u)) t_.interrupt_guest();
    }
    // Returns true if the bus thread may sleep (and has asked the guest to ring the doorbell).
    bool prepare_sleep() {
        auto* h = shm_hdr(t_.shm());
        detail::store_rel(h->host_want_doorbell, 1u);
        detail::full_fence();
        if (detail::load_acq(h->g2h_pending) != 0) {
            detail::store_rel(h->host_want_doorbell, 0u);
            return false;
        }
        return true;
    }
    int ping() {
        if (!session_) return WSMBUS_E_AGAIN;
        wsmbus_ctl_ping q{};
        q.id = ++ping_id_;
        q.t1 = now_();
        return send(WSMBUS_CTL_PING, as_bytes(q));
    }

    bool session_up() const { return session_; }
    uint32_t guest_epoch() const { return guest_epoch_; }
    uint32_t epoch() const { return epoch_; }
    uint64_t errors() const { return errors_; }
    const ClockSync& clock() const { return clock_; }   // peer = guest, local = host
    ChanState state(uint32_t chan) const { return valid(chan) ? ch_[chan].state : ChanState::Free; }
    const DeviceSpec* spec(uint32_t chan) const { return valid(chan) && ch_[chan].state != ChanState::Free ? &ch_[chan].spec : nullptr; }
    uint32_t gen(uint32_t chan) const { return valid(chan) ? ch_[chan].gen : 0; }
    std::string guest_agent() const { return guest_agent_; }
    Layout& layout() { return layout_; }

private:
    struct Chan {
        DeviceSpec spec;
        ChanState state = ChanState::Free;
        uint32_t gen = 0;
        int32_t close_reason = 0;
        bool removing = false;
        Ring h2g, g2h;
    };

    static bool valid(uint32_t chan) { return chan >= 1 && chan < WSMBUS_MAX_CHANNELS; }

    int send(uint16_t type, std::span<const uint8_t> a, std::span<const uint8_t> b = {}) {
        int rc = ctl_tx_.write(type, 0, 0, now_(), a, b);
        if (rc) {
            errors_++;
            return rc;
        }
        notify(WSMBUS_CONTROL_CHAN);
        return 0;
    }
    void send_announce(uint32_t chan) {
        const auto& ch = ch_[chan];
        wsmbus_ctl_announce a{};
        a.chan = chan;
        a.gen = ch.gen;
        a.dev_class = ch.spec.dev_class;
        a.dev_id = ch.spec.dev_id;
        a.flags = ch.spec.flags;
        a.desc_len = static_cast<uint32_t>(ch.spec.descriptor.size());
        std::memcpy(a.name, chan_desc(t_.shm(), chan)->name, sizeof(a.name));
        send(WSMBUS_CTL_DEV_ANNOUNCE, as_bytes(a), ch.spec.descriptor);
    }
    void set_session(bool up) {
        if (session_ == up) return;
        session_ = up;
        if (cb_.on_session) cb_.on_session(up);
    }
    // Back to ANNOUNCED with fresh rings.
    void closed(uint32_t chan) {
        auto& ch = ch_[chan];
        ch.state = ChanState::Announced;
        ch.h2g = Ring{};
        ch.g2h = Ring{};
        layout_.reset_rings(chan);
        detail::store_rel(chan_desc(t_.shm(), chan)->state, static_cast<uint32_t>(WSMBUS_CH_ANNOUNCED));
        if (ch.removing) finish_remove(chan);
    }
    void finish_remove(uint32_t chan) {
        auto& ch = ch_[chan];
        uint32_t gen = ch.gen;
        layout_.release(chan);
        ch = Chan{};
        if (session_) {
            wsmbus_ctl_chan m{chan, gen, 0, 0};
            send(WSMBUS_CTL_DEV_REMOVE, as_bytes(m));
        }
    }
    void guest_gone() {
        for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++) {
            auto& ch = ch_[c];
            if (ch.state == ChanState::Open) {
                if (cb_.on_close) cb_.on_close(c, WSMBUS_CLOSE_CLIENT_DIED);
                closed(c);
            } else if (ch.state == ChanState::Closing) {
                closed(c);
            }
        }
        set_session(false);
    }

    void handle(const Frame& f) {
        switch (f.hdr.type) {
        case WSMBUS_CTL_HELLO: {
            wsmbus_ctl_hello h{};
            if (f.hdr.len < sizeof(h)) { errors_++; return; }
            std::memcpy(&h, f.payload, sizeof(h));
            if (session_ && h.epoch != guest_epoch_) guest_gone();   // guest driver restarted
            wsmbus_ctl_hello ack{};
            ack.major = WSMBUS_PROTO_MAJOR;
            ack.minor = WSMBUS_PROTO_MINOR;
            ack.role = WSMBUS_ROLE_HOST;
            ack.features = WSMBUS_FEAT_CLOCK_SYNC | WSMBUS_FEAT_CREDITS | WSMBUS_FEAT_FRAGMENTS;
            ack.epoch = epoch_;
            ack.status = (h.major == WSMBUS_PROTO_MAJOR && h.role == WSMBUS_ROLE_GUEST) ? 0 : WSMBUS_E_VERSION;
            std::snprintf(ack.agent, sizeof(ack.agent), "wsmd bus host %u.%u", WSMBUS_PROTO_MAJOR, WSMBUS_PROTO_MINOR);
            send(WSMBUS_CTL_HELLO_ACK, as_bytes(ack));
            if (ack.status != 0) { errors_++; return; }
            guest_epoch_ = h.epoch;
            h.agent[sizeof(h.agent) - 1] = 0;
            guest_agent_ = h.agent;
            features_ = h.features & ack.features;
            set_session(true);
            for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++)
                if (ch_[c].state == ChanState::Announced) send_announce(c);
            return;
        }
        case WSMBUS_CTL_OPEN: {
            wsmbus_ctl_chan m{};
            if (f.hdr.len < sizeof(m)) { errors_++; return; }
            std::memcpy(&m, f.payload, sizeof(m));
            if (m.params_len > f.hdr.len - sizeof(m)) { errors_++; return; }
            int32_t status = 0;
            if (!valid(m.chan) || ch_[m.chan].state == ChanState::Free) status = WSMBUS_E_NOENT;
            else if (ch_[m.chan].gen != m.gen) status = WSMBUS_E_STALE;
            else if (ch_[m.chan].state != ChanState::Announced || ch_[m.chan].removing) status = WSMBUS_E_BUSY;
            if (status == 0) {
                auto& ch = ch_[m.chan];
                layout_.reset_rings(m.chan);
                if (layout_.rings(m.chan, ch.h2g, ch.g2h) != 0) status = WSMBUS_E_IO;
                else if (cb_.on_open) {
                    opening_ = m.chan;   // tx()/rx() work inside on_open: the runner it starts needs the rings
                    status = cb_.on_open(m.chan, {f.payload + sizeof(m), m.params_len});
                    opening_ = 0;
                }
                if (status == 0) {
                    ch.state = ChanState::Open;
                    detail::store_rel(chan_desc(t_.shm(), m.chan)->state, static_cast<uint32_t>(WSMBUS_CH_OPEN));
                } else {
                    ch.h2g = Ring{};
                    ch.g2h = Ring{};
                }
            }
            wsmbus_ctl_chan ack{m.chan, m.gen, status, 0};
            send(WSMBUS_CTL_OPEN_ACK, as_bytes(ack));
            return;
        }
        case WSMBUS_CTL_CLOSE: {
            wsmbus_ctl_chan m{};
            if (f.hdr.len < sizeof(m)) { errors_++; return; }
            std::memcpy(&m, f.payload, sizeof(m));
            if (!valid(m.chan) || ch_[m.chan].gen != m.gen) { errors_++; return; }
            auto& ch = ch_[m.chan];
            if (ch.state == ChanState::Open) {
                if (cb_.on_close) cb_.on_close(m.chan, m.status);
                closed(m.chan);
            } else if (ch.state == ChanState::Closing) {
                closed(m.chan);   // both sides closed at once: our CLOSE's ACK will be stale and ignored
            }
            wsmbus_ctl_chan ack{m.chan, m.gen, m.status, 0};
            send(WSMBUS_CTL_CLOSE_ACK, as_bytes(ack));
            return;
        }
        case WSMBUS_CTL_CLOSE_ACK: {
            wsmbus_ctl_chan m{};
            if (f.hdr.len < sizeof(m)) { errors_++; return; }
            std::memcpy(&m, f.payload, sizeof(m));
            if (valid(m.chan) && ch_[m.chan].gen == m.gen && ch_[m.chan].state == ChanState::Closing) closed(m.chan);
            return;
        }
        case WSMBUS_CTL_PING: {
            wsmbus_ctl_ping q{};
            if (f.hdr.len < sizeof(q)) { errors_++; return; }
            std::memcpy(&q, f.payload, sizeof(q));
            q.t2 = now_();
            q.t3 = now_();
            send(WSMBUS_CTL_PONG, as_bytes(q));
            return;
        }
        case WSMBUS_CTL_PONG: {
            wsmbus_ctl_ping q{};
            if (f.hdr.len < sizeof(q)) { errors_++; return; }
            std::memcpy(&q, f.payload, sizeof(q));
            if (q.id == ping_id_) clock_.add(q.t1, q.t2, q.t3, now_());
            return;
        }
        case WSMBUS_CTL_ERROR:
            return;
        default:
            errors_++;   // unknown (newer minor): ignored
            return;
        }
    }

    Transport& t_;
    Clock now_;
    Callbacks cb_;
    Layout layout_;
    Ring ctl_tx_, ctl_rx_;
    std::array<Chan, WSMBUS_MAX_CHANNELS> ch_{};
    uint32_t epoch_ = 0, guest_epoch_ = 0, ping_id_ = 0, opening_ = 0;
    uint64_t features_ = 0, errors_ = 0;
    bool session_ = false;
    std::string guest_agent_;
    ClockSync clock_;
};

} // namespace wsm::bus
