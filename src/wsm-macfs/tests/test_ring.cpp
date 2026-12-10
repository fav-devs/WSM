// Reverse-channel ring and session tests (wsm_rev_ring.h on top of wsm_fs_proto.h): ordering, wraparound, full and
// corrupt rings, out-of-order completion under threads, epoch/session rules, device reset, event overflow.
#include "test_util.hpp"
#include "wsm_rev_ring.h"

#include <atomic>
#include <memory>
#include <random>
#include <thread>

namespace {
struct Region {
    std::unique_ptr<uint8_t[]> mem{new uint8_t[WSMFS_REV_SIZE]};
    void* base() { return mem.get(); }
    Region() { wsmr_device_init(base(), 1, 1234); }
};

// Bring a fresh region to a VALID session the way the two sides do it.
void make_valid(void* b, uint32_t guest_epoch = 0x1234567) {
    wsmr_host_begin_reset(b);
    wsmr_guest_start(b, guest_epoch);
    if (wsmr_guest_must_ack(b)) wsmr_guest_ack(b);
    if (wsmr_host_may_reset(b)) wsmr_host_reset(b);
}
}  // namespace

TEST(geometry) {
    Region r;
    CHECK(wsmr_check_geometry(r.base(), WSMFS_REV_SIZE) == nullptr);
    CHECK(wsmr_check_geometry(r.base(), WSMFS_REV_SIZE - 1) != nullptr);
    wsmr_hdr(r.base())->magic = 0;
    CHECK(wsmr_check_geometry(r.base(), WSMFS_REV_SIZE) != nullptr);
    wsmr_device_init(r.base(), 1, 1);
    wsmr_hdr(r.base())->nslots = 25;
    CHECK(wsmr_check_geometry(r.base(), WSMFS_REV_SIZE) != nullptr);
    // layout: the last slot ends inside the region
    CHECK(WSMFS_REV_SLOT_BASE + (uint64_t)WSMFS_REV_NSLOTS * WSMFS_REV_SLOT_SIZE <= WSMFS_REV_SIZE);
    CHECK(WSMFS_REV_EV_OFF + (uint64_t)WSMFS_REV_EV_ENTRIES * sizeof(wsmfs_rev_event) <= WSMFS_REV_SLOT_BASE);
    CHECK(WSMFS_REV_OFF + (uint64_t)WSMFS_REV_SIZE == 128ull * 1024 * 1024);
    CHECK(WSMFS_SLOT_BASE + (uint64_t)WSMFS_NSLOTS * WSMFS_SLOT_SIZE <= WSMFS_REV_OFF);
}

TEST(ring_fifo_full_wrap) {
    Region r;
    auto* q = wsmr_sq(r.base());
    uint64_t e = 0;
    CHECK_EQ(wsmr_ring_pop(q, &e), 0);
    // start near the u32 wrap so the free-running indices overflow during the test
    q->head = 0xFFFFFFF0u;
    q->tail = 0xFFFFFFF0u;
    for (uint32_t round = 0; round < 5; ++round) {
        for (uint32_t i = 0; i < WSMFS_REV_RING_ENTRIES; ++i) CHECK_EQ(wsmr_ring_push(q, WSMFS_REV_ENTRY(i, round * 1000 + i)), 0);
        CHECK_EQ(wsmr_ring_push(q, 1), -1);   // full
        for (uint32_t i = 0; i < WSMFS_REV_RING_ENTRIES; ++i) {
            CHECK_EQ(wsmr_ring_pop(q, &e), 1);
            CHECK_EQ(WSMFS_REV_ENTRY_SLOT(e), i);
            CHECK_EQ(WSMFS_REV_ENTRY_SEQ(e), round * 1000 + i);
        }
        CHECK_EQ(wsmr_ring_pop(q, &e), 0);
        CHECK(wsmr_ring_empty(q));
    }
    CHECK(q->head < 0x1000u);   // wrapped
}

