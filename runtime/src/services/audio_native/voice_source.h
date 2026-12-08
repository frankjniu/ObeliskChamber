// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: one voice channel's data source. Reads the voice's queue of four wave buffers (PCM16, float or DSP-ADPCM, in
// guest memory), follows loops and end-of-stream, and resamples to the output rate with the console DSP's resampler (src_tables.h).
// Writes `count` output samples as floats in int16 range, the input of the voice's mix and volume commands.
//
// Must give the same samples as the console's DSP; it is checked sample by sample against the Ryujinx.Audio port
// (src/services/audren/Dsp/DataSourceHelper.h, tests/test_audio_native_source.cpp), including the port's quirks listed at
// render_source() below, so shadow mode can compare both renderers bit for bit.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <memory>

#include "adpcm.h"
#include "dsp_switch.h"
#include "mix.h"
#include "src_tables.h"

namespace nxrt::audio_native {

enum class SourceFormat : uint8_t { Invalid = 0, Pcm8 = 1, Pcm16 = 2, Pcm24 = 3, Pcm32 = 4, Float = 5, Adpcm = 6 };  // wire values
enum class SrcQuality : uint8_t { Default = 0, High = 1, Low = 2 };                                                  // wire values

// Decoding behaviour flags (wire values).
constexpr uint16_t kResetPlayedCountOnLoop = 1;
constexpr uint16_t kSkipResampling = 2;

constexpr uint32_t kWaveBuffers = 4;

// One queued wave buffer, as the update describes it. Addresses are host pointers into guest memory.
struct WaveBufferDesc {
    uint64_t buffer = 0;
    uint64_t context = 0;  // ADPCM loop context (pred/scale, hist0, hist1 as int16) to load when the buffer starts; 0 = none
    uint32_t buffer_size = 0;
    uint32_t start = 0, end = 0;            // sample offsets
    uint32_t loop_start = 0, loop_end = 0;  // sample offsets of the loop part, used from the second pass on when both are set
    int32_t loop_count = 0;                 // passes after the first; negative = forever
    bool looping = false;
    bool end_of_stream = false;
    bool operator==(const WaveBufferDesc&) const = default;
};

// Per-channel playback state, carried from frame to frame.
struct SourceState {
    float fraction = 0.0f;        // resampler phase, 0 <= fraction < 1
    uint32_t index = 0;           // current wave buffer
    int32_t offset = 0;           // samples played in the current buffer pass
    uint64_t played = 0;          // played sample count reported to the game
    uint32_t consumed = 0;        // wave buffers finished (reported to the game)
    int32_t loops = 0;            // passes of the current buffer so far
    bool valid[kWaveBuffers] = {};
    int16_t history[8] = {};      // the resampler's last input samples, carried into the next frame
    AdpcmState adpcm;
};

struct SourceParams {
    uint32_t rate = 48000;  // the voice's sample rate
    float pitch = 1.0f;
    SourceFormat format = SourceFormat::Pcm16;
    SrcQuality quality = SrcQuality::Default;
    uint16_t behaviour = 0;
    int32_t channel = 0, channels = 1;  // this channel and the buffer's channel count (PCM is interleaved)
    const int16_t* coefs = nullptr;     // ADPCM coefficients
    size_t ncoefs = 0;
    bool operator==(const SourceParams&) const = default;
};

namespace source_detail {

constexpr int32_t kTemp = 0x3F00;  // decode scratch, in samples

inline int32_t taps_of(SrcQuality q) { return q == SrcQuality::High ? 8 : 4; }

// Float to int32 the way .NET 9 truncates: NaN 0, saturating.
inline int32_t trunc_i32(float v) {
    if (v != v) return 0;
    if (v >= 2147483648.0f) return INT32_MAX;
    if (v <= -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(v);
}

inline int16_t float_to_s16(float v) {
    if (v > 32767.0f) return 32767;
    if (v < -32768.0f) return -32768;
    if (v != v) return 0;
    return static_cast<int16_t>(v);
}

// Curve for the rate ratio (input samples per output sample): upsampling, mild or strong downsampling.
inline const int16_t* curve(SrcQuality q, float ratio) {
    using namespace src_tables;
    if (q == SrcQuality::High) return ratio <= 1.0f ? kHigh1 : ratio > 1.333313f ? kHigh0 : kHigh2;
    return ratio <= 1.0f ? kDefault1 : ratio > 1.333313f ? kDefault0 : kDefault2;
}

// FIR resampling over `in` (int16) into `out`, `n` outputs; 128 phases; sum in float, rounded to nearest even.
template <int Taps>
inline void resample_fir(float* out, const int16_t* in, const int16_t* table, float ratio, float& fraction, int32_t n) {
    int32_t pos = 0;
    for (int32_t i = 0; i < n; i++) {
        const int16_t* k = table + static_cast<int32_t>(fraction * 128) * Taps;
        float mix = static_cast<float>(in[pos]) * (static_cast<float>(k[0]) / 32768.0f);
        for (int t = 1; t < Taps; t++) mix = mix + static_cast<float>(in[pos + t]) * (static_cast<float>(k[t]) / 32768.0f);
        out[i] = round_even(mix);
        fraction += ratio;
        pos += static_cast<int32_t>(fraction);
        fraction -= static_cast<float>(static_cast<int32_t>(fraction));
    }
}

// Nearest-sample "low" quality.
inline void resample_low(float* out, const int16_t* in, float ratio, float& fraction, int32_t n) {
    int32_t pos = 0;
    for (int32_t i = 0; i < n; i++) {
        int32_t v = in[pos];
        if (fraction > 1.0f) v = in[pos + 1];  // never true (fraction < 1), kept as the DSP has it
        out[i] = static_cast<float>(v);
        fraction += ratio;
        pos += static_cast<int32_t>(fraction);
        fraction -= static_cast<float>(static_cast<int32_t>(fraction));
    }
}

// The decode scratch (one per thread), shared by the plain and the fast path.
inline int16_t* scratch() {
    static thread_local int16_t temp[kTemp];
    return temp;
}

// ----- [audio] fast_dsp: the default-quality resampler, the same bits as resample_fir<4>() -----
//
// The plain path clears the whole 0x3F00-sample scratch every call and runs the 4-tap filter one output at a time. The fast path clears
// only what the filter can read (decoded part + kFastMargin), works out every output's input position and filter phase first (the same
// float steps as resample_fir(), in the same order), then runs the filter four outputs at a time with SSE2: each lane does the plain
// path's products and left-to-right sum for its own output, then the same round-to-nearest-even. At ratio 1 (the voice's rate is the
// output rate, pitch 1) the phase stops moving after the first step, so the whole frame uses one filter row.

constexpr int32_t kFastMargin = 16;    // scratch samples cleared past the decoded part
constexpr int32_t kFastMaxCount = 1024;  // outputs per call the fast path takes (a 5 ms frame is 240)

// A default-quality curve as floats, coefficient / 32768 (what resample_fir() computes for each tap), one 16-byte row per phase.
struct CurveF {
    alignas(16) float k[128][4];
};

inline CurveF make_curve_f(const int16_t* t) {
    CurveF c{};
    for (int r = 0; r < 128; r++)
        for (int k = 0; k < 4; k++) c.k[r][k] = static_cast<float>(t[r * 4 + k]) / 32768.0f;
    return c;
}

inline const float* curve_f(const int16_t* table) {
    using namespace src_tables;
    static const CurveF d0 = make_curve_f(kDefault0), d1 = make_curve_f(kDefault1), d2 = make_curve_f(kDefault2);
    return (table == kDefault0 ? d0 : table == kDefault1 ? d1 : d2).k[0];
}

// round_even() on four lanes.
inline __m128 round_even_ps(__m128 x) {
    const __m128 signbit = _mm_set1_ps(-0.0f);
    const __m128 sign = _mm_and_ps(x, signbit);
    const __m128 small = _mm_cmplt_ps(_mm_andnot_ps(signbit, x), _mm_set1_ps(8388608.0f));  // false for NaN too
    const __m128 r = _mm_or_ps(_mm_cvtepi32_ps(_mm_cvtps_epi32(x)), sign);
    return _mm_or_ps(_mm_and_ps(small, r), _mm_andnot_ps(small, x));
}

// One output, as resample_fir<4>() computes it, from the float input and float row.
inline float fir4_one(const float* x, const float* k) {
    float mix = x[0] * k[0];
    mix = mix + x[1] * k[1];
    mix = mix + x[2] * k[2];
    mix = mix + x[3] * k[3];
    return round_even(mix);
}

// resample_fir<4>() over `in` for 0 <= fraction < 1 and ratio > 0. `in` must hold zeros up to `limit`; returns false, with nothing
// written and `fraction` unchanged, when the filter would read past it (the caller then clears the rest and runs the plain one).
inline bool resample_fir4_fast(float* out, const int16_t* in, int32_t limit, const int16_t* table, float ratio, float& fraction, int32_t n) {
    if (n <= 0) return true;
    // Allocated on first use, so only threads that render (the audio thread) pay for them, not every thread in the process.
    struct Scratch {
        alignas(16) float fin[kTemp];
        int32_t posv[kFastMaxCount], rowv[kFastMaxCount];
    };
    static thread_local std::unique_ptr<Scratch> scratch;
    if (!scratch) scratch = std::make_unique<Scratch>();
    float* const fin = scratch->fin;
    int32_t* const posv = scratch->posv;
    int32_t* const rowv = scratch->rowv;
    const float* curve = curve_f(table);

    float f = fraction;
    bool steady = false;
    if (ratio == 1.0f) {
        // fraction += 1; pos += trunc(fraction); fraction -= trunc(fraction): if one step gives back the same fraction and moves by
        // one sample, every step does.
        const float g = f + 1.0f;
        steady = static_cast<int32_t>(g) == 1 && g - 1.0f == f;
    }
    int32_t last;  // input position of the last output
    if (steady) {
        last = n - 1;
    } else if (ratio < 1.0f) {
        // Upsampling: fraction + ratio < 2, so trunc() is 0 or 1 and fraction - trunc() is fraction - 1.0f or fraction itself
        // (x - 0.0f == x). Without the float-int-float round trip each step is about half as long.
        int32_t pos = 0;
        for (int32_t i = 0; i < n; i++) {
            posv[i] = pos;
            rowv[i] = static_cast<int32_t>(f * 128);
            const float g = f + ratio;
            const bool wrap = g >= 1.0f;
            pos += wrap;
            f = wrap ? g - 1.0f : g;
        }
        last = posv[n - 1];
    } else {
        int32_t pos = 0;
        for (int32_t i = 0; i < n; i++) {
            posv[i] = pos;
            rowv[i] = static_cast<int32_t>(f * 128);
            f += ratio;
            const int32_t whole = static_cast<int32_t>(f);
            pos += whole;
            f -= static_cast<float>(whole);
        }
        last = posv[n - 1];
    }
    if (last + 4 > limit) return false;

    // The input as floats (int16 to float is exact), eight at a time; the caller leaves room for the rounding up.
    const int32_t m = last + 4;
    for (int32_t i = 0; i < m; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
        _mm_storeu_ps(fin + i, _mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16)));
        _mm_storeu_ps(fin + i + 4, _mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpackhi_epi16(v, v), 16)));
    }

    int32_t i = 0;
    if (steady) {
        const float* k = curve + static_cast<int32_t>(f * 128) * 4;
        const __m128 k0 = _mm_set1_ps(k[0]), k1 = _mm_set1_ps(k[1]), k2 = _mm_set1_ps(k[2]), k3 = _mm_set1_ps(k[3]);
        for (; i + 4 <= n; i += 4) {
            __m128 mix = _mm_mul_ps(_mm_loadu_ps(fin + i), k0);
            mix = _mm_add_ps(mix, _mm_mul_ps(_mm_loadu_ps(fin + i + 1), k1));
            mix = _mm_add_ps(mix, _mm_mul_ps(_mm_loadu_ps(fin + i + 2), k2));
            mix = _mm_add_ps(mix, _mm_mul_ps(_mm_loadu_ps(fin + i + 3), k3));
            _mm_storeu_ps(out + i, round_even_ps(mix));
        }
        for (; i < n; i++) out[i] = fir4_one(fin + i, k);
        // fraction is unchanged
    } else {
        for (; i + 4 <= n; i += 4) {
            __m128 x0 = _mm_loadu_ps(fin + posv[i]), x1 = _mm_loadu_ps(fin + posv[i + 1]), x2 = _mm_loadu_ps(fin + posv[i + 2]),
                   x3 = _mm_loadu_ps(fin + posv[i + 3]);
            __m128 k0 = _mm_load_ps(curve + rowv[i] * 4), k1 = _mm_load_ps(curve + rowv[i + 1] * 4),
                   k2 = _mm_load_ps(curve + rowv[i + 2] * 4), k3 = _mm_load_ps(curve + rowv[i + 3] * 4);
            _MM_TRANSPOSE4_PS(x0, x1, x2, x3);  // x<t> = tap t of the four outputs
            _MM_TRANSPOSE4_PS(k0, k1, k2, k3);
            __m128 mix = _mm_mul_ps(x0, k0);
            mix = _mm_add_ps(mix, _mm_mul_ps(x1, k1));
            mix = _mm_add_ps(mix, _mm_mul_ps(x2, k2));
            mix = _mm_add_ps(mix, _mm_mul_ps(x3, k3));
            _mm_storeu_ps(out + i, round_even_ps(mix));
        }
        for (; i < n; i++) out[i] = fir4_one(fin + posv[i], curve + rowv[i] * 4);
        fraction = f;
    }
    return true;
}

