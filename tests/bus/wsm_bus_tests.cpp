// WSM bus tests (docs/wsm-bus.md): rings, layout, clock sync and the host endpoint.
// Built two ways:
//   - in the Windows CMake build (tests/CMakeLists.txt): host C++ only, with a small C++ stand-in for the guest;
//   - on Linux by tests/bus/run.sh with -DWSM_BUS_WITH_C_GUEST: the REAL guest C core (src/wsm-guest-agent/bus) talks to
//     the host over a loopback transport, plus a threaded C <-> C++ ring stress test, under ASan/UBSan.
#include <atomic>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "wsm/bus/clock.hpp"
#include "wsm/bus/host_bus.hpp"
#include "wsm/bus/layout.hpp"
#include "wsm/bus/ring.hpp"
#include "test_util.hpp"

#ifdef WSM_BUS_WITH_C_GUEST
extern "C" {
#include "wsm_bus_core.h"
#include "wsm_bus_ring.h"
}
#endif

using namespace wsm::bus;

static std::span<const uint8_t> bytes(const char* s) { return {reinterpret_cast<const uint8_t*>(s), std::strlen(s)}; }

static void test_ring_basics() {
    std::vector<uint8_t> mem(ring_bytes(4096));
    CHECK_EQ(Ring::format(mem.data(), static_cast<uint32_t>(mem.size())), 0);
    CHECK(Ring::format(mem.data(), ring_bytes(3000)) == WSMBUS_E_INVAL);   // not a power of two
    Ring p, c;
    CHECK_EQ(p.attach(mem.data(), static_cast<uint32_t>(mem.size())), 0);
    CHECK_EQ(c.attach(mem.data(), static_cast<uint32_t>(mem.size())), 0);
    CHECK_EQ(p.max_payload(), 4096u / 2 - kFrameHdr);
    Frame f;
    CHECK_EQ(c.peek(f), 0);
    CHECK_EQ(p.write(7, WSMBUS_FF_KEY, 42, 1000, bytes("hello")), 0);
    CHECK_EQ(c.peek(f), 1);
    CHECK_EQ(f.hdr.type, 7);
    CHECK_EQ(f.hdr.len, 5u);
    CHECK_EQ(f.hdr.aux, 42u);
    CHECK_EQ(f.hdr.ts_ns, 1000ull);
    CHECK_EQ(f.hdr.flags, WSMBUS_FF_KEY);
    CHECK(std::memcmp(f.payload, "hello", 5) == 0);
    c.consume();
    CHECK_EQ(c.peek(f), 0);
    // too big
    std::vector<uint8_t> big(p.max_payload() + 1);
    CHECK_EQ(p.write(1, 0, 0, 0, big), WSMBUS_E_TOOBIG);
    CHECK_EQ(p.write(WSMBUS_FT_PAD, 0, 0, 0, bytes("x")), WSMBUS_E_INVAL);
    // wrap-around many times with varying sizes; content and seq must survive PAD and implicit skips
    std::mt19937 rng(1);
    uint32_t expect_seq = 1, written = 0, read = 0;
    for (int i = 0; i < 20000; i++) {
        uint32_t len = rng() % 700;
        std::vector<uint8_t> buf(len);
        for (uint32_t k = 0; k < len; k++) buf[k] = static_cast<uint8_t>(written + k);
        int rc = p.write(3, 0, len, written, buf);
        if (rc == WSMBUS_E_AGAIN) {
            // drain everything
            while (c.peek(f) == 1) {
                CHECK_EQ(f.hdr.seq, expect_seq);
                CHECK_EQ(f.hdr.len, f.hdr.aux);
                bool ok = true;
                for (uint32_t k = 0; k < f.hdr.len; k++) ok &= f.payload[k] == static_cast<uint8_t>(f.hdr.ts_ns + k);
                CHECK(ok);
                expect_seq++;
                read++;
                c.consume();
            }
            continue;
        }
        CHECK_EQ(rc, 0);
        written++;
    }
    while (c.peek(f) == 1) { expect_seq++; read++; c.consume(); }
    CHECK_EQ(read, written);
    CHECK(c.queued() == 0);
}

