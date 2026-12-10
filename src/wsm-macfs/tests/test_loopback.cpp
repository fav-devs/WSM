// Loopback harness: the Windows client stack (FuseClient -> RevTransport -> RevClient) talks through a reverse-channel
// region in memory to the Mac stack (macfs_guest -> macfs_server) running on threads of the same process over a
// temporary directory. The doorbells are condition variables. Covers the session life cycle under traffic: attach in
// either order, guest restart, host re-attach, device reset (the Mac rebooted), a dead guest, a slow guest (timeouts and
// orphaned slots), configuration, change events, and throughput figures for information.
#include "test_util.hpp"
#include "wsm/macfs/fuse_client.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm/macfs/rev_client.hpp"
#include "wsm/fuse_abi.hpp"
#include "wsm_rev_ring.h"
extern "C" {
#include "macfs_guest.h"
#include "macfs_server.h"
}

#include <atomic>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <unistd.h>

using namespace wsm::macfs;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
constexpr uint32_t LX_RDONLY = 0, LX_RDWR = 2;

struct Bells : RevHost {
    t::Event host_ev, guest_ev;
    std::atomic<uint64_t> guest_wakes{0}, host_kicks{0};
    void wake_guest() override { guest_wakes++; guest_ev.signal(); }
    void wait_doorbell(uint32_t ms) override { host_ev.wait(ms); }
    void wake_self() override { host_ev.signal(); }
    uint64_t now_ms() override {
        return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static void g_wait(void* c, uint32_t ms) { static_cast<Bells*>(c)->guest_ev.wait(ms); }
    static void g_kick(void* c) { auto* b = static_cast<Bells*>(c); b->host_kicks++; b->host_ev.signal(); }
    macfs_guest_ops guest_ops() { macfs_guest_ops o{}; o.ctx = this; o.wait = g_wait; o.kick = g_kick; return o; }
};

struct Mac {   // the guest side: a server over dir/home plus the guest threads
    macfs_server* srv = nullptr;
    macfs_guest* g = nullptr;
    Mac(void* base, Bells& b, const fs::path& home, uint32_t seed, int workers = 4) {
        macfs_export ex{};
        std::snprintf(ex.name, sizeof ex.name, "Home");
        std::snprintf(ex.path, sizeof ex.path, "%s", home.c_str());
        macfs_server_opts so{};
        so.attr_timeout_s = 1;
        so.uid = getuid();
        so.gid = getgid();
        if (macfs_server_create(&ex, 1, &so, &srv) != 0) std::abort();
        macfs_guest_opts go{};
        go.workers = workers;
        go.epoch_seed = seed;
        auto ops = b.guest_ops();
        if (macfs_guest_start(base, WSMFS_REV_SIZE, srv, &ops, &go, &g) != 0) std::abort();
    }
    ~Mac() { stop(); }
    void stop() {
        if (g) { macfs_guest_stop(g); g = nullptr; }
        if (srv) { macfs_server_destroy(srv); srv = nullptr; }
    }
};

struct Rig {
    t::TempDir dir;
    std::unique_ptr<uint8_t[]> mem{new uint8_t[WSMFS_REV_SIZE]};
    Bells bells;
    std::unique_ptr<RevClient> rev;
    std::unique_ptr<RevTransport> tr;
    std::unique_ptr<FuseClient> cl;
    std::unique_ptr<Mac> mac;
    RevOptions ropt;
    void* base() { return mem.get(); }
    fs::path home() const { return dir.p / "home"; }
    Rig() {
        fs::create_directories(home());
        wsmr_device_init(base(), 1, uint32_t(getpid()));
        ropt.guest_dead_ms = 600;
    }
    ~Rig() { cl.reset(); tr.reset(); if (rev) rev->stop(); rev.reset(); mac.reset(); }
    void start_host(ClientOptions co = {}) {
        rev = std::make_unique<RevClient>(base(), WSMFS_REV_SIZE, bells, ropt);
        rev->start();
        tr = std::make_unique<RevTransport>(*rev);
        co.timeout_ms = co.timeout_ms == 30000 ? 5000 : co.timeout_ms;
        cl = std::make_unique<FuseClient>(*tr, co);
    }
    void start_mac(uint32_t seed = 0, int workers = 4) { mac = std::make_unique<Mac>(base(), bells, home(), seed, workers); }
    bool wait_live(uint32_t ms = 3000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            if (rev->state() == LinkState::Live) return true;
            std::this_thread::sleep_for(2ms);
        }
        return false;
    }
    bool wait_state(LinkState s, uint32_t ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            if (rev->state() == s) return true;
            std::this_thread::sleep_for(2ms);
        }
        return false;
    }
};

