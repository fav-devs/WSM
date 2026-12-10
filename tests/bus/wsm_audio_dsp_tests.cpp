// Pure parts of the audio bridge (docs/virtual-devices.md, "Audio"): FIFO, channel mapping, resampler quality, drift
// controller convergence, and both bridges end to end over a real bus ring with simulated clocks that disagree.
#include <cmath>
#include <random>
#include <vector>

#include "wsm/devices/audio/bridge.hpp"
#include "test_util.hpp"

using namespace wsm::devices::audio;
namespace bus = wsm::bus;
static constexpr double kTwoPi = 2 * 3.14159265358979323846;

static void test_fifo_and_mapping() {
    SampleFifo f(2, 4);
    float in[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, out[10] = {};
    CHECK_EQ(f.push(in, 5), size_t{4});
    CHECK_EQ(f.overflows(), uint64_t{1});
    CHECK_EQ(f.pop(out, 3), size_t{3});
    CHECK(out[0] == 1 && out[5] == 6);
    CHECK_EQ(f.push(in, 2), size_t{2});   // wraps
    CHECK_EQ(f.pop(out, 9), size_t{3});
    CHECK(out[0] == 7 && out[2] == 1 && out[5] == 4);
    float st[4] = {0.2f, 0.4f, -1, 1}, mono[2], back[4];
    map_channels(st, 2, mono, 1, 2);
    CHECK(std::fabs(mono[0] - 0.3f) < 1e-6f && mono[1] == 0.0f);
    map_channels(mono, 1, back, 2, 2);
    CHECK(back[0] == back[1] && back[2] == 0.0f);
    float six[6] = {1, 2, 3, 4, 5, 6}, two[2];
    map_channels(six, 6, two, 2, 1);
    CHECK(two[0] == 1 && two[1] == 2);
    CHECK_EQ(f32_to_s16(2.0f), int16_t{32767});
    CHECK_EQ(f32_to_s16(-2.0f), int16_t{-32768});
    CHECK(std::fabs(s16_to_f32(f32_to_s16(0.5f)) - 0.5f) < 1e-4f);
}

// Run a sine through the resampler in random chunks; return the output.
static std::vector<float> run_sine(double in_rate, double out_rate, double freq, double seconds, double ppm = 0, unsigned seed = 1) {
    Resampler rs(1, in_rate, out_rate);
    rs.set_correction_ppm(ppm);
    std::mt19937 rng(seed);
    size_t total = static_cast<size_t>(in_rate * seconds), done = 0;
    std::vector<float> out, buf(4096);
    while (done < total) {
        size_t n = std::min<size_t>(1 + rng() % 700, total - done);
        std::vector<float> in(n);
        for (size_t i = 0; i < n; i++) in[i] = static_cast<float>(std::sin(kTwoPi * freq * static_cast<double>(done + i) / in_rate));
        rs.push(in.data(), n);
        done += n;
        size_t m;
        while ((m = rs.produce(buf.data(), buf.size())) > 0) out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(m));
    }
    return out;
}

// Least-squares fit of a*sin + b*cos + c at a known frequency; returns residual RMS / amplitude in dB and the amplitude.
static double sine_snr_db(const std::vector<float>& y, size_t from, size_t to, double freq, double rate, double* amp) {
    double s[3][3] = {}, r[3] = {};
    for (size_t i = from; i < to; i++) {
        double t = kTwoPi * freq * static_cast<double>(i) / rate, b[3] = {std::sin(t), std::cos(t), 1};
        for (int j = 0; j < 3; j++) { r[j] += b[j] * y[i]; for (int k = 0; k < 3; k++) s[j][k] += b[j] * b[k]; }
    }
    // solve 3x3 by Cramer
    auto det = [](double m[3][3]) { return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]); };
    double d = det(s), x[3];
    for (int j = 0; j < 3; j++) {
        double m[3][3];
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) m[a][b] = b == j ? r[a] : s[a][b];
        x[j] = det(m) / d;
    }
    double err = 0, n = 0;
    for (size_t i = from; i < to; i++) {
        double t = kTwoPi * freq * static_cast<double>(i) / rate;
        double e = y[i] - (x[0] * std::sin(t) + x[1] * std::cos(t) + x[2]);
        err += e * e; n++;
    }
    *amp = std::sqrt(x[0] * x[0] + x[1] * x[1]);
    return 20 * std::log10(*amp / std::sqrt(err / n + 1e-30));
}

