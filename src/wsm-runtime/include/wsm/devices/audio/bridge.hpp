#pragma once
// The two audio bridges between a WSM bus channel and a Windows endpoint (docs/virtual-devices.md, "Audio").
//   AudioOutBridge: Mac "WSM Speakers" -> bus (AU_PCM, Mac rate) -> FIFO -> resampler (+ drift ppm) -> RenderSink (WASAPI)
//   AudioInBridge:  CaptureSource (WASAPI) -> resampler (+ drift ppm) -> bus (AU_PCM chunks of the Mac period) -> "WSM Microphone"
// The consumer side owns the clock; the bridge measures the buffer in between and steers the resampler (drift.hpp).
// Glitch policy: never block. A late Mac means silence on Windows (counted underrun, re-buffer to the target), a Mac that is
// not reading means dropped chunks (ring credit), never growing latency.
// Pure: no WASAPI here (wasapi.hpp implements RenderSink / feeds AudioInBridge); tested with fakes in wsm_audio_dsp_tests.
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "../../bus/ring.hpp"
#include "../../bus/wsm_bus_devices.h"
#include "drift.hpp"
#include "resampler.hpp"
#include "sample_fifo.hpp"

namespace wsm::devices::audio {

struct Format {
    uint32_t rate = 48000;
    uint16_t channels = 2;
};

class RenderSink {
public:
    virtual ~RenderSink() = default;
    virtual Format format() const = 0;
    virtual uint32_t writable_frames() = 0;                         // room in the endpoint buffer right now
    virtual void write(const float* interleaved, uint32_t frames) = 0;
};

struct BridgeStats {
    uint64_t underruns = 0, overruns = 0, gaps = 0, resyncs = 0;
    uint64_t frames_in = 0, frames_out = 0;
    double ppm = 0, fill = 0;
};

// Checks OPEN parameters from the Mac. Returns 0 or WSMBUS_E_INVAL.
inline int32_t validate_open(const wsmbus_audio_open& o) {
    if (o.rate < 8000 || o.rate > 192000) return WSMBUS_E_INVAL;
    if (o.channels < 1 || o.channels > 8) return WSMBUS_E_INVAL;
    if (o.format != WSMBUS_AUDIO_F32 && o.format != WSMBUS_AUDIO_S16) return WSMBUS_E_INVAL;
    if (o.period_frames < 16 || o.period_frames > 8192) return WSMBUS_E_INVAL;
    if (o.target_frames < o.period_frames || o.target_frames > o.rate) return WSMBUS_E_INVAL;   // <= 1 s
    return 0;
}
inline uint32_t sample_bytes(uint16_t format) { return format == WSMBUS_AUDIO_S16 ? 2 : 4; }

// Decode one AU_PCM payload into float frames (mac channels). Returns frames, 0 if malformed.
inline uint32_t decode_pcm(const wsmbus_audio_open& o, const bus::Frame& f, std::vector<float>& out) {
    const uint32_t frames = f.hdr.aux, bpf = o.channels * sample_bytes(o.format);
    if (frames == 0 || static_cast<uint64_t>(frames) * bpf != f.hdr.len) return 0;
    out.resize(static_cast<size_t>(frames) * o.channels);
    if (o.format == WSMBUS_AUDIO_F32) {
        std::memcpy(out.data(), f.payload, f.hdr.len);
        for (float& v : out) if (!(v >= -4.0f && v <= 4.0f)) v = 0.0f;   // NaN/inf/garbage from the guest never reaches Windows
    } else {
        for (size_t i = 0; i < out.size(); i++) {
            int16_t s;
            std::memcpy(&s, f.payload + i * 2, 2);
            out[i] = s16_to_f32(s);
        }
    }
    return frames;
}

class AudioOutBridge {
public:
    AudioOutBridge(const wsmbus_audio_open& mac, Format host)
        : mac_(mac), host_(host), fifo_(mac.channels, static_cast<size_t>(mac.rate)),   // 1 s of headroom
          rs_(mac.channels, mac.rate, host.rate), drift_(make_cfg(mac)) {}

    std::function<void(float scalar, bool muted)> on_mac_volume;