std::vector<uint8_t> pattern(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    std::mt19937 r(seed);
    for (auto& b : v) b = uint8_t(r());
    return v;
}
void write_file(const fs::path& p, const std::vector<uint8_t>& d) {
    std::ofstream o(p, std::ios::binary);
    o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}
double secs_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}
}  // namespace

TEST(attach_host_first_then_guest) {
    Rig r;
    r.start_host();
    CHECK(r.wait_state(LinkState::NoGuest, 2000));
    Attr a;
    CHECK_EQ(r.cl->stat("Home", a), -lx::NOTCONN);   // fails at once, no hang
    r.start_mac(11);
    CHECK(r.wait_live());
    CHECK_EQ(r.cl->stat("Home", a), 0);
    CHECK(r.cl->wsm_ext());
}

TEST(attach_guest_first_then_host) {
    Rig r;
    r.start_mac(12);
    std::this_thread::sleep_for(50ms);
    r.start_host();
    CHECK(r.wait_live());
    Attr a;
    CHECK_EQ(r.cl->stat("Home", a), 0);
    CHECK_EQ(r.rev->stats().sessions, 1ull);
}

TEST(data_round_trip_and_events) {
    Rig r;
    r.start_mac(13);
    r.start_host();
    CHECK(r.wait_live());
    std::mutex em;
    std::vector<std::string> events;
    bool overflowed = false;
    r.rev->set_event_sink([&](const wsmfs_rev_event* ev, bool ovf) {
        std::lock_guard<std::mutex> g(em);
        if (ovf) overflowed = true;
        if (ev) events.emplace_back(reinterpret_cast<const char*>(ev->path), ev->path_len);
    });
    Handle h;
    Attr a;
    CHECK_EQ(r.cl->create("Home/blob", 0644, LX_RDWR, h, a), 0);
    const auto data = pattern(8 * 1024 * 1024 + 7, 3);
    uint32_t put = 0, got = 0;
    CHECK_EQ(r.cl->write(h, 0, data.data(), uint32_t(data.size()), put), 0);
    CHECK_EQ(put, uint32_t(data.size()));
    std::vector<uint8_t> back(data.size());
    CHECK_EQ(r.cl->read(h, 0, back.data(), uint32_t(back.size()), got), 0);
    CHECK(got == data.size() && back == data);
    CHECK_EQ(r.cl->release(h), 0);
    CHECK_EQ(fs::file_size(r.home() / "blob"), uintmax_t(data.size()));
    // change events from the Mac reach the host's sink
    for (int i = 0; i < 10; ++i) {
        const std::string p = "Home/ev" + std::to_string(i);
        CHECK_EQ(macfs_guest_post_event(r.mac->g, WSMFS_REV_EV_CHANGED, p.data(), p.size(), 0), 0);
    }
    for (int i = 0; i < 200; ++i) {
        { std::lock_guard<std::mutex> g(em); if (events.size() >= 10) break; }
        std::this_thread::sleep_for(5ms);
    }
    {
        std::lock_guard<std::mutex> g(em);
        CHECK_EQ(events.size(), size_t(10));
        CHECK(!events.empty() && events.front() == "Home/ev0" && events.back() == "Home/ev9");
        CHECK(!overflowed);
    }
    // a burst larger than the event ring: the host is told to drop everything
    for (int i = 0; i < 2000; ++i) macfs_guest_post_event(r.mac->g, WSMFS_REV_EV_CHANGED, "Home/x", 6, 0);
    for (int i = 0; i < 200; ++i) {
        { std::lock_guard<std::mutex> g(em); if (overflowed || events.size() >= 2010) break; }
        std::this_thread::sleep_for(5ms);
    }
    r.rev->stop();   // the sink refers to locals of this test
    std::lock_guard<std::mutex> g(em);
    CHECK(overflowed || events.size() >= 2010);
}

