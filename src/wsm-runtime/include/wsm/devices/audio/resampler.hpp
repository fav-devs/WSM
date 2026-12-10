#pragma once
// Streaming sample-rate converter with a continuously adjustable ratio (docs/virtual-devices.md, "Audio").
// Windowed-sinc polyphase (Kaiser, beta 8), `half_taps` zero crossings each side, `phases` table rows with linear
// interpolation between rows, cutoff lowered for downsampling (no aliasing). Rate correction in ppm lets the drift
// controller pull the two clocks together without clicks: the ratio changes smoothly, nothing is skipped or repeated.
// Pure C++: tested in tests/bus/wsm_audio_dsp_tests.cpp (frequency accuracy, SNR, DC gain, chunking invariance).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace wsm::devices::audio {

inline constexpr double kPi = 3.14159265358979323846;

class Resampler {
public:
    Resampler(unsigned channels, double in_rate, double out_rate, int half_taps = 16, int phases = 128)
        : ch_(channels ? channels : 1), in_rate_(in_rate), out_rate_(out_rate), H_(half_taps < 2 ? 2 : half_taps),
          P_(phases < 4 ? 4 : phases) {
        build_table();
        reset();
    }

    unsigned channels() const { return ch_; }
    double in_rate() const { return in_rate_; }
    double out_rate() const { return out_rate_; }
    // > 0: consume input faster (fewer output frames per input frame). Clamped to +-5000 ppm.
    void set_correction_ppm(double ppm) { ppm_ = std::clamp(ppm, -5000.0, 5000.0); }
    double correction_ppm() const { return ppm_; }
    double step() const { return in_rate_ / out_rate_ * (1.0 + ppm_ * 1e-6); }

    void reset() {
        buf_.assign(static_cast<size_t>(H_) * ch_, 0.0f);   // H frames of silence: the first output is centred on input 0
        pos_ = static_cast<double>(H_);
    }
    void push(const float* in, size_t frames) { buf_.insert(buf_.end(), in, in + frames * ch_); }
    size_t buffered_frames() const { return buf_.size() / ch_; }
    // Input frames still needed before `out_frames` more can be produced (an estimate, exact for a constant ratio).
    size_t input_needed(size_t out_frames) const {
        double last = pos_ + step() * static_cast<double>(out_frames ? out_frames - 1 : 0);
        double need = std::floor(last) + H_ + 1 - static_cast<double>(buffered_frames());
        return need > 0 ? static_cast<size_t>(need) : 0;
    }
    // Input frames buffered but not yet "passed" by the read position (latency contribution, in input frames).
    double pending_input() const { return static_cast<double>(buffered_frames()) - pos_; }

    // Produce up to max_out frames into out (interleaved). Returns frames produced.
    size_t produce(float* out, size_t max_out) {
        const size_t frames = buffered_frames();
        const double st = step();
        size_t n = 0;
        while (n < max_out) {
            double fl = std::floor(pos_);
            size_t i0 = static_cast<size_t>(fl);
            if (i0 + static_cast<size_t>(H_) >= frames) break;   // needs x[i0 + H]
            double frac = pos_ - fl;
            double pf = frac * P_;
            int p = static_cast<int>(pf);
            if (p >= P_) p = P_ - 1;
            float a = static_cast<float>(pf - p);
            const float* r0 = &table_[static_cast<size_t>(p) * taps()];
            const float* r1 = r0 + taps();
            float* o = out + n * ch_;
            for (unsigned c = 0; c < ch_; c++) o[c] = 0.0f;
            // taps k = 0 .. 2H-1 cover input frames i0 - H + 1 .. i0 + H
            const float* x = &buf_[(i0 + 1 - static_cast<size_t>(H_)) * ch_];
            for (int k = 0; k < taps(); k++) {
                float w = r0[k] + a * (r1[k] - r0[k]);
                const float* xs = x + static_cast<size_t>(k) * ch_;
                for (unsigned c = 0; c < ch_; c++) o[c] += w * xs[c];
            }
            pos_ += st;
            n++;
        }
        // drop input frames no output will need again (keep H - 1 frames before the read position)
        size_t keep_from = static_cast<size_t>(std::floor(pos_));
        keep_from = keep_from >= static_cast<size_t>(H_) ? keep_from - static_cast<size_t>(H_) + 1 : 0;
        keep_from = std::min(keep_from, frames);
        if (keep_from > 0) {
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(keep_from * ch_));
            pos_ -= static_cast<double>(keep_from);
        }
        return n;
    }

    // Group delay in output frames (for latency accounting).
    double latency_out_frames() const { return H_ / step(); }

private:
    int taps() const { return 2 * H_; }

    static double bessel_i0(double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 50; k++) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
            if (term < 1e-12 * sum) break;
        }
        return sum;
    }

    void build_table() {
        const double fc = std::min(1.0, out_rate_ / in_rate_) * 0.94;   // normalised cutoff (1 = input Nyquist)
        const double beta = 8.0, i0b = bessel_i0(beta);
        table_.assign(static_cast<size_t>(P_ + 1) * taps(), 0.0f);
        for (int p = 0; p <= P_; p++) {
            double frac = static_cast<double>(p) / P_;
            double sum = 0;
            std::vector<double> row(static_cast<size_t>(taps()));
            for (int k = 0; k < taps(); k++) {
                double x = static_cast<double>(k - H_ + 1) - frac;   // distance from the output instant, in input frames
                double s = x == 0 ? 1.0 : std::sin(kPi * fc * x) / (kPi * fc * x);
                double r = x / H_;
                double w = std::fabs(r) >= 1 ? 0 : bessel_i0(beta * std::sqrt(1 - r * r)) / i0b;
                row[static_cast<size_t>(k)] = s * w;
                sum += s * w;
            }
            for (int k = 0; k < taps(); k++)
                table_[static_cast<size_t>(p) * taps() + static_cast<size_t>(k)] = static_cast<float>(row[static_cast<size_t>(k)] / sum);
        }
    }

    unsigned ch_;
    double in_rate_, out_rate_;
    int H_, P_;
    double ppm_ = 0;
    std::vector<float> table_;
    std::vector<float> buf_;
    double pos_ = 0;
};

} // namespace wsm::devices::audio