TEST(ring_corrupt) {
    Region r;
    auto* q = wsmr_sq(r.base());
    uint64_t e = 0;
    q->head = 1000;   // a producer index that is impossible relative to the tail
    q->tail = 0;
    CHECK_EQ(wsmr_ring_pop(q, &e), -1);
    CHECK_EQ(q->tail, 0u);   // nothing consumed
    uint32_t slot, seq, bad = 0;
    make_valid(r.base());
    q->head = 500;
    CHECK_EQ(wsmr_guest_take(r.base(), &slot, &seq, &bad), -1);
}

TEST(guest_take_skips_bogus_entries) {
    Region r;
    void* b = r.base();
    make_valid(b);
    CHECK(wsmr_session_valid(b));
    auto* sq = wsmr_sq(b);
    // slot out of range, seq mismatch, state not SUBMITTED, then a good one
    wsmr_ring_push(sq, WSMFS_REV_ENTRY(WSMFS_REV_NSLOTS, 1));
    wsmr_slot_hdr(b, 3)->seq = 7;
    wsmr_slot_hdr(b, 3)->state = WSMFS_REV_SUBMITTED;
    wsmr_ring_push(sq, WSMFS_REV_ENTRY(3, 8));
    wsmr_slot_hdr(b, 4)->seq = 9;
    wsmr_slot_hdr(b, 4)->state = WSMFS_REV_FREE;
    wsmr_ring_push(sq, WSMFS_REV_ENTRY(4, 9));
    CHECK_EQ(wsmr_host_submit(b, 5, 42), 0);
    uint32_t slot = 99, seq = 0, bad = 0;
    CHECK_EQ(wsmr_guest_take(b, &slot, &seq, &bad), 1);
    CHECK_EQ(slot, 5u);
    CHECK_EQ(seq, 42u);
    CHECK_EQ(bad, 3u);
    CHECK_EQ(wsmr_slot_hdr(b, 5)->state, (uint32_t)WSMFS_REV_BUSY);
    // the same entry submitted twice is served once
    wsmr_ring_push(sq, WSMFS_REV_ENTRY(5, 42));
    CHECK_EQ(wsmr_guest_take(b, &slot, &seq, &bad), 0);
    CHECK_EQ(bad, 4u);
    // completion: sleeping host must be woken
    wsmr_hdr(b)->host_sleeping = 1;
    CHECK_EQ(wsmr_guest_complete(b, 5, 42, 16), 1);
    wsmr_hdr(b)->host_sleeping = 0;
    uint64_t e = 0;
    CHECK_EQ(wsmr_ring_pop(wsmr_cq(b), &e), 1);
    CHECK_EQ(e, WSMFS_REV_ENTRY(5, 42));
    CHECK_EQ(wsmr_slot_hdr(b, 5)->rsp_len, 16u);
    // a sleeping guest must be woken on submit
    wsmr_hdr(b)->guest_sleeping = 1;
    CHECK_EQ(wsmr_host_submit(b, 6, 43), 1);
}

TEST(sleep_handshake) {
    Region r;
    void* b = r.base();
    auto* h = wsmr_hdr(b);
    CHECK_EQ(wsmr_prepare_sleep(&h->guest_sleeping, wsmr_sq(b)), 1);
    CHECK_EQ(h->guest_sleeping, 1u);
    h->guest_sleeping = 0;
    wsmr_ring_push(wsmr_sq(b), 1);
    CHECK_EQ(wsmr_prepare_sleep(&h->guest_sleeping, wsmr_sq(b)), 0);   // work arrived: do not block
    CHECK_EQ(h->guest_sleeping, 0u);
}