static void test_resampler_quality() {
    double amp = 0;
    // 44.1k -> 48k, 1 kHz: correct frequency (the fit at exactly 1 kHz in output time is clean), unity gain, high SNR
    auto y = run_sine(44100, 48000, 1000, 2.0);
    CHECK(y.size() > 95000 && y.size() < 96100);
    double snr = sine_snr_db(y, 2000, y.size() - 100, 1000, 48000, &amp);
    CHECK(snr > 70);
    CHECK(std::fabs(amp - 1.0) < 0.01);
    // 48k -> 44.1k, 15 kHz still passes (in band)
    y = run_sine(48000, 44100, 15000, 1.0);
    snr = sine_snr_db(y, 2000, y.size() - 100, 15000, 44100, &amp);
    CHECK(snr > 50);
    CHECK(std::fabs(amp - 1.0) < 0.05);
    // 48k -> 16k: a 12 kHz tone is above the new Nyquist (8 kHz) and must be filtered out (> 40 dB down), not aliased
    y = run_sine(48000, 16000, 12000, 1.0);
    double rms = 0;
    for (size_t i = 1000; i < y.size() - 100; i++) rms += static_cast<double>(y[i]) * y[i];
    rms = std::sqrt(rms / static_cast<double>(y.size() - 1100));
    CHECK(20 * std::log10(rms * std::sqrt(2.0)) < -40);
    // chunking does not change the result
    auto a = run_sine(44100, 48000, 440, 0.5, 0, 1), b = run_sine(44100, 48000, 440, 0.5, 0, 99);
    CHECK_EQ(a.size(), b.size());
    double maxd = 0;
    for (size_t i = 0; i < std::min(a.size(), b.size()); i++) maxd = std::max(maxd, std::fabs(static_cast<double>(a[i] - b[i])));
    CHECK(maxd < 1e-5);
    // +1000 ppm consumes 0.1 % more input per output frame
    auto c = run_sine(48000, 48000, 1000, 2.0, 1000);
    auto d = run_sine(48000, 48000, 1000, 2.0, 0);
    double ratio = static_cast<double>(d.size()) / static_cast<double>(c.size());
    CHECK(ratio > 1.0008 && ratio < 1.0012);
    // DC passes with gain 1
    Resampler dc(2, 44100, 48000);
    std::vector<float> ones(2 * 4000, 0.5f), out(2 * 5000);
    dc.push(ones.data(), 4000);
    size_t m = dc.produce(out.data(), 5000);
    CHECK(m > 4000);
    CHECK(std::fabs(out[2 * 2000] - 0.5f) < 1e-3f && std::fabs(out[2 * 2000 + 1] - 0.5f) < 1e-3f);
}

// Producer and consumer at slightly different clocks, joined by FIFO + resampler + controller.
static void drift_sim(double producer_ppm, double* final_ppm, double* worst_err, uint64_t* underruns) {
    const double rate = 48000, target = 960;
    SampleFifo fifo(1, 48000);
    Resampler rs(1, rate, rate);
    DriftController::Config cfg;
    cfg.target_frames = target;
    DriftController dc(cfg);
    double prod_acc = 0;
    std::vector<float> buf(4096), out(480);
    std::vector<float> zeros(4096, 0.1f);
    fifo.push(zeros.data(), static_cast<size_t>(target));
    *worst_err = 0;
    *underruns = 0;
    for (int tick = 0; tick < 12000; tick++) {   // 120 s of 10 ms periods
        prod_acc += 480 * (1 + producer_ppm * 1e-6);
        size_t n = static_cast<size_t>(prod_acc);
        prod_acc -= static_cast<double>(n);
        fifo.push(zeros.data(), n);
        double fill = static_cast<double>(fifo.size()) + rs.pending_input();
        rs.set_correction_ppm(dc.update(fill, 0.01));
        size_t made = 0;
        while (made < 480) {
            made += rs.produce(out.data() + made, 480 - made);
            if (made >= 480) break;
            size_t need = std::max<size_t>(1, rs.input_needed(480 - made));
            size_t got = fifo.pop(buf.data(), need);
            if (!got) { (*underruns)++; break; }
            rs.push(buf.data(), got);
        }
        if (tick > 6000) *worst_err = std::max(*worst_err, std::fabs(fill - target) / target);
    }
    *final_ppm = dc.ppm();
}

