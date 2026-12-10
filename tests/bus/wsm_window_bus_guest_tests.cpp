// wsm_window_bus_guest_tests.cpp - window pictures over the WSM bus (docs/window-bus.md): the host's window::Link (C++)
// against the guest relay (src/wsm-guest-agent/window/wsm_winbus_core.c, C) over real rings, with a socketpair and a
// small fake wsm_winshot standing in for the helper. Checks that the winshot byte stream arrives whole and in order
// through a ring much smaller than one picture, that sessions start and end cleanly, and that stale frames are ignored.
// Linux only (links the guest C core).
#include <atomic>
#include <csignal>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

#include "test_util.hpp"
#include "wsm/devices/window/window_link.hpp"
#include "wsm/winshot_protocol.hpp"
extern "C" {
#include "wsm_bus_ring.h"
#include "wsm_winbus_core.h"
}

using namespace wsm;
namespace ws = wsm::runtime::winshot;

namespace {

// ---- winshot wire helpers (same layout as wsm_winshot.m) ----
void put(std::vector<uint8_t>& v, const void* p, size_t n) {
    auto* b = static_cast<const uint8_t*>(p);
    v.insert(v.end(), b, b + n);
}
void header(std::vector<uint8_t>& v, uint32_t wid, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt, uint32_t seq, uint32_t payload) {
    const uint32_t f[8] = {ws::kMagic, wid, w, h, stride, fmt, seq, payload};
    put(v, f, sizeof f);
}
std::vector<uint8_t> control(const std::string& t) {
    std::vector<uint8_t> v;
    header(v, 0, 0, 0, 0, 1, 0, static_cast<uint32_t>(t.size()));
    put(v, t.data(), t.size());
    return v;
}
uint8_t pixel(uint32_t seq, size_t i) { return static_cast<uint8_t>((i * 131 + seq * 7) ^ (i >> 11)); }
std::vector<uint8_t> full(uint32_t wid, uint32_t w, uint32_t h, uint32_t seq) {
    std::vector<uint8_t> v;
    header(v, wid, w, h, w * 4, 0, seq, w * h * 4);
    const size_t n = static_cast<size_t>(w) * h * 4;
    v.reserve(v.size() + n);
    for (size_t i = 0; i < n; i++) v.push_back(pixel(seq, i));
    return v;
}
bool write_all(int fd, const std::vector<uint8_t>& v) {
    size_t off = 0;
    while (off < v.size()) {
        ssize_t n = ::write(fd, v.data() + off, v.size() - off);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

// ---- a fake wsm_winshot: answers PROTO with HELLO, SUB with `frames` whole pictures, PING with PONG ----
struct FakeHelper {
    uint32_t w = 64, h = 48;
    int frames = 3;
    std::atomic<int> connections{0};
    std::vector<std::string> commands;   // every line it received (all connections), for checks
    std::mutex mu;

    void serve(int fd) {
        connections++;
        std::string in;
        char b[512];
        for (;;) {
            ssize_t n = ::read(fd, b, sizeof b);
            if (n <= 0) break;
            in.append(b, static_cast<size_t>(n));
            size_t nl;
            while ((nl = in.find('\n')) != std::string::npos) {
                std::string line = in.substr(0, nl);
                in.erase(0, nl + 1);
                { std::lock_guard<std::mutex> lk(mu); commands.push_back(line); }
                bool ok = true;
                if (line.rfind("PROTO", 0) == 0) ok = write_all(fd, control("HELLO wsm_winshot 1 perm=granted ax=granted lz4"));
                else if (line.rfind("SUB", 0) == 0)
                    for (int i = 0; i < frames && ok; i++) ok = write_all(fd, full(5, w, h, static_cast<uint32_t>(i + 1)));
                else if (line == "PING") ok = write_all(fd, control("PONG"));
                else if (line == "BYE") ok = false;
                if (!ok) { ::close(fd); return; }
            }
        }
        ::close(fd);
    }
};

// ---- rings, link and relay wired together like wsmd + wsm-winbus ----
struct Rig {
    std::vector<uint8_t> h2g_mem, g2h_mem;
    bus::Ring h2g_host, g2h_host;            // host: producer of h2g, consumer of g2h
    wsmbus_ring_view h2g_guest{}, g2h_guest{};
    devices::window::Link link;
    FakeHelper helper;
    bool refuse_connect = false;
    std::atomic<bool> stop{false};
    std::atomic<int> host_notifies{0};
    std::vector<std::thread> helper_threads;
    wsmwin_relay relay{};
    std::thread up, down;

    static void g_notify(void* ctx) { static_cast<Rig*>(ctx)->link.on_data(); }
    static int g_wait_room(void* ctx) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        return static_cast<Rig*>(ctx)->stop.load() ? 1 : 0;
    }
    static int g_connect(void* ctx) {
        auto* r = static_cast<Rig*>(ctx);
        if (r->refuse_connect) return -1;
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
        r->helper_threads.emplace_back([r, fd = sv[1]] { r->helper.serve(fd); });
        return sv[0];
    }

    Rig(uint32_t h2g_data, uint32_t g2h_data) : h2g_mem(bus::ring_bytes(h2g_data)), g2h_mem(bus::ring_bytes(g2h_data)) {
        bus::Ring::format(h2g_mem.data(), static_cast<uint32_t>(h2g_mem.size()));
        bus::Ring::format(g2h_mem.data(), static_cast<uint32_t>(g2h_mem.size()));
        h2g_host.attach(h2g_mem.data(), static_cast<uint32_t>(h2g_mem.size()));
        g2h_host.attach(g2h_mem.data(), static_cast<uint32_t>(g2h_mem.size()));
        CHECK_EQ(wsmbus_ring_attach(&h2g_guest, h2g_mem.data(), static_cast<uint32_t>(h2g_mem.size())), 0);
        CHECK_EQ(wsmbus_ring_attach(&g2h_guest, g2h_mem.data(), static_cast<uint32_t>(g2h_mem.size())), 0);
        link.attach(&h2g_host, &g2h_host, [this] { host_notifies++; });
    }
    void start_relay() {
        wsmwin_io io{g_notify, g_wait_room, g_connect, this};
        wsmwin_relay_init(&relay, &h2g_guest, &g2h_guest, &io, 0);
        up = std::thread([this] { wsmwin_relay_up(&relay); });
        down = std::thread([this] {
            while (!stop.load()) {
                int rc = wsmwin_relay_down(&relay);
                CHECK(rc >= 0);
                if (rc <= 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
    }
    ~Rig() {
        stop = true;
        if (down.joinable()) down.join();
        if (up.joinable()) {
            wsmwin_relay_stop(&relay);
            up.join();
            wsmwin_relay_destroy(&relay);
        }
        for (auto& t : helper_threads) t.join();
        link.detach();
    }
};

// Reads the session until `until` returns true or the session ends; feeds the decoder.
struct Reader {
    ws::FrameDecoder dec;
    std::vector<ws::Event::Kind> kinds;
    std::vector<std::string> texts;
    std::vector<uint32_t> seqs;
    bool pixels_ok = true, ended = false, decode_ok = true;
    size_t bytes = 0;

    template <class Pred> void run(devices::window::Link& link, uint32_t sid, size_t cap, Pred until, int max_ms = 5000) {
        std::vector<uint8_t> buf(cap);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
        while (!until() && std::chrono::steady_clock::now() < deadline) {
            int n = link.read(sid, buf.data(), buf.size(), 50);
            if (n < 0) { ended = true; return; }
            bytes += static_cast<size_t>(n);
            if (n > 0 && !dec.feed(buf.data(), static_cast<size_t>(n), [&](const ws::Event& e) {
                    kinds.push_back(e.kind);
                    if (e.kind == ws::Event::Control) texts.push_back(e.text);
                    if (e.kind == ws::Event::Full) {
                        seqs.push_back(e.seq);
                        for (size_t i = 0; i < e.px_len; i += 997)
                            if (e.px[i] != pixel(e.seq, i)) { pixels_ok = false; break; }
                    }
                }))
                decode_ok = false;
        }
    }
};

bool send(devices::window::Link& link, uint32_t sid, const std::string& s) { return link.write(sid, s.data(), s.size()); }

// A whole session: HELLO, pictures far bigger than the g2h ring, PING/PONG; read sizes smaller than a ring frame.
void test_session_through_small_ring() {
    Rig rig(16 * 1024, 64 * 1024);            // g2h: 64 KiB; each picture is 320*240*4 = 300 KiB
    rig.helper.w = 320; rig.helper.h = 240; rig.helper.frames = 8;
    rig.start_relay();
    const uint32_t sid = rig.link.begin();
    CHECK(sid != 0);
    CHECK(send(rig.link, sid, "PROTO 3\n"));
    Reader r;
    r.run(rig.link, sid, 7000, [&] { return !r.texts.empty(); });
    CHECK_EQ(r.texts.size(), size_t{1});
    CHECK(!r.texts.empty() && r.texts[0].rfind("HELLO", 0) == 0);
    CHECK(send(rig.link, sid, "SUB 5 33\n"));
    r.run(rig.link, sid, 7000, [&] { return r.seqs.size() >= 8; });
    CHECK_EQ(r.seqs.size(), size_t{8});
    for (size_t i = 0; i < r.seqs.size(); i++) CHECK_EQ(r.seqs[i], static_cast<uint32_t>(i + 1));   // in order, none lost
    CHECK(r.pixels_ok);
    CHECK(r.decode_ok);
    CHECK(send(rig.link, sid, "PING\n"));
    r.run(rig.link, sid, 1 << 20, [&] { return r.texts.size() >= 2; });
    CHECK(r.texts.size() >= 2 && r.texts.back() == "PONG");
    CHECK_EQ(rig.helper.connections.load(), 1);   // one connection for the whole session
    CHECK(!r.ended);
    const auto st = rig.link.stats();
    CHECK_EQ(st.sessions, uint64_t{1});
    CHECK(st.bytes_in == r.bytes);
    CHECK_EQ(st.ring_errors, uint64_t{0});
}

// The helper closes: the relay reports the end and the host's read says so (-1), then a new session reconnects.
void test_helper_closes_then_new_session() {
    Rig rig(16 * 1024, 256 * 1024);
    rig.start_relay();
    uint32_t sid = rig.link.begin();
    CHECK(send(rig.link, sid, "PROTO 3\n"));
    Reader r;
    r.run(rig.link, sid, 4096, [&] { return !r.texts.empty(); });
    CHECK_EQ(r.texts.size(), size_t{1});
    CHECK(send(rig.link, sid, "BYE\n"));       // the fake helper hangs up
    r.run(rig.link, sid, 4096, [] { return false; }, 3000);
    CHECK(r.ended);
    CHECK(!send(rig.link, sid, "PING\n"));    // the session is over: writes refuse
    const uint32_t sid2 = rig.link.begin();
    CHECK(sid2 != 0 && sid2 != sid);
    CHECK(send(rig.link, sid2, "PROTO 3\n"));
    Reader r2;
    r2.run(rig.link, sid2, 4096, [&] { return !r2.texts.empty(); });
    CHECK_EQ(r2.texts.size(), size_t{1});
    CHECK_EQ(rig.helper.connections.load(), 2);
    CHECK(!r2.ended);
}

// A new host session while the old connection is still open: the relay drops it and connects afresh. Bytes the old
// connection still delivers are stale (old session id) and never reach the new session's reader.
void test_new_session_replaces_old() {
    Rig rig(16 * 1024, 1 << 20);
    rig.helper.w = 128; rig.helper.h = 128; rig.helper.frames = 20;
    rig.start_relay();
    uint32_t s1 = rig.link.begin();
    CHECK(send(rig.link, s1, "PROTO 3\n"));
    CHECK(send(rig.link, s1, "SUB 5 33\n"));   // the old connection streams 20 pictures nobody reads
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    uint32_t s2 = rig.link.begin();
    CHECK(send(rig.link, s2, "PROTO 3\n"));
    Reader r;
    r.run(rig.link, s2, 64 * 1024, [&] { return !r.texts.empty(); });
    CHECK(r.decode_ok);                        // no half picture of the old stream leaked into this one
    CHECK_EQ(r.texts.size(), size_t{1});
    CHECK(r.seqs.empty());
    CHECK_EQ(rig.helper.connections.load(), 2);
}

// The helper is not running: the session ends at once instead of hanging, and later bytes of it are ignored.
void test_connect_refused() {
    Rig rig(16 * 1024, 64 * 1024);
    rig.refuse_connect = true;
    rig.start_relay();
    uint32_t sid = rig.link.begin();
    CHECK(send(rig.link, sid, "PROTO 3\n"));
    Reader r;
    const auto t0 = std::chrono::steady_clock::now();
    r.run(rig.link, sid, 4096, [] { return false; }, 3000);
    CHECK(r.ended);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1000));
    CHECK_EQ(rig.relay.connect_failures, uint64_t{1});
}

// Host side alone: stale and unknown frames are skipped, a frame bigger than the read buffer is read in pieces,
// detach() ends the session.
void test_link_alone() {
    std::vector<uint8_t> a(bus::ring_bytes(16 * 1024)), b(bus::ring_bytes(64 * 1024));
    bus::Ring::format(a.data(), static_cast<uint32_t>(a.size()));
    bus::Ring::format(b.data(), static_cast<uint32_t>(b.size()));
    bus::Ring h2g, g2h;
    h2g.attach(a.data(), static_cast<uint32_t>(a.size()));
    g2h.attach(b.data(), static_cast<uint32_t>(b.size()));
    wsmbus_ring_view gin{}, gout{};
    CHECK_EQ(wsmbus_ring_attach(&gin, a.data(), static_cast<uint32_t>(a.size())), 0);
    CHECK_EQ(wsmbus_ring_attach(&gout, b.data(), static_cast<uint32_t>(b.size())), 0);
    devices::window::Link link;
    CHECK_EQ(link.begin(), 0u);                // not attached
    link.attach(&h2g, &g2h, [] {});
    const uint32_t sid = link.begin();
    CHECK(sid != 0);
    wsmbus_frame f;
    const uint8_t* p;
    CHECK_EQ(wsmbus_ring_peek(&gin, &f, &p), 1);
    CHECK_EQ(f.type, uint16_t{WSMBUS_WIN_RESET});
    CHECK_EQ(f.aux, sid);
    wsmbus_ring_consume(&gin);

    std::string big(10000, 'x');
    for (size_t i = 0; i < big.size(); i++) big[i] = static_cast<char>('a' + i % 26);
    CHECK_EQ(wsmbus_ring_write(&gout, WSMBUS_WIN_BYTES, 0, sid + 7, 0, "stale", 5), 0);   // another session: skipped
    CHECK_EQ(wsmbus_ring_write(&gout, 99, 0, sid, 0, "what", 4), 0);                      // unknown type: skipped
    CHECK_EQ(wsmbus_ring_write(&gout, WSMBUS_WIN_BYTES, 0, sid, 0, big.data(), static_cast<uint32_t>(big.size())), 0);
    std::string got;
    uint8_t buf[3000];
    int n;
    while ((n = link.read(sid, buf, sizeof buf, 10)) > 0) got.append(reinterpret_cast<char*>(buf), static_cast<size_t>(n));
    CHECK_EQ(n, 0);
    CHECK(got == big);
    CHECK_EQ(link.stats().stale, uint64_t{2});
    CHECK_EQ(link.read(sid + 1, buf, sizeof buf, 0), -1);   // not the current session

    CHECK_EQ(wsmbus_ring_write(&gout, WSMBUS_WIN_RESET, 0, sid, 0, nullptr, 0), 0);
    CHECK_EQ(link.read(sid, buf, sizeof buf, 10), -1);
    const uint32_t sid2 = link.begin();
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        link.detach();
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_EQ(link.read(sid2, buf, sizeof buf, 2000), -1);   // detach wakes a waiting reader
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    t.join();
    CHECK(!link.write(sid2, "x", 1));
}

// Commands bigger than the h2g ring go through in pieces while the guest drains (host producer waits for room).
void test_host_write_waits_for_room() {
    Rig rig(4096, 64 * 1024);
    rig.start_relay();
    const uint32_t sid = rig.link.begin();
    std::string line = "TYPE ";
    line.append(20000, 'Q');
    line += "\nPING\n";
    CHECK(rig.link.write(sid, line.data(), line.size(), 3000));
    Reader r;
    r.run(rig.link, sid, 4096, [&] { return !r.texts.empty(); });
    CHECK(!r.texts.empty() && r.texts[0] == "PONG");
    std::lock_guard<std::mutex> lk(rig.helper.mu);
    CHECK(rig.helper.commands.size() >= 2 && rig.helper.commands[0].size() == 20005);
}

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);   // a dropped helper connection must fail the write, not kill the test (as in wsm-winbus)
    test_link_alone();
    test_session_through_small_ring();
    test_helper_closes_then_new_session();
    test_new_session_replaces_old();
    test_connect_refused();
    test_host_write_waits_for_room();
    return finish("wsm_window_bus_guest_tests");
}
