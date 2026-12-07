// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the per-buffer mixing steps of the console DSP. Mix buffers are 240 floats in int16 range; every product with
// a volume is rounded to the nearest integer (ties to even), as the DSP's fixed-point maths does. Checked bit for bit against the
// Ryujinx.Audio port's commands (tests/test_audio_native_mix.cpp).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

namespace nxrt::audio_native {

// Round to the nearest integer, ties to even: std::nearbyint bit for bit under the default rounding mode (sign kept, so -0.3 gives -0.0;
// values of 2^23 and up, infinities and NaN come back unchanged), but with one SSE2 conversion. The C runtime's nearbyint reads the
// floating-point environment on every call, which made rounding most of the mixer's time (see [audio] dsp_fast_round in the port).
inline float round_even(float a) {
    const __m128 x = _mm_set_ss(a);
    const __m128 sign = _mm_and_ps(x, _mm_set_ss(-0.0f));
    if (!(_mm_cvtss_f32(_mm_andnot_ps(_mm_set_ss(-0.0f), x)) < 8388608.0f)) return a;
    return _mm_cvtss_f32(_mm_or_ps(_mm_cvtepi32_ps(_mm_cvtps_epi32(x)), sign));
}

inline float round_mul(float a, float b) { return round_even(a * b); }

// out = in * volume
inline void apply_volume(float* out, const float* in, float volume, int32_t n) {
    for (int32_t i = 0; i < n; i++) out[i] = round_mul(in[i], volume);
}

// out = in * v, v going from v0 (first sample) towards v1 in n equal steps (v1 itself is reached after the last sample).
inline void apply_volume_ramp(float* out, const float* in, float v0, float v1, int32_t n) {
    const float step = (v1 - v0) / static_cast<float>(n);
    float v = v0;
    for (int32_t i = 0; i < n; i++) {
        out[i] = round_mul(in[i], v);
        v += step;
    }
}

// out += in * volume
inline void mix_into(float* out, const float* in, float volume, int32_t n) {
    for (int32_t i = 0; i < n; i++) out[i] += round_mul(in[i], volume);
}

// out += in * ramp(v0 -> v1); returns the last mixed sample (kept for de-popping when the voice stops).
inline float mix_ramp_into(float* out, const float* in, float v0, float v1, int32_t n) {
    const float step = (v1 - v0) / static_cast<float>(n);
    float v = v0, last = 0.0f;
    for (int32_t i = 0; i < n; i++) {
        last = round_mul(in[i], v);
        out[i] += last;
        v += step;
    }
    return last;
}

// De-pop: a stopped voice's last sample fades out of the mix buffer by `decay` per sample. Returns what is left for the next frame.
inline float depop_fade(float* buf, float value, float decay, int32_t n) {
    if (value < 0) {
        value = -value;
        for (int32_t i = 0; i < n; i++) {
            value = round_mul(decay, value);
            buf[i] -= value;
        }
        return -value;
    }
    for (int32_t i = 0; i < n; i++) {
        value = round_mul(decay, value);
        buf[i] += value;
    }
    return value;
}

inline float depop_decay(uint32_t sample_rate) { return sample_rate == 48000 ? 0.962189f : 0.943695f; }

// ---- biquad filters ----
struct Biquad {
    float b0 = 0, b1 = 0, b2 = 0;  // numerator
    float a1 = 0, a2 = 0;          // denominator (signs as the game sends them: added, not subtracted)
};

// The game's Q14 fixed-point coefficients as floats.
inline Biquad biquad_from_q14(const int16_t num[3], const int16_t den[2]) {
    Biquad q;
    q.b0 = static_cast<float>(num[0]) / 16384.0f;
    q.b1 = static_cast<float>(num[1]) / 16384.0f;
    q.b2 = static_cast<float>(num[2]) / 16384.0f;
    q.a1 = static_cast<float>(den[0]) / 16384.0f;
    q.a2 = static_cast<float>(den[1]) / 16384.0f;
    return q;
}

// s0..s3: transposed form uses s0/s1; direct form uses x[n-1], x[n-2], y[n-1], y[n-2].
struct BiquadState {
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
};

// Transposed direct form II, in place allowed.
inline void biquad_tdf2(const Biquad& q, BiquadState& st, float* out, const float* in, int32_t n) {
    for (int32_t i = 0; i < n; i++) {
        const float x = in[i];
        const float y = x * q.b0 + st.s0;
        st.s0 = x * q.b1 + y * q.a1 + st.s1;
        st.s1 = x * q.b2 + y * q.a2;
        out[i] = y;
    }
}

// Direct form I, one sample.
inline float biquad_df1_step(const Biquad& q, BiquadState& st, float x) {
    const float y = x * q.b0 + st.s0 * q.b1 + st.s1 * q.b2 + st.s2 * q.a1 + st.s3 * q.a2;
    st.s1 = st.s0;
    st.s0 = x;
    st.s3 = st.s2;
    st.s2 = y;
    return y;
}

// Direct form I through `stages` filters (stage k reads stage k-1's output from `out`).
inline void biquad_df1_stages(const Biquad* q, BiquadState* st, int32_t stages, float* out, const float* in, int32_t n) {
    for (int32_t s = 0; s < stages; s++)
        for (int32_t i = 0; i < n; i++) out[i] = biquad_df1_step(q[s], st[s], s ? out[i] : in[i]);
}

// out += filter(in) * volume (one or two stages, direct form I).
inline void biquad_mix(const Biquad* q, BiquadState* st, int32_t stages, float* out, const float* in, float volume, int32_t n) {
    for (int32_t i = 0; i < n; i++) {
        float y = biquad_df1_step(q[0], st[0], in[i]);
        if (stages > 1) y = biquad_df1_step(q[1], st[1], y);
        out[i] += round_mul(y, volume);
    }
}

// Same with a volume ramp (step per sample, as the caller computed it); returns the last mixed sample.
inline float biquad_mix_ramp(const Biquad* q, BiquadState* st, int32_t stages, float* out, const float* in, float volume, float step,
                             int32_t n) {
    float last = 0.0f;
    for (int32_t i = 0; i < n; i++) {
        float y = biquad_df1_step(q[0], st[0], in[i]);
        if (stages > 1) y = biquad_df1_step(q[1], st[1], y);
        last = round_mul(y, volume);
        out[i] += last;
        volume += step;
    }
    return last;
}

// ---- 5.1 to stereo ----
// coefs: front, center, LFE, back. Output buffers 2..5 (center, LFE, back left, back right) are cleared after.
inline float downmix_one(const float c[4], float back, float lfe, float center, float front) {
    return round_even(c[3] * back + c[2] * lfe + c[1] * center + c[0] * front);
}

inline void downmix_to_stereo(float* const in[6], float* const out[6], const float c[4], int32_t n) {
    for (int32_t i = 0; i < n; i++) {
        // Left is written before right is computed (matters only if the left output is also an input).
        out[0][i] = downmix_one(c, in[4][i], in[3][i], in[2][i], in[0][i]);
        out[1][i] = downmix_one(c, in[5][i], in[3][i], in[2][i], in[1][i]);
    }
    for (int k = 2; k < 6; k++) std::memset(out[k], 0, static_cast<size_t>(n) * sizeof(float));
}

// ---- final output ----
inline int16_t to_s16(float v) {
    if (v > 32767.0f) return 32767;
    if (v < -32768.0f) return -32768;
    if (v != v) return 0;
    return static_cast<int16_t>(v);
}

}  // namespace nxrt::audio_native
