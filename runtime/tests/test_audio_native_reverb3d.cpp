// SPDX-License-Identifier: GPL-3.0-or-later
// Our own I3DL2 reverb (src/services/audio_native/reverb3d.h) against the Ryujinx.Audio port's Reverb3dCommand, bit for bit: 1, 2, 4
// and 6 channels, parameters across the I3DL2 ranges, over many frames with updates, restarts, disabled frames and in-place buffers.
#include <cstdint>
#include <cstdio>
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