TEST(status_and_config) {
    Rig r;
    r.start_mac(14);
    r.start_host();
    CHECK(r.wait_live());
    macfs_guest_set_status(r.mac->g, WSMFS_REV_GS_SERVING | WSMFS_REV_GS_NEED_FDA, "Full Disk Access is missing", "wsm-macfsd test");
    CHECK_EQ(r.rev->guest_status(), WSMFS_REV_GS_SERVING | WSMFS_REV_GS_NEED_FDA);
    CHECK(r.rev->guest_msg() == "Full Disk Access is missing");
    CHECK(r.rev->guest_info() == "wsm-macfsd test");
    uint32_t gen = 0;
    char buf[WSMFS_REV_CONFIG_MAX];
    CHECK_EQ(macfs_guest_take_config(r.mac->g, &gen, buf, sizeof buf), 0);
    CHECK(r.rev->set_config("home=1\ndisk=0\n"));
    CHECK_EQ(macfs_guest_take_config(r.mac->g, &gen, buf, sizeof buf), 1);
    CHECK(std::string(buf) == "home=1\ndisk=0\n");
    macfs_guest_ack_config(r.mac->g, gen);
    CHECK_EQ(r.rev->guest_config_gen(), gen);
    CHECK(!r.rev->set_config(std::string(WSMFS_REV_CONFIG_MAX, 'x')));   // too long: refused
}

