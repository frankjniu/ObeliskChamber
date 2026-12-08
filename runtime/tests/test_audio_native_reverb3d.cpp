// SPDX-License-Identifier: GPL-3.0-or-later
// Our own I3DL2 reverb (src/services/audio_native/reverb3d.h) against the Ryujinx.Audio port's Reverb3dCommand, bit for bit: 1, 2, 4
// and 6 channels, parameters across the I3DL2 ranges, over many frames with updates, restarts, disabled frames and in-place buffers.
// Also the [audio] fast_dsp path (process_fast()) against process().
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/reverb3d.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/Reverb3dCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_reverb3d)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

constexpr int N = 240, kBufs = 14;

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

float rnd_sample(std::mt19937& r) {
    switch (r() % 4) {
        case 0: return static_cast<float>(static_cast<int32_t>(r() % 65536) - 32768);
        case 1: return (static_cast<float>(r() % 2000001) - 1000000.0f) / 37.0f;
        case 2: return static_cast<float>(static_cast<int32_t>(r() % 7) - 3) + 0.5f;
        default: return 0.0f;
    }
}

float uni(std::mt19937& r, float lo, float hi) { return lo + (hi - lo) * static_cast<float>(r() % 100001) / 100000.0f; }

// I3DL2 ranges (millibels, seconds, ratios, percent, Hz), with the ends picked often.
float pick(std::mt19937& r, float lo, float hi) {
    switch (r() % 6) {
        case 0: return lo;
        case 1: return hi;
        default: return uni(r, lo, hi);
    }
}

void rnd_params(std::mt19937& r, ar::Reverb3dParameter& p) {
    p.room_hf = pick(r, -10000.0f, 0.0f);
    p.hf_reference = pick(r, 20.0f, 20000.0f);
    p.decay_time = pick(r, 0.1f, 20.0f);
    p.hf_decay_ratio = pick(r, 0.1f, 2.0f);
    p.room_gain = pick(r, -10000.0f, 0.0f);
    p.reflections_gain = pick(r, -10000.0f, 1000.0f);
    p.reverb_gain = pick(r, -10000.0f, 2000.0f);
    p.diffusion = pick(r, 0.0f, 100.0f);
    p.reflection_delay = pick(r, 0.0f, 0.3f);
    p.reverb_delay_time = pick(r, 0.0f, 0.1f);
    p.density = r() % 10 ? pick(r, 0.0f, 100.0f) : uni(r, 100.0f, 130.0f);  // past 100: the line keeps its old length
    p.dry_gain = pick(r, 0.0f, 1.0f);
}

an::Reverb3dParams mine(const ar::Reverb3dParameter& p) {
    an::Reverb3dParams d;
    d.channels = p.channel_count;
    d.sample_rate = p.sample_rate;
    d.room_hf = p.room_hf;
    d.hf_reference = p.hf_reference;
    d.decay_time = p.decay_time;
    d.hf_decay_ratio = p.hf_decay_ratio;
    d.room_gain = p.room_gain;
    d.reflections_gain = p.reflections_gain;
    d.reverb_gain = p.reverb_gain;
    d.diffusion = p.diffusion;
    d.reflection_delay = p.reflection_delay;
    d.reverb_delay_time = p.reverb_delay_time;
    d.density = p.density;
    d.dry_gain = p.dry_gain;
    return d;
}

}  // namespace