static void test_ring_credits_and_drops() {
    std::vector<uint8_t> mem(ring_bytes(8192));
    Ring::format(mem.data(), static_cast<uint32_t>(mem.size()), 1024);
    Ring p, c;
    p.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    c.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    CHECK_EQ(p.max_payload(), 1024u);
    c.set_window(1024);   // a low-latency consumer: at most 1 KiB queued
    std::vector<uint8_t> chunk(200);
    int ok = 0;
    while (p.write(1, 0, 0, 0, chunk) == 0) ok++;
    CHECK_EQ(ok, 4);   // 4 * frame_bytes(200) = 4 * 224 = 896 <= 1024, a fifth (1120) is over the credit
    CHECK(p.writable() < 200);
    CHECK_EQ(p.write_or_drop(1, 0, 0, 0, chunk), 1);
    CHECK_EQ(p.dropped(), 1ull);
    Frame f;
    CHECK_EQ(c.peek(f), 1);
    c.consume();   // credit moves with the tail
    CHECK_EQ(p.write(1, 0, 0, 0, chunk), 0);
    // the drop shows as a gap in seq
    uint32_t last = 0;
    bool gap = false;
    while (c.peek(f) == 1) { if (last && f.hdr.seq != last + 1) gap = true; last = f.hdr.seq; c.consume(); }
    CHECK(gap);
    // wake-up handshake
    CHECK(c.consumer_prepare_wait());           // empty: may sleep
    CHECK_EQ(p.write(1, 0, 0, 0, chunk), 0);
    CHECK(p.take_consumer_wake());              // producer must signal
    CHECK(!p.take_consumer_wake());             // only once
    CHECK(!c.consumer_prepare_wait());          // not empty: must not sleep
    c.set_window(0);
    while (p.write(1, 0, 0, 0, chunk) == 0) {}
    CHECK(p.producer_prepare_wait(200));        // full: producer may sleep
    CHECK_EQ(c.peek(f), 1);
    c.consume();
    CHECK(c.take_producer_wake());
}

static void test_ring_corruption() {
    std::vector<uint8_t> mem(ring_bytes(4096));
    Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
    Ring p, c;
    p.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    c.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    auto* r = reinterpret_cast<wsmbus_ring*>(mem.data());
    p.write(1, 0, 0, 0, bytes("abc"));
    Frame f;
    // a lying length
    auto* fh = reinterpret_cast<wsmbus_frame*>(mem.data() + WSMBUS_RING_HDR);
    fh->len = 100000;
    CHECK_EQ(c.peek(f), WSMBUS_E_IO);
    fh->len = 3;
    // head beyond tail + size
    r->head = 1 << 20;
    CHECK_EQ(c.peek(f), WSMBUS_E_IO);
    r->head = 32;
    CHECK_EQ(c.peek(f), 1);
    // bad header magic / size at attach
    r->magic = 0;
    CHECK_EQ(c.attach(mem.data(), static_cast<uint32_t>(mem.size())), WSMBUS_E_IO);
    // random garbage never crashes (ASan in run.sh) and never yields a frame outside the ring
    std::mt19937 rng(7);
    for (int i = 0; i < 2000; i++) {
        Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
        Ring q;
        q.attach(mem.data(), static_cast<uint32_t>(mem.size()));
        for (size_t k = WSMBUS_RING_HDR; k < mem.size(); k++) mem[k] = static_cast<uint8_t>(rng());
        r->head = rng() % 9000;
        r->tail = (rng() % 4) ? 0 : rng() % 9000;
        for (int n = 0; n < 50; n++) {
            int rc = q.peek(f);
            if (rc != 1) break;
            CHECK(f.payload >= mem.data() + WSMBUS_RING_HDR && f.payload + f.hdr.len <= mem.data() + mem.size());
            q.consume();
        }
    }
}