    // Call once per Windows render period. from_mac: the channel's g2h ring; to_mac: h2g (status), may be null.
    void pump(bus::Ring& from_mac, bus::Ring* to_mac, RenderSink& sink, double now_s) {
        drain(from_mac);
        double fill = static_cast<double>(fifo_.size()) + rs_.pending_input();
        const double target = drift_.config().target_frames;
        if (buffering_ && fill >= target) buffering_ = false;
        if (!buffering_) {
            switch (drift_.resync(fill)) {
            case DriftController::Resync::DropExcess:
                fifo_.drop(static_cast<size_t>(fill - target));
                stats_.resyncs++;
                fill = static_cast<double>(fifo_.size()) + rs_.pending_input();
                drift_.reset_level(fill);
                break;
            default:
                break;
            }
            stats_.ppm = drift_.update(fill, last_s_ < 0 ? 0.01 : now_s - last_s_);
            rs_.set_correction_ppm(stats_.ppm);
        }
        last_s_ = now_s;
        stats_.fill = fill;

        uint32_t want = sink.writable_frames();
        if (want == 0) return;
        scratch_.assign(static_cast<size_t>(want) * mac_.channels, 0.0f);
        size_t made = 0;
        if (!buffering_) {
            while (made < want) {
                made += rs_.produce(scratch_.data() + made * mac_.channels, want - made);
                if (made >= want) break;
                size_t need = rs_.input_needed(want - made);
                if (need == 0) need = 1;
                in_.resize(need * mac_.channels);
                size_t got = fifo_.pop(in_.data(), need);
                if (got == 0) {   // ran dry: count it, play silence, buffer up to the target again
                    stats_.underruns++;
                    buffering_ = true;
                    break;
                }
                rs_.push(in_.data(), got);
            }
        }
        out_.resize(static_cast<size_t>(want) * host_.channels);
        map_channels(scratch_.data(), mac_.channels, out_.data(), host_.channels, want);
        if (muted_) std::fill(out_.begin(), out_.end(), 0.0f);
        sink.write(out_.data(), want);
        stats_.frames_out += want;

        if (to_mac && now_s - last_status_s_ >= 0.25) {
            wsmbus_audio_status st{};
            st.queued_frames = static_cast<uint32_t>(fill);
            st.underruns = static_cast<uint32_t>(stats_.underruns);
            st.overruns = static_cast<uint32_t>(stats_.overruns);
            st.rate_ppm = static_cast<int32_t>(stats_.ppm);
            st.endpoint_ok = 1;
            to_mac->write_or_drop(WSMBUS_AU_STATUS, 0, 0, 0, bus::as_bytes(st));
            last_status_s_ = now_s;
        }
    }

    // Windows-side volume of our session changed (Volume Mixer): tell the Mac.
    void send_volume(bus::Ring& to_mac, float scalar, bool muted) {
        wsmbus_audio_volume v{scalar, muted ? 1u : 0u};
        to_mac.write_or_drop(WSMBUS_AU_VOLUME, 0, 0, 0, bus::as_bytes(v));
    }
    void set_muted(bool m) { muted_ = m; }
    const BridgeStats& stats() const { return stats_; }
    bool buffering() const { return buffering_; }

private:
    static DriftController::Config make_cfg(const wsmbus_audio_open& o) {
        DriftController::Config c;
        c.target_frames = o.target_frames;
        c.rate = o.rate;   // the FIFO holds Mac-rate frames
        return c;
    }
    void drain(bus::Ring& r) {
        bus::Frame f;
        int n = 0;
        while (n++ < 4096 && r.peek(f) == 1) {
            // seq counts every frame on the ring (PCM and control): a jump means the Mac dropped frames
            if (have_seq_ && f.hdr.seq != last_seq_ + 1) stats_.gaps++;
            have_seq_ = true;
            last_seq_ = f.hdr.seq;
            if (f.hdr.type == WSMBUS_AU_PCM) {
                uint32_t frames = decode_pcm(mac_, f, dec_);
                if (frames) {
                    size_t stored = fifo_.push(dec_.data(), frames);
                    if (stored < frames) stats_.overruns++;
                    stats_.frames_in += frames;
                }
            } else if (f.hdr.type == WSMBUS_AU_VOLUME && f.hdr.len >= sizeof(wsmbus_audio_volume)) {
                wsmbus_audio_volume v;
                std::memcpy(&v, f.payload, sizeof(v));
                if (v.scalar >= 0.0f && v.scalar <= 1.0f && on_mac_volume) on_mac_volume(v.scalar, v.muted != 0);
            }
            r.consume();
        }
    }

