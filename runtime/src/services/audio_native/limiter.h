// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the limiter (peak detector and gain smoother with attack/release coefficients, plus a look-ahead delay) for
// 1, 2, 4 or 6 channels. Version 1 and version 2 differ only in the statistics that version 2 reports back to the game (per-channel
// input peak and lowest gain); pass a statistics block to get them. Checked bit for bit against the Ryujinx.Audio port's
// LimiterCommandVersion1/2 (tests/test_audio_native_limiter.cpp); behaviour as Ryujinx (MIT) documented the console's DSP. Quirks kept:
// each channel is run over the whole frame before the next one, and the delay wraps at the minimum delay length while the buffer is
// laid out with the maximum length per channel.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace nxrt::audio_native {

// The game's parameters (the coefficients and gains are floats on the wire, already computed by the SDK).
struct LimiterParams {
    uint16_t channels = 0;
    float attack = 0, release = 0, threshold = 0, input_gain = 0, output_gain = 0;
    int32_t delay_min = 0, delay_max = 0;  // samples
};

// Same layout as the result the game reads (6 peaks, then 6 lowest gains).
struct LimiterStats {
    float input_max[6];
    float gain_min[6];
    void reset() {
        for (int i = 0; i < 6; i++) {
            input_max[i] = 0.0f;
            gain_min[i] = 1.0f;
        }
    }
};

class LimiterEffect {
  public:
    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    void reset(const LimiterParams& p) {
        detector_.assign(p.channels, 0.0f);
        gain_.assign(p.channels, 1.0f);
        delay_.assign(static_cast<size_t>(p.channels) * static_cast<size_t>(p.delay_max), 0.0f);
        pos_.assign(p.channels, 0);
    }

    // `cur` is this frame's parameters (all read every frame); stats may be null (version 1).
    void process(const LimiterParams& cur, float* const* out, const float* const* in, uint32_t n, LimiterStats* stats) {
        for (uint16_t c = 0; c < cur.channels; c++) {
            for (uint32_t s = 0; s < n; s++) {
                const float x = (in[c][s] / 32767.0f) * cur.input_gain;
                const float peak = std::fabs(x);
                detector_[c] += (peak > detector_[c] ? cur.attack : cur.release) * (peak - detector_[c]);
                const float det = detector_[c];
                const float atten = det > cur.threshold ? cur.threshold / det : 1.0f;
                gain_[c] += (gain_[c] > atten ? cur.attack : cur.release) * (atten - gain_[c]);
                const float g = gain_[c];
                float& d = delay_[c * static_cast<size_t>(cur.delay_max) + static_cast<size_t>(pos_[c])];
                out[c][s] = (d * g * cur.output_gain) * 32767.0f;
                d = x;
                pos_[c]++;
                while (pos_[c] >= cur.delay_min) pos_[c] -= cur.delay_min;
                if (stats) {
                    stats->input_max[c] = std::max(stats->input_max[c], peak);
                    stats->gain_min[c] = std::min(stats->gain_min[c], g);
                }
            }
        }
    }

  private:
    std::vector<float> detector_, gain_, delay_;
    std::vector<int32_t> pos_;
};

}  // namespace nxrt::audio_native
