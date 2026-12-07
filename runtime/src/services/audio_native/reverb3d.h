// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the I3DL2 reverb (the "3D" reverb with room, reflections and late-reverb levels in millibels, decay and
// damping in seconds and ratios, density and diffusion in percent) for 1, 2, 4 or 6 channels. Checked bit for bit against the
// Ryujinx.Audio port's Reverb3dCommand (tests/test_audio_native_reverb3d.cpp). Tables and structure follow the console's DSP as Ryujinx
// (MIT) documented it; quirks kept on purpose so the output matches:
//  - its delay lines write at a separate end index and wrap both indices at the maximum length, while taps wrap at maximum + 1;
//  - shortening a line keeps the read position; a length above the maximum is ignored;
//  - each early tap's output channel is looked up by the tap's line number, so the 5.1 layout only reads the first 20 entries;
//  - the dry gain is latched when parameters are applied, not read each frame;
//  - the 5.1 centre output adds to what the buffer already holds.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "delay.h"
#include "reverb.h"

namespace nxrt::audio_native {

class DelayLine3d {
  public:
    DelayLine3d() = default;
    DelayLine3d(uint32_t rate_khz, float max_ms) : rate_(rate_khz) {
        max_ = delay_samples(rate_, max_ms);
        buf_.assign(static_cast<size_t>(max_) + 1, 0.0f);
        set_delay(max_ms);
    }
    void set_delay(float ms) {
        const uint32_t target = delay_samples(rate_, ms);
        if (max_ >= target) {
            count_ = target;
            end_ = (index_ + target) % (max_ + 1);
        }
    }
    float read() const { return buf_[index_]; }
    float update(float v) {
        buf_[end_++] = v;
        const float out = buf_[index_];
        if (++index_ >= max_) index_ = 0;
        if (end_ >= max_) end_ = 0;
        return out;
    }
    // end - (back + offset), wrapped once by max + 1.
    float tap(uint32_t back, int32_t offset) const {
        int32_t t = static_cast<int32_t>(end_) - (static_cast<int32_t>(back) + offset);
        if (t < 0) t += static_cast<int32_t>(max_) + 1;
        return buf_[static_cast<size_t>(t)];
    }
    uint32_t count() const { return count_; }
    uint32_t max() const { return max_; }

