// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the standard reverb effect (early reflections tapped off a pre-delay line, then a 4-line feedback delay network
// with decaying all-pass stages and a high-frequency damping filter) for 1, 2, 4 or 6 channels. Checked bit for bit against the
// Ryujinx.Audio port's ReverbCommand (tests/test_audio_native_reverb.cpp). The room tables and the structure follow the console's DSP as
// Ryujinx (MIT) documented it; quirks kept on purpose so the output matches:
//  - the early reflections always use the first (room) row of delay times, whatever the early mode; the mode only picks the late tap;
//  - the sample rate is taken as the Q14 value's whole part, and the damping filter's cosine takes 1280 / rate in degrees;
//  - 10^x is 1 for x >= 0 and 0 for x <= -5.3, as on the console.
// Open question for the shadow run: with a pre-delay so long that an early tap reaches the end of the pre-delay line (pre-delay plus
// 13.4 ms at or past 150 ms, or 350 ms with the long line), the port reads one sample before its buffer. The tests stay below that.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "delay.h"

namespace nxrt::audio_native {

namespace reverb_tables {
// Per late mode (room, hall, plate, cathedral, and the maximum used to size the lines): four FDN line lengths and four decay stage
// lengths, in ms.
inline constexpr float kFdn[5][4] = {{53.953247f, 79.192566f, 116.238770f, 130.615295f},
                                     {53.953247f, 79.192566f, 116.238770f, 170.615295f},
                                     {5.0f, 10.0f, 5.0f, 10.0f},
                                     {47.03f, 71.0f, 103.0f, 170.0f},
                                     {53.953247f, 79.192566f, 116.238770f, 170.615295f}};
inline constexpr float kDecay[5][4] = {{7.0f, 9.0f, 13.0f, 17.0f}, {7.0f, 9.0f, 13.0f, 17.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                                       {7.0f, 7.0f, 13.0f, 9.0f}, {7.0f, 9.0f, 13.0f, 17.0f}};
// Early reflections (only the first row is read; see the header comment).
inline constexpr float kEarlyTime[10] = {0.0f, 3.5f, 2.8f, 3.9f, 2.7f, 13.4f, 7.9f, 8.4f, 9.9f, 12.0f};
inline constexpr float kEarlyGain[10] = {0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f};
// Late tap per early mode (room, chamber, hall, cathedral, disabled), ms.
inline constexpr float kPreDelay[5] = {12.5f, 40.0f, 50.0f, 50.0f, 0.0f};

// Per channel layout: which output each early tap feeds, and which FDN line feeds each output (-1 = none).
struct Layout {
    int taps;
    int early_out[20];
    int early_line[20];
    int outs;
    int fdn_out[6];
    int fdn_line[6];
};
inline constexpr Layout kMono = {10, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}, 4, {0, 0, 0, 0}, {0, 1, 2, 3}};
inline constexpr Layout kStereo = {10, {0, 0, 1, 1, 0, 1, 0, 0, 1, 1}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}, 4, {0, 0, 1, 1}, {2, 0, 3, 1}};
inline constexpr Layout kQuad = {10, {0, 0, 1, 1, 0, 1, 2, 2, 3, 3}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}, 4, {0, 1, 2, 3}, {0, 1, 2, 3}};
inline constexpr Layout kSurround = {20,
                                     {0, 5, 0, 5, 1, 5, 1, 5, 4, 5, 4, 5, 2, 5, 2, 5, 3, 5, 3, 5},
                                     {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9},
                                     6,
                                     {0, 1, 2, 3, 4, 5},
                                     {0, 1, 2, 3, -1, 3}};
}  // namespace reverb_tables

inline float pow10_dsp(float x) {
    if (x >= 0.0f) return 1.0f;
    if (x <= -5.3f) return 0.0f;
    return std::pow(10.0f, x);
}

inline float q14s(int32_t v) { return static_cast<float>(static_cast<int64_t>(v)) / 16384.0f; }

// The game's parameters (Q14 unless said otherwise).
struct ReverbParams {
    uint16_t channels = 0;
    int32_t sample_rate = 0;
    uint32_t early_mode = 0, late_mode = 0;  // 0..4
    int32_t early_gain = 0, pre_delay_time = 0, late_gain = 0, decay_time = 0, hf_decay_ratio = 0, coloration = 0;
    int32_t reverb_gain = 0, out_gain = 0, dry_gain = 0;
};

// A delay line with a decaying all-pass around it.
struct DecayStage {
    DelayLine line;
    float rate = 0;
    float update(float v) {
        const float p = v - rate * line.read();
        return line.update(p) + p * rate;
    }
};

class ReverbEffect {
  public:
    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    void reset(const ReverbParams& p, bool long_pre_delay) {
        const uint32_t rate = rate_of(p);
        pre_ = DelayLine(rate, long_pre_delay ? 350.0f : 150.0f);
        centre_ = DelayLine(rate, 5.0f);
        for (int i = 0; i < 4; i++) {
            fdn_[i] = DelayLine(rate, reverb_tables::kFdn[4][i]);
            decay_[i] = DecayStage{DelayLine(rate, reverb_tables::kDecay[4][i]), 0.0f};
        }
        update(p);
    }

