#include "wsm/macfs/rev_client.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm_rev_ring.h"

#include <chrono>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#define WSMR_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#define WSMR_PAUSE() __builtin_ia32_pause()
#else
#define WSMR_PAUSE() ((void)0)
#endif

namespace wsm::macfs {

static uint64_t mono_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

const char* link_state_name(LinkState s) {
    switch (s) {
    case LinkState::Offline: return "offline";
    case LinkState::NoGuest: return "no-guest";
    case LinkState::Resetting: return "resetting";
    case LinkState::Live: return "live";
    }
    return "?";
}

RevClient::RevClient(void* base, size_t mapped, RevHost& host, RevOptions opt)
    : base_(static_cast<uint8_t*>(base)), mapped_(mapped), host_(host), opt_(opt) {
    nslots_ = WSMFS_REV_NSLOTS;
    static_assert(WSMFS_REV_NSLOTS <= 64, "slot table");
}

RevClient::~RevClient() { stop(); }

std::string RevClient::geometry_error() const {
    const char* e = base_ ? wsmr_check_geometry(base_, mapped_) : "not mapped";
    return e ? e : "";
}

void RevClient::start() {
    if (pump_thread_.joinable()) return;
    quit_ = false;
    pump_thread_ = std::thread([this] { pump(); });
}

void RevClient::stop() {
    if (!pump_thread_.joinable()) return;
    quit_ = true;
    host_.wake_self();
    pump_thread_.join();
    {
        std::lock_guard<std::mutex> g(mu_);
        if (attached_ && base_) wsmr_st32(&wsmr_hdr(base_)->ready, 0);   // the guest stops serving us
        attached_ = false;
    }
    set_state(LinkState::Offline);
    fail_inflight(lx::NOTCONN);
}

uint32_t RevClient::guest_status() const { return base_ ? wsmr_ld32(&wsmr_hdr(base_)->guest_status) : 0; }

static std::string bounded(const char* p, size_t cap) {
    size_t n = 0;
    while (n < cap && p[n]) ++n;
    return std::string(p, n);
}
std::string RevClient::guest_msg() const { return base_ ? bounded(wsmr_hdr(base_)->guest_msg, sizeof(wsmr_hdr(base_)->guest_msg)) : ""; }
std::string RevClient::guest_info() const { return base_ ? bounded(wsmr_hdr(base_)->guest_info, sizeof(wsmr_hdr(base_)->guest_info)) : ""; }
uint32_t RevClient::guest_config_gen() const { return base_ ? wsmr_ld32(&wsmr_hdr(base_)->guest_config_gen) : 0; }

RevStats RevClient::stats() const {
    std::lock_guard<std::mutex> g(stats_mu_);
    return stats_;
}

void RevClient::set_event_sink(std::function<void(const wsmfs_rev_event*, bool)> sink) {
    std::lock_guard<std::mutex> g(sink_mu_);
    event_sink_ = std::move(sink);
}
void RevClient::set_session_sink(std::function<void(uint64_t)> sink) {
    std::lock_guard<std::mutex> g(sink_mu_);
    session_sink_ = std::move(sink);
}

bool RevClient::set_config(const std::string& text) {
    if (!base_ || text.size() >= WSMFS_REV_CONFIG_MAX || text.find('\0') != std::string::npos) return false;
    auto* h = wsmr_hdr(base_);
    std::lock_guard<std::mutex> g(mu_);
    std::memcpy(h->config, text.data(), text.size());
    std::memset(h->config + text.size(), 0, WSMFS_REV_CONFIG_MAX - text.size());
    wsmr_fence();
    wsmr_st32(&h->config_gen, wsmr_ld32(&h->config_gen) + 1);
    wsmr_fence();
    if (wsmr_ld32(&h->guest_sleeping)) host_.wake_guest();
    return true;
}

// ---- requests ----------------------------------------------------------------------------------------------------
int RevClient::begin(Call& c, uint32_t timeout_ms) {
    c = Call{};
    const uint64_t deadline = host_.now_ms() + timeout_ms;
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        if (state() != LinkState::Live || quit_) return -lx::NOTCONN;
        for (uint32_t i = 0; i < nslots_; ++i) {
            if (slots_[i].st == SlotState::Free) {
                slots_[i].st = SlotState::Owned;
                c.slot = i;
                c.session = session_.load();
                c.req = wsmr_slot_req(base_, i);
                c.req_cap = WSMFS_REV_REQ_MAX;
                return 0;
            }
        }
        const uint64_t now = host_.now_ms();
        if (now >= deadline) return -lx::TIMEDOUT;
        free_cv_.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(deadline - now, 50)));
    }
}