static void test_layout() {
    std::vector<uint8_t> shm(4u << 20);
    Layout l;
    CHECK_EQ(l.format(shm.data(), shm.size(), 0), WSMBUS_E_INVAL);   // epoch 0 is reserved
    CHECK_EQ(l.format(shm.data(), shm.size(), 5), 0);
    auto* h = shm_hdr(shm.data());
    CHECK_EQ(h->magic, WSMBUS_SHM_MAGIC);
    CHECK_EQ(h->host_epoch, 5u);
    CHECK_EQ(h->host_state, uint32_t{WSMBUS_PEER_READY});
    CHECK_EQ(chan_desc(shm.data(), 0)->state, uint32_t{WSMBUS_CH_OPEN});
    size_t before = l.free_pages();
    int c = l.free_channel();
    CHECK_EQ(c, 1);
    CHECK_EQ(l.alloc(1, 100000, 5000, WSMBUS_CLASS_AUDIO_OUT, 9, 0, "speakers"), 0);
    auto* d = chan_desc(shm.data(), 1);
    CHECK_EQ(d->region_off % WSMBUS_PAGE, 0ull);
    CHECK_EQ(d->h2g_size, ring_bytes(131072));
    CHECK_EQ(d->g2h_size, ring_bytes(8192));
    CHECK_EQ(std::string(d->name), std::string("speakers"));
    CHECK_EQ(l.alloc(1, 4096, 4096, 1, 0, 0, "x"), WSMBUS_E_BUSY);
    Ring a, b;
    CHECK_EQ(l.rings(1, a, b), 0);
    uint32_t g1 = d->gen;
    l.release(1);
    CHECK_EQ(l.free_pages(), before);
    CHECK_EQ(l.alloc(1, 4096, 4096, 1, 0, 0, std::string(200, 'n')), 0);   // long names are cut, still terminated
    CHECK_EQ(d->gen, g1 + 1);
    CHECK_EQ(std::strlen(d->name), sizeof(d->name) - 1);
    // exhaustion: the heap runs out cleanly
    int n = 0;
    for (uint32_t ch = 2; ch < WSMBUS_MAX_CHANNELS; ch++) if (l.alloc(ch, 1u << 20, 1u << 20, 1, 0, 0, "big") == 0) n++;
    CHECK(n > 0 && n < 62);
}

static void test_clock() {
    // peer clock runs 40 ppm fast and starts 1 s ahead
    ClockSync cs;
    std::mt19937 rng(3);
    auto peer = [](double local) { return local * (1 + 40e-6) + 1e9; };
    for (int i = 0; i < 64; i++) {
        double t1 = 1e9 + i * 50e6;   // every 50 ms
        // mostly fast round trips with a few us of jitter, one in eight descheduled for up to 400 us
        auto delay = [&] { return 10e3 + ((rng() % 8 == 0) ? rng() % 400000 : rng() % 5000); };
        double up = delay(), down = delay();
        double t2 = peer(t1 + up), t3 = t2 + 5e3, t4 = t1 + up + 5e3 / (1 + 40e-6) + down;
        CHECK(cs.add(static_cast<uint64_t>(t1), static_cast<uint64_t>(t2), static_cast<uint64_t>(t3), static_cast<uint64_t>(t4)));
    }
    CHECK(!cs.add(10, 5, 6, 9));   // t4 < t1
    double t = 1e9 + 64 * 50e6;
    double err = static_cast<double>(cs.local_to_peer(static_cast<uint64_t>(t))) - peer(t);
    CHECK(err > -150e3 && err < 150e3);                // within 150 us
    CHECK(cs.drift_ppm() > 20 && cs.drift_ppm() < 60);
    uint64_t back = cs.peer_to_local(cs.local_to_peer(static_cast<uint64_t>(t)));
    CHECK(back + 2 >= static_cast<uint64_t>(t) && back <= static_cast<uint64_t>(t) + 2);
}