NXTEST(native_reverb3d_matches_the_port) {
    std::mt19937 r(123);
    const uint16_t counts[4] = {1, 2, 4, 6};
    int frames_checked = 0;
    for (int effect = 0; effect < 160; effect++) {
        ar::Reverb3dParameter p{};
        p.channel_count = p.channel_count_max = counts[effect % 4];
        p.sample_rate = r() % 2 ? 48000u : 32000u;
        rnd_params(r, p);
        const bool in_place = r() % 2;
        for (int c = 0; c < p.channel_count; c++) {
            p.input[c] = static_cast<uint8_t>(c);
            p.output[c] = static_cast<uint8_t>(in_place ? c : 6 + c);
        }
        std::vector<float> port(kBufs * N), mb;
        p.parameter_status = ar::UsageState::Invalid;
        std::optional<ar::Reverb3dState> st;
        st.emplace(p, 0);
        an::Reverb3dEffect fx;
        fx.reset(mine(p));
        for (int frame = 0; frame < 25; frame++) {
            for (auto& v : port) v = rnd_sample(r);
            mb = port;
            const bool enabled = r() % 8 != 0;
            if (frame > 0) {
                const uint32_t pick_ = r() % 10;
                if (pick_ == 0) {
                    p.parameter_status = ar::UsageState::Invalid;
                    rnd_params(r, p);
                } else if (pick_ < 3) {
                    p.parameter_status = ar::UsageState::New;
                    rnd_params(r, p);
                } else {
                    p.parameter_status = ar::UsageState::Enabled;
                }
            }
            ar::CommandList list(ar::Span<float>(port.data(), port.size()), N, 48000, kBufs, 0);
            ar::Reverb3dCommand cmd;
            cmd.Initialize(0, p, ar::Span<ar::Reverb3dState>(&*st, 1), enabled, 0, 0, false);
            cmd.Process(list);

            if (enabled) {
                if (p.parameter_status == ar::UsageState::Invalid) fx.reset(mine(p));
                else if (p.parameter_status == ar::UsageState::New) fx.update(mine(p));
            }
            float* outs[6];
            const float* ins[6];
            for (int c = 0; c < p.channel_count; c++) {
                outs[c] = mb.data() + p.output[c] * N;
                ins[c] = mb.data() + p.input[c] * N;
            }
            if (enabled) {
                fx.process(p.channel_count, outs, ins, N);
            } else {
                for (int c = 0; c < p.channel_count; c++)
                    if (outs[c] != ins[c]) std::memcpy(outs[c], ins[c], N * sizeof(float));
            }
            int differ = 0;
            for (size_t i = 0; i < port.size(); i++) differ += bits(port[i]) != bits(mb[i]) && !(port[i] != port[i] && mb[i] != mb[i]);
            CHECK_EQ(differ, 0);
            if (differ) return;
            frames_checked++;
        }
    }
    CHECK_EQ(frames_checked, 160 * 25);
}

// [audio] fast_dsp: process_fast() against process(), bit for bit, with the same parameters, inputs and updates: every channel count,
// both rates, in-place and shared buffers (two channels writing one buffer), short reflection delays (blocks shortened or run one sample
// at a time) and frame sizes that are not a multiple of four.
NXTEST(fast_reverb3d_matches_plain) {
    std::mt19937 r(77);
    const uint16_t counts[4] = {1, 2, 4, 6};
    int frames_checked = 0, differ_total = 0;
    for (int effect = 0; effect < 240; effect++) {
        ar::Reverb3dParameter p{};
        p.channel_count = counts[effect % 4];
        p.sample_rate = r() % 2 ? 48000u : 32000u;
        rnd_params(r, p);
        if (effect % 5 == 0) p.reflection_delay = static_cast<float>(r() % 4) * 0.00002f;  // 0-2 samples: taps read the block's own writes
        else if (effect % 5 == 1) p.reflection_delay = static_cast<float>(r() % 200) * 0.00002f;  // shortened blocks
        else if (effect % 5 == 2) {
            // Longest early tap (time 0.8595) just under the 400 ms line: reads that wrap to slots the block writes later.
            p.reverb_delay_time = 0.1f;
            const float khz = static_cast<float>(p.sample_rate / 1000);
            p.reflection_delay = (400.0f - 859.5f * (0.1f * 0.9998f + 0.02f) - static_cast<float>(r() % 90) / khz) / 1000.0f;
        }
        const int layout = static_cast<int>(r() % 3);  // 0 separate, 1 in place, 2 outputs share buffers
        uint8_t in_idx[6], out_idx[6];
        for (int c = 0; c < p.channel_count; c++) {
            in_idx[c] = static_cast<uint8_t>(c);
            out_idx[c] = static_cast<uint8_t>(layout == 0 ? 6 + c : layout == 1 ? c : 6 + c / 2);
        }
        an::Reverb3dEffect a, b;
        a.reset(mine(p));
        b.reset(mine(p));
        for (int frame = 0; frame < 30; frame++) {
            const uint32_t n = frame % 7 == 3 ? 1 + r() % 239 : N;
            std::vector<float> ma(kBufs * N);
            for (auto& v : ma) v = rnd_sample(r);
            std::vector<float> mb = ma;
            if (frame > 0 && r() % 6 == 0) {
                rnd_params(r, p);
                if (r() % 2) {
                    a.reset(mine(p));
                    b.reset(mine(p));
                } else {
                    a.update(mine(p));
                    b.update(mine(p));
                }
            }
            float *oa[6], *ob[6];
            const float *ia[6], *ib[6];
            for (int c = 0; c < p.channel_count; c++) {
                oa[c] = ma.data() + out_idx[c] * N;
                ia[c] = ma.data() + in_idx[c] * N;
                ob[c] = mb.data() + out_idx[c] * N;
                ib[c] = mb.data() + in_idx[c] * N;
            }
            a.process(p.channel_count, oa, ia, n);
            b.process_fast(p.channel_count, ob, ib, n);
            int differ = 0;
            for (size_t i = 0; i < ma.size(); i++) differ += bits(ma[i]) != bits(mb[i]) && !(ma[i] != ma[i] && mb[i] != mb[i]);
            CHECK_EQ(differ, 0);
            differ_total += differ;
            if (differ) return;
            frames_checked++;
        }
    }
    CHECK_EQ(frames_checked, 240 * 30);
    CHECK_EQ(differ_total, 0);
}

