// SPDX-License-Identifier: GPL-3.0-or-later
// Our own mixing steps (src/services/audio_native/mix.h) against the Ryujinx.Audio port's commands, bit for bit, on random buffers:
// volume, volume ramp, mix, mix ramp, de-pop fade, the biquad forms (transposed single, direct form multi-stage, filter-and-mix with
// one or two stages, with and without a ramp) and the 5.1-to-stereo down-mix.
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "../src/services/audio_native/mix.h"
#include "../src/services/audren/Dsp/BiquadFilterHelper.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/DepopForMixBuffersCommand.h"
#include "../src/services/audren/Dsp/Command/DownMixSurroundToStereoCommand.h"
#include "../src/services/audren/Dsp/Command/MixCommand.h"
#include "../src/services/audren/Dsp/Command/MixRampCommand.h"
#include "../src/services/audren/Dsp/Command/VolumeCommand.h"
#include "../src/services/audren/Dsp/Command/VolumeRampCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_mix)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

constexpr int N = 240, kBufs = 8;

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

float rnd_sample(std::mt19937& r) {
    switch (r() % 4) {
        case 0: return static_cast<float>(static_cast<int32_t>(r() % 65536) - 32768);
        case 1: return (static_cast<float>(r() % 2000001) - 1000000.0f) / 37.0f;
        case 2: return static_cast<float>(static_cast<int32_t>(r() % 7) - 3) + 0.5f;  // ties for the rounding
        default: return 0.0f;
    }
}

float rnd_volume(std::mt19937& r) {
    switch (r() % 4) {
        case 0: return 0.0f;
        case 1: return 1.0f;
        case 2: return static_cast<float>(r() % 4001) / 1000.0f - 2.0f;
        default: return static_cast<float>(r() % 1001) / 1000.0f;
    }
}

struct Bufs {
    std::vector<float> port = std::vector<float>(kBufs * N), mine;
    void fill(std::mt19937& r) {
        for (auto& v : port) v = rnd_sample(r);
        mine = port;
    }
    float* m(int i) { return mine.data() + i * N; }
};

void same(Bufs& b) {
    for (size_t i = 0; i < b.port.size(); i++) CHECK_EQ(bits(b.mine[i]), bits(b.port[i]));
}

}  // namespace

NXTEST(native_volume_and_mix_steps_match_the_port) {
    std::mt19937 r(42);
    for (int iter = 0; iter < 3000; iter++) {
        Bufs b;
        b.fill(r);
        ar::CommandList list(ar::Span<float>(b.port.data(), b.port.size()), N, 48000, kBufs, 0);
        const int in = static_cast<int>(r() % kBufs), out = static_cast<int>(r() % kBufs);
        const float v0 = rnd_volume(r), v1 = rnd_volume(r);
        ar::VoiceState vs{};
        switch (iter % 4) {
            case 0: {
                ar::VolumeCommand c;
                c.Initialize(v0, static_cast<uint32_t>(in), 0);
                c.Process(list);
                std::vector<float> tmp(b.m(in), b.m(in) + N);
                an::apply_volume(b.m(in), tmp.data(), v0, N);
                break;
            }
            case 1: {
                ar::VolumeRampCommand c;
                c.Initialize(v0, v1, static_cast<uint32_t>(in), 0);
                c.Process(list);
                std::vector<float> tmp(b.m(in), b.m(in) + N);
                an::apply_volume_ramp(b.m(in), tmp.data(), v0, v1, N);
                break;
            }
            case 2: {
                ar::MixCommand c;
                c.Initialize(static_cast<uint32_t>(in), static_cast<uint32_t>(out), 0, v0);
                c.Process(list);
                if (in == out) {
                    std::vector<float> tmp(b.m(in), b.m(in) + N);
                    // the port reads and writes the same buffer sample by sample: same as in place
                    for (int i = 0; i < N; i++) b.m(out)[i] += an::round_mul(b.m(in)[i], v0);
                } else {
                    an::mix_into(b.m(out), b.m(in), v0, N);
                }
                break;
            }
            default: {
                ar::MixRampCommand c;
                c.Initialize(v0, v1, static_cast<uint32_t>(in), static_cast<uint32_t>(out), 3, ar::Span<ar::VoiceState>(&vs, 1), 0);
                c.Process(list);
                const float last = an::mix_ramp_into(b.m(out), b.m(in), v0, v1, N);
                CHECK_EQ(bits(last), bits(vs.last_samples[3]));
                break;
            }
        }
        same(b);
    }
}

