#pragma once
// Clock-drift compensation for the audio bridges (docs/virtual-devices.md, "Audio").
// The Mac plug-in runs on the Mac's clock, WASAPI on the Windows device's clock; they differ by tens of ppm and the Mac's
// is itself a VM clock. Instead of exchanging clocks, the bridge watches the FILL LEVEL of the buffer between the two
// (frames queued) and steers the resampler: too full -> consume faster (positive ppm), too empty -> slower.
// PI controller on the smoothed, normalised error (gains derived from the rate and a settle time), dead band, anti-windup; plus a resync decision when the
// level is so far off that steering would take too long (start-up, a stall in the VM): the bridge then drops or inserts
// silence once. Pure, simulated in tests/bus/wsm_audio_dsp_tests.cpp.
#include <algorithm>
#include <cmath>

namespace wsm::devices::audio {

class DriftController {
public:
    struct Config {
        double target_frames = 960;     // 20 ms at 48 kHz
        double rate = 48000;            // frames per second flowing through the buffer (sets the plant gain)
        double settle_s = 8;            // closed-loop time constant; critically damped
        double max_ppm = 1000;
        double smoothing_s = 0.3;       // EMA time constant of the measured level
        double deadband = 0.005;        // ignore +-0.5 % of target
        double resync_high = 4.0;       // level > 4x target -> drop down to target
        double resync_low = 0.0;        // level <= 0 (underrun) -> refill up to target
    };
    // The plant: a correction of u ppm changes the level by rate * u * 1e-6 frames/s, i.e. the normalised error e by
    // k * u per second with k = rate * 1e-6 / target. A PI controller u = Kp e + Ki integral(e) then gives
    // s^2 + k Kp s + k Ki = 0; with w = 1 / settle_s and damping 1: Kp = 2 w / k, Ki = w^2 / k.
    double kp() const { return 2.0 / c_.settle_s / plant(); }
    double ki() const { return 1.0 / (c_.settle_s * c_.settle_s) / plant(); }

    DriftController() = default;
    explicit DriftController(Config c) : c_(c) {}

    enum class Resync { None, DropExcess, Refill };

    // fill: frames currently queued; dt: seconds since the previous call. Returns the correction in ppm.
    double update(double fill, double dt) {
        if (dt <= 0) dt = 1e-3;
        if (!init_) {
            level_ = fill;
            init_ = true;
        } else {
            double a = 1.0 - std::exp(-dt / c_.smoothing_s);
            level_ += a * (fill - level_);
        }
        double e = (level_ - c_.target_frames) / c_.target_frames;
        if (std::fabs(e) < c_.deadband) e = 0;
        double p = kp() * e;
        double next_i = integ_ + ki() * e * dt;
        // anti-windup: only integrate while the output is not saturated in the same direction
        double out = p + next_i;
        if (std::fabs(out) <= c_.max_ppm || (out > 0) != (e > 0)) integ_ = std::clamp(next_i, -c_.max_ppm, c_.max_ppm);
        ppm_ = std::clamp(p + integ_, -c_.max_ppm, c_.max_ppm);
        return ppm_;
    }
    // Ask after update(): a level this far off is corrected at once (the caller drops/inserts and calls reset_level).
    Resync resync(double fill) const {
        if (fill > c_.target_frames * c_.resync_high) return Resync::DropExcess;
        if (fill <= c_.resync_low) return Resync::Refill;
        return Resync::None;
    }
    void reset_level(double fill) { level_ = fill; }
    double ppm() const { return ppm_; }
    double level() const { return level_; }
    double integral() const { return integ_; }
    const Config& config() const { return c_; }
    void set_target(double frames) { c_.target_frames = frames > 1 ? frames : 1; }

private:
    double plant() const { return c_.rate * 1e-6 / c_.target_frames; }
    Config c_;
    bool init_ = false;
    double level_ = 0, integ_ = 0, ppm_ = 0;
};

} // namespace wsm::devices::audio