// Several threads read and write their own files and verify every byte while the Mac daemon restarts twice, the host
// service re-attaches once and the device is reset (the Mac rebooted) once. Requests may fail during a switch-over;
// they must never return wrong data, and everything must work again afterwards.
TEST(restarts_under_traffic) {
    Rig r;
    r.start_mac(21);
    r.start_host();
    CHECK(r.wait_live());
    constexpr int kThreads = 6;
    constexpr size_t kSize = 256 * 1024;
    for (int i = 0; i < kThreads; ++i) write_file(r.home() / ("f" + std::to_string(i)), pattern(kSize, 100 + i));
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> ok_reads{0}, failed{0}, corrupt{0}, ok_writes{0};
    std::mutex cl_mu;   // the client object is swapped at host re-attach
    std::vector<std::thread> th;
    for (int i = 0; i < kThreads; ++i) {
        th.emplace_back([&, i] {
            const std::string path = "Home/f" + std::to_string(i);
            const auto ref = pattern(kSize, 100 + i);
            std::vector<uint8_t> buf(kSize);
            std::mt19937 rng(i);
            while (!stop.load()) {
                std::unique_lock<std::mutex> lk(cl_mu);
                FuseClient* c = r.cl.get();
                Handle h;
                Attr a;
                int e = c->open(path, (rng() % 4 == 0) ? LX_RDWR : LX_RDONLY, h, a);
                if (e) { failed++; lk.unlock(); std::this_thread::sleep_for(1ms); continue; }
                for (int k = 0; k < 8 && !stop.load(); ++k) {
                    const uint64_t off = rng() % (kSize - 4096);
                    const uint32_t len = 1 + rng() % 4096;
                    uint32_t got = 0;
                    if (h.flags == LX_RDWR && k == 3) {   // rewrite a range with the same bytes: content stays known
                        uint32_t put = 0;
                        e = c->write(h, off, ref.data() + off, len, put);
                        if (e == 0 && put == len) ok_writes++; else failed++;
                        continue;
                    }
                    e = c->read(h, off, buf.data(), len, got);
                    if (e) { failed++; continue; }
                    if (got != len || std::memcmp(buf.data(), ref.data() + off, len) != 0) corrupt++;
                    else ok_reads++;
                }
                c->release(h);
            }
        });
    }
    auto traffic_for = [&](std::chrono::milliseconds d) { std::this_thread::sleep_for(d); };
    traffic_for(300ms);
    const uint64_t before = ok_reads.load();
    CHECK(before > 0);
    // 1. the Mac daemon restarts
    r.mac.reset();
    traffic_for(50ms);
    r.start_mac(22);
    CHECK(r.wait_live());
    traffic_for(300ms);
    // 2. the daemon restarts again, quickly
    r.mac.reset();
    r.start_mac(23);
    CHECK(r.wait_live());
    traffic_for(300ms);
    // 3. the Windows service re-attaches (new RevClient + client)
    {
        std::lock_guard<std::mutex> g(cl_mu);
        r.cl.reset();
        r.tr.reset();
        r.rev->stop();
        r.rev.reset();
        r.start_host();
    }
    CHECK(r.wait_live());
    traffic_for(300ms);
    // 4. the Mac reboots: the device resets (guest fields zeroed), then a new daemon starts
    r.mac.reset();
    wsmr_device_init(r.base(), 0, uint32_t(getpid()));
    traffic_for(50ms);
    r.start_mac(24);
    CHECK(r.wait_live());
    const uint64_t mid = ok_reads.load();
    traffic_for(400ms);
    stop = true;
    for (auto& t : th) t.join();
    CHECK(ok_reads.load() > mid);   // it works again after the last switch
    CHECK_EQ(corrupt.load(), 0ull);
    for (int i = 0; i < kThreads; ++i) {
        std::ifstream in(r.home() / ("f" + std::to_string(i)), std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(d == pattern(kSize, 100 + i));
    }
    std::fprintf(stderr, "    reads ok %llu, writes ok %llu, failed during switch-overs %llu, sessions %llu\n",
                 (unsigned long long)ok_reads.load(), (unsigned long long)ok_writes.load(), (unsigned long long)failed.load(),
                 (unsigned long long)r.rev->stats().sessions);
}

TEST(replace_server_in_place) {
    Rig r;
    r.start_mac(31);
    r.start_host();
    CHECK(r.wait_live());
    Attr a;
    CHECK_EQ(r.cl->stat("Home", a), 0);
    const uint64_t s0 = r.rev->session();
    fs::create_directories(r.dir.p / "other");
    std::ofstream(r.dir.p / "other" / "only-here") << "1";
    macfs_export ex[2] = {};
    std::snprintf(ex[0].name, sizeof ex[0].name, "Home");
    std::snprintf(ex[0].path, sizeof ex[0].path, "%s", r.home().c_str());
    std::snprintf(ex[1].name, sizeof ex[1].name, "Other");
    std::snprintf(ex[1].path, sizeof ex[1].path, "%s", (r.dir.p / "other").c_str());
    macfs_server_opts so{};
    so.attr_timeout_s = 1;
    macfs_server* ns = nullptr;
    CHECK_EQ(macfs_server_create(ex, 2, &so, &ns), 0);
    macfs_server* old = macfs_guest_replace_server(r.mac->g, ns);
    r.mac->srv = ns;
    macfs_server_destroy(old);
    for (int i = 0; i < 300 && r.rev->session() == s0; ++i) std::this_thread::sleep_for(5ms);
    CHECK(r.wait_live());
    CHECK(r.rev->session() > s0);
    CHECK_EQ(r.cl->stat("Other/only-here", a), 0);
}

TEST(dead_guest_fails_fast) {
    Rig r;
    r.start_mac(41);
    r.start_host();
    CHECK(r.wait_live());
    // the daemon stops answering without telling anyone (crash / SIGSTOP): its fields stay, its heartbeat stops
    macfs_guest_stop(r.mac->g);
    r.mac->g = nullptr;
    wsmr_st32(&wsmr_hdr(r.base())->guest_status, 0);
    CHECK(r.wait_state(LinkState::NoGuest, 3000));
    Attr a;
    const auto t0 = std::chrono::steady_clock::now();
    r.cl->invalidate_all();
    CHECK_EQ(r.cl->stat("Home/anything", a), -lx::NOTCONN);
    CHECK(secs_since(t0) < 0.1);
    // it comes back
    r.start_mac(42);
    CHECK(r.wait_live());
    CHECK_EQ(r.cl->stat("Home", a), 0);
}

// A guest written by hand that answers slowly: the host times out, the slot becomes an orphan, the late reply is reaped
// and the slot is reused; a reply carrying a wrong sequence number is ignored.
TEST(slow_guest_orphans) {
    Rig r;
    r.ropt.guest_dead_ms = 5000;
    std::atomic<bool> stop{false};
    std::atomic<int> delay_ms{300};
    std::thread guest([&] {
        void* b = r.base();
        auto* h = wsmr_hdr(b);
        wsmr_guest_start(b, 0x5150);
        uint64_t hb = 0;
        while (!stop.load()) {
            wsmr_st64(&h->guest_heartbeat, ++hb);
            if (wsmr_guest_must_ack(b)) wsmr_guest_ack(b);
            if (!wsmr_session_valid(b)) { std::this_thread::sleep_for(1ms); continue; }
            uint32_t slot, seq, bad = 0;
            if (wsmr_guest_take(b, &slot, &seq, &bad) != 1) { std::this_thread::sleep_for(1ms); continue; }
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms.load()));
            wsm::virtiofs::fuse::InHeader ih;
            std::memcpy(&ih, wsmr_slot_req(b, slot), sizeof ih);
            wsm::virtiofs::fuse::OutHeader oh{uint32_t(sizeof oh + 4), 0, ih.unique};
            std::memcpy(wsmr_slot_rsp(b, slot), &oh, sizeof oh);
            std::memcpy(wsmr_slot_rsp(b, slot) + sizeof oh, "pong", 4);
            if (!wsmr_session_valid(b)) continue;
            wsmr_ring_push(wsmr_cq(b), WSMFS_REV_ENTRY(slot, seq + 1000));   // a bogus completion first
            if (wsmr_guest_complete(b, slot, seq, uint32_t(sizeof oh + 4))) r.bells.host_ev.signal();
        }
    });
    r.start_host();
    CHECK(r.wait_live());
    auto ping = [&](uint32_t timeout) {
        RevClient::Call c;
        int e = r.rev->begin(c, timeout);
        if (e) return e;
        wsm::virtiofs::fuse::InHeader ih{};
        ih.len = sizeof ih;
        ih.opcode = 9999;
        ih.unique = 77;
        std::memcpy(c.req, &ih, sizeof ih);
        e = r.rev->run(c, sizeof ih, 4096, timeout);
        if (e == 0 && (c.rsp_len != sizeof(wsm::virtiofs::fuse::OutHeader) + 4 || std::memcmp(c.rsp + c.rsp_len - 4, "pong", 4) != 0)) e = -1000;
        r.rev->end(c);
        return e;
    };
    CHECK_EQ(ping(100), -lx::TIMEDOUT);
    std::this_thread::sleep_for(400ms);   // the late reply arrives and frees the orphan
    CHECK(r.rev->stats().orphans_reaped >= 1);
    CHECK(r.rev->stats().stale_replies >= 1);
    delay_ms = 0;
    for (int i = 0; i < 100; ++i) CHECK_EQ(ping(2000), 0);
    stop = true;
    guest.join();
}

