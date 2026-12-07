// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the delay effect (echo with feedback, channel spread and a one-pole low pass in the loop) for 1, 2, 4 or 6
// channels, and the delay line the reverbs share. Gains arrive as Q14 fixed point, times in milliseconds. Checked bit for bit against
// the Ryujinx.Audio port's DelayCommand (tests/test_audio_native_delay.cpp); behaviour follows the console's DSP as Ryujinx (MIT)
// documented it, including its quirks:
//  - the line wraps one sample early (at count - 1), so a line of n samples delays by n - 1;
//  - the matrix rows are summed in full, zero terms included, left to right, as the port's vector maths does;
//  - mono and the LFE row of 5.1 use the raw feedback gain, the other paths the stored one (raw * 0.98).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace nxrt::audio_native {

inline uint32_t delay_samples(uint32_t rate_khz, float ms) { return static_cast<uint32_t>(std::nearbyint(static_cast<float>(rate_khz) * ms)); }

inline float q14(uint32_t v) { return static_cast<float>(static_cast<int64_t>(v)) / 16384.0f; }

class DelayLine {
  public:
    DelayLine() = default;
    DelayLine(uint32_t rate_khz, float max_ms) : rate_(rate_khz) {
        max_ = delay_samples(rate_, max_ms);
        buf_.assign(static_cast<size_t>(max_) + 1, 0.0f);
        set_delay(max_ms);
    }
    void set_delay(float ms) {
        count_ = std::min(max_, delay_samples(rate_, ms));
        index_ = 0;
        last_ = count_ == 0 ? 0 : count_ - 1;
    }
    float read() const { return buf_[index_]; }
    float update(float v) {
        float out = buf_[index_];
        buf_[index_++] = v;
        if (index_ >= last_) index_ = 0;
        return out;
    }
    // Tap `back` samples behind the write position (clamped to count - 1), as the console's DSP indexes it: index - back + 1.
    float tap(uint32_t back) const {
        if (back >= count_) back = count_ - 1;
        int32_t t = static_cast<int32_t>(index_) - (static_cast<int32_t>(back) - 1);
        if (t < 0) t += static_cast<int32_t>(count_);
        return buf_[static_cast<size_t>(t)];
    }
    // Tap `back` samples behind the write position with no clamp: index - back, wrapped once by the line length.
    float tap_raw(uint32_t back) const {
        int32_t t = static_cast<int32_t>(index_) - static_cast<int32_t>(back);
        if (t < 0) t += static_cast<int32_t>(count_);
        return buf_[static_cast<size_t>(t)];
    }
    uint32_t count() const { return count_; }
    uint32_t max() const { return max_; }

  private:
    std::vector<float> buf_;
    uint32_t rate_ = 0, index_ = 0, last_ = 0, count_ = 0, max_ = 0;
};

// The effect's parameters as the game sends them (all gains Q14, times in ms, sample_rate Q14 Hz).
struct DelayParams {
    uint16_t channels = 0;
    uint32_t delay_time_max = 0, delay_time = 0, sample_rate = 0;
    uint32_t in_gain = 0, feedback_gain = 0, out_gain = 0, dry_gain = 0, channel_spread = 0, low_pass_amount = 0;
};

class DelayEffect {
  public:
    // A fresh effect (the game's "invalid" status): new lines, cleared filters.
    void reset(const DelayParams& p) {
        lines_.clear();
        lp_z_.assign(p.channels, 0.0f);
        const uint32_t khz = static_cast<uint32_t>(static_cast<int64_t>(p.sample_rate) >> 14) / 1000;
        for (uint32_t i = 0; i < p.channels; i++) {
            lines_.emplace_back(khz, static_cast<float>(p.delay_time_max));
            lines_[i].set_delay(static_cast<float>(p.delay_time));
        }
        update(p);
    }
    // New parameters on a running effect (the "new" status): gains only, the lines keep their length and contents.
    void update(const DelayParams& p) {
        feedback_ = q14(p.feedback_gain) * 0.98f;
        const float spread = q14(p.channel_spread);
        base_ = (1.0f - spread) * feedback_;
        cross_ = (p.channels == 4 || p.channels == 6) ? spread * 0.5f * feedback_ : spread * feedback_;
        lp_fb_ = 0.95f * q14(p.low_pass_amount);
        lp_base_ = 1.0f - lp_fb_;
    }

    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    // in[c] / out[c]: the channel buffers (may alias). Only call with valid_channels(cur.channels). `cur` is this frame's parameters:
    // the in, dry, out and raw feedback gains come from it every frame, while the derived feedback, spread and low-pass gains only
    // change on reset() or update(), as on the console (a "new" status that arrives while the effect is off is not applied).
    void process(const DelayParams& cur, float* const* out, const float* const* in, uint32_t n) {
        const uint16_t c = cur.channels;
        const float in_g = q14(cur.in_gain), dry = q14(cur.dry_gain), out_g = q14(cur.out_gain), raw_fb = q14(cur.feedback_gain);
        float m[6][6] = {};
        build_matrix(m, c, raw_fb);
        float x[6], d[6], t[6];
        for (uint32_t i = 0; i < n; i++) {
            for (uint16_t k = 0; k < c; k++) {
                x[k] = in[k][i] * 64;
                d[k] = lines_[k].read();
            }
            if (c == 1) {
                t[0] = x[0] * in_g + d[0] * raw_fb;
            } else {
                for (uint16_t r = 0; r < c; r++) {
                    float s = m[r][0] * d[0];
                    for (uint16_t k = 1; k < c; k++) s = s + m[r][k] * d[k];
                    t[r] = s + x[r] * in_g;
                }
            }
            for (uint16_t k = 0; k < c; k++) {
                const float lp = lp_fb_ * lp_z_[k] + t[k] * lp_base_;
                lp_z_[k] = lp;
                lines_[k].update(lp);
            }
            for (uint16_t k = 0; k < c; k++) out[k][i] = (x[k] * dry + d[k] * out_g) / 64;
        }
    }

  private:
    void build_matrix(float (&m)[6][6], uint16_t channels, float f) const {
        const float b = base_, x = cross_;
        if (channels == 2) {
            const float v[2][2] = {{b, x}, {x, b}};
            for (int r = 0; r < 2; r++)
                for (int k = 0; k < 2; k++) m[r][k] = v[r][k];
        } else if (channels == 4) {
            const float v[4][4] = {{b, x, x, 0}, {x, b, 0, x}, {x, 0, b, x}, {0, x, x, b}};
            for (int r = 0; r < 4; r++)
                for (int k = 0; k < 4; k++) m[r][k] = v[r][k];
        } else if (channels == 6) {
            // Order front L, front R, centre, LFE, back L, back R; the LFE line only feeds itself, at the raw feedback gain.
            const float v[6][6] = {{b, 0, x, 0, x, 0}, {0, b, x, 0, 0, x}, {x, x, b, 0, 0, 0},
                                   {0, 0, 0, f, 0, 0}, {x, 0, 0, 0, b, x}, {0, x, 0, 0, x, b}};
            for (int r = 0; r < 6; r++)
                for (int k = 0; k < 6; k++) m[r][k] = v[r][k];
        }
    }

    std::vector<DelayLine> lines_;
    std::vector<float> lp_z_;
    float feedback_ = 0, base_ = 0, cross_ = 0, lp_fb_ = 0, lp_base_ = 0;
};

}  // namespace nxrt::audio_native
