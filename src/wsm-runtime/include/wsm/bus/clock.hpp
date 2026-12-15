#pragma once
// Clock sync for the WSM bus (PING/PONG on the control channel, wsm_bus_proto.h). Frames carry the SENDER's monotonic
// clock in ns (host: QueryPerformanceCounter, guest: mach_absolute_time); this estimator maps one clock to the other so
// audio and video from Windows can be presented in sync on the Mac, and so latency can be measured end to end.
//
// NTP-style: a ping sent at t1 (local), read at t2 and answered at t3 (peer), received at t4 (local) gives
//   offset = ((t2 - t1) + (t3 - t4)) / 2   (peer - local)      rtt = (t4 - t1) - (t3 - t2)
// Samples with a long round trip are noisy (the guest vCPU may have been descheduled), so only the fastest ones count:
// the estimate is a least-squares line offset(t) = a + b * (t - t0) through the samples whose rtt is within 2x of the best
// in the window, which also gives the relative drift (b, in ppm) of the two clocks. Pure, tested in tests/bus/.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

namespace wsm::bus {

class ClockSync {
public:
    explicit ClockSync(size_t window = 32) : window_(window < 4 ? 4 : window) {}

    // Returns false (sample ignored) when the timestamps are inconsistent.
    bool add(uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4) {
        if (t4 < t1 || t3 < t2) return false;
        uint64_t total = t4 - t1, remote = t3 - t2;
        if (remote > total) return false;
        Sample s;
        s.local = t1 + total / 2;
        s.rtt = total - remote;
        s.offset = (static_cast<double>(static_cast<int64_t>(t2 - t1)) + static_cast<double>(static_cast<int64_t>(t3 - t4))) / 2.0;
        samples_.push_back(s);
        while (samples_.size() > window_) samples_.pop_front();
        fit();
        return true;
    }
    bool valid() const { return !samples_.empty(); }
    size_t samples() const { return samples_.size(); }
    uint64_t best_rtt_ns() const { return best_rtt_; }
    double drift_ppm() const { return slope_ * 1e6; }
    // peer - local at local time t (ns).
    double offset_at(uint64_t local_ns) const { return a_ + slope_ * (static_cast<double>(local_ns) - t0_); }
    uint64_t local_to_peer(uint64_t local_ns) const { return static_cast<uint64_t>(static_cast<double>(local_ns) + offset_at(local_ns)); }
    uint64_t peer_to_local(uint64_t peer_ns) const {
        // solve local + a + b (local - t0) = peer  =>  local = (peer - a + b t0) / (1 + b)
        return static_cast<uint64_t>((static_cast<double>(peer_ns) - a_ + slope_ * t0_) / (1.0 + slope_));
    }

private:
    struct Sample { uint64_t local = 0, rtt = 0; double offset = 0; };

    void fit() {
        best_rtt_ = UINT64_MAX;
        for (const auto& s : samples_) best_rtt_ = std::min(best_rtt_, s.rtt);
        const uint64_t limit = best_rtt_ * 2 + 1000;   // +1 us so a perfect 0-rtt loopback still keeps several samples
        double n = 0, sx = 0, sy = 0;
        t0_ = static_cast<double>(samples_.front().local);
        for (const auto& s : samples_) {
            if (s.rtt > limit) continue;
            double x = static_cast<double>(s.local) - t0_;
            n += 1; sx += x; sy += s.offset;
        }
        double mx = sx / n, my = sy / n, sxx = 0, sxy = 0;
        for (const auto& s : samples_) {
            if (s.rtt > limit) continue;
            double x = static_cast<double>(s.local) - t0_ - mx;
            sxx += x * x; sxy += x * (s.offset - my);
        }
        // Needs a time span of at least 100 ms before a slope means anything; clamp to +-500 ppm (crystals are ~50).
        slope_ = (n >= 3 && sxx > 1e15) ? std::clamp(sxy / sxx, -500e-6, 500e-6) : 0.0;
        a_ = my - slope_ * mx;
    }

    size_t window_;
    std::deque<Sample> samples_;
    uint64_t best_rtt_ = 0;
    double a_ = 0, slope_ = 0, t0_ = 0;
};

} // namespace wsm::bus