// ---- host endpoint against a guest -----------------------------------------------------------------------------
static uint64_t fake_now = 1000;
static uint64_t clock_now() { return fake_now += 1000; }

// A minimal guest in C++ (used where the C core is not compiled in): speaks HELLO/OPEN/CLOSE on the raw rings.
struct CppGuest {
    uint8_t* shm;
    Ring rx, tx;   // control: rx = h2g, tx = g2h
    void start(uint32_t epoch) {
        auto* h = shm_hdr(shm);
        h->guest_epoch = epoch;
        h->guest_state = WSMBUS_PEER_READY;
        auto* d = chan_desc(shm, 0);
        rx.attach(shm + d->region_off, d->h2g_size);
        tx.attach(shm + d->region_off + d->h2g_size, d->g2h_size);
        wsmbus_ctl_hello hello{};
        hello.major = WSMBUS_PROTO_MAJOR;
        hello.role = WSMBUS_ROLE_GUEST;
        hello.epoch = epoch;
        tx.write(WSMBUS_CTL_HELLO, 0, 0, 0, as_bytes(hello));
        h->g2h_pending |= 1;
    }
    std::vector<std::pair<uint16_t, std::vector<uint8_t>>> drain() {
        std::vector<std::pair<uint16_t, std::vector<uint8_t>>> out;
        Frame f;
        while (rx.peek(f) == 1) { out.emplace_back(f.hdr.type, std::vector<uint8_t>(f.payload, f.payload + f.hdr.len)); rx.consume(); }
        return out;
    }
};

static void test_host_bus_cpp_guest() {
    LoopbackTransport t(4u << 20);
    int opened = 0, closed = 0, sessions = 0, rings_in_open = 0;
    HostBus::Callbacks cb;
    HostBus* busp = nullptr;
    cb.on_open = [&](uint32_t c, std::span<const uint8_t> p) {
        opened++;
        rings_in_open += busp->tx(c) && busp->rx(c);   // a runner started here needs the rings
        return p.size() == 3 ? 0 : WSMBUS_E_INVAL;
    };
    cb.on_close = [&](uint32_t, int32_t) { closed++; };
    cb.on_session = [&](bool up) { sessions += up ? 1 : 0; };
    HostBus bus(t, clock_now, cb);
    busp = &bus;
    CHECK_EQ(bus.attach(1), 0);
    DeviceSpec s;
    s.name = "test device";
    s.descriptor = {1, 2, 3, 4};
    int ch = bus.announce(s);
    CHECK_EQ(ch, 1);
    CppGuest g{t.shm(), {}, {}};
    g.start(77);
    CHECK_EQ(bus.service(), 1);
    CHECK(bus.session_up());
    CHECK_EQ(bus.guest_epoch(), 77u);
    auto msgs = g.drain();
    CHECK_EQ(msgs.size(), size_t{2});
    CHECK_EQ(msgs[0].first, WSMBUS_CTL_HELLO_ACK);
    CHECK_EQ(msgs[1].first, WSMBUS_CTL_DEV_ANNOUNCE);
    wsmbus_ctl_announce a{};
    std::memcpy(&a, msgs[1].second.data(), sizeof(a));
    CHECK_EQ(a.chan, 1u);
    CHECK_EQ(a.desc_len, 4u);
    CHECK_EQ(msgs[1].second.size(), sizeof(a) + 4);
    // OPEN with a stale gen is refused, the right one accepted
    wsmbus_ctl_chan o{1, a.gen + 1, 0, 3};
    const uint8_t params[3] = {9, 9, 9};
    g.tx.write(WSMBUS_CTL_OPEN, 0, 0, 0, as_bytes(o), params);
    o.gen = a.gen;
    g.tx.write(WSMBUS_CTL_OPEN, 0, 0, 0, as_bytes(o), params);
    bus.service();
    msgs = g.drain();
    CHECK_EQ(msgs.size(), size_t{2});
    wsmbus_ctl_chan ack{};
    std::memcpy(&ack, msgs[0].second.data(), sizeof(ack));
    CHECK_EQ(ack.status, WSMBUS_E_STALE);
    std::memcpy(&ack, msgs[1].second.data(), sizeof(ack));
    CHECK_EQ(ack.status, 0);
    CHECK(bus.state(1) == ChanState::Open);
    CHECK(bus.tx(1) != nullptr);
    CHECK_EQ(opened, 1);
    CHECK_EQ(rings_in_open, opened);
    // a guest restart (new epoch in the header) closes the channel on the host
    shm_hdr(t.shm())->guest_epoch = 78;
    bus.service();
    CHECK(!bus.session_up());
    CHECK_EQ(closed, 1);
    CHECK(bus.state(1) == ChanState::Announced);
    // unknown message types are counted, not fatal
    g.tx.write(999, 0, 0, 0, bytes("?"));
    bus.service();
    CHECK(bus.errors() >= 1);
}