  private:
    std::vector<float> buf_;
    uint32_t rate_ = 0, index_ = 0, end_ = 0, count_ = 0, max_ = 0;
};

struct DecayStage3d {
    DelayLine3d line;
    float rate = 0;
    float update(float v) {
        const float p = v - rate * line.read();
        return line.update(p) + p * rate;
    }
};

// The game's parameters, as floats (I3DL2 units) except the rate (Hz).
struct Reverb3dParams {
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    float room_hf = 0, hf_reference = 0, decay_time = 0, hf_decay_ratio = 0, room_gain = 0, reflections_gain = 0, reverb_gain = 0;
    float diffusion = 0, reflection_delay = 0, reverb_delay_time = 0, density = 0, dry_gain = 0;
};

namespace reverb3d_tables {
inline constexpr float kFdnMin[4] = {5.0f, 6.0f, 13.0f, 14.0f};
inline constexpr float kFdnMax[4] = {45.704f, 82.782f, 149.94f, 271.58f};
inline constexpr float kDecay1Max[4] = {17.0f, 13.0f, 9.0f, 7.0f};
inline constexpr float kDecay2Max[4] = {19.0f, 11.0f, 10.0f, 6.0f};
inline constexpr float kEarlyTime[20] = {0.017136f, 0.059154f, 0.16173f, 0.39019f, 0.42526f, 0.45541f, 0.68974f,
                                         0.74591f,  0.83384f,  0.8595f,  0.0f,      0.075024f, 0.16879f, 0.2999f,
                                         0.33744f,  0.3719f,   0.59901f, 0.71674f,  0.81786f,  0.85166f};
inline constexpr float kEarlyGain[20] = {0.67096f, 0.61027f, 1.0f,     0.35680f, 0.68361f, 0.65978f, 0.51939f,
                                         0.24712f, 0.45945f, 0.45021f, 0.64196f, 0.54879f, 0.92925f, 0.38270f,
                                         0.72867f, 0.69794f, 0.5464f,  0.24563f, 0.45214f, 0.44042f};
// Output channel per early line (indexed by line number) and the FDN line per output channel (-1: none).
inline constexpr int kEarlyOutMono[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
inline constexpr int kEarlyOutStereo[20] = {0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1};
inline constexpr int kEarlyOutQuad[20] = {0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 0, 0, 0, 0, 3, 3, 3};
inline constexpr int kEarlyOutSurround[20] = {4, 5, 0, 5, 0, 5, 1, 5, 1, 5, 1, 5, 1, 5, 2, 5, 2, 5, 2, 5};
inline constexpr int kFdnOutSurround[6] = {0, 1, 2, 3, -1, 3};
}  // namespace reverb3d_tables

inline float cos_deg(float d) { return std::cos(d * 3.14159265358979323846f / 180.0f); }
inline float sin_deg(float d) { return std::sin(d * 3.14159265358979323846f / 180.0f); }

class Reverb3dEffect {
  public:
    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    void reset(const Reverb3dParams& p) {
        using namespace reverb3d_tables;
        const uint32_t khz = p.sample_rate / 1000;
        prev_out_[0] = prev_out_[1] = prev_out_[2] = prev_out_[3] = 0.0f;
        for (int i = 0; i < 4; i++) {
            fdn_[i] = DelayLine3d(khz, kFdnMax[i]);
            d1_[i] = DecayStage3d{DelayLine3d(khz, kDecay1Max[i]), 0.0f};
            d2_[i] = DecayStage3d{DelayLine3d(khz, kDecay2Max[i]), 0.0f};
        }
        pre_ = DelayLine3d(khz, 400.0f);
        centre_ = DelayLine3d(khz, 5.0f);
        update(p);
    }

    void update(const Reverb3dParams& p) {
        using namespace reverb3d_tables;
        const uint32_t khz = p.sample_rate / 1000;
        const float rate = static_cast<float>(p.sample_rate);
        dry_ = p.dry_gain;
        for (float& v : prev_out_) v = 0.0f;
        prev_pre_ = 0;
        early_refl_gain_ = pow10_dsp(std::min(p.room_gain + p.reflections_gain, 5000.0f) / 2000.0f);
        late_gain_ = pow10_dsp(std::min(p.room_gain + p.reverb_gain, 5000.0f) / 2000.0f);
        const float hf_room = pow10_dsp(p.room_hf / 2000.0f);
        if (hf_room < 1.0f) {
            const float a = 1.0f - hf_room;
            const float b = 2.0f - ((2.0f * hf_room) * cos_deg(256.0f * p.hf_reference / rate));
            const float c = std::sqrt(std::pow(b, 2.0f) - (4.0f * (1.0f - hf_room) * (1.0f - hf_room)));
            prev_pre_gain_ = (b - c) / (2.0f * a);
            target_pre_gain_ = 1.0f - prev_pre_gain_;
        } else {
            prev_pre_gain_ = 0.0f;
            target_pre_gain_ = 1.0f;
        }
        reflection_tap_ = delay_samples(khz, 1000.0f * (p.reflection_delay + p.reverb_delay_time));
        const float echo_decay = 0.6f * p.diffusion * 0.01f;
        for (int i = 0; i < 4; i++) {
            fdn_[i].set_delay(kFdnMin[i] + (p.density / 100.0f * (kFdnMax[i] - kFdnMin[i])));
            const uint32_t n = fdn_[i].count() + d1_[i].line.count() + d2_[i].line.count();
            const float a = (-60.0f * static_cast<float>(n)) / (p.decay_time * rate);
            const float b = a / p.hf_decay_ratio;
            const float c = cos_deg(128.0f * 0.5f * p.hf_reference / rate) / sin_deg(128.0f * 0.5f * p.hf_reference / rate);
            const float d = pow10_dsp((b - a) / 40.0f);
            const float e = pow10_dsp((b + a) / 40.0f) * 0.7071f;
            direct_[i] = e * ((d * c) + 1.0f) / (c + d);
            cur_fdn_[i] = e * (1.0f - (d * c)) / (c + d);
            cur_out_[i] = (c - d) / (c + d);
            d1_[i].rate = echo_decay;
            d2_[i].rate = echo_decay * -0.9f;
        }
        for (int i = 0; i < 20; i++) {
            early_tap_[i] = std::min(delay_samples(khz, (p.reflection_delay * 1000.0f) +
                                                            (kEarlyTime[i] * 1000.0f * ((p.reverb_delay_time * 0.9998f) + 0.02f))),
                                     pre_.max());
        }
    }