    void update(const ReverbParams& p) {
        const uint32_t rate = rate_of(p);
        const float pre_ms = q14s(p.pre_delay_time), early = q14s(p.early_gain), colour = q14s(p.coloration), decay = q14s(p.decay_time);
        for (int i = 0; i < 10; i++) {
            early_time_[i] = std::min(delay_samples(rate, reverb_tables::kEarlyTime[i] + pre_ms), pre_.max()) + 1;
            early_gain_[i] = reverb_tables::kEarlyGain[i] * early;
        }
        if (p.channels == 2) {
            early_gain_[4] = early_gain_[4] * 0.5f;
            early_gain_[5] = early_gain_[5] * 0.5f;
        }
        late_tap_ = std::min(delay_samples(rate, reverb_tables::kPreDelay[p.early_mode] + pre_ms), pre_.max());
        const float hf_ratio = q14s(p.hf_decay_ratio);
        const float cosv = std::cos(1280.0f / static_cast<float>(rate) * 3.14159265358979323846f / 180.0f);
        for (int i = 0; i < 4; i++) {
            fdn_[i].set_delay(reverb_tables::kFdn[p.late_mode][i]);
            decay_[i].line.set_delay(reverb_tables::kDecay[p.late_mode][i]);
            const uint32_t sum = decay_[i].line.count() + fdn_[i].count();
            const float a = static_cast<float>(-3LL * static_cast<int64_t>(sum));
            const float b = a / (decay * static_cast<float>(rate));
            float c = 0.0f, d = 1.0f;
            if (hf_ratio < 0.995f) {
                const float e = pow10_dsp((((1.0f / hf_ratio) - 1.0f) * 2) / 100 * (b / 10));
                const float f = 1.0f - e;
                const float g = 2.0f - (e * 2 * cosv);
                const float h = std::sqrt((g * g) - (f * f * 4));
                c = (g - h) / (f * 2);
                d = 1.0f - c;
            }
            hf_direct_[i] = pow10_dsp(b / 1000) * d * 0.7071f;
            hf_prev_gain_[i] = c;
            prev_[i] = 0.0f;
            decay_[i].rate = 0.6f * (1.0f - colour);
        }
    }

    // `cur` is this frame's parameters: the reverb, late, out and dry gains come from it every frame.
    void process(const ReverbParams& cur, float* const* out, const float* const* in, uint32_t n) {
        using namespace reverb_tables;
        const Layout& L = cur.channels == 1 ? kMono : cur.channels == 2 ? kStereo : cur.channels == 4 ? kQuad : kSurround;
        const bool surround = cur.channels == 6;
        const float rev_g = q14s(cur.reverb_gain), late_g = q14s(cur.late_gain), out_g = q14s(cur.out_gain), dry_g = q14s(cur.dry_gain);
        float o[6], x[6] = {}, fb[4], fo[4];
        for (uint32_t s = 0; s < n; s++) {
            for (float& v : o) v = 0.0f;
            for (int i = 0; i < L.taps; i++) {
                const int e = L.early_line[i];
                o[L.early_out[i]] += pre_tap0(early_time_[e]) * early_gain_[e];
            }
            if (surround) o[5] *= 0.2f;
            float pre_in = 0;
            for (uint16_t c = 0; c < cur.channels; c++) {
                x[c] = in[c][s] * 64;
                pre_in += x[c] * rev_g;
            }
            pre_.update(pre_in);
            const float late = pre_.tap(late_tap_) * late_g;
            for (int i = 0; i < 4; i++) {
                fo[i] = fdn_[i].read() * hf_direct_[i] + prev_[i] * hf_prev_gain_[i];
                prev_[i] = fo[i];
            }
            fb[0] = fo[2] + fo[1];
            fb[1] = -fo[0] - fo[3];
            fb[2] = fo[0] - fo[3];
            fb[3] = fo[1] - fo[2];
            for (int i = 0; i < 4; i++) {
                fo[i] = decay_[i].update(fb[i] + late);
                fdn_[i].update(fo[i]);
            }
            for (int i = 0; i < L.outs; i++)
                if (L.fdn_line[i] >= 0) o[L.fdn_out[i]] += fo[L.fdn_line[i]];
            if (surround) o[4] += centre_.update((fo[2] - fo[3]) * 0.5f);
            for (uint16_t c = 0; c < cur.channels; c++) out[c][s] = (o[c] * out_g + x[c] * dry_g) / 64;
        }
    }

  private:
    static uint32_t rate_of(const ReverbParams& p) {
        return static_cast<uint32_t>(static_cast<float>(static_cast<int64_t>(static_cast<uint32_t>(p.sample_rate))) / 16384.0f);
    }
    // Tap `back` samples behind without clamping (the early taps are bounded by the line's maximum when computed).
    float pre_tap0(uint32_t back) const { return pre_.tap_raw(back); }

    DelayLine pre_, centre_, fdn_[4];
    DecayStage decay_[4];
    uint32_t early_time_[10] = {}, late_tap_ = 0;
    float early_gain_[10] = {}, hf_direct_[4] = {}, hf_prev_gain_[4] = {}, prev_[4] = {};
};

}  // namespace nxrt::audio_native
