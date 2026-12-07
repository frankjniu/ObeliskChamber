// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the compressor (linked across channels: mean-square level, soft knee 3 dB wide around the threshold, attack
// and release smoothing with a hold band, optional make-up gain) for 1, 2, 4 or 6 channels, with the statistics the game can read back.
// Checked bit for bit against the Ryujinx.Audio port's CompressorCommand (tests/test_audio_native_compressor.cpp); behaviour as Ryujinx
// (MIT) documented the console's DSP. Quirks kept: the knee's curve is divided by 6 (the maximum channel count) whatever the channel
// count, the input smoothing uses the parameter's input gain as its coefficient, and level is in dB of the mean square (10 log10, floor
// at 1e-10, -100 dB below that).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nxrt::audio_native {

struct CompressorParams {
    uint16_t channels = 0;
    float threshold = 0, ratio = 0, input_gain = 0, attack = 0, release = 0, output_gain = 0;  // dB, x:1, coefficient, coefficients, dB
    bool makeup = false;
};

// Same layout as the result the game reads.
struct CompressorStats {
    float max_mean;
    float min_gain;
    float last[6];
    void reset(uint16_t channels) {
        max_mean = 0.0f;
        min_gain = 1.0f;
        for (uint16_t i = 0; i < channels; i++) last[i] = 0.0f;
    }
};

inline float db_to_linear(float db) { return std::pow(10.0f, db / 20.0f); }

class CompressorEffect {
  public:
    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    void reset(const CompressorParams& p) {
        in_avg_ = 0.0f;
        held_ = 1.0f;
        gain_avg_ = 1.0f;
        update(p);
    }

    void update(const CompressorParams& p) {
        const float inv_ratio = 1.0f / p.ratio;
        const float makeup = p.makeup ? (p.threshold * 0.5f * (inv_ratio - 1.0f)) - 3.0f : 0.0f;
        prev_alpha_ = p.attack;
        knee_curve_ = (1.0f - inv_ratio) / 6.0f;
        knee_lo_ = p.threshold - 1.5f;
        knee_hi_ = p.threshold + 1.5f;
        out_gain_ = db_to_linear(p.output_gain + makeup);
    }

    // `cur` is this frame's parameters: threshold, ratio, input gain and the coefficients come from it; the knee, make-up and output
    // gain were latched by reset()/update(). stats may be null.
    void process(const CompressorParams& cur, float* const* out, const float* const* in, uint32_t n, CompressorStats* stats) {
        const uint16_t ch = cur.channels;
        float x[6] = {};
        for (uint32_t s = 0; s < n; s++) {
            float mean = 0.0f;
            for (uint16_t c = 0; c < ch; c++) {
                x[c] = in[c][s];
                const float v = x[c] * (1.0f / 32768.0f);
                mean += v * v;
            }
            mean /= static_cast<float>(ch);
            in_avg_ += cur.input_gain * (mean - in_avg_);
            const float level = in_avg_;
            float y = std::log10(std::max(level, 1.0e-10f)) * 10.0f;
            bool above = y >= knee_lo_;
            if (level < 1.0e-10f) {
                y = -100.0f;
                above = knee_lo_ <= -100.0f;
            }
            float z = 1.0f;
            if (above) {
                const float g = y >= knee_hi_ ? ((1.0f / cur.ratio) - 1.0f) * (y - cur.threshold) : (y - knee_lo_) * ((y - knee_lo_) * -knee_curve_);
                z = db_to_linear(g);
            }
            float held_new = z, alpha;
            if ((held_ - z) <= 0.08f) {
                alpha = cur.release;
                if ((held_ - z) >= -0.08f) {
                    if (std::fabs(gain_avg_ - z) >= 0.001f) held_new = held_;
                    alpha = prev_alpha_;
                }
            } else {
                alpha = cur.attack;
            }
            gain_avg_ += alpha * (z - gain_avg_);
            const float gain = gain_avg_;
            for (uint16_t c = 0; c < ch; c++) out[c][s] = x[c] * gain * out_gain_;
            held_ = held_new;
            prev_alpha_ = alpha;
            if (stats) {
                stats->min_gain = std::min(stats->min_gain, gain * out_gain_);
                stats->max_mean = std::max(stats->max_mean, mean);
                for (uint16_t c = 0; c < ch; c++) stats->last[c] = std::fabs(x[c] * (1.0f / 32768.0f));
            }
        }
    }

  private:
    float in_avg_ = 0, held_ = 1, gain_avg_ = 1, prev_alpha_ = 0, knee_curve_ = 0, knee_lo_ = 0, knee_hi_ = 0, out_gain_ = 0;
};

}  // namespace nxrt::audio_native
