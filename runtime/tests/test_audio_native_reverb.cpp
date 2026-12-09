// SPDX-License-Identifier: GPL-3.0-or-later
// Our own reverb (src/services/audio_native/reverb.h) against the Ryujinx.Audio port's ReverbCommand, bit for bit: 1, 2, 4 and 6
// channels, every early and late mode, random gains, decay, damping and colouration, both pre-delay sizes, over many frames with
// parameter updates, restarts, disabled frames and in-place buffers.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/reverb.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/ReverbCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_reverb)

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

int32_t rnd_unit(std::mt19937& r) {  // Q14 in [0, 1]
    switch (r() % 4) {
        case 0: return 0;
        case 1: return 16384;
        default: return static_cast<int32_t>(r() % 16385);
    }
}

// Pre-delay up to just below where the longest early tap would pass the pre-delay line's end (150 or 350 ms lines; the port reads out
// of bounds past that, see the note in reverb.h).
void rnd_params(std::mt19937& r, ar::ReverbParameter& p, bool long_pre) {
    p.early_mode = static_cast<ar::ReverbEarlyMode>(r() % 5);
    p.late_mode = static_cast<ar::ReverbLateMode>(r() % 4);
    p.early_gain = rnd_unit(r);
    p.pre_delay_time = static_cast<int32_t>(r() % (long_pre ? 330 : 135)) << 14;
    p.late_gain = rnd_unit(r);
    p.decay_time = static_cast<int32_t>(1638 + r() % (20 * 16384));
    // Ratios around the 0.995 cut-off (16302 is the first Q14 value at or above it) are picked often.
    p.high_frequency_decay_ratio = r() % 3 ? static_cast<int32_t>(1638 + r() % (16384 - 1638 + 1)) : static_cast<int32_t>(16200 + r() % 140);
    p.coloration = rnd_unit(r);
    p.reverb_gain = rnd_unit(r);
    p.out_gain = rnd_unit(r);
    p.dry_gain = rnd_unit(r);
}

void rnd_gains_only(std::mt19937& r, ar::ReverbParameter& p) {
    p.late_gain = rnd_unit(r);
    p.reverb_gain = rnd_unit(r);
    p.out_gain = rnd_unit(r);
    p.dry_gain = rnd_unit(r);
}

an::ReverbParams mine(const ar::ReverbParameter& p) {
    an::ReverbParams d;
    d.channels = p.channel_count;
    d.sample_rate = p.sample_rate;
    d.early_mode = static_cast<uint32_t>(p.early_mode);
    d.late_mode = static_cast<uint32_t>(p.late_mode);
    d.early_gain = p.early_gain;
    d.pre_delay_time = p.pre_delay_time;
    d.late_gain = p.late_gain;
    d.decay_time = p.decay_time;
    d.hf_decay_ratio = p.high_frequency_decay_ratio;
    d.coloration = p.coloration;
    d.reverb_gain = p.reverb_gain;
    d.out_gain = p.out_gain;
    d.dry_gain = p.dry_gain;
    return d;
}

}  // namespace

NXTEST(native_reverb_matches_the_port) {
    std::mt19937 r(91);
    const uint16_t counts[4] = {1, 2, 4, 6};
    for (int effect = 0; effect < 120; effect++) {
        ar::ReverbParameter p{};
        p.channel_count = p.channel_count_max = counts[effect % 4];
        // The rate as the port reads it: whole part of the Q14 value. Mostly kHz; every tenth effect in Hz (much longer lines).
        p.sample_rate = static_cast<int32_t>((effect % 10 == 9 ? 48000u : (r() % 2 ? 48u : 32u)) << 14);
        const bool long_pre = r() % 2;
        rnd_params(r, p, long_pre);
        const bool in_place = r() % 2;
        for (int c = 0; c < p.channel_count; c++) {
            p.input[c] = static_cast<uint8_t>(c);
            p.output[c] = static_cast<uint8_t>(in_place ? c : 6 + c);
        }
        std::vector<float> port(kBufs * N), mb;
        p.status = ar::UsageState::Invalid;
        std::optional<ar::ReverbState> st;
        st.emplace(p, 0, long_pre);
        an::ReverbEffect fx;
        fx.reset(mine(p), long_pre);
        for (int frame = 0; frame < 25; frame++) {
            for (auto& v : port) v = rnd_sample(r);
            mb = port;
            const bool enabled = r() % 8 != 0;
            if (frame > 0) {
                const uint32_t pick = r() % 10;
                if (pick == 0) {
                    p.status = ar::UsageState::Invalid;
                    rnd_params(r, p, long_pre);
                } else if (pick < 3) {
                    p.status = ar::UsageState::New;
                    rnd_params(r, p, long_pre);
                } else {
                    p.status = ar::UsageState::Enabled;
                    if (pick == 3) rnd_gains_only(r, p);
                }
            }
            ar::CommandList list(ar::Span<float>(port.data(), port.size()), N, 48000, kBufs, 0);
            ar::ReverbCommand cmd;
            // New-mapping flag false: channel order stays straight (the port remaps 5.1 to its legacy order when it is true; that is
            // a command-generator concern).
            cmd.Initialize(0, p, ar::Span<ar::ReverbState>(&*st, 1), enabled, 0, 0, long_pre, false);
            cmd.Process(list);

            if (enabled) {
                if (p.status == ar::UsageState::Invalid) fx.reset(mine(p), long_pre);
                else if (p.status == ar::UsageState::New) fx.update(mine(p));
            }
            float* outs[6];
            const float* ins[6];
            for (int c = 0; c < p.channel_count; c++) {
                outs[c] = mb.data() + p.output[c] * N;
                ins[c] = mb.data() + p.input[c] * N;
            }
            if (enabled) {
                fx.process(mine(p), outs, ins, N);
            } else {
                for (int c = 0; c < p.channel_count; c++)
                    if (outs[c] != ins[c]) std::memcpy(outs[c], ins[c], N * sizeof(float));
            }
            int differ = 0;
            for (size_t i = 0; i < port.size(); i++) differ += bits(port[i]) != bits(mb[i]);
            CHECK_EQ(differ, 0);
            if (differ) return;
        }
    }
}