inline void finish_buffer(SourceState& st, const WaveBufferDesc& wb) {
    st.valid[st.index++] = false;
    st.loops = 0;
    st.consumed++;
    if (st.index >= kWaveBuffers) st.index = 0;
    if (wb.end_of_stream) st.played = 0;
}

}  // namespace source_detail

// Renders `count` samples (at `target_rate`) of one channel into `out`. Behaviour kept from the console DSP as the port has it:
//  * nothing is written and no state moves when the frame needs more input than the 0x3F00-sample scratch holds;
//  * every chunk of output is written from out[0] (only one chunk happens unless a frame needs more than the scratch);
//  * a starving voice (no valid buffer) resamples zeros for the missing part;
//  * with kSkipResampling the decoded samples are copied as they are and the rest of `out` is left alone (the flag is meant for voices
//    at the output rate and pitch 1; at other ratios the port overruns its output, we stop at `count`).
//
// Fast = true is the [audio] fast_dsp path: the same samples and state (tests/test_audio_native_source.cpp compares the two over random
// voices), faster for what voices mostly are: default quality, one chunk, PCM16 or ADPCM. Anything else goes to the plain path.
template <bool Fast>
inline void render_source_impl(float* out, int32_t count, uint32_t target_rate, const SourceParams& p,
                               const WaveBufferDesc (&wbs)[kWaveBuffers], SourceState& st) {
    using namespace source_detail;
    int16_t* const temp = scratch();
    if constexpr (!Fast) std::memset(temp, 0, kTemp * sizeof(int16_t));

    const float ratio = static_cast<float>(p.rate) / static_cast<float>(target_rate) * p.pitch;
    const int32_t taps = taps_of(p.quality);
    const bool skip = (p.behaviour & kSkipResampling) != 0;

    float fraction = st.fraction;
    const int32_t needed = trunc_i32(std::trunc(fraction + ratio * static_cast<float>(count)));
    if (needed + taps > kTemp || needed < 0) return;

    const int32_t per_chunk = std::min(trunc_i32(std::trunc((static_cast<float>(kTemp) - fraction) / ratio)), count);
    if constexpr (Fast) {
#if defined(__FMA__) || defined(__AVX2__) || defined(__FP_FAST_FMAF) || defined(__FAST_MATH__) || defined(_M_FP_FAST)
        // With FMA or fast-math allowed the compiler may contract the plain path's multiply-adds, which the SSE2 path never does: the bits could
        // differ, so use the plain path.
        render_source_impl<false>(out, count, target_rate, p, wbs, st);
        return;
#endif
        // One chunk (to_decode == needed), with room for the cleared margin and the eight-at-a-time conversion past it.
        if (p.quality != SrcQuality::Default || skip || !(ratio > 0.0f) || !(fraction >= 0.0f && fraction < 1.0f) || std::signbit(fraction) || per_chunk < count ||
            count > kFastMaxCount || needed + taps + kFastMargin + 8 > kTemp) {
            render_source_impl<false>(out, count, target_rate, p, wbs, st);
            return;
        }
    }
    int32_t index = static_cast<int32_t>(st.index);
    uint64_t played = st.played;
    int32_t offset = st.offset;
    uint32_t consumed = st.consumed;

    for (int32_t done = 0; done < count;) {
        int32_t base = 0;
        if (!skip) {
            for (int32_t k = 0; k < taps; k++) temp[k] = st.history[k];
            base = taps;
        }
        const int32_t chunk = std::min(count, per_chunk);
        const int32_t to_decode = trunc_i32(std::trunc(fraction + ratio * static_cast<float>(chunk)));
        int32_t y = 0;

        while (y < to_decode) {
            if (index >= static_cast<int32_t>(kWaveBuffers)) {
                index = 0;
                played = 0;
            }
            if (!st.valid[index]) break;  // starving
            const WaveBufferDesc& wb = wbs[index];
            if (offset == 0 && p.format == SourceFormat::Adpcm && wb.context != 0) {
                const auto* ctx = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(wb.context));
                st.adpcm.header = ctx[0];
                st.adpcm.hist0 = ctx[1];
                st.adpcm.hist1 = ctx[2];
            }
            int32_t first, last;
            if (st.loops > 0 && wb.loop_start != 0 && wb.loop_end != 0 && wb.loop_start <= wb.loop_end) {
                first = static_cast<int32_t>(wb.loop_start);
                last = static_cast<int32_t>(wb.loop_end);
            } else {
                first = static_cast<int32_t>(wb.start);
                last = static_cast<int32_t>(wb.end);
            }
            const int32_t span = last - first;
            const int32_t want = to_decode - y;
            int16_t* dst = temp + base + y;
            int32_t got = -1;
            switch (p.format) {
                case SourceFormat::Adpcm:
                    if (wb.buffer == 0 || wb.buffer_size == 0 || last < first) {
                        got = 0;
                    } else {
                        const int32_t n = std::min(want, span - offset);
                        const auto* data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(wb.buffer));
                        got = n <= 0 ? 0
                                     : static_cast<int32_t>((Fast ? decode_adpcm_fast : decode_adpcm)(
                                           dst, data, wb.buffer_size, static_cast<uint64_t>(first + offset), static_cast<uint32_t>(n), p.coefs,
                                           p.ncoefs, st.adpcm));
                    }
                    break;
                case SourceFormat::Pcm16:
                case SourceFormat::Float: {
                    got = 0;
                    if (wb.buffer == 0 || wb.buffer_size == 0 || last < first) break;
                    const int32_t n = std::min(want, span - offset);
                    if (n <= 0) break;
                    const size_t start = static_cast<size_t>(p.channels) * static_cast<size_t>(first + offset);
                    if (p.format == SourceFormat::Pcm16) {
                        const auto* src = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(wb.buffer)) + start;
                        if (Fast && p.channels == 1 && p.channel == 0)
                            std::memcpy(dst, src, static_cast<size_t>(n) * sizeof(int16_t));
                        else
                            for (int32_t i = 0; i < n; i++) dst[i] = src[i * p.channels + p.channel];
                    } else {
                        const auto* src = reinterpret_cast<const float*>(static_cast<uintptr_t>(wb.buffer)) + start;
                        for (int32_t i = 0; i < n; i++) dst[i] = float_to_s16(src[i * p.channels + p.channel] * 32767.0f);
                    }
                    got = n;
                    break;
                }
                default:
                    break;  // unsupported format: the buffer is skipped below
            }
            if (got < 0) {
                st.index = static_cast<uint32_t>(index);
                st.consumed = consumed;
                st.played = played;
                finish_buffer(st, wb);
                index = static_cast<int32_t>(st.index);
                consumed = st.consumed;
                played = st.played;
                got = 0;
            }
            y += got;
            offset += got;
            played += static_cast<uint32_t>(got);
            if (offset >= span || got == 0) {
                offset = 0;
                auto finish = [&] {
                    st.index = static_cast<uint32_t>(index);
                    st.consumed = consumed;
                    st.played = played;
                    finish_buffer(st, wb);
                    index = static_cast<int32_t>(st.index);
                    consumed = st.consumed;
                    played = st.played;
                };
                if (wb.looping) {
                    st.loops++;
                    if (wb.loop_count >= 0 && (got == 0 || st.loops > wb.loop_count)) finish();
                    if (got == 0) break;  // starving
                    if (p.behaviour & kResetPlayedCountOnLoop) played = 0;
                } else {
                    finish();
                }
            }
        }

        if (skip) {
            for (int32_t j = 0; j < y && j < count; j++) out[j] = static_cast<float>(temp[j]);  // the port writes past `count` here
        } else if constexpr (Fast) {
            // Default quality only (checked above). The plain path's scratch is all zeros past the decoded part; here only up to `limit`.
            const int32_t limit = base + to_decode + kFastMargin;
            std::memset(temp + base + y, 0, static_cast<size_t>(limit - base - y) * sizeof(int16_t));
            const int16_t* table = curve(p.quality, ratio);
            if (!resample_fir4_fast(out, temp, limit, table, ratio, fraction, chunk)) {
                std::memset(temp + limit, 0, static_cast<size_t>(kTemp - limit) * sizeof(int16_t));
                resample_fir<4>(out, temp, table, ratio, fraction, chunk);
            }
            std::memcpy(st.history, temp + to_decode, static_cast<size_t>(taps) * sizeof(int16_t));
        } else {
            std::memset(temp + base + y, 0, static_cast<size_t>(to_decode - y) * sizeof(int16_t));
            if (p.quality == SrcQuality::Low)
                resample_low(out, temp, ratio, fraction, chunk);
            else if (p.quality == SrcQuality::High)
                resample_fir<8>(out, temp, curve(p.quality, ratio), ratio, fraction, chunk);
            else
                resample_fir<4>(out, temp, curve(p.quality, ratio), ratio, fraction, chunk);
            std::memcpy(st.history, temp + to_decode, static_cast<size_t>(taps) * sizeof(int16_t));
        }
        done += chunk;
        if (chunk == 0) break;  // guard: a zero chunk would never advance (the DSP loops forever here)
    }

    st.consumed = consumed;
    st.offset = offset;
    st.played = played;
    st.index = static_cast<uint32_t>(index);
    st.fraction = fraction;
}

inline void render_source_plain(float* out, int32_t count, uint32_t target_rate, const SourceParams& p,
                                const WaveBufferDesc (&wbs)[kWaveBuffers], SourceState& st) {
    render_source_impl<false>(out, count, target_rate, p, wbs, st);
}

inline void render_source_fast(float* out, int32_t count, uint32_t target_rate, const SourceParams& p,
                               const WaveBufferDesc (&wbs)[kWaveBuffers], SourceState& st) {
    render_source_impl<true>(out, count, target_rate, p, wbs, st);
}

// The plain path, or with [audio] fast_dsp the fast one (same output).
inline void render_source(float* out, int32_t count, uint32_t target_rate, const SourceParams& p, const WaveBufferDesc (&wbs)[kWaveBuffers],
                          SourceState& st) {
    if (fast_dsp())
        render_source_fast(out, count, target_rate, p, wbs, st);
    else
        render_source_plain(out, count, target_rate, p, wbs, st);
}

}  // namespace nxrt::audio_native
