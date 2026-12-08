// SPDX-License-Identifier: GPL-3.0-or-later
// Our own limiter (src/services/audio_native/limiter.h) against the Ryujinx.Audio port's LimiterCommandVersion1 and Version2, bit for
// bit, outputs and version 2's statistics: 1, 2, 4 and 6 channels, random coefficients, thresholds, gains and look-ahead lengths, over
// many frames with restarts, statistics resets, disabled frames and in-place buffers.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/limiter.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/LimiterCommandVersion1.h"
#include "../src/services/audren/Dsp/Command/LimiterCommandVersion2.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_limiter)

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

void rnd_gains(std::mt19937& r, ar::LimiterParameter& p) {
    p.attack_coefficient = uni(r, 0.0001f, 1.0f);
    p.release_coefficient = uni(r, 0.0001f, 1.0f);
    p.threshold = r() % 5 ? uni(r, 0.01f, 1.0f) : 1.0f;
    p.input_gain = uni(r, 0.0f, 4.0f);
    p.output_gain = uni(r, 0.0f, 4.0f);
}

an::LimiterParams mine(const ar::LimiterParameter& p) {
    an::LimiterParams d;
    d.channels = p.channel_count;
    d.attack = p.attack_coefficient;
    d.release = p.release_coefficient;
    d.threshold = p.threshold;
    d.input_gain = p.input_gain;
    d.output_gain = p.output_gain;
    d.delay_min = p.delay_buffer_sample_count_min;
    d.delay_max = p.delay_buffer_sample_count_max;
    return d;
}

}  // namespace

NXTEST(native_limiter_matches_the_port) {
    std::mt19937 r(2024);
    const uint16_t counts[4] = {1, 2, 4, 6};
    int frames_checked = 0;
    for (int effect = 0; effect < 200; effect++) {
        const bool v2 = effect % 2;
        ar::LimiterParameter p{};
        p.channel_count = p.channel_count_max = counts[(effect / 2) % 4];
        p.delay_buffer_sample_count_max = static_cast<int32_t>(1 + r() % 480);
        p.delay_buffer_sample_count_min = static_cast<int32_t>(1 + r() % p.delay_buffer_sample_count_max);
        rnd_gains(r, p);
        const bool in_place = r() % 2;
        for (int c = 0; c < p.channel_count; c++) {
            p.input[c] = static_cast<uint8_t>(c);
            p.output[c] = static_cast<uint8_t>(in_place ? c : 6 + c);
        }
        std::vector<float> port(kBufs * N), mb;
        p.status = ar::UsageState::Invalid;
        std::optional<ar::LimiterState> st;
        st.emplace(p, 0);
        an::LimiterEffect fx;
        fx.reset(mine(p));
        ar::EffectResultState result{};
        an::LimiterStats my_stats;
        my_stats.reset();
        std::memcpy(result.specific_data, &my_stats, sizeof(my_stats));
        for (int frame = 0; frame < 25; frame++) {
            for (auto& v : port) v = rnd_sample(r);
            mb = port;
            const bool enabled = r() % 8 != 0;
            p.statistics_reset = r() % 6 == 0;
            if (frame > 0) {
                const uint32_t pick = r() % 10;
                if (pick == 0) {
                    p.status = ar::UsageState::Invalid;
                    p.delay_buffer_sample_count_min = static_cast<int32_t>(1 + r() % p.delay_buffer_sample_count_max);
                    rnd_gains(r, p);
                } else if (pick < 3) {
                    p.status = ar::UsageState::New;
                    rnd_gains(r, p);
                } else {
                    p.status = ar::UsageState::Enabled;
                    if (pick == 3) rnd_gains(r, p);
                }
            }
            ar::CommandList list(ar::Span<float>(port.data(), port.size()), N, 48000, kBufs, 0);
            if (v2) {
                ar::LimiterCommandVersion2 cmd;
                cmd.Initialize(0, p, ar::Span<ar::LimiterState>(&*st, 1), ar::Span<ar::EffectResultState>(&result, 1), enabled, 0, 0);
                cmd.Process(list);
            } else {
                ar::LimiterCommandVersion1 cmd;
                cmd.Initialize(0, p, ar::Span<ar::LimiterState>(&*st, 1), enabled, 0, 0);
                cmd.Process(list);
            }

            if (enabled && p.status == ar::UsageState::Invalid) fx.reset(mine(p));
            float* outs[6];
            const float* ins[6];
            for (int c = 0; c < p.channel_count; c++) {
                outs[c] = mb.data() + p.output[c] * N;
                ins[c] = mb.data() + p.input[c] * N;
            }
            if (enabled) {
                if (v2 && p.statistics_reset) my_stats.reset();
                fx.process(mine(p), outs, ins, N, v2 ? &my_stats : nullptr);
            } else {
                for (int c = 0; c < p.channel_count; c++)
                    if (outs[c] != ins[c]) std::memcpy(outs[c], ins[c], N * sizeof(float));
            }
            int differ = 0;
            for (size_t i = 0; i < port.size(); i++) differ += bits(port[i]) != bits(mb[i]);
            if (v2) differ += std::memcmp(result.specific_data, &my_stats, sizeof(my_stats)) != 0;
            CHECK_EQ(differ, 0);
            if (differ) {
                std::printf("effect %d v2 %d ch %d frame %d\n", effect, v2, p.channel_count, frame);
                return;
            }
            frames_checked++;
        }
    }
    CHECK_EQ(frames_checked, 200 * 25);
}