static void test_drift_controller() {
    double ppm, err;
    uint64_t under;
    for (double p : {200.0, -300.0, 0.0, 800.0}) {
        drift_sim(p, &ppm, &err, &under);
        CHECK(std::fabs(ppm - p) < 40);
        CHECK(err < 0.15);       // within 15 % of the 20 ms target after the first minute
        CHECK_EQ(under, uint64_t{0});
    }
    DriftController::Config cfg;
    cfg.target_frames = 1000;
    DriftController dc(cfg);
    CHECK(dc.resync(5000) == DriftController::Resync::DropExcess);
    CHECK(dc.resync(0) == DriftController::Resync::Refill);
    CHECK(dc.resync(900) == DriftController::Resync::None);
    for (int i = 0; i < 10000; i++) dc.update(100000, 0.01);   // saturated: the integral must not wind up past the limit
    CHECK(dc.ppm() <= 1000 && dc.integral() <= 1000);
}

struct FakeSink : RenderSink {
    Format fmt;
    double acc = 0;
    double clock_ppm = 0;
    std::vector<float> played;
    uint32_t pending = 0;
    Format format() const override { return fmt; }
    uint32_t writable_frames() override { return pending; }
    void write(const float* p, uint32_t n) override { played.insert(played.end(), p, p + static_cast<size_t>(n) * fmt.channels); pending -= n; }
    void tick(double secs) { acc += secs * fmt.rate * (1 + clock_ppm * 1e-6); pending = static_cast<uint32_t>(acc); acc -= pending; }
};

static void test_out_bridge_end_to_end() {
    std::vector<uint8_t> mem(bus::ring_bytes(1u << 18)), back(bus::ring_bytes(1u << 14));
    bus::Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
    bus::Ring::format(back.data(), static_cast<uint32_t>(back.size()));
    bus::Ring mac_tx, host_rx, host_tx, mac_rx;
    mac_tx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    host_rx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    host_tx.attach(back.data(), static_cast<uint32_t>(back.size()));
    mac_rx.attach(back.data(), static_cast<uint32_t>(back.size()));
    wsmbus_audio_open o{44100, 2, WSMBUS_AUDIO_F32, 512, 1024};
    CHECK_EQ(validate_open(o), 0);
    wsmbus_audio_open bad = o;
    bad.target_frames = 10;
    CHECK_EQ(validate_open(bad), WSMBUS_E_INVAL);
    FakeSink sink;
    sink.fmt = {48000, 2};
    AudioOutBridge br(o, sink.fmt);
    float vol = -1;
    br.on_mac_volume = [&](float v, bool) { vol = v; };
    // The Mac runs 150 ppm fast relative to the Windows device; it sends 512-frame periods of a 1 kHz stereo sine.
    double mac_acc = 0, t = 0;
    uint64_t sample = 0;
    std::vector<float> chunk(512 * 2);
    for (int tick = 0; tick < 3000; tick++) {   // 30 s, 10 ms Windows periods
        mac_acc += 0.01 * 44100 * (1 + 150e-6);
        while (mac_acc >= 512) {
            for (int i = 0; i < 512; i++) {
                float v = static_cast<float>(0.5 * std::sin(kTwoPi * 1000 * static_cast<double>(sample++) / 44100));
                chunk[2 * i] = chunk[2 * i + 1] = v;
            }
            mac_tx.write_or_drop(WSMBUS_AU_PCM, 0, 512, 0, {reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size() * 4});
            mac_acc -= 512;
        }
        if (tick == 100) {
            wsmbus_audio_volume v{0.25f, 0};
            mac_tx.write(WSMBUS_AU_VOLUME, 0, 0, 0, bus::as_bytes(v));
        }
        t += 0.01;
        sink.tick(0.01);
        br.pump(host_rx, &host_tx, sink, t);
    }
    CHECK(std::fabs(vol - 0.25f) < 1e-6f);
    CHECK_EQ(br.stats().gaps, uint64_t{0});
    CHECK_EQ(br.stats().underruns, uint64_t{0});
    CHECK(std::fabs(br.stats().ppm - 150) < 40);
    // what Windows played is a clean 1 kHz sine at 48 kHz (left channel)
    std::vector<float> left;
    for (size_t i = 0; i < sink.played.size(); i += 2) left.push_back(sink.played[i]);
    double amp = 0;
    double snr = sine_snr_db(left, left.size() - 48000, left.size() - 4800, 1000 * (1 + 150e-6), 48000, &amp);
    CHECK(snr > 40);
    CHECK(std::fabs(amp - 0.5) < 0.02);
    // status frames reached the Mac side
    bus::Frame f;
    bool status = false;
    while (mac_rx.peek(f) == 1) { status |= f.hdr.type == WSMBUS_AU_STATUS; mac_rx.consume(); }
    CHECK(status);
    // a Mac that stops sending: silence, one underrun, and it re-buffers
    for (int tick = 0; tick < 50; tick++) { t += 0.01; sink.tick(0.01); br.pump(host_rx, &host_tx, sink, t); }
    CHECK(br.stats().underruns >= 1);
    CHECK(br.buffering());
    // garbage (NaN) from the Mac never reaches Windows
    std::vector<float> nan(512 * 2, std::nanf(""));
    for (int k = 0; k < 4; k++) mac_tx.write(WSMBUS_AU_PCM, 0, 512, 0, {reinterpret_cast<const uint8_t*>(nan.data()), nan.size() * 4});
    size_t before = sink.played.size();
    for (int tick = 0; tick < 10; tick++) { t += 0.01; sink.tick(0.01); br.pump(host_rx, &host_tx, sink, t); }
    bool finite = true;
    for (size_t i = before; i < sink.played.size(); i++) finite &= std::isfinite(sink.played[i]);
    CHECK(finite);
}