void RevClient::complete_slot(uint32_t i, int err, uint32_t rsp_len) {
    SlotRec& s = slots_[i];
    {
        std::lock_guard<std::mutex> g(s.m);
        s.err = err;
        s.rsp_len = rsp_len;
        s.done.store(1, std::memory_order_release);
    }
    s.cv.notify_all();
}

int RevClient::run(Call& c, size_t req_len, size_t rsp_cap, uint32_t timeout_ms) {
    if (c.slot >= nslots_ || c.orphaned) return -lx::INVAL;
    if (req_len > WSMFS_REV_REQ_MAX) return -lx::BIG;
    if (rsp_cap > WSMFS_REV_RSP_MAX) rsp_cap = WSMFS_REV_RSP_MAX;
    SlotRec& s = slots_[c.slot];
    bool wake_guest = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (state() != LinkState::Live) return -lx::NOTCONN;
        if (session_.load() != c.session) return -lx::STALE;
        auto* sh = wsmr_slot_hdr(base_, c.slot);
        sh->req_len = static_cast<uint32_t>(req_len);
        sh->rsp_cap = static_cast<uint32_t>(rsp_cap);
        sh->tag = c.slot;
        sh->flags = 0;
        s.seq = seq_counter_++;
        if (seq_counter_ == 0) seq_counter_ = 1;
        s.done.store(0);
        s.err = 0;
        s.rsp_len = 0;
        s.st = SlotState::InFlight;
        s.t_submit_ns = mono_ns();
        inflight_.fetch_add(1);
        wake_guest = wsmr_host_submit(base_, c.slot, s.seq) != 0;
    }
    if (wake_guest) {
        host_.wake_guest();
        std::lock_guard<std::mutex> g(stats_mu_);
        stats_.guest_wakes++;
    }
    if (pump_sleeping_.load()) host_.wake_self();
    {
        std::lock_guard<std::mutex> g(stats_mu_);
        stats_.submitted++;
        stats_.bytes_out += req_len;
    }

    // wait: spin a little, then block
    const uint64_t spin_until = mono_ns() + uint64_t(opt_.waiter_spin_us) * 1000;
    while (!s.done.load(std::memory_order_acquire) && mono_ns() < spin_until) WSMR_PAUSE();
    const uint64_t deadline = host_.now_ms() + timeout_ms;
    {
        std::unique_lock<std::mutex> lk(s.m);
        while (!s.done.load(std::memory_order_acquire)) {
            const uint64_t now = host_.now_ms();
            if (now >= deadline) break;
            s.cv.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(deadline - now, 50)));
        }
    }
    if (!s.done.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> g(mu_);
            if (s.st == SlotState::InFlight) {
                s.st = SlotState::Orphan;     // the guest still owns the slot; the pump frees it on reply or reset
                c.orphaned = true;
                std::lock_guard<std::mutex> g2(stats_mu_);
                stats_.timeouts++;
                return -lx::TIMEDOUT;
            }
        }
        // the pump took the reply (or failed the slot) under mu_ and is about to set `done`: wait for it
        std::unique_lock<std::mutex> lk(s.m);
        s.cv.wait(lk, [&] { return s.done.load(std::memory_order_acquire) != 0; });
    }
    if (s.err) return -s.err;
    c.rsp = wsmr_slot_rsp(base_, c.slot);
    c.rsp_len = s.rsp_len;
    return 0;
}

void RevClient::end(Call& c) {
    if (c.slot >= nslots_ || c.orphaned) { c = Call{}; return; }
    {
        std::lock_guard<std::mutex> g(mu_);
        SlotRec& s = slots_[c.slot];
        if (s.st == SlotState::InFlight) {
            // run() returned an error while the request may still be with the guest (e.g. ESTALE raced): orphan it
            s.st = SlotState::Orphan;
        } else if (s.st != SlotState::Orphan) {
            s.st = SlotState::Free;
        }
    }
    free_cv_.notify_one();
    c = Call{};
}