TEST(session_attach_then_guest) {
    Region r;
    void* b = r.base();
    auto* h = wsmr_hdr(b);
    CHECK(!wsmr_session_valid(b));
    // host attaches before any guest: may reset at once (guest_epoch == 0), but the session is not valid
    const uint32_t he = wsmr_host_begin_reset(b);
    CHECK(he != 0);
    CHECK(wsmr_host_may_reset(b));
    wsmr_host_reset(b);
    CHECK(!wsmr_session_valid(b));
    // the guest starts: it is quiescent for the current host epoch; the host sees it changed and resets
    const uint32_t ge = wsmr_guest_start(b, 777);
    CHECK_EQ(ge, 777u);
    CHECK(!wsmr_guest_must_ack(b));
    CHECK(wsmr_host_guest_changed(b));
    CHECK(!wsmr_session_valid(b));
    h->ready = 0;
    CHECK(wsmr_host_may_reset(b));
    wsmr_host_reset(b);
    CHECK(wsmr_session_valid(b));
    CHECK_EQ(h->host_ack, 777u);
}

TEST(session_guest_then_host_and_reattach) {
    Region r;
    void* b = r.base();
    auto* h = wsmr_hdr(b);
    wsmr_guest_start(b, 5);
    CHECK(!wsmr_session_valid(b));
    wsmr_host_begin_reset(b);
    // the guest has not acknowledged the new host epoch: no reset allowed yet
    CHECK(wsmr_guest_must_ack(b));
    CHECK(!wsmr_host_may_reset(b));
    wsmr_guest_ack(b);
    CHECK(wsmr_host_may_reset(b));
    wsmr_host_reset(b);
    CHECK(wsmr_session_valid(b));
    // put traffic in the rings, then the host re-attaches (e.g. the service restarted): ready drops at once
    wsmr_host_submit(b, 0, 1);
    wsmr_ev_push(b, WSMFS_REV_EV_CHANGED, "Home/a", 6, 0);
    wsmr_host_begin_reset(b);
    CHECK(!wsmr_session_valid(b));
    CHECK(!wsmr_host_may_reset(b));
    // a guest that (wrongly) checks validity sees invalid and must not touch the rings
    uint32_t s, q, bad = 0;
    (void)s; (void)q; (void)bad;
    wsmr_guest_ack(b);
    wsmr_host_reset(b);
    CHECK(wsmr_session_valid(b));
    CHECK(wsmr_ring_empty(wsmr_sq(b)));
    CHECK(wsmr_ring_empty(wsmr_cq(b)));
    CHECK_EQ(wsmr_evr(b)->head, 0u);
    CHECK_EQ(wsmr_slot_hdr(b, 0)->state, (uint32_t)WSMFS_REV_FREE);
    CHECK(h->host_epoch >= 2u);
}

TEST(session_epoch_wrap_and_guest_restart) {
    Region r;
    void* b = r.base();
    auto* h = wsmr_hdr(b);
    h->host_epoch = 0xFFFFFFFFu;
    CHECK_EQ(wsmr_host_begin_reset(b), 1u);   // skips 0
    wsmr_guest_start(b, 0);                   // 0 is replaced by a non-zero value
    CHECK(h->guest_epoch != 0u);
    const uint32_t old = h->guest_epoch;
    CHECK(wsmr_guest_start(b, old) != old);   // the same value is never reused
    CHECK(h->guest_epoch != 0u);
    wsmr_host_reset(b);
    CHECK(wsmr_session_valid(b));
    // guest restart while valid: the session becomes invalid at once
    wsmr_guest_start(b, 99);
    CHECK(!wsmr_session_valid(b));
    CHECK(wsmr_host_guest_changed(b));
}

TEST(device_reset) {
    Region r;
    void* b = r.base();
    auto* h = wsmr_hdr(b);
    make_valid(b);
    CHECK(wsmr_session_valid(b));
    const uint32_t dev = h->dev_epoch, he = h->host_epoch;
    std::snprintf(h->guest_msg, sizeof h->guest_msg, "x");
    h->guest_heartbeat = 50;
    wsmr_device_init(b, 0, 4321);   // the Mac rebooted
    CHECK_EQ(h->dev_epoch, dev + 1);
    CHECK_EQ(h->host_epoch, he);    // host fields kept
    CHECK_EQ(h->guest_epoch, 0u);
    CHECK_EQ(h->guest_ack, 0u);
    CHECK_EQ(h->guest_heartbeat, 0ull);
    CHECK_EQ(h->guest_msg[0], 0);
    CHECK_EQ(h->qemu_pid, 4321u);
    CHECK(!wsmr_session_valid(b));
    CHECK(wsmr_host_may_reset(b));  // no guest: the host may reset at once
}

