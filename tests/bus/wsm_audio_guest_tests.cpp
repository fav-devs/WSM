// wsm_audio_guest_tests.cpp - the Mac plug-in's real-time core (src/wsm-guest-agent/audio/wsm_audio_link.c, C) against
// the host bridges (wsm/devices/audio/bridge.hpp, C++) over real rings, in both directions. Linux only (tests/bus/run.sh).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <thread>
#include <vector>

#include "wsm/devices/audio/bridge.hpp"
#include "test_util.hpp"
extern "C" {
#include "wsm_audio_link.h"
#include "wsm_bus_ring.h"
}

using namespace wsm::devices::audio;
using namespace wsm;
static constexpr double kTwoPi = 2 * 3.14159265358979323846;

struct Pair {   // one channel: g2h and h2g rings, C views on the Mac side, C++ views on the host side
    std::vector<uint8_t> g2h, h2g;
    wsmbus_ring_view mac_rx{}, mac_tx{};
    bus::Ring host_rx, host_tx;
    Pair(uint32_t g2h_data, uint32_t h2g_data) : g2h(bus::ring_bytes(g2h_data)), h2g(bus::ring_bytes(h2g_data)) {
        bus::Ring::format(g2h.data(), static_cast<uint32_t>(g2h.size()));
        bus::Ring::format(h2g.data(), static_cast<uint32_t>(h2g.size()));
        CHECK_EQ(wsmbus_ring_attach(&mac_tx, g2h.data(), static_cast<uint32_t>(g2h.size())), 0);
        CHECK_EQ(wsmbus_ring_attach(&mac_rx, h2g.data(), static_cast<uint32_t>(h2g.size())), 0);
        host_rx.attach(g2h.data(), static_cast<uint32_t>(g2h.size()));
        host_tx.attach(h2g.data(), static_cast<uint32_t>(h2g.size()));
    }
};

struct Sink : RenderSink {
    Format fmt{48000, 2};
    double acc = 0;
    std::vector<float> played;
    uint32_t pending = 0;
    Format format() const override { return fmt; }
    uint32_t writable_frames() override { return pending; }
    void write(const float* p, uint32_t n) override { played.insert(played.end(), p, p + static_cast<size_t>(n) * fmt.channels); pending -= n; }
    void tick(double s) { acc += s * fmt.rate; pending = static_cast<uint32_t>(acc); acc -= pending; }
};

