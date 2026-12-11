// WinshotClient end to end against a fake wsm_winshot server on loopback (no guest, no ssh):
// the "tunnel" is a harmless child process and the fake server listens on the port the client picked.
// Covers: slots created on subscription, HELLO/PROTO/SUB handshake, a 4.9 MB frame delivered in small
// TCP writes, partial frames applied to the base picture, unsubscribed ids ignored, PLACE answers, prompt stop().
#include "wsm/winshot_client.hpp"
#include "wsm/winshot_protocol.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static void put(std::vector<uint8_t>& v, const void* p, size_t n) { const uint8_t* b = static_cast<const uint8_t*>(p); v.insert(v.end(), b, b + n); }
static std::vector<uint8_t> hdr(uint32_t wid, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt, uint32_t seq, uint32_t payload) {
    std::vector<uint8_t> v; const uint32_t f[8] = {winshot::kMagic, wid, w, h, stride, fmt, seq, payload}; put(v, f, sizeof f); return v;
}
static std::vector<uint8_t> control(const std::string& t) { auto v = hdr(0, 0, 0, 0, 1, 0, static_cast<uint32_t>(t.size())); put(v, t.data(), t.size()); return v; }
static std::vector<uint8_t> full(uint32_t wid, uint32_t w, uint32_t h, uint32_t seq) {
    auto v = hdr(wid, w, h, w * 4, 0, seq, w * h * 4);
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < px.size(); ++i) px[i] = static_cast<uint8_t>((i / 4 + i) * 7);   // deterministic pattern
    put(v, px.data(), px.size());
    return v;
}
static uint8_t pat(size_t i) { return static_cast<uint8_t>((i / 4 + i) * 7); }

static bool send_all(SOCKET s, const std::vector<uint8_t>& v, size_t chunk) {
    for (size_t i = 0; i < v.size(); i += chunk) {
        const size_t n = std::min(chunk, v.size() - i);
        if (send(s, reinterpret_cast<const char*>(v.data() + i), static_cast<int>(n), 0) != static_cast<int>(n)) return false;
    }
    return true;
}

template <class F> static bool wait_for(F f, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) { if (f()) return true; Sleep(10); }
    return f();
}