NXTEST(native_depop_matches_the_port) {
    std::mt19937 r(5);
    for (int iter = 0; iter < 2000; iter++) {
        Bufs b;
        b.fill(r);
        ar::CommandList list(ar::Span<float>(b.port.data(), b.port.size()), N, 48000, kBufs, 0);
        std::vector<float> depop(kBufs), mine(kBufs);
        for (int i = 0; i < kBufs; i++) depop[i] = mine[i] = r() % 3 ? rnd_sample(r) : 0.0f;
        const uint32_t rate = r() % 2 ? 48000 : 32000;
        ar::DepopForMixBuffersCommand c;
        c.Initialize(ar::Span<float>(depop.data(), depop.size()), 0, kBufs, 0, rate);
        c.Process(list);
        for (int i = 0; i < kBufs; i++)
            if (mine[i] != 0) mine[i] = an::depop_fade(b.m(i), mine[i], an::depop_decay(rate), N);
        same(b);
        for (int i = 0; i < kBufs; i++) CHECK_EQ(bits(mine[i]), bits(depop[i]));
    }
}

NXTEST(native_biquads_match_the_port) {
    std::mt19937 r(9);
    for (int iter = 0; iter < 3000; iter++) {
        int16_t num[2][3], den[2][2];
        for (int s = 0; s < 2; s++) {
            for (auto& v : num[s]) v = static_cast<int16_t>(static_cast<int32_t>(r() % 32768) - 16384);
            den[s][0] = static_cast<int16_t>(static_cast<int32_t>(r() % 32768) - 16384);
            den[s][1] = static_cast<int16_t>(static_cast<int32_t>(r() % 16384) - 16384);  // keep it mostly stable
        }
        ar::BiquadFilterParameter2 pp[2];
        an::Biquad q[2];
        for (int s = 0; s < 2; s++) {
            ar::BiquadFilterParameter1 p1{};
            p1.enable = true;
            std::memcpy(p1.numerator, num[s], sizeof(num[s]));
            std::memcpy(p1.denominator, den[s], sizeof(den[s]));
            pp[s] = ar::BiquadFilterHelper::ToBiquadFilterParameter2(p1);
            q[s] = an::biquad_from_q14(num[s], den[s]);
            CHECK_EQ(bits(q[s].b0), bits(pp[s].numerator[0]));
            CHECK_EQ(bits(q[s].a2), bits(pp[s].denominator[1]));
        }
        std::vector<float> in(N), po(N), mo(N);
        for (auto& v : in) v = rnd_sample(r);
        for (int i = 0; i < N; i++) po[i] = mo[i] = rnd_sample(r);
        ar::BiquadFilterState ps[2]{};
        an::BiquadState ms[2]{};
        for (int s = 0; s < 2; s++) {
            ps[s].state0 = ms[s].s0 = rnd_sample(r);
            ps[s].state1 = ms[s].s1 = rnd_sample(r);
            ps[s].state2 = ms[s].s2 = rnd_sample(r);
            ps[s].state3 = ms[s].s3 = rnd_sample(r);
        }
        const float vol = rnd_volume(r), vol1 = rnd_volume(r);
        const float step = (vol1 - vol) / static_cast<float>(N);
        float plast = 0, mlast = 0;
        switch (iter % 6) {
            case 0:
                ar::BiquadFilterHelper::ProcessBiquadFilter(pp[0], ps[0], ar::Span<float>(po.data(), N), ar::Span<const float>(in.data(), N), N);
                an::biquad_tdf2(q[0], ms[0], mo.data(), in.data(), N);
                break;
            case 1:
                ar::BiquadFilterHelper::ProcessBiquadFilter(ar::Span<const ar::BiquadFilterParameter2>(pp, 2), ar::Span<ar::BiquadFilterState>(ps, 2),
                                                            ar::Span<float>(po.data(), N), ar::Span<const float>(in.data(), N), N);
                an::biquad_df1_stages(q, ms, 2, mo.data(), in.data(), N);
                break;
            case 2:
                ar::BiquadFilterHelper::ProcessBiquadFilterAndMix(pp[0], ps[0], ar::Span<float>(po.data(), N), ar::Span<const float>(in.data(), N), N, vol);
                an::biquad_mix(q, ms, 1, mo.data(), in.data(), vol, N);
                break;
            case 3:
                plast = ar::BiquadFilterHelper::ProcessBiquadFilterAndMixRamp(pp[0], ps[0], ar::Span<float>(po.data(), N),
                                                                              ar::Span<const float>(in.data(), N), N, vol, step);
                mlast = an::biquad_mix_ramp(q, ms, 1, mo.data(), in.data(), vol, step, N);
                break;
            case 4:
                ar::BiquadFilterHelper::ProcessDoubleBiquadFilterAndMix(pp[0], pp[1], ps[0], ps[1], ar::Span<float>(po.data(), N),
                                                                        ar::Span<const float>(in.data(), N), N, vol);
                an::biquad_mix(q, ms, 2, mo.data(), in.data(), vol, N);
                break;
            default:
                plast = ar::BiquadFilterHelper::ProcessDoubleBiquadFilterAndMixRamp(pp[0], pp[1], ps[0], ps[1], ar::Span<float>(po.data(), N),
                                                                                    ar::Span<const float>(in.data(), N), N, vol, step);
                mlast = an::biquad_mix_ramp(q, ms, 2, mo.data(), in.data(), vol, step, N);
                break;
        }
        for (int i = 0; i < N; i++) CHECK_EQ(bits(mo[i]), bits(po[i]));
        CHECK_EQ(bits(mlast), bits(plast));
        for (int s = 0; s < 2; s++) {
            CHECK_EQ(bits(ms[s].s0), bits(ps[s].state0));
            CHECK_EQ(bits(ms[s].s1), bits(ps[s].state1));
            CHECK_EQ(bits(ms[s].s2), bits(ps[s].state2));
            CHECK_EQ(bits(ms[s].s3), bits(ps[s].state3));
        }
    }
}

