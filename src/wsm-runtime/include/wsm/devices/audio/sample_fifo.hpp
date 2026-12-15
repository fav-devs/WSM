#pragma once
// Interleaved float sample FIFO (single thread): the audio bridges keep the samples that arrived over the bus but are not
// yet consumed by the resampler. Fixed capacity; push() refuses (and counts) what does not fit, pop() never blocks.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wsm::devices::audio {

class SampleFifo {
public:
    SampleFifo(unsigned channels, size_t capacity_frames)
        : ch_(channels ? channels : 1), cap_(capacity_frames ? capacity_frames : 1), buf_(cap_ * ch_) {}

    unsigned channels() const { return ch_; }
    size_t capacity() const { return cap_; }
    size_t size() const { return n_; }
    size_t space() const { return cap_ - n_; }
    uint64_t overflows() const { return overflows_; }

    // Returns the frames stored (the rest is dropped and counted).
    size_t push(const float* in, size_t frames) {
        size_t take = std::min(frames, space());
        if (take < frames) overflows_ += frames - take;
        for (size_t i = 0; i < take; i++) {
            std::copy_n(in + i * ch_, ch_, &buf_[((head_ + n_) % cap_) * ch_]);
            n_++;
        }
        return take;
    }
    size_t pop(float* out, size_t frames) {
        size_t take = std::min(frames, n_);
        for (size_t i = 0; i < take; i++) {
            std::copy_n(&buf_[head_ * ch_], ch_, out + i * ch_);
            head_ = (head_ + 1) % cap_;
            n_--;
        }
        return take;
    }
    size_t drop(size_t frames) {
        size_t take = std::min(frames, n_);
        head_ = (head_ + take) % cap_;
        n_ -= take;
        return take;
    }
    void clear() { head_ = n_ = 0; }

private:
    unsigned ch_;
    size_t cap_;
    std::vector<float> buf_;
    size_t head_ = 0, n_ = 0;
    uint64_t overflows_ = 0;
};

// Channel mapping used where the Mac and the Windows endpoint disagree: mono -> all, stereo -> mono (average), N -> M
// (first min(N, M) channels, the rest silent). Pure and tested.
inline void map_channels(const float* in, unsigned in_ch, float* out, unsigned out_ch, size_t frames) {
    for (size_t f = 0; f < frames; f++) {
        const float* s = in + f * in_ch;
        float* d = out + f * out_ch;
        if (in_ch == out_ch) {
            std::copy_n(s, in_ch, d);
        } else if (in_ch == 1) {
            std::fill_n(d, out_ch, s[0]);
        } else if (out_ch == 1) {
            float sum = 0;
            for (unsigned c = 0; c < in_ch; c++) sum += s[c];
            d[0] = sum / static_cast<float>(in_ch);
        } else {
            for (unsigned c = 0; c < out_ch; c++) d[c] = c < in_ch ? s[c] : 0.0f;
        }
    }
}

// int16 <-> float, with clipping on the way down.
inline float s16_to_f32(int16_t v) { return static_cast<float>(v) / 32768.0f; }
inline int16_t f32_to_s16(float v) {
    float x = v * 32768.0f;
    if (x > 32767.0f) return 32767;
    if (x < -32768.0f) return -32768;
    return static_cast<int16_t>(x < 0 ? x - 0.5f : x + 0.5f);
}

} // namespace wsm::devices::audio