// ---- pump ----------------------------------------------------------------------------------------------------------
void RevClient::fail_inflight(int err) {
    std::vector<uint32_t> fail;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (uint32_t i = 0; i < nslots_; ++i) {
            if (slots_[i].st == SlotState::InFlight) { slots_[i].st = SlotState::Done; fail.push_back(i); inflight_.fetch_sub(1); }
            else if (slots_[i].st == SlotState::Orphan) { slots_[i].st = SlotState::Free; inflight_.fetch_sub(1); }
        }
    }
    for (uint32_t i : fail) complete_slot(i, err, 0);
    if (!fail.empty()) {
        std::lock_guard<std::mutex> g(stats_mu_);
        stats_.failed_by_reset += fail.size();
    }
    free_cv_.notify_all();
}

bool RevClient::guest_alive(uint64_t now) {
    const uint64_t hb = wsmr_ld64(&wsmr_hdr(base_)->guest_heartbeat);
    if (hb != guest_hb_val_) { guest_hb_val_ = hb; guest_hb_seen_ms_ = now; }
    return hb != 0 && now - guest_hb_seen_ms_ < opt_.guest_dead_ms;
}

// Returns true if the session is live after this call.
bool RevClient::manage_session(uint64_t now) {
    auto* h = wsmr_hdr(base_);
    if (now - last_hb_ms_ >= opt_.heartbeat_ms) {
        wsmr_st64(&h->host_heartbeat, wsmr_ld64(&h->host_heartbeat) + 1);
        last_hb_ms_ = now;
    }
    const uint32_t dev = wsmr_ld32(&h->dev_epoch);
    const bool live = state() == LinkState::Live;

    if (!attached_) {
        std::lock_guard<std::mutex> g(mu_);
        wsmr_host_begin_reset(base_);
        attached_ = true;
        seen_dev_epoch_ = dev;
        reset_started_ms_ = now;
        set_state(LinkState::Resetting);
    } else if (live && (dev != seen_dev_epoch_ || wsmr_host_guest_changed(base_) || !wsmr_session_valid(base_))) {
        // the Mac restarted (daemon or whole VM): everything it was working on is lost
        {
            std::lock_guard<std::mutex> g(mu_);
            wsmr_st32(&h->ready, 0);
            wsmr_fence();
            seen_dev_epoch_ = dev;
            reset_started_ms_ = now;
            set_state(LinkState::Resetting);
        }
        fail_inflight(lx::IO);
    }

    if (state() != LinkState::Live) {
        if (wsmr_ld32(&h->ready) == 1 && wsmr_session_valid(base_)) {
            set_state(LinkState::Live);
        } else if (wsmr_host_may_reset(base_) && (wsmr_ld32(&h->ready) == 0 || wsmr_host_guest_changed(base_))) {
            std::lock_guard<std::mutex> g(mu_);
            wsmr_st32(&h->ready, 0);
            // nothing may be in flight from the old session: in-flight and orphans were failed/freed above
            for (uint32_t i = 0; i < nslots_; ++i) {
                if (slots_[i].st == SlotState::InFlight || slots_[i].st == SlotState::Orphan) {
                    if (slots_[i].st == SlotState::InFlight) { slots_[i].st = SlotState::Done; complete_slot(i, lx::IO, 0); }
                    else slots_[i].st = SlotState::Free;
                    inflight_.fetch_sub(1);
                }
            }
            wsmr_host_reset(base_);
            seen_dev_epoch_ = wsmr_ld32(&h->dev_epoch);
            if (wsmr_session_valid(base_)) {
                session_.fetch_add(1);
                set_state(LinkState::Live);
                {
                    std::lock_guard<std::mutex> g2(stats_mu_);
                    stats_.sessions++;
                }
                std::function<void(uint64_t)> sink;
                {
                    std::lock_guard<std::mutex> g3(sink_mu_);
                    sink = session_sink_;
                }
                if (sink) sink(session_.load());
            } else {
                set_state(LinkState::NoGuest);   // no guest yet: it will start and acknowledge, we reset again then
            }
            free_cv_.notify_all();
        } else if (wsmr_ld32(&h->guest_epoch) == 0 || !guest_alive(now)) {
            set_state(LinkState::NoGuest);
        }
    }
    if (state() == LinkState::Live && !guest_alive(now)) {
        // the daemon stopped answering (crashed without the kext noticing, or macOS is suspended): fail fast
        set_state(LinkState::NoGuest);
    } else if (state() == LinkState::NoGuest && wsmr_session_valid(base_) && guest_alive(now)) {
        set_state(LinkState::Live);
    }
    return state() == LinkState::Live;
}