NXTEST(native_downmix_matches_the_port) {
    std::mt19937 r(11);
    for (int iter = 0; iter < 500; iter++) {
        Bufs b;
        b.fill(r);
        ar::CommandList list(ar::Span<float>(b.port.data(), b.port.size()), N, 48000, kBufs, 0);
        float c[4];
        for (auto& v : c) v = static_cast<float>(r() % 1001) / 1000.0f;
        const uint8_t offs[6] = {0, 1, 2, 3, 4, 5};
        ar::DownMixSurroundToStereoCommand cmd;
        cmd.Initialize(1, ar::Span<const uint8_t>(offs, 6), ar::Span<const uint8_t>(offs, 6), ar::Span<const float>(c, 4), 0);
        cmd.Process(list);
        float* bufs[6];
        for (int i = 0; i < 6; i++) bufs[i] = b.m(1 + i);
        an::downmix_to_stereo(bufs, bufs, c, N);
        same(b);
    }
}

NXTEST(native_round_even_matches_nearbyint) {
    // Every 97th float bit pattern (both signs, all exponents incl. denormals, infinities, NaN) plus all halves near zero.
    int differ = 0;
    for (uint64_t u = 0; u <= 0xFFFFFFFFull; u += 97) {
        float f;
        const uint32_t b = static_cast<uint32_t>(u);
        std::memcpy(&f, &b, 4);
        const float a = an::round_even(f), e = std::nearbyint(f);
        if (bits(a) != bits(e) && !(std::isnan(a) && std::isnan(e))) differ++;
    }
    for (int i = -100000; i <= 100000; i++) {
        const float f = static_cast<float>(i) + 0.5f;
        differ += bits(an::round_even(f)) != bits(std::nearbyint(f));
    }
    CHECK_EQ(differ, 0);
}
