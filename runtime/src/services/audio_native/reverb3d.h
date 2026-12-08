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
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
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
    // For process_fast(): the next write slot and the buffer (max + 1 floats).
    uint32_t end() const { return end_; }
    const float* data() const { return buf_.data(); }

  private:
    friend class Reverb3dEffect;  // process_fast() keeps the positions in locals for a block
    std::vector<float> buf_;
    uint32_t rate_ = 0, index_ = 0, end_ = 0, count_ = 0, max_ = 0;
};

// A DelayLine3d's positions held in locals (process_fast()): read() and update() as DelayLine3d's.
struct LineCursor3d {
    float* buf;
    uint32_t index, end, max;
    float read() const { return buf[index]; }
    float update(float v) {
        buf[end++] = v;
        const float out = buf[index];
        if (++index >= max) index = 0;
        if (end >= max) end = 0;
        return out;
    }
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

// [audio] profile: samples process_fast() ran in SSE2 blocks vs through process() (whole calls included), since the last read.
inline std::atomic<uint64_t> g_reverb3d_fast_samples{0}, g_reverb3d_plain_samples{0};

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

    // [audio] fast_dsp: the same bits and state as process(). Works in blocks of up to kBlock samples with no write wrap of the
    // pre-delay line inside: the block's pre-delay writes are computed first (they depend only on the inputs), and every tap reads
    // either one of them or the line as it was before the block, whichever process() would read (see tap_at()). The early reflections
    // are then summed four samples at a time with SSE2, each lane adding the same products in the same order as process(). The
    // feedback network runs per sample exactly as in process(); the outputs are then written four samples at a time, channel by
    // channel in process()'s order (so buffers shared between channels end up the same).
    void process_fast(uint16_t channels, float* const* out, const float* const* in, uint32_t n) {
#if defined(__FMA__) || defined(__AVX2__) || defined(__FP_FAST_FMAF) || defined(__FAST_MATH__) || defined(_M_FP_FAST)
        // FMA or fast-math could change process()'s scalar multiply-adds but not the SSE2 ones: keep the bits the same.
        g_reverb3d_plain_samples.fetch_add(n, std::memory_order_relaxed);
        process(channels, out, in, n);
        return;
#endif
        // A reflection tap past the line's end (process() reads outside the line then): leave it to process().
        if (reflection_tap_ > pre_.max()) {
            g_reverb3d_plain_samples.fetch_add(n, std::memory_order_relaxed);
            return process(channels, out, in, n);
        }
        switch (channels) {
            case 1: return process_fast_ch<1>(out, in, n);
            case 2: return process_fast_ch<2>(out, in, n);
            case 4: return process_fast_ch<4>(out, in, n);
            case 6: return process_fast_ch<6>(out, in, n);
            default: g_reverb3d_plain_samples.fetch_add(n, std::memory_order_relaxed); return process(channels, out, in, n);
        }
    }

    // [audio] profile: the latched settings that decide process_fast()'s blocks.
    uint32_t min_early_tap() const { return *std::min_element(early_tap_, early_tap_ + 20); }
    uint32_t max_early_tap() const { return *std::max_element(early_tap_, early_tap_ + 20); }
    uint32_t reflection_tap() const { return reflection_tap_; }
    uint32_t pre_delay_max() const { return pre_.max(); }

  private:
    static constexpr uint32_t kBlock = 64;

    static LineCursor3d cursor(DelayLine3d& l) { return {l.buf_.data(), l.index_, l.end_, l.max_}; }
    static void store(DelayLine3d& l, const LineCursor3d& c) {
        l.index_ = c.index;
        l.end_ = c.end;
    }