    // `channels` is this frame's channel count; everything else was latched by reset()/update().
    void process(uint16_t channels, float* const* out, const float* const* in, uint32_t n) {
        using namespace reverb3d_tables;
        const int* early_out = channels == 1 ? kEarlyOutMono : channels == 2 ? kEarlyOutStereo : channels == 4 ? kEarlyOutQuad : kEarlyOutSurround;
        const int taps = channels == 6 ? 40 : 20;
        const int fdn_outs = channels == 6 ? 6 : channels;
        float o[6], x[6] = {}, fo[4], fb[4], v[4] = {};
        for (uint32_t s = 0; s < n; s++) {
            for (float& t : o) t = 0.0f;
            const float tap_out = pre_.tap(reflection_tap_, 1);
            // 5.1 runs each line twice (its layout lists every line twice and reads the channel by line number).
            for (int i = 0; i < taps; i++) {
                const int e = channels == 6 ? i / 2 : i;
                o[early_out[e]] += pre_.tap(early_tap_[e], 1) * kEarlyGain[e];
            }
            float pre_in = 0;
            for (uint16_t c = 0; c < channels; c++) {
                x[c] = in[c][s];
                pre_in += x[c];
            }
            for (uint16_t c = 0; c < channels; c++) o[c] *= early_refl_gain_;
            prev_pre_ = (pre_in * target_pre_gain_) + (prev_pre_ * prev_pre_gain_);
            pre_.update(prev_pre_);
            for (int i = 0; i < 4; i++) {
                const float f = fdn_[i].read();
                const float y = f * direct_[i] + prev_out_[i];
                prev_out_[i] = (f * cur_fdn_[i]) + (y * cur_out_[i]);
                fo[i] = y;
            }
            fb[0] = fo[2] + fo[1];
            fb[1] = -fo[0] - fo[3];
            fb[2] = fo[0] - fo[3];
            fb[3] = fo[1] - fo[2];
            for (int i = 0; i < 4; i++) {
                const float t = d1_[i].update(tap_out * late_gain_ + fb[i]);
                v[i] = d2_[i].update(t);
                fdn_[i].update(v[i]);
            }
            for (int c = 0; c < fdn_outs; c++) {
                const int line = channels == 6 ? kFdnOutSurround[c] : c;
                if (line >= 0) out[c][s] = (o[c] + v[line] + x[c] * dry_);
            }
            if (channels == 1) out[0][s] += v[1];
            if (channels == 6) out[4][s] += (o[4] + centre_.update((v[2] - v[3]) * 0.5f) + x[4] * dry_);
        }
    }

  private:
    DelayLine3d fdn_[4], pre_, centre_;
    DecayStage3d d1_[4], d2_[4];
    uint32_t early_tap_[20] = {}, reflection_tap_ = 0;
    float dry_ = 0, prev_pre_ = 0, prev_pre_gain_ = 0, target_pre_gain_ = 0, early_refl_gain_ = 0, late_gain_ = 0;
    float direct_[4] = {}, cur_fdn_[4] = {}, cur_out_[4] = {}, prev_out_[4] = {};
};

}  // namespace nxrt::audio_native