    wsmbus_audio_open mac_;
    Format host_;
    SampleFifo fifo_;
    Resampler rs_;
    DriftController drift_;
    BridgeStats stats_;
    bool buffering_ = true, muted_ = false, have_seq_ = false;
    uint32_t last_seq_ = 0;
    double last_s_ = -1, last_status_s_ = -1;
    std::vector<float> dec_, in_, scratch_, out_;
};

class AudioInBridge {
public:
    AudioInBridge(const wsmbus_audio_open& mac, Format host)
        : mac_(mac), host_(host), rs_(mac.channels, host.rate, mac.rate), drift_(make_cfg(mac)),
          chunk_bytes_(bus::frame_bytes(mac.period_frames * mac.channels * sample_bytes(mac.format))) {}

    // Feed what WASAPI captured (host format). Emits AU_PCM chunks of exactly period_frames into to_mac.
    void push_capture(const float* host_frames, uint32_t frames, bus::Ring& to_mac, double now_s, uint64_t ts_ns) {
        const double fill = static_cast<double>(to_mac.queued()) / chunk_bytes_ * mac_.period_frames +
                            static_cast<double>(pending_.size() / mac_.channels);
        stats_.fill = fill;
        stats_.ppm = drift_.update(fill, last_s_ < 0 ? 0.01 : now_s - last_s_);
        last_s_ = now_s;
        rs_.set_correction_ppm(stats_.ppm);
        if (drift_.resync(fill) == DriftController::Resync::DropExcess) {
            stats_.resyncs++;   // the Mac is not reading (no app records): skip instead of queueing old sound
            drift_.reset_level(fill);
            return;
        }
        mapped_.resize(static_cast<size_t>(frames) * mac_.channels);
        map_channels(host_frames, host_.channels, mapped_.data(), mac_.channels, frames);
        if (muted_) std::fill(mapped_.begin(), mapped_.end(), 0.0f);
        rs_.push(mapped_.data(), frames);
        stats_.frames_in += frames;
        size_t can = static_cast<size_t>(static_cast<double>(frames) / rs_.step()) + 4;
        out_.resize(can * mac_.channels);
        size_t made = rs_.produce(out_.data(), can);
        pending_.insert(pending_.end(), out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(made * mac_.channels));
        const size_t per = static_cast<size_t>(mac_.period_frames) * mac_.channels;
        size_t off = 0;
        while (pending_.size() - off >= per) {
            int rc;
            if (mac_.format == WSMBUS_AUDIO_F32) {
                rc = to_mac.write_or_drop(WSMBUS_AU_PCM, 0, mac_.period_frames, ts_ns,
                                          {reinterpret_cast<const uint8_t*>(pending_.data() + off), per * 4});
            } else {
                s16_.resize(per);
                for (size_t i = 0; i < per; i++) s16_[i] = f32_to_s16(pending_[off + i]);
                rc = to_mac.write_or_drop(WSMBUS_AU_PCM, 0, mac_.period_frames, ts_ns,
                                          {reinterpret_cast<const uint8_t*>(s16_.data()), per * 2});
            }
            if (rc == 1) stats_.overruns++;
            else stats_.frames_out += mac_.period_frames;
            off += per;
        }
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(off));
    }
    // Control messages from the Mac (input mute).
    void poll_control(bus::Ring& from_mac) {
        bus::Frame f;
        while (from_mac.peek(f) == 1) {
            if (f.hdr.type == WSMBUS_AU_VOLUME && f.hdr.len >= sizeof(wsmbus_audio_volume)) {
                wsmbus_audio_volume v;
                std::memcpy(&v, f.payload, sizeof(v));
                muted_ = v.muted != 0;
            }
            from_mac.consume();
        }
    }
    bool muted() const { return muted_; }
    const BridgeStats& stats() const { return stats_; }

private:
    static DriftController::Config make_cfg(const wsmbus_audio_open& o) {
        DriftController::Config c;
        c.target_frames = o.target_frames;
        c.rate = o.rate;   // the ring holds Mac-rate frames
        // The level is only visible in whole Mac periods (the Mac consumes one chunk at a time), so it is a staircase:
        // smooth harder and steer slower than the output bridge, or the quantisation turns into rate wobble.
        c.smoothing_s = 2.0;
        c.settle_s = 20;
        c.resync_low = -1;   // an empty ring is normal at start (nothing captured yet)
        return c;
    }
    wsmbus_audio_open mac_;
    Format host_;
    Resampler rs_;
    DriftController drift_;
    double chunk_bytes_;
    BridgeStats stats_;
    bool muted_ = false;
    double last_s_ = -1;
    std::vector<float> mapped_, out_, pending_;
    std::vector<int16_t> s16_;
};

} // namespace wsm::devices::audio