    // A block of b samples with no write wrap inside it writes slots [end, end + b), sample j writing w[j]. Sample s's tap reads slot
    // end + k with k = s - back - 1, wrapped by max + 1 when negative (taps are at most max). For k >= 0 that is w[k], written by an
    // earlier sample. For k < 0 it is end + k (below the block's slots) or end + k + max + 1, which only sample k + max + 1 = s + max -
    // back >= s writes, after process() has read it. So: w[k] when k >= 0, else the line as it was before the block.
    static float tap_at(const float* buf, const float* w, int32_t end0, uint32_t back, uint32_t max, uint32_t s) {
        const int32_t k = static_cast<int32_t>(s) - static_cast<int32_t>(back) - 1;
        if (k >= 0) return w[k];
        int32_t t = end0 + k;
        if (t < 0) t += static_cast<int32_t>(max) + 1;
        return buf[t];
    }
    // Four samples of tap_at() from sample s.
    static __m128 tap4(const float* buf, const float* w, int32_t end0, uint32_t back, uint32_t max, uint32_t s) {
        const int32_t k = static_cast<int32_t>(s) - static_cast<int32_t>(back) - 1;
        if (k >= 0) return _mm_loadu_ps(w + k);
        if (k + 3 < 0) {
            const int32_t t = end0 + k;
            if (t >= 0) return _mm_loadu_ps(buf + t);
            if (t + 3 < 0) return _mm_loadu_ps(buf + (t + static_cast<int32_t>(max) + 1));
        }
        float v[4];
        for (uint32_t j = 0; j < 4; j++) v[j] = tap_at(buf, w, end0, back, max, s + j);
        return _mm_loadu_ps(v);
    }