#ifdef WSM_BUS_WITH_C_GUEST
struct GuestCtx {
    LoopbackTransport* t;
    std::vector<std::pair<int, uint32_t>> events;
    int32_t last_status = 0;
    bool defer_host_close = false;   // act like the kext with a process mapping the channel
};
static uint64_t guest_now(void*) { return fake_now += 700; }
static void guest_doorbell(void* ctx, uint32_t) { static_cast<GuestCtx*>(ctx)->t->doorbell(); }
static void guest_event(void* ctx, wsmbus_guest* g, int kind, uint32_t chan, int32_t status) {
    auto* c = static_cast<GuestCtx*>(ctx);
    c->events.emplace_back(kind, chan);
    c->last_status = status;
    if (kind == WSMBUS_EV_CLOSED && c->defer_host_close && g->in_host_close) g->defer_ack = 1;
}
static bool has_event(const GuestCtx& c, int kind, uint32_t chan) {
    for (auto& e : c.events) if (e.first == kind && e.second == chan) return true;
    return false;
}

static void pump(HostBus& bus, wsmbus_guest* g, int rounds = 4) {
    for (int i = 0; i < rounds; i++) { bus.service(); wsmbus_guest_service(g); }
}

// A host CLOSE while a process still maps the channel: the guest holds the CLOSE_ACK; the host keeps the region and does
// not announce the removal until the ACK; the channel cannot be reopened meanwhile.
static void test_c_guest_deferred_close_ack() {
    LoopbackTransport t(8u << 20);
    HostBus::Callbacks cb;
    cb.on_open = [](uint32_t, std::span<const uint8_t>) { return 0; };
    HostBus bus(t, clock_now, cb);
    static wsmbus_guest g;
    GuestCtx ctx{&t, {}, 0};
    ctx.defer_host_close = true;
    wsmbus_guest_ops ops{guest_doorbell, guest_now, guest_event};
    CHECK_EQ(wsmbus_guest_start(&g, t.shm(), t.size(), &ops, &ctx, 21), 0);
    CHECK_EQ(bus.attach(5), 0);
    DeviceSpec spk;
    spk.dev_class = WSMBUS_CLASS_AUDIO_OUT;
    spk.name = "Speakers";
    int ch = bus.announce(spk);
    pump(bus, &g);
    CHECK_EQ(wsmbus_guest_open(&g, ch, 3, nullptr, 0), 0);
    pump(bus, &g);
    CHECK(bus.state(ch) == ChanState::Open);
    const uint32_t free_before = bus.layout().free_pages();
    CHECK_EQ(bus.remove(ch), 0);
    pump(bus, &g, 8);
    CHECK(has_event(ctx, WSMBUS_EV_CLOSED, static_cast<uint32_t>(ch)));
    CHECK(g.dev[ch].ack_pending == 1);
    CHECK(bus.state(ch) == ChanState::Closing);            // host still waits
    CHECK(g.dev[ch].present);                               // no DEV_REMOVE yet
    CHECK_EQ(bus.layout().free_pages(), free_before);       // region not reused
    CHECK_EQ(wsmbus_guest_open(&g, ch, 3, nullptr, 0), WSMBUS_E_BUSY);
    CHECK_EQ(wsmbus_guest_ack_close(&g, ch), 0);            // the process let go
    CHECK_EQ(wsmbus_guest_ack_close(&g, ch), WSMBUS_E_NOENT);
    pump(bus, &g, 8);
    CHECK(bus.state(ch) == ChanState::Free);
    CHECK(!g.dev[ch].present);
    CHECK(bus.layout().free_pages() > free_before);
    wsmbus_guest_stop(&g);
}