// Mac speakers -> Windows: C link writes 512-frame IO cycles at 48 kHz (Mac clock 200 ppm fast), host bridge plays them.
static void test_out_direction() {
    Pair p(1u << 18, 1u << 14);
    static wsmaudio_link l;
    wsmbus_audio_open o{48000, 2, WSMBUS_AUDIO_F32, 512, 1024};
    wsmaudio_set_volume(&l, 0.6f, 0);
    wsmaudio_link_attach(&l, &p.mac_rx, &p.mac_tx, &o);
    Sink sink;
    AudioOutBridge br(o, sink.fmt);
    float vol = -1;
    bool muted = true;
    br.on_mac_volume = [&](float v, bool m) { vol = v; muted = m; };
    std::vector<float> cyc(512 * 2);
    double mac_acc = 0, t = 0;
    uint64_t s = 0;
    float win_vol = -1;
    int win_muted = -1;
    double ppm_sum = 0;
    int ppm_n = 0;
    for (int tick = 0; tick < 3000; tick++) {   // 30 s
        mac_acc += 0.01 * 48000 * (1 + 200e-6);
        while (mac_acc >= 512) {
            mac_acc -= 512;
            for (int i = 0; i < 512; i++) cyc[2 * i] = cyc[2 * i + 1] = static_cast<float>(0.4 * std::sin(kTwoPi * 997 * static_cast<double>(s++) / 48000));
            CHECK(wsmaudio_io_begin(&l) == 1);
            CHECK_EQ(wsmaudio_out_write(&l, cyc.data(), 512, 0), 0);
            wsmaudio_io_end(&l);
        }
        if (tick == 500) wsmaudio_set_volume(&l, 0.3f, 1);
        if (tick == 700) br.send_volume(p.host_tx, 0.8f, false);   // Windows Volume Mixer
        t += 0.01;
        sink.tick(0.01);
        br.pump(p.host_rx, &p.host_tx, sink, t);
        if (tick >= 1200) { ppm_sum += br.stats().ppm; ppm_n++; }
        float v;
        int m, got_status;
        wsmbus_audio_status st{};
        if (wsmaudio_poll_control(&l, &v, &m, &st, &got_status) == 1) { win_vol = v; win_muted = m; }
    }
    CHECK(std::fabs(vol - 0.3f) < 1e-6f && muted);              // Mac volume reached the Windows session
    CHECK(std::fabs(win_vol - 0.8f) < 1e-6f && win_muted == 0);   // and the other way round
    CHECK_EQ(l.stats.drops, uint64_t{0});
    CHECK_EQ(br.stats().underruns, uint64_t{0});
    CHECK_EQ(br.stats().gaps, uint64_t{0});
    std::printf("  out: mean correction %.1f ppm over the last 18 s (Mac clock +200 ppm), fill %.0f frames\n", ppm_sum / ppm_n, br.stats().fill);
    CHECK(std::fabs(ppm_sum / ppm_n - 200) < 40);
    float maxjump = 0;
    for (size_t i = sink.played.size() / 2; i + 2 < sink.played.size(); i += 2) maxjump = std::max(maxjump, std::fabs(sink.played[i + 2] - sink.played[i]));
    CHECK(maxjump < 0.06f);   // 997 Hz, 0.4: at most ~0.052 per sample
}

// Windows microphone -> Mac: host bridge (44.1 kHz stereo mic, 250 ppm slow) produces 512-frame chunks at 48 kHz mono;
// the Mac's HAL reads 480 frames per cycle, so chunks are consumed across cycle boundaries.
static void test_in_direction() {
    Pair p(1u << 14, 1u << 17);
    static wsmaudio_link l;
    wsmbus_audio_open o{48000, 1, WSMBUS_AUDIO_F32, 512, 1536};
    wsmaudio_link_attach(&l, &p.mac_rx, &p.mac_tx, &o);
    AudioInBridge br(o, {44100, 2});
    std::vector<float> cap, got, cyc(480);
    double cap_acc = 0, mac_acc = 0, t = 0;
    uint64_t s = 0;
    int real_cycles = 0;
    for (int tick = 0; tick < 4000; tick++) {   // 40 s
        t += 0.01;
        cap_acc += 0.01 * 44100 * (1 - 250e-6);
        uint32_t n = static_cast<uint32_t>(cap_acc);
        cap_acc -= n;
        cap.resize(static_cast<size_t>(n) * 2);
        for (uint32_t i = 0; i < n; i++) cap[2 * i] = cap[2 * i + 1] = static_cast<float>(0.3 * std::sin(kTwoPi * 440 * static_cast<double>(s++) / 44100));
        br.push_capture(cap.data(), n, p.host_tx, t, 0);
        if (tick % 50 == 0) wsmaudio_send_input_mute(&l);
        br.poll_control(p.host_rx);
        mac_acc += 0.01 * 48000;
        while (mac_acc >= 480) {
            mac_acc -= 480;
            CHECK(wsmaudio_io_begin(&l) == 1);
            int r = wsmaudio_in_read(&l, cyc.data(), 480);
            wsmaudio_io_end(&l);
            CHECK(r >= 0);
            if (r == 480) real_cycles++;
            if (tick > 2000) got.insert(got.end(), cyc.begin(), cyc.end());
        }
        if (tick == 3990) wsmaudio_set_volume(&l, 1.0f, 1);
    }
    wsmaudio_send_input_mute(&l);
    br.poll_control(p.host_rx);
    CHECK(br.muted());
    CHECK(l.stats.underruns <= 2);   // the start, at most
    CHECK(real_cycles > 3900);
    float maxjump = 0;
    for (size_t i = 1; i < got.size(); i++) maxjump = std::max(maxjump, std::fabs(got[i] - got[i - 1]));
    CHECK(maxjump < 0.02f);   // continuous across chunk and cycle boundaries: no clicks
    double peak = 0;
    for (float v : got) peak = std::max(peak, static_cast<double>(std::fabs(v)));
    CHECK(std::fabs(peak - 0.3) < 0.02);
}

