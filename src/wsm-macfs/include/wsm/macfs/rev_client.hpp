#pragma once
// RevClient: the HOST (Windows) end of the reverse channel (src/wsm-fs-kext/wsm_fs_proto.h, "REVERSE CHANNEL").
// It owns the slots, submits requests, reaps replies, runs the session state machine (attach, guest restart, device
// reset) and drains the Mac's change events. Portable C++20; everything OS-specific (the Windows events that reach QEMU,
// the QEMU process watch, the clock without sleep time) is behind RevHost so the same code runs in the Linux tests.
//
// Threads: any number of callers (WinFsp dispatcher threads) use begin()/run()/end(); one internal "pump" thread reaps
// the reply ring, drains events, heartbeats and resets the session. The pump spins while replies are outstanding (the
// Mac answers in microseconds under load) and blocks on the doorbell event otherwise (the guest rings it only when the
// host said it sleeps).
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct wsmfs_rev_event;

namespace wsm::macfs {

struct RevHost {
    virtual ~RevHost() = default;
    virtual void wake_guest() = 0;                         // host -> guest doorbell (QEMU raises the interrupt)
    virtual void wait_doorbell(uint32_t timeout_ms) = 0;   // block until wake_self() or the guest's RDOORBELL, or timeout
    virtual void wake_self() = 0;                          // make wait_doorbell() return (a new request was submitted)
    virtual uint64_t now_ms() = 0;                         // monotonic, excluding time the machine slept
    virtual bool device_alive() { return true; }           // is QEMU (the VM) still there?
};

enum class LinkState : int {
    Offline = 0,      // no device / QEMU gone / bad geometry
    NoGuest = 1,      // device there, but the Mac daemon does not run (or stopped answering)
    Resetting = 2,    // waiting for the guest to acknowledge a new session
    Live = 3,         // requests flow
};
const char* link_state_name(LinkState s);

struct RevOptions {
    uint32_t spin_us = 200;             // pump: keep polling this long after the last completion before blocking
    uint32_t waiter_spin_us = 30;       // caller: poll its own slot this long before blocking
    uint32_t heartbeat_ms = 250;
    uint32_t guest_dead_ms = 3000;      // guest heartbeat older than this: NoGuest (requests fail at once)
    uint32_t idle_wait_ms = 100;        // pump block when nothing is outstanding
};

struct RevStats {
    uint64_t submitted = 0, completed = 0, timeouts = 0, orphans_reaped = 0, stale_replies = 0, guest_wakes = 0;
    uint64_t sessions = 0, events = 0, event_overflows = 0, failed_by_reset = 0, bytes_out = 0, bytes_in = 0;
    uint64_t lat_ns_total = 0;
};

class RevClient {
public:
    // base: start of the reverse region (mapped, at least WSMFS_REV_SIZE bytes).
    RevClient(void* base, size_t mapped, RevHost& host, RevOptions opt = {});
    ~RevClient();
    RevClient(const RevClient&) = delete;
    RevClient& operator=(const RevClient&) = delete;

    std::string geometry_error() const;   // "" if usable
    void start();                         // attach and run the pump
    void stop();                          // detach: fails everything in flight with ENOTCONN

    LinkState state() const { return static_cast<LinkState>(state_.load()); }
    uint64_t session() const { return session_.load(); }   // +1 every time a new session became live
    uint32_t guest_status() const;
    std::string guest_msg() const;
    std::string guest_info() const;
    RevStats stats() const;

    // Change events from the Mac (called on the pump thread; keep it short). overflow = true: drop every cache.
    void set_event_sink(std::function<void(const wsmfs_rev_event* ev, bool overflow)> sink);
    // Called on the pump thread when a new session goes live (caches and handles of the old one are invalid).
    void set_session_sink(std::function<void(uint64_t session)> sink);
    // Writes the export configuration for the Mac daemon (hdr.config) and bumps config_gen. Max 2047 bytes.
    bool set_config(const std::string& text);
    uint32_t guest_config_gen() const;

    // ---- requests ----
    struct Call {
        uint32_t slot = UINT32_MAX;
        uint64_t session = 0;
        uint8_t* req = nullptr;          // request area (capacity req_cap)
        size_t req_cap = 0;
        const uint8_t* rsp = nullptr;    // valid after run() returned 0, until end()
        size_t rsp_len = 0;
        bool orphaned = false;
    };
    // Reserve a slot. 0, or -ENOTCONN (no live session / guest absent), -ETIMEDOUT (no free slot in time).
    int begin(Call& c, uint32_t timeout_ms);
    // Submit c.req[0..req_len) and wait for the reply (rsp_cap = how much reply the caller accepts). 0, or -ESTALE (the
    // session changed since begin: nodeids are invalid), -ENOTCONN, -ETIMEDOUT (the slot becomes an orphan), -EIO.
    int run(Call& c, size_t req_len, size_t rsp_cap, uint32_t timeout_ms);
    void end(Call& c);                   // give the slot back (no-op for an orphan)

private:
    enum class SlotState : uint8_t { Free, Owned, InFlight, Done, Orphan };
    struct SlotRec {
        SlotState st = SlotState::Free;
        uint32_t seq = 0;
        int err = 0;
        uint32_t rsp_len = 0;
        uint64_t t_submit_ns = 0;
        std::atomic<uint32_t> done{0};
        std::mutex m;
        std::condition_variable cv;
    };

    void pump();
    bool manage_session(uint64_t now);
    void fail_inflight(int err);
    bool reap();
    bool drain_events();
    void set_state(LinkState s) { state_.store(static_cast<int>(s)); }
    bool guest_alive(uint64_t now);
    void complete_slot(uint32_t i, int err, uint32_t rsp_len);

    uint8_t* base_;
    size_t mapped_;
    RevHost& host_;
    RevOptions opt_;

    std::atomic<int> state_{0};
    std::atomic<uint64_t> session_{0};
    std::atomic<bool> quit_{false};
    std::atomic<uint32_t> inflight_{0};
    std::atomic<bool> pump_sleeping_{false};
    std::thread pump_thread_;

    mutable std::mutex mu_;              // slot table, free list, SQ producer, session reset
    std::condition_variable free_cv_;
    SlotRec slots_[64];
    uint32_t nslots_ = 0;
    uint32_t seq_counter_ = 1;

    // pump-thread-only state
    uint32_t seen_dev_epoch_ = 0;
    bool attached_ = false;
    uint64_t last_hb_ms_ = 0, guest_hb_val_ = 0, guest_hb_seen_ms_ = 0;
    uint64_t reset_started_ms_ = 0;

    std::mutex sink_mu_;
    std::function<void(const wsmfs_rev_event*, bool)> event_sink_;
    std::function<void(uint64_t)> session_sink_;
    mutable std::mutex stats_mu_;
    RevStats stats_;
};

}  // namespace wsm::macfs