static void test_c_guest_session() {
    LoopbackTransport t(8u << 20);
    std::vector<std::vector<uint8_t>> host_got;
    int32_t closes = 0;
    HostBus::Callbacks cb;
    cb.on_open = [](uint32_t, std::span<const uint8_t> p) { return (p.size() == 1 && p[0] == 0x42) ? 0 : WSMBUS_E_PERM; };
    cb.on_close = [&](uint32_t, int32_t) { closes++; };
    HostBus bus(t, clock_now, cb);
    static wsmbus_guest g;   // ~280 KiB: keep it off the stack
    GuestCtx ctx{&t, {}, 0};
    wsmbus_guest_ops ops{guest_doorbell, guest_now, guest_event};
    CHECK_EQ(wsmbus_guest_start(&g, t.shm(), t.size(), &ops, &ctx, 11), 0);
    CHECK_EQ(wsmbus_guest_service(&g), 0);   // host not there yet: nothing happens
    CHECK_EQ(bus.attach(3), 0);
    DeviceSpec mic;
    mic.dev_class = WSMBUS_CLASS_AUDIO_IN;
    mic.dev_id = 0xABCD;
    mic.name = "Windows microphone";
    mic.descriptor = {0x10, 0x20};
    int ch = bus.announce(mic);
    pump(bus, &g);
    CHECK(bus.session_up());
    CHECK(has_event(ctx, WSMBUS_EV_SESSION_UP, 0));
    CHECK(has_event(ctx, WSMBUS_EV_DEV_ADDED, static_cast<uint32_t>(ch)));
    CHECK_EQ(g.dev[ch].dev_class, uint32_t{WSMBUS_CLASS_AUDIO_IN});
    CHECK_EQ(std::string(g.dev[ch].name), std::string("Windows microphone"));
    CHECK_EQ(g.dev[ch].desc_len, 2u);
    // refused open (host policy), then accepted
    uint8_t bad = 1, good = 0x42;
    CHECK_EQ(wsmbus_guest_open(&g, ch, 5, &bad, 1), 0);
    CHECK_EQ(wsmbus_guest_open(&g, ch, 5, &bad, 1), WSMBUS_E_BUSY);   // already opening
    pump(bus, &g);
    CHECK_EQ(ctx.last_status, WSMBUS_E_PERM);
    CHECK_EQ(g.dev[ch].open_state, int32_t{WSMBUS_OS_CLOSED});
    CHECK_EQ(wsmbus_guest_open(&g, ch, 5, &good, 1), 0);
    pump(bus, &g);
    CHECK_EQ(g.dev[ch].open_state, int32_t{WSMBUS_OS_OPEN});
    // data both ways, C on the guest side, C++ on the host side
    wsmbus_ring_view rx{}, tx{};
    CHECK_EQ(wsmbus_guest_rings(&g, ch, &rx, &tx), 0);
    Ring* htx = bus.tx(ch);
    Ring* hrx = bus.rx(ch);
    CHECK(htx && hrx);
    CHECK_EQ(htx->write(100, 0, 1, 12345, bytes("from windows")), 0);
    bus.notify(ch);
    ctx.events.clear();
    wsmbus_guest_service(&g);
    CHECK(has_event(ctx, WSMBUS_EV_DATA, static_cast<uint32_t>(ch)));
    wsmbus_frame f{};
    char buf[64] = {};
    int got = 0;
    CHECK_EQ(wsmbus_ring_read(&rx, &f, buf, sizeof(buf), &got), 12);
    CHECK(got && f.type == 100 && f.ts_ns == 12345 && std::memcmp(buf, "from windows", 12) == 0);
    CHECK_EQ(wsmbus_ring_write(&tx, 200, 0, 0, 1, "from mac", 8), 0);
    wsmbus_guest_notify(&g, ch);
    Frame hf;
    CHECK_EQ(hrx->peek(hf), 1);
    CHECK(hf.hdr.type == 200 && hf.hdr.len == 8 && std::memcmp(hf.payload, "from mac", 8) == 0);
    hrx->consume();
    // clock sync both ways
    CHECK_EQ(wsmbus_guest_ping(&g), 0);
    CHECK_EQ(bus.ping(), 0);
    pump(bus, &g);
    CHECK(g.clock_rtt_ns > 0);
    CHECK(bus.clock().valid());
    // guest closes
    CHECK_EQ(wsmbus_guest_close(&g, ch, WSMBUS_CLOSE_NORMAL), 0);
    pump(bus, &g);
    CHECK_EQ(g.dev[ch].open_state, int32_t{WSMBUS_OS_CLOSED});
    CHECK(bus.state(ch) == ChanState::Announced);
    CHECK_EQ(closes, 1);
    // re-open, then the device disappears on Windows while open: CLOSE, CLOSE_ACK, then REMOVE
    CHECK_EQ(wsmbus_guest_open(&g, ch, 9, &good, 1), 0);
    pump(bus, &g);
    CHECK(bus.state(ch) == ChanState::Open);
    ctx.events.clear();
    CHECK_EQ(bus.remove(ch), 0);
    pump(bus, &g);
    CHECK(has_event(ctx, WSMBUS_EV_CLOSED, static_cast<uint32_t>(ch)));
    CHECK(has_event(ctx, WSMBUS_EV_DEV_REMOVED, static_cast<uint32_t>(ch)));
    CHECK(!g.dev[ch].present);
    CHECK(bus.state(ch) == ChanState::Free);
    CHECK_EQ(chan_desc(t.shm(), ch)->state, uint32_t{WSMBUS_CH_FREE});
    // owner death closes what it held
    int ch2 = bus.announce(mic);
    pump(bus, &g);
    CHECK_EQ(wsmbus_guest_open(&g, ch2, 77, &good, 1), 0);
    pump(bus, &g);
    CHECK_EQ(wsmbus_guest_close_owner(&g, 77), 1);
    pump(bus, &g);
    CHECK(bus.state(ch2) == ChanState::Announced);
    // host restart (new epoch): the guest drops everything and comes back by itself
    CHECK_EQ(wsmbus_guest_open(&g, ch2, 1, &good, 1), 0);
    pump(bus, &g);
    ctx.events.clear();
    CHECK_EQ(bus.attach(4), 0);
    pump(bus, &g);
    CHECK(has_event(ctx, WSMBUS_EV_SESSION_DOWN, 0));
    CHECK(has_event(ctx, WSMBUS_EV_CLOSED, static_cast<uint32_t>(ch2)));
    CHECK(has_event(ctx, WSMBUS_EV_SESSION_UP, 0));
    CHECK(g.dev[ch2].present);   // re-announced after the new HELLO
    CHECK(bus.session_up());
    // guest stops: host closes everything
    CHECK_EQ(wsmbus_guest_open(&g, ch2, 1, &good, 1), 0);
    pump(bus, &g);
    CHECK(bus.state(ch2) == ChanState::Open);
    wsmbus_guest_stop(&g);
    bus.service();
    CHECK(!bus.session_up());
    CHECK(bus.state(ch2) == ChanState::Announced);
    CHECK_EQ(g.proto_errors, 0ull);
}