int main(int argc, char**) {
    if (argc > 1) { Sleep(60000); return 0; }          // the stand-in for the ssh tunnel process
    WSADATA wd{}; if (WSAStartup(MAKEWORD(2, 2), &wd)) return 1;
    wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char exe_a[MAX_PATH]{}; WideCharToMultiByte(CP_ACP, 0, exe, -1, exe_a, MAX_PATH, nullptr, nullptr);

    constexpr uint32_t kBigW = 1298, kBigH = 940;      // Safari's size: 4,880,480 bytes
    SOCKET listener = INVALID_SOCKET;
    std::thread server;
    std::atomic<bool> stop_server{false};
    std::atomic<bool> got_proto{false}, got_sub{false};
    std::string sub_line;
    std::atomic<bool> partial_sent{false};

    auto tunnel = [&](uint16_t port) {
        // The client picked `port`; open the "guest helper" there before it connects.
        if (listener != INVALID_SOCKET) { closesocket(listener); if (server.joinable()) server.join(); }
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(port);
        if (bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(listener, 1)) { std::cerr << "listen failed\n"; }
        server = std::thread([&] {
            SOCKET c = accept(listener, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            send_all(c, control("HELLO v2 perm=granted backend=cg"), 100);
            std::string in;
            while (!stop_server.load()) {
                char buf[256];
                int n = recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                in.append(buf, n);
                size_t nl;
                while ((nl = in.find('\n')) != std::string::npos) {
                    std::string line = in.substr(0, nl); in.erase(0, nl + 1);
                    if (line == "PROTO 2" || line == "PROTO 3") got_proto = true;   // PROTO 3 since the LZ4 frames
                    // PING: the helper "gets" Accessibility (a new HELLO). PLACE: 146 is clamped by the app,
                    // 200 is not found, 300 never answers.
                    if (line == "PING") send_all(c, control("HELLO v2 perm=granted backend=cg ax=granted"), 7);
                    if (line == "PLACE 146 0 25 1400 900") send_all(c, control("PLACED 146 0 25 1280 775"), 3);
                    if (line.rfind("PLACE 200 ", 0) == 0) {
                        send_all(c, control("PLACED 999 1 2 3 4"), 9);       // someone else's answer: ignored
                        send_all(c, control("ERR place 200 not found by accessibility"), 9);
                    }
                    if (line.rfind("SUB ", 0) == 0 && !got_sub.load()) {
                        sub_line = line; got_sub = true;
                        // A frame for an id nobody subscribed to must be ignored, not break anything.
                        send_all(c, full(777, 4, 4, 1), 1460);
                        // Safari-sized frame in MTU-sized writes, then a small window, then a partial update.
                        send_all(c, full(146, kBigW, kBigH, 1), 1460);
                        send_all(c, full(200, 8, 4, 1), 5);
                        auto p = hdr(200, 8, 4, 32, 2, 2, 16 + 32 * 2);
                        const uint32_t r[4] = {0, 2, 8, 2};
                        put(p, r, sizeof r);
                        p.insert(p.end(), 32 * 2, 0xAB);
                        send_all(c, p, 3);
                        partial_sent = true;
                    }
                }
            }
            closesocket(c);
        });
        return std::string("\"") + exe_a + "\" --sleep";
    };

    std::mutex log_mu; std::vector<std::string> logs;
    WinshotClient client(tunnel, [] {}, [&](const std::string& m) { std::lock_guard<std::mutex> lk(log_mu); logs.push_back(m); });
    client.start();
    client.set_windows({146, 200});                    // subscribed before the connection exists

    CHECK(wait_for([&] { return client.usable(); }, 15000));
    CHECK(wait_for([&] { return got_proto.load() && got_sub.load(); }, 5000));
    CHECK(sub_line.rfind("SUB 146,200 ", 0) == 0);
    // The regression: a subscribed window must become servable once its first frame arrived.
    CHECK(wait_for([&] { return client.serving(146); }, 15000));
    CHECK(wait_for([&] { return client.serving(200) && partial_sent.load(); }, 5000));
    CHECK(!client.serving(777));
    CHECK(!client.serving(999));
    CHECK(client.why_not(146).empty());
    CHECK(!client.why_not(999).empty());

    WinshotClient::Frame f;
    CHECK(client.take(146, f));
    CHECK(f.w == static_cast<int>(kBigW) && f.h == static_cast<int>(kBigH));
    CHECK(f.bgra.size() == static_cast<size_t>(kBigW) * kBigH * 4);
    bool same = f.bgra.size() == static_cast<size_t>(kBigW) * kBigH * 4;
    for (size_t i = 0; same && i < f.bgra.size(); i += 4099) same = f.bgra[i] == pat(i);
    CHECK(same);
    CHECK(!client.take(146, f));                       // nothing new until the next frame

    // Window 200: full 8x4 frame, then rows 2..3 replaced by the partial (the partial is sent right after the full frame).
    WinshotClient::Frame g;
    CHECK(wait_for([&] { return client.take(200, g); }, 2000));
    CHECK(g.w == 8 && g.h == 4 && g.bgra.size() == 128);
    if (g.bgra.size() == 128) {
        CHECK(g.bgra[0] == pat(0) && g.bgra[63] == pat(63));        // rows 0..1 keep the base picture
        CHECK(g.bgra[64] == 0xAB && g.bgra[127] == 0xAB);           // rows 2..3: the partial update
    }

    // PLACE: refused while the helper has no Accessibility, then the answers above.
    {
        WinshotClient::Placed pl;
        std::string why;
        CHECK(!client.ax());
        CHECK(!client.place(146, 0, 25, 1400, 900, pl, &why) && why.find("Accessibility") != std::string::npos);
        CHECK(client.send_command("PING"));
        CHECK(wait_for([&] { return client.ax(); }, 5000));
        CHECK(client.place(146, 0, 25, 1400, 900, pl, &why));
        CHECK(pl.x == 0 && pl.y == 25 && pl.w == 1280 && pl.h == 775);
        CHECK(!client.place(200, 10, 40, 500, 300, pl, &why) && why == "not found by accessibility");
        const auto p0 = std::chrono::steady_clock::now();
        CHECK(!client.place(300, 10, 40, 500, 300, pl, &why, 300) && why == "no answer in time");
        CHECK(std::chrono::steady_clock::now() - p0 < std::chrono::seconds(2));
        CHECK(!client.place(0, 10, 40, 500, 300, pl, &why) && why == "frame out of range");
    }

    const auto t0 = std::chrono::steady_clock::now();
    client.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    stop_server = true;
    if (listener != INVALID_SOCKET) closesocket(listener);
    if (server.joinable()) server.join();
    WSACleanup();
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "WinshotClient: subscription, 4.9 MB frame in small writes, partial frame, unsubscribed id, PLACE and stop() verified.\n";
    return 0;
}