bool RevClient::reap() {
    bool any = false;
    uint64_t e;
    int r;
    while ((r = wsmr_ring_pop(wsmr_cq(base_), &e)) == 1) {
        any = true;
        const uint32_t i = WSMFS_REV_ENTRY_SLOT(e), seq = WSMFS_REV_ENTRY_SEQ(e);
        bool complete = false, freed = false;
        uint32_t rsp_len = 0;
        uint64_t lat = 0;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (i >= nslots_ || slots_[i].seq != seq || (slots_[i].st != SlotState::InFlight && slots_[i].st != SlotState::Orphan)) {
                std::lock_guard<std::mutex> g2(stats_mu_);
                stats_.stale_replies++;
                continue;
            }
            rsp_len = wsmr_slot_hdr(base_, i)->rsp_len;
            if (rsp_len > WSMFS_REV_RSP_MAX) rsp_len = 0;
            lat = mono_ns() - slots_[i].t_submit_ns;
            if (slots_[i].st == SlotState::Orphan) { slots_[i].st = SlotState::Free; freed = true; }
            else { slots_[i].st = SlotState::Done; complete = true; }
            inflight_.fetch_sub(1);
        }
        if (complete) complete_slot(i, 0, rsp_len);
        if (freed) free_cv_.notify_one();
        std::lock_guard<std::mutex> g2(stats_mu_);
        stats_.completed++;
        stats_.bytes_in += rsp_len;
        stats_.lat_ns_total += lat;
        if (freed) stats_.orphans_reaped++;
    }
    if (r < 0) {
        // corrupt reply ring: the only safe thing is a new session
        std::lock_guard<std::mutex> g(mu_);
        wsmr_host_begin_reset(base_);
        set_state(LinkState::Resetting);
    }
    return any;
}

bool RevClient::drain_events() {
    wsmfs_rev_event ev;
    int overflow = 0, r, n = 0;
    std::function<void(const wsmfs_rev_event*, bool)> sink;
    {
        std::lock_guard<std::mutex> g(sink_mu_);
        sink = event_sink_;
    }
    while ((r = wsmr_ev_pop(base_, &ev, &overflow)) != 0) {
        if (overflow) { if (sink) sink(nullptr, true); std::lock_guard<std::mutex> g(stats_mu_); stats_.event_overflows++; overflow = 0; }
        if (r < 0) continue;
        ++n;
        if (sink) sink(&ev, false);
    }
    if (overflow) { if (sink) sink(nullptr, true); std::lock_guard<std::mutex> g(stats_mu_); stats_.event_overflows++; }
    if (n) { std::lock_guard<std::mutex> g(stats_mu_); stats_.events += n; }
    return n > 0;
}

void RevClient::pump() {
    uint64_t last_activity_ns = 0;
    auto* h = wsmr_hdr(base_);
    while (!quit_) {
        const uint64_t now = host_.now_ms();
        if (!base_ || !host_.device_alive() || wsmr_check_geometry(base_, mapped_)) {
            if (state() != LinkState::Offline) { set_state(LinkState::Offline); fail_inflight(lx::NOTCONN); }
            attached_ = false;   // re-attach (new epoch) when the device comes back
            host_.wait_doorbell(500);
            continue;
        }
        const bool live = manage_session(now);
        bool any = false;
        if (live) {
            any = reap();
            any = drain_events() || any;
        }
        if (any) { last_activity_ns = mono_ns(); continue; }
        if (inflight_.load() > 0 && mono_ns() - last_activity_ns < uint64_t(opt_.spin_us) * 1000) { WSMR_PAUSE(); continue; }
        // block: tell the guest to ring the doorbell, re-check, then wait
        pump_sleeping_.store(true);
        if (wsmr_prepare_sleep(&h->host_sleeping, wsmr_cq(base_))) {
            const auto* evr = wsmr_evr(base_);
            if (wsmr_ld32(&evr->head) == wsmr_ld32(&evr->tail) && !wsmr_ld32(&evr->overflow)) {
                const uint32_t ms = inflight_.load() > 0 ? 1 : (state() == LinkState::Live ? opt_.idle_wait_ms : 50);
                host_.wait_doorbell(ms);
            }
            wsmr_st32(&h->host_sleeping, 0);
        }
        pump_sleeping_.store(false);
        last_activity_ns = mono_ns();   // a short spin after every wake-up
    }
}

}  // namespace wsm::macfs