// Many small requests from several threads, and big reads: figures for information (CI machines vary).
TEST(throughput_info) {
    Rig r;
    r.start_mac(51, 8);
    r.start_host();
    CHECK(r.wait_live());
    fs::create_directories(r.home() / "d");
    for (int i = 0; i < 2000; ++i) std::ofstream(r.home() / "d" / ("n" + std::to_string(i)));
    write_file(r.home() / "big", pattern(64 * 1024 * 1024, 9));
    // cold stats (each a LOOKUP_PATH round trip)
    std::atomic<uint64_t> n{0};
    auto t0 = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> th;
        for (int k = 0; k < 4; ++k)
            th.emplace_back([&, k] {
                Attr a;
                for (int i = k; i < 2000; i += 4) if (r.cl->stat("Home/d/n" + std::to_string(i), a) == 0) n++;
            });
        for (auto& t : th) t.join();
    }
    const double cold = n.load() / secs_since(t0);
    CHECK_EQ(n.load(), 2000ull);
    // warm stats (cache)
    n = 0;
    t0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < 20; ++rep) {
        Attr a;
        for (int i = 0; i < 2000; ++i) if (r.cl->stat("Home/d/n" + std::to_string(i), a) == 0) n++;
    }
    const double warm = n.load() / secs_since(t0);
    // sequential read of 64 MiB in 1 MiB requests, 4 readers on disjoint ranges
    Handle h[4];
    Attr a;
    for (auto& hh : h) CHECK_EQ(r.cl->open("Home/big", LX_RDONLY, hh, a), 0);
    std::atomic<uint64_t> bytes{0};
    t0 = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> th;
        for (int k = 0; k < 4; ++k)
            th.emplace_back([&, k] {
                std::vector<uint8_t> buf(1 << 20);
                for (uint64_t off = uint64_t(k) * 16 * 1024 * 1024; off < uint64_t(k + 1) * 16 * 1024 * 1024; off += buf.size()) {
                    uint32_t got = 0;
                    if (r.cl->read(h[k], off, buf.data(), uint32_t(buf.size()), got) == 0) bytes += got;
                }
            });
        for (auto& t : th) t.join();
    }
    const double mbs = bytes.load() / secs_since(t0) / (1024.0 * 1024.0);
    for (auto& hh : h) r.cl->release(hh);
    CHECK_EQ(bytes.load(), 64ull * 1024 * 1024);
    std::fprintf(stderr, "    loopback (memory ring, page-cached files): cold stat %.0f/s, warm stat %.0f/s, read %.0f MB/s\n",
                 cold, warm, mbs);
}

TEST_MAIN()