// Prebuffering, silence on underrun, malformed frames skipped.
static void test_in_edge_cases() {
    Pair p(1u << 12, 1u << 15);
    static wsmaudio_link l;
    wsmbus_audio_open o{48000, 2, WSMBUS_AUDIO_F32, 256, 512};
    wsmaudio_link_attach(&l, &p.mac_rx, &p.mac_tx, &o);
    std::vector<float> out(300 * 2, 7.0f), chunk(256 * 2, 0.5f);
    CHECK(wsmaudio_io_begin(&l));
    CHECK_EQ(wsmaudio_in_read(&l, out.data(), 300), 0);   // nothing queued: silence
    CHECK(out[0] == 0.0f && out[599] == 0.0f);
    p.host_tx.write(WSMBUS_AU_PCM, 0, 256, 0, {reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size() * 4});
    CHECK_EQ(wsmaudio_in_read(&l, out.data(), 300), 0);   // 256 < target 512: still prebuffering
    p.host_tx.write(WSMBUS_AU_PCM, 0, 100, 0, {reinterpret_cast<const uint8_t*>(chunk.data()), 7});   // malformed
    p.host_tx.write(WSMBUS_AU_PCM, 0, 256, 0, {reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size() * 4});
    CHECK_EQ(wsmaudio_in_read(&l, out.data(), 300), 300);
    CHECK(out[0] == 0.5f && out[599] == 0.5f);
    CHECK_EQ(l.stats.bad_frames, uint64_t{1});
    CHECK_EQ(wsmaudio_in_read(&l, out.data(), 300), 212);   // the rest, then silence and back to prebuffering
    CHECK(out[423] == 0.5f && out[424] == 0.0f);
    CHECK_EQ(l.stats.underruns, uint64_t{1});
    wsmaudio_io_end(&l);
}

// The worker's quiesce never returns while an IO cycle is inside the rings, and no cycle starts afterwards.
static void test_quiesce() {
    Pair p(1u << 14, 1u << 14);
    static wsmaudio_link l;
    wsmbus_audio_open o{48000, 2, WSMBUS_AUDIO_F32, 256, 512};
    for (int round = 0; round < 50; round++) {
        wsmaudio_link_attach(&l, &p.mac_rx, &p.mac_tx, &o);
        std::atomic<bool> inside{false}, violated{false}, stop{false};
        std::atomic<int> after_quiesce{0};
        std::thread io([&] {
            std::vector<float> buf(256 * 2);
            while (!stop) {
                if (wsmaudio_io_begin(&l)) {
                    inside = true;
                    if (l.state.load() == WSMAUDIO_DOWN) violated = true;
                    wsmaudio_in_read(&l, buf.data(), 256);
                    inside = false;
                    wsmaudio_io_end(&l);
                }
            }
        });
        std::this_thread::sleep_for(std::chrono::microseconds(200 + round * 10));
        wsmaudio_link_quiesce(&l);
        if (inside) violated = true;   // quiesce returned while a cycle was inside
        for (int i = 0; i < 1000; i++) if (wsmaudio_io_begin(&l)) { after_quiesce++; wsmaudio_io_end(&l); }
        stop = true;
        io.join();
        CHECK(!violated);
        CHECK_EQ(after_quiesce.load(), 0);
    }
}

int main() {
    test_out_direction();
    test_in_direction();
    test_in_edge_cases();
    test_quiesce();
    return finish("wsm_audio_guest_tests");
}