TEST(events_order_overflow_corrupt) {
    Region r;
    void* b = r.base();
    wsmfs_rev_event ev;
    int ovf = 0;
    CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), 0);
    CHECK_EQ(ovf, 0);
    for (uint32_t i = 0; i < WSMFS_REV_EV_ENTRIES; ++i) {
        const std::string p = "Home/f" + std::to_string(i);
        CHECK_EQ(wsmr_ev_push(b, WSMFS_REV_EV_CHANGED, p.data(), p.size(), i), 0);
    }
    CHECK_EQ(wsmr_ev_push(b, WSMFS_REV_EV_CHANGED, "x", 1, 0), -1);   // full: dropped, overflow set
    CHECK_EQ(wsmr_evr(b)->overflow, 1u);
    for (uint32_t i = 0; i < WSMFS_REV_EV_ENTRIES; ++i) {
        CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), 1);
        const std::string p = "Home/f" + std::to_string(i);
        CHECK(ev.path_len == p.size() && std::memcmp(ev.path, p.data(), p.size()) == 0);
        CHECK_EQ(ev.fse_flags, i);
    }
    CHECK_EQ(ovf, 1);
    CHECK_EQ(wsmr_evr(b)->overflow, 0u);
    // a path longer than an event: dropped with overflow
    std::string longp(WSMFS_REV_EV_PATH_MAX + 1, 'a');
    CHECK_EQ(wsmr_ev_push(b, WSMFS_REV_EV_SUBTREE, longp.data(), longp.size(), 0), -1);
    std::string maxp(WSMFS_REV_EV_PATH_MAX, 'b');
    CHECK_EQ(wsmr_ev_push(b, WSMFS_REV_EV_SUBTREE, maxp.data(), maxp.size(), 0), 0);
    ovf = 0;
    CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), 1);
    CHECK_EQ(ovf, 1);
    CHECK_EQ(ev.path_len, WSMFS_REV_EV_PATH_MAX);
    // corrupt: a bogus path_len is turned into "drop everything"
    wsmr_ev_push(b, WSMFS_REV_EV_CHANGED, "a", 1, 0);
    wsmr_ev(b, wsmr_evr(b)->tail)->path_len = 5000;
    CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), 1);
    CHECK_EQ(ev.kind, (uint32_t)WSMFS_REV_EV_ALL);
    CHECK_EQ(ev.path_len, 0u);
    // corrupt indices: resync and report overflow
    wsmr_evr(b)->head = wsmr_evr(b)->tail + 100000;
    ovf = 0;
    CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), -1);
    CHECK_EQ(ovf, 1);
    CHECK_EQ(wsmr_ev_pop(b, &ev, &ovf), 0);
}

