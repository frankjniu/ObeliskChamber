// SPDX-License-Identifier: GPL-3.0-or-later
// Our own compressor (src/services/audio_native/compressor.h) against the Ryujinx.Audio port's CompressorCommand, bit for bit, outputs
// and statistics: 1, 2, 4 and 6 channels, random thresholds, ratios, coefficients and gains with and without make-up gain, over many
// frames with updates, restarts, statistics resets, disabled frames and in-place buffers. Inputs include quiet stretches so the
// -100 dB floor and the knee are reached.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/compressor.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/CompressorCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_compressor)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

constexpr int N = 240, kBufs = 14;

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

float uni(std::mt19937& r, float lo, float hi) { return lo + (hi - lo) * static_cast<float>(r() % 100001) / 100000.0f; }

// Loudness varies per frame: silence, very quiet, moderate, loud.
float rnd_sample(std::mt19937& r, int level) {
    switch (level) {
        case 0: return 0.0f;
        case 1: return uni(r, -0.5f, 0.5f);
        case 2: return uni(r, -3000.0f, 3000.0f);
        default: return uni(r, -32768.0f, 32767.0f);
    }
}

void rnd_params(std::mt19937& r, ar::CompressorParameter& p) {
    p.threshold = r() % 6 ? uni(r, -60.0f, 0.0f) : -100.0f + uni(r, -2.0f, 2.0f);
    p.ratio = uni(r, 1.0f, 32.0f);
    p.input_gain = uni(r, 0.0001f, 1.0f);
    p.attack_coefficient = uni(r, 0.0001f, 1.0f);
    p.release_coefficient = uni(r, 0.0001f, 1.0f);
    p.output_gain = uni(r, -20.0f, 20.0f);
    p.makeup_gain_enabled = r() % 2;
}

an::CompressorParams mine(const ar::CompressorParameter& p) {
    an::CompressorParams d;
    d.channels = p.channel_count;
    d.threshold = p.threshold;
    d.ratio = p.ratio;
    d.input_gain = p.input_gain;
    d.attack = p.attack_coefficient;
    d.release = p.release_coefficient;
    d.output_gain = p.output_gain;
    d.makeup = p.makeup_gain_enabled;
    return d;
}

}  // namespace

NXTEST(native_compressor_matches_the_port) {
    std::mt19937 r(31337);
    const uint16_t counts[4] = {1, 2, 4, 6};
    int frames_checked = 0;
    for (int effect = 0; effect < 200; effect++) {
        ar::CompressorParameter p{};
        p.channel_count = p.channel_count_max = counts[effect % 4];
        rnd_params(r, p);
        const bool in_place = r() % 2;
        for (int c = 0; c < p.channel_count; c++) {
            p.input[c] = static_cast<uint8_t>(c);
            p.output[c] = static_cast<uint8_t>(in_place ? c : 6 + c);
        }
        std::vector<float> port(kBufs * N), mb;
        p.status = ar::UsageState::Invalid;
        std::optional<ar::CompressorState> st;
        st.emplace(p);
        an::CompressorEffect fx;
        fx.reset(mine(p));
        ar::EffectResultState result{};
        an::CompressorStats my_stats{};
        my_stats.reset(6);
        std::memcpy(result.specific_data, &my_stats, sizeof(my_stats));
        for (int frame = 0; frame < 30; frame++) {
            const int level = static_cast<int>(r() % 4);
            for (auto& v : port) v = rnd_sample(r, level);
            mb = port;
            const bool enabled = r() % 8 != 0;
            p.statistics_reset = r() % 6 == 0;
            if (frame > 0) {
                const uint32_t pick = r() % 10;
                if (pick == 0) {
                    p.status = ar::UsageState::Invalid;
                    rnd_params(r, p);
                } else if (pick < 3) {
                    p.status = ar::UsageState::New;
                    rnd_params(r, p);
                } else {
                    p.status = ar::UsageState::Enabled;
                    if (pick == 3) rnd_params(r, p);  // changed values without the "new" status
                }
            }
            ar::CommandList list(ar::Span<float>(port.data(), port.size()), N, 48000, kBufs, 0);
            ar::CompressorCommand cmd;
            cmd.Initialize(0, p, ar::Span<ar::CompressorState>(&*st, 1), ar::Span<ar::EffectResultState>(&result, 1), enabled, 0);
            cmd.Process(list);

            if (enabled) {
                if (p.status == ar::UsageState::Invalid) fx.reset(mine(p));
                else if (p.status == ar::UsageState::New) fx.update(mine(p));
            }
            float* outs[6];
            const float* ins[6];
            for (int c = 0; c < p.channel_count; c++) {
                outs[c] = mb.data() + p.output[c] * N;
                ins[c] = mb.data() + p.input[c] * N;
            }
            if (enabled) {
                if (p.statistics_reset) my_stats.reset(p.channel_count);
                fx.process(mine(p), outs, ins, N, &my_stats);
            } else {
                for (int c = 0; c < p.channel_count; c++)
                    if (outs[c] != ins[c]) std::memcpy(outs[c], ins[c], N * sizeof(float));
            }
            int differ = 0;
            for (size_t i = 0; i < port.size(); i++) differ += bits(port[i]) != bits(mb[i]);
            differ += std::memcmp(result.specific_data, &my_stats, sizeof(my_stats)) != 0;
            CHECK_EQ(differ, 0);
            if (differ) {
                std::printf("effect %d ch %d frame %d differ %d\n", effect, p.channel_count, frame, differ);
                return;
            }
            frames_checked++;
        }
    }
    CHECK_EQ(frames_checked, 200 * 30);
}