// Timing only (no pass/fail); off unless NXRT_AUDIO_TIMING is set.
NXTEST(fast_reverb3d_timing) {
    if (!std::getenv("NXRT_AUDIO_TIMING")) return;
    std::mt19937 r(9);
    for (int kase = 0; kase < 3; kase++) {
        const uint16_t ch = kase == 0 ? 2 : 6;
        ar::Reverb3dParameter p{};
        p.channel_count = ch;
        p.sample_rate = 48000;
        rnd_params(r, p);
        p.reflection_delay = kase == 2 ? 0.0f : 0.02f;  // case 2: no reflection delay (early taps from 0), as one of the game's reverbs
        p.reverb_delay_time = 0.04f;
        p.density = 100.0f;
        std::vector<float> m(kBufs * N);
        for (auto& v : m) v = rnd_sample(r) * 0.001f;
        float* o[6];
        const float* i[6];
        for (int c = 0; c < ch; c++) {
            o[c] = m.data() + (6 + c) * N;
            i[c] = m.data() + c * N;
        }
        double ns[2];
        for (int mode = 0; mode < 2; mode++) {
            an::Reverb3dEffect fx;
            fx.reset(mine(p));
            double best = 1e30;
            for (int rep = 0; rep < 5; rep++) {
                const auto t0 = std::chrono::steady_clock::now();
                for (int f = 0; f < 4000; f++) mode ? fx.process_fast(ch, o, i, N) : fx.process(ch, o, i, N);
                best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 4000);
            }
            ns[mode] = best;
        }
        std::printf("  reverb3d timing, %d channels%s: plain %.0f ns, fast %.0f ns per 240-sample frame (%.2fx)\n", ch, kase == 2 ? ", no reflection delay" : "", ns[0], ns[1], ns[0] / ns[1]);
    }
}

// process_fast() against process() over long runs from one reset, so the 400 ms pre-delay line wraps several times (blocks cut at the
// wrap, taps reading across it), with outputs written into other channels' inputs (out[c] == in[c + 1]) and the effect's state
// compared through the following frames.
NXTEST(fast_reverb3d_matches_plain_across_line_wraps) {
    std::mt19937 r(31);
    const uint16_t counts[4] = {1, 2, 4, 6};
    int frames_checked = 0;
    for (int effect = 0; effect < 16; effect++) {
        ar::Reverb3dParameter p{};
        p.channel_count = counts[effect % 4];
        p.sample_rate = effect % 8 < 4 ? 48000u : 32000u;
        rnd_params(r, p);
        if (effect % 3 == 0) p.reflection_delay = static_cast<float>(r() % 200) * 0.00002f;
        an::Reverb3dEffect a, b;
        a.reset(mine(p));
        b.reset(mine(p));
        const bool cross = effect % 2 == 1;
        for (int frame = 0; frame < 300; frame++) {  // 72,000 samples: 3.75 wraps at 48 kHz, 5.6 at 32 kHz
            const uint32_t n = frame % 11 == 5 ? 1 + r() % 239 : N;
            std::vector<float> ma(kBufs * N);
            for (auto& v : ma) v = rnd_sample(r) * (frame % 50 < 25 ? 1.0f : 0.0f);  // silent stretches let the tail ring
            std::vector<float> mb = ma;
            float *oa[6], *ob[6];
            const float *ia[6], *ib[6];
            for (int c = 0; c < p.channel_count; c++) {
                const int in_i = cross ? c + 1 : c, out_i = cross ? c : 6 + c;
                oa[c] = ma.data() + out_i * N;
                ia[c] = ma.data() + in_i * N;
                ob[c] = mb.data() + out_i * N;
                ib[c] = mb.data() + in_i * N;
            }
            a.process(p.channel_count, oa, ia, n);
            b.process_fast(p.channel_count, ob, ib, n);
            int differ = 0;
            for (size_t i = 0; i < ma.size(); i++) differ += bits(ma[i]) != bits(mb[i]) && !(ma[i] != ma[i] && mb[i] != mb[i]);
            CHECK_EQ(differ, 0);
            if (differ) {
                std::printf("  effect %d (%d channels, %u Hz) differs at frame %d\n", effect, p.channel_count, p.sample_rate, frame);
                return;
            }
            frames_checked++;
        }
    }
    CHECK_EQ(frames_checked, 16 * 300);
}
