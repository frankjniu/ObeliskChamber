// SPDX-License-Identifier: GPL-3.0-or-later
// Our own delay effect (src/services/audio_native/delay.h) against the Ryujinx.Audio port's DelayCommand, bit for bit: 1, 2, 4 and 6
// channels, random gains, spreads, low pass and line lengths, over many frames with parameter updates, restarts, disabled frames and
// in-place buffers. Outputs and every mix buffer are compared after each frame.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/delay.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/DelayCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_delay)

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

uint32_t rnd_q14(std::mt19937& r) {
    switch (r() % 4) {
        case 0: return 0;
        case 1: return 16384;
        default: return r() % 16385;
    }
}

void rnd_gains(std::mt19937& r, ar::DelayParameter& p) {
    p.in_gain = rnd_q14(r);
    p.feedback_gain = rnd_q14(r);
    p.out_gain = rnd_q14(r);
    p.dry_gain = rnd_q14(r);
    p.channel_spread = rnd_q14(r);
    p.low_pass_amount = rnd_q14(r);
}

an::DelayParams mine(const ar::DelayParameter& p) {
    an::DelayParams d;
    d.channels = p.channel_count;
    d.delay_time_max = p.delay_time_max;
    d.delay_time = p.delay_time;
    d.sample_rate = p.sample_rate;
    d.in_gain = p.in_gain;
    d.feedback_gain = p.feedback_gain;
    d.out_gain = p.out_gain;
    d.dry_gain = p.dry_gain;
    d.channel_spread = p.channel_spread;
    d.low_pass_amount = p.low_pass_amount;
    return d;
}

}  // namespace

NXTEST(native_delay_matches_the_port) {
    std::mt19937 r(77);
    const uint16_t counts[4] = {1, 2, 4, 6};
    for (int effect = 0; effect < 160; effect++) {
        ar::DelayParameter p{};
        p.channel_count = p.channel_count_max = counts[effect % 4];
        p.sample_rate = (r() % 2 ? 48000u : 32000u) << 14;
        p.delay_time_max = 1 + r() % 60;
        p.delay_time = r() % 3 ? 1 + r() % p.delay_time_max : p.delay_time_max;
        rnd_gains(r, p);
        // Inputs and outputs: distinct buffers, or in place.
        const bool in_place = r() % 2;
        for (int c = 0; c < p.channel_count; c++) {
            p.input[c] = static_cast<uint8_t>(c);
            p.output[c] = static_cast<uint8_t>(in_place ? c : 6 + c);
        }

        std::vector<float> port(kBufs * N), mine_b;
        p.status = ar::UsageState::Invalid;
        std::optional<ar::DelayState> st;
        st.emplace(p, 0);
        an::DelayEffect fx;
        fx.reset(mine(p));  // the port test state starts built too
        for (int frame = 0; frame < 30; frame++) {
            for (auto& v : port) v = rnd_sample(r);
            mine_b = port;
            const bool enabled = r() % 8 != 0;
            if (frame > 0) {
                const uint32_t pick = r() % 10;
                if (pick == 0) {
                    p.status = ar::UsageState::Invalid;
                    p.delay_time = 1 + r() % p.delay_time_max;
                    rnd_gains(r, p);
                } else if (pick < 3) {
                    p.status = ar::UsageState::New;
                    rnd_gains(r, p);
                } else {
                    p.status = ar::UsageState::Enabled;
                }
            }
            ar::CommandList list(ar::Span<float>(port.data(), port.size()), N, 48000, kBufs, 0);
            ar::DelayCommand cmd;
            cmd.Initialize(0, p, ar::Span<ar::DelayState>(&*st, 1), enabled, 0, 0, true);
            cmd.Process(list);

            // Ours: the same status rules the command generator will apply.
            if (enabled) {
                if (p.status == ar::UsageState::Invalid) fx.reset(mine(p));
                else if (p.status == ar::UsageState::New) fx.update(mine(p));
            }
            float* outs[6];
            const float* ins[6];
            for (int c = 0; c < p.channel_count; c++) {
                outs[c] = mine_b.data() + p.output[c] * N;
                ins[c] = mine_b.data() + p.input[c] * N;
            }
            if (enabled && an::DelayEffect::valid_channels(p.channel_count)) {
                fx.process(mine(p), outs, ins, N);
            } else {
                for (int c = 0; c < p.channel_count; c++)
                    if (outs[c] != ins[c]) std::memcpy(outs[c], ins[c], N * sizeof(float));
            }
            int differ = 0;
            for (size_t i = 0; i < port.size(); i++) differ += bits(port[i]) != bits(mine_b[i]);
            CHECK_EQ(differ, 0);
            if (differ) return;
        }
    }
}