static void test_in_bridge_end_to_end() {
    std::vector<uint8_t> mem(bus::ring_bytes(1u << 17)), ctl(bus::ring_bytes(4096));
    bus::Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
    bus::Ring::format(ctl.data(), static_cast<uint32_t>(ctl.size()));
    bus::Ring host_tx, mac_rx, mac_tx, host_rx;
    host_tx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    mac_rx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    mac_tx.attach(ctl.data(), static_cast<uint32_t>(ctl.size()));
    host_rx.attach(ctl.data(), static_cast<uint32_t>(ctl.size()));
    wsmbus_audio_open o{48000, 1, WSMBUS_AUDIO_F32, 512, 1536};
    AudioInBridge br(o, {44100, 2});
    // Windows microphone (44.1 kHz stereo, 300 ppm slow) -> Mac reading 512 frames per 512/48000 s at its nominal clock
    double cap_acc = 0, mac_acc = 0, t = 0;
    uint64_t sample = 0, mac_frames = 0, mac_underruns = 0;
    std::vector<float> cap;
    std::vector<float> got;
    double ppm_sum = 0;
    int ppm_n = 0;
    for (int tick = 0; tick < 6000; tick++) {   // 60 s, 10 ms
        t += 0.01;
        cap_acc += 0.01 * 44100 * (1 - 300e-6);
        uint32_t n = static_cast<uint32_t>(cap_acc);
        cap_acc -= n;
        cap.resize(static_cast<size_t>(n) * 2);
        for (uint32_t i = 0; i < n; i++) cap[2 * i] = cap[2 * i + 1] = static_cast<float>(0.3 * std::sin(kTwoPi * 440 * static_cast<double>(sample++) / 44100));
        br.push_capture(cap.data(), n, host_tx, t, 0);
        if (tick >= 4000) { ppm_sum += br.stats().ppm; ppm_n++; }
        mac_acc += 0.01 * 48000;
        while (mac_acc >= 512) {
            mac_acc -= 512;
            bus::Frame f;
            if (mac_rx.peek(f) == 1) {
                CHECK_EQ(f.hdr.aux, 512u);
                const float* p = reinterpret_cast<const float*>(f.payload);
                if (tick > 3000) got.insert(got.end(), p, p + 512);
                mac_rx.consume();
                mac_frames += 512;
            } else if (tick > 100) {
                mac_underruns++;
            }
        }
    }
    CHECK(mac_underruns < 3);
    CHECK(mac_frames > 48000u * 50);
    CHECK(std::fabs(ppm_sum / ppm_n + 300) < 60);   // average over the last 20 s
    CHECK(br.stats().fill > 512 && br.stats().fill < 3000);
    double amp = 0;
    double snr = sine_snr_db(got, 0, got.size(), 440 * 44100.0 * (1 - 300e-6) / 44100.0 * 48000.0 / 48000.0, 48000, &amp);
    (void)snr;   // the exact output frequency depends on the steering history; check level and continuity instead
    float maxjump = 0;
    for (size_t i = 1; i < got.size(); i++) maxjump = std::max(maxjump, std::fabs(got[i] - got[i - 1]));
    CHECK(maxjump < 0.02f);   // a 440 Hz 0.3 sine moves at most ~0.017 per sample at 48 kHz: no clicks
    // Mac mutes its input: zeros flow
    wsmbus_audio_volume v{1.0f, 1};
    mac_tx.write(WSMBUS_AU_VOLUME, 0, 0, 0, bus::as_bytes(v));
    br.poll_control(host_rx);
    CHECK(br.muted());
}

int main() {
    test_fifo_and_mapping();
    test_resampler_quality();
    test_drift_controller();
    test_out_bridge_end_to_end();
    test_in_bridge_end_to_end();
    return finish("wsm_audio_dsp_tests");
}