static void test_c_guest_rejects_bad_table() {
    LoopbackTransport t(2u << 20);
    HostBus bus(t, clock_now);
    static wsmbus_guest g;
    GuestCtx ctx{&t, {}, 0};
    wsmbus_guest_ops ops{guest_doorbell, guest_now, guest_event};
    wsmbus_guest_start(&g, t.shm(), t.size(), &ops, &ctx, 1);
    bus.attach(1);
    DeviceSpec s;
    int ch = bus.announce(s);
    // a host bug (or a hostile host) pointing a region outside the shared memory must not be trusted by the guest
    chan_desc(t.shm(), ch)->region_off = t.size();
    pump(bus, &g);
    CHECK(!g.dev[ch].present);
    CHECK(g.proto_errors >= 1);
}

static void test_c_cpp_ring_threads() {
    // C++ producer thread -> C consumer thread through one ring, with the sleep/wake handshake, 200k frames.
    std::vector<uint8_t> mem(ring_bytes(1u << 16));
    Ring::format(mem.data(), static_cast<uint32_t>(mem.size()), 4096);
    std::mutex m;
    std::condition_variable cv_c, cv_p;
    const uint32_t N = 200000;
    std::atomic<bool> fail{false};
    std::thread prod([&] {
        Ring p;
        p.attach(mem.data(), static_cast<uint32_t>(mem.size()));
        std::vector<uint8_t> buf(4096);
        for (uint32_t i = 0; i < N; i++) {
            uint32_t len = (i * 2654435761u) % 3000;
            for (uint32_t k = 0; k < len; k++) buf[k] = static_cast<uint8_t>(i ^ k);
            while (p.write(1, 0, len, i, {buf.data(), len}) == WSMBUS_E_AGAIN) {
                std::unique_lock<std::mutex> lk(m);
                if (p.producer_prepare_wait(len)) cv_p.wait_for(lk, std::chrono::milliseconds(50));
            }
            if (p.take_consumer_wake()) { std::lock_guard<std::mutex> lk(m); cv_c.notify_one(); }
        }
    });
    std::thread cons([&] {
        wsmbus_ring_view v;
        wsmbus_ring_attach(&v, mem.data(), static_cast<uint32_t>(mem.size()));
        wsmbus_ring_set_window(&v, 1u << 14);
        for (uint32_t i = 0; i < N;) {
            wsmbus_frame f;
            const uint8_t* p;
            int rc = wsmbus_ring_peek(&v, &f, &p);
            if (rc < 0) { fail = true; return; }
            if (rc == 0) {
                std::unique_lock<std::mutex> lk(m);
                if (wsmbus_ring_consumer_prepare_wait(&v)) cv_c.wait_for(lk, std::chrono::milliseconds(50));
                continue;
            }
            if (f.ts_ns != i || f.len != f.aux) fail = true;
            for (uint32_t k = 0; k < f.len; k++) if (p[k] != static_cast<uint8_t>(i ^ k)) { fail = true; break; }
            wsmbus_ring_consume(&v);
            if (wsmbus_ring_take_producer_wake(&v)) { std::lock_guard<std::mutex> lk(m); cv_p.notify_one(); }
            i++;
        }
    });
    prod.join();
    cons.join();
    CHECK(!fail);
}
#endif

int main() {
    test_ring_basics();
    test_ring_credits_and_drops();
    test_ring_corruption();
    test_layout();
    test_clock();
    test_host_bus_cpp_guest();
#ifdef WSM_BUS_WITH_C_GUEST
    test_c_guest_session();
    test_c_guest_deferred_close_ack();
    test_c_guest_rejects_bad_table();
    test_c_cpp_ring_threads();
#endif
    return finish("wsm_bus_tests");
}