    template <int C>
    void process_fast_ch(float* const* out, const float* const* in, uint32_t n) {
        using namespace reverb3d_tables;
        constexpr int kOuts = C == 6 ? 6 : C;  // o[] entries the outputs read
        const int* early_out = C == 1 ? kEarlyOutMono : C == 2 ? kEarlyOutStereo : C == 4 ? kEarlyOutQuad : kEarlyOutSurround;
        const uint32_t max = pre_.max();
        alignas(16) float o[kOuts][kBlock];
        alignas(16) float x[C][kBlock];
        alignas(16) float v[4][kBlock];
        alignas(16) float centre[kBlock];
        alignas(16) float w[kBlock], tap_out[kBlock];  // the block's pre-delay writes; the late reverb's input tap per sample
        float* oo[6];
        const float* ii[6];
        uint32_t plain = 0;
        for (uint32_t done = 0; done < n;) {
            const uint32_t end0 = pre_.end();
            uint32_t b = std::min<uint32_t>(n - done, kBlock);
            if (end0 < max) b = std::min(b, max - end0);
            if (end0 >= max || b == 0) {
                // The line's end sits on its last slot (set_delay() can leave it there): one sample through process().
                for (int c = 0; c < C; c++) {
                    oo[c] = out[c] + done;
                    ii[c] = in[c] + done;
                }
                process(C, oo, ii, 1);
                done++;
                plain++;
                continue;
            }
            const float* buf = pre_.data();
            const int32_t e0 = static_cast<int32_t>(end0);
            // Inputs (read before any output of the block is written, as process() reads each sample's inputs first), and the
            // block's pre-delay writes.
            for (int c = 0; c < C; c++) std::memcpy(x[c], in[c] + done, b * sizeof(float));
            float pp = prev_pre_;
            for (uint32_t s = 0; s < b; s++) {
                float pre_in = 0;
                for (int c = 0; c < C; c++) pre_in += x[c][s];
                pp = (pre_in * target_pre_gain_) + (pp * prev_pre_gain_);
                w[s] = pp;
                tap_out[s] = tap_at(buf, w, e0, reflection_tap_, max, s);
            }
            prev_pre_ = pp;
            // Early reflections: o[ch] += tap * gain over the taps in process()'s order, then * the reflections gain.
            const uint32_t b4 = b & ~3u;
            const __m128 refl = _mm_set1_ps(early_refl_gain_);
            for (uint32_t s = 0; s < b4; s += 4) {
                __m128 acc[kOuts];
                for (int c = 0; c < kOuts; c++) acc[c] = _mm_setzero_ps();
                for (int i = 0; i < (C == 6 ? 40 : 20); i++) {
                    const int e = C == 6 ? i / 2 : i;
                    const int ch = early_out[e];
                    acc[ch] = _mm_add_ps(acc[ch], _mm_mul_ps(tap4(buf, w, e0, early_tap_[e], max, s), _mm_set1_ps(kEarlyGain[e])));
                }
                for (int c = 0; c < kOuts; c++) _mm_store_ps(o[c] + s, c < C ? _mm_mul_ps(acc[c], refl) : acc[c]);
            }
            for (uint32_t s = b4; s < b; s++) {
                float a[6] = {};
                for (int i = 0; i < (C == 6 ? 40 : 20); i++) {
                    const int e = C == 6 ? i / 2 : i;
                    a[early_out[e]] += tap_at(buf, w, e0, early_tap_[e], max, s) * kEarlyGain[e];
                }
                for (int c = 0; c < kOuts; c++) o[c][s] = c < C ? a[c] * early_refl_gain_ : a[c];
            }
            // The pre-delay writes and the feedback network, per sample as in process() (line positions in locals).
            LineCursor3d lf[4], l1[4], l2[4], lp = cursor(pre_), lc = cursor(centre_);
            float r1[4], r2[4], po[4];
            for (int i = 0; i < 4; i++) {
                lf[i] = cursor(fdn_[i]);
                l1[i] = cursor(d1_[i].line);
                l2[i] = cursor(d2_[i].line);
                r1[i] = d1_[i].rate;
                r2[i] = d2_[i].rate;
                po[i] = prev_out_[i];
            }
            for (uint32_t s = 0; s < b; s++) {
                lp.update(w[s]);
                float fo[4], fb[4];
                for (int i = 0; i < 4; i++) {
                    const float f = lf[i].read();
                    const float y = f * direct_[i] + po[i];
                    po[i] = (f * cur_fdn_[i]) + (y * cur_out_[i]);
                    fo[i] = y;
                }
                fb[0] = fo[2] + fo[1];
                fb[1] = -fo[0] - fo[3];
                fb[2] = fo[0] - fo[3];
                fb[3] = fo[1] - fo[2];
                for (int i = 0; i < 4; i++) {
                    // DecayStage3d::update() twice, then the line.
                    const float in1 = tap_out[s] * late_gain_ + fb[i];
                    const float p1 = in1 - r1[i] * l1[i].read();
                    const float t = l1[i].update(p1) + p1 * r1[i];
                    const float p2 = t - r2[i] * l2[i].read();
                    v[i][s] = l2[i].update(p2) + p2 * r2[i];
                    lf[i].update(v[i][s]);
                }
                if constexpr (C == 6) centre[s] = lc.update((v[2][s] - v[3][s]) * 0.5f);
            }
            store(pre_, lp);
            store(centre_, lc);
            for (int i = 0; i < 4; i++) {
                store(fdn_[i], lf[i]);
                store(d1_[i].line, l1[i]);
                store(d2_[i].line, l2[i]);
                prev_out_[i] = po[i];
            }
            // Outputs: out = (o + v[line]) + x * dry, channel by channel.
            const __m128 dry = _mm_set1_ps(dry_);
            for (int c = 0; c < kOuts; c++) {
                const int line = C == 6 ? kFdnOutSurround[c] : c;
                if (line < 0) continue;
                float* dst = out[c] + done;
                uint32_t s = 0;
                for (; s < b4; s += 4)
                    _mm_storeu_ps(dst + s, _mm_add_ps(_mm_add_ps(_mm_load_ps(o[c] + s), _mm_load_ps(v[line] + s)),
                                                      _mm_mul_ps(_mm_load_ps(x[c] + s), dry)));
                for (; s < b; s++) dst[s] = (o[c][s] + v[line][s] + x[c][s] * dry_);
            }
            if constexpr (C == 1) {
                float* dst = out[0] + done;
                for (uint32_t s = 0; s < b; s++) dst[s] += v[1][s];
            }
            if constexpr (C == 6) {
                float* dst = out[4] + done;
                for (uint32_t s = 0; s < b; s++) dst[s] += (o[4][s] + centre[s] + x[4][s] * dry_);
            }
            done += b;
        }
        g_reverb3d_plain_samples.fetch_add(plain, std::memory_order_relaxed);
        g_reverb3d_fast_samples.fetch_add(n - plain, std::memory_order_relaxed);
    }

  private:
    DelayLine3d fdn_[4], pre_, centre_;
    DecayStage3d d1_[4], d2_[4];
    uint32_t early_tap_[20] = {}, reflection_tap_ = 0;
    float dry_ = 0, prev_pre_ = 0, prev_pre_gain_ = 0, target_pre_gain_ = 0, early_refl_gain_ = 0, late_gain_ = 0;
    float direct_[4] = {}, cur_fdn_[4] = {}, cur_out_[4] = {}, prev_out_[4] = {};
};

}  // namespace nxrt::audio_native