// Host submits from several threads (under a lock, as RevClient does), the guest dispatcher hands requests to workers
// that complete them out of order with random delays; the host reaps and checks each reply belongs to its request.
TEST(threaded_out_of_order) {
    Region r;
    void* b = r.base();
    make_valid(b);
    constexpr int kWorkers = 6;
    constexpr uint32_t kTotal = 200000;
    std::atomic<bool> stop{false};
    std::mutex sq_mu, cq_mu, q_mu;
    std::vector<std::pair<uint32_t, uint32_t>> work;   // guest queue: (slot, seq)
    std::condition_variable q_cv;
    std::atomic<uint64_t> served{0}, stale{0}, mismatched{0};

    std::thread dispatcher([&] {
        while (!stop.load()) {
            uint32_t slot, seq, bad = 0;
            int got = 0;
            while (wsmr_guest_take(b, &slot, &seq, &bad) == 1) {
                std::lock_guard<std::mutex> g(q_mu);
                work.emplace_back(slot, seq);
                ++got;
            }
            if (got) q_cv.notify_all(); else std::this_thread::yield();
            stale += bad;
        }
        q_cv.notify_all();
    });
    std::vector<std::thread> workers;
    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&, w] {
            std::mt19937 rng(w);
            for (;;) {
                std::pair<uint32_t, uint32_t> it;
                {
                    std::unique_lock<std::mutex> g(q_mu);
                    q_cv.wait(g, [&] { return stop.load() || !work.empty(); });
                    if (work.empty()) return;
                    // take a random element: out-of-order service
                    const size_t k = rng() % work.size();
                    it = work[k];
                    work[k] = work.back();
                    work.pop_back();
                }
                if (rng() % 8 == 0) std::this_thread::yield();
                uint32_t v;
                std::memcpy(&v, wsmr_slot_req(b, it.first), 4);
                const uint32_t out = v * 2654435761u ^ it.second;
                std::memcpy(wsmr_slot_rsp(b, it.first), &out, 4);
                std::lock_guard<std::mutex> g(cq_mu);
                wsmr_guest_complete(b, it.first, it.second, 4);
                served++;
            }
        });
    }
    // host side: a free list of slots, submissions from 4 threads, one reaper
    std::mutex host_mu;
    std::condition_variable host_cv;
    std::vector<uint32_t> free_slots;
    for (uint32_t i = 0; i < WSMFS_REV_NSLOTS; ++i) free_slots.push_back(i);
    struct Pending { uint32_t seq = 0, val = 0; bool busy = false; };
    std::vector<Pending> pend(WSMFS_REV_NSLOTS);
    uint32_t seq_ctr = 1;
    std::atomic<uint32_t> submitted{0}, reaped{0};
    std::thread reaper([&] {
        while (reaped.load() < kTotal) {
            uint64_t e;
            if (wsmr_ring_pop(wsmr_cq(b), &e) != 1) { std::this_thread::yield(); continue; }
            const uint32_t s = WSMFS_REV_ENTRY_SLOT(e), q = WSMFS_REV_ENTRY_SEQ(e);
            std::lock_guard<std::mutex> g(host_mu);
            if (s >= WSMFS_REV_NSLOTS || !pend[s].busy || pend[s].seq != q) { mismatched++; continue; }
            uint32_t out;
            std::memcpy(&out, wsmr_slot_rsp(b, s), 4);
            if (out != (pend[s].val * 2654435761u ^ q) || wsmr_slot_hdr(b, s)->rsp_len != 4 ||
                wsmr_slot_hdr(b, s)->state != WSMFS_REV_DONE) mismatched++;
            pend[s].busy = false;
            free_slots.push_back(s);
            reaped++;
            host_cv.notify_one();
        }
    });
    std::vector<std::thread> submitters;
    for (int k = 0; k < 4; ++k) {
        submitters.emplace_back([&] {
            for (;;) {
                std::unique_lock<std::mutex> g(host_mu);
                if (submitted.load() >= kTotal) return;
                host_cv.wait(g, [&] { return !free_slots.empty() || submitted.load() >= kTotal; });
                if (submitted.load() >= kTotal) return;
                const uint32_t s = free_slots.back();
                free_slots.pop_back();
                const uint32_t q = seq_ctr++;
                pend[s] = {q, q * 7 + 3, true};
                std::memcpy(wsmr_slot_req(b, s), &pend[s].val, 4);
                wsmr_slot_hdr(b, s)->req_len = 4;
                std::lock_guard<std::mutex> g2(sq_mu);
                wsmr_host_submit(b, s, q);
                submitted++;
            }
        });
    }
    for (auto& t : submitters) t.join();
    reaper.join();
    stop = true;
    q_cv.notify_all();
    dispatcher.join();
    for (auto& t : workers) t.join();
    CHECK_EQ(reaped.load(), kTotal);
    CHECK_EQ(served.load(), (uint64_t)kTotal);
    CHECK_EQ(mismatched.load(), 0ull);
    CHECK_EQ(stale.load(), 0ull);
}

TEST_MAIN()
