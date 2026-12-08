// SPDX-License-Identifier: GPL-3.0-or-later
// The native DSP bridge (src/services/audio_native/bridge.h) in shadow mode on frames shaped like the game's: a clear, PCM16 and ADPCM
// voices (V2 data sources) into voice buffers, mix ramps and grouped ramps, filter-and-mix (one and two stages), biquads, volumes,
// depop, delay, reverb, I3DL2 reverb, limiter, compressor, aux send/return, capture, a 5.1 down-mix, a copy and a circular sink.
// Each command runs ours on private copies and the port's on the real data; the bridge must see no difference over 300 frames. A
// planted change to one of our steps must show up as mismatches of that command type.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <vector>

#include "../src/services/audio_native/port_bridge.h"
#include "../src/services/audren/Dsp/Command/ClearMixBufferCommand.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_bridge)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

constexpr uint32_t N = 240, kMix = 24, kVoiceCh = 6, kBufs = kMix + kVoiceCh;

float uni(std::mt19937& r, float lo, float hi) { return lo + (hi - lo) * static_cast<float>(r() % 100001) / 100000.0f; }

struct World {
    std::mt19937 r{4242};
    std::vector<float> mix = std::vector<float>(kBufs * N);
    ar::VoiceState voices[2]{};
    std::vector<int16_t> pcm = std::vector<int16_t>(48000);
    std::vector<uint8_t> adpcm = std::vector<uint8_t>(8 * 4000);
    int16_t coefs[16];
    std::vector<float> depop = std::vector<float>(kBufs);
    ar::BiquadFilterState bq[8]{};
    std::optional<ar::DelayState> delay;
    std::optional<ar::ReverbState> reverb;
    std::optional<ar::ReverbState> reverb_long;  // long pre-delay allowed (200 ms here, past the short limit)
    std::optional<ar::Reverb3dState> reverb3d;
    std::optional<ar::LimiterState> limiter;
    std::optional<ar::CompressorState> compressor;
    ar::EffectResultState limiter_result{}, compressor_result{};
    an::RingInfo aux_info[2]{};
    // Capture as the server lays it out: the game's 0x80-byte header, then the ring, whose first 0x40 bytes the DSP uses as its info.
    std::vector<int32_t> cap_mem = std::vector<int32_t>(0x80 / 4 + 1000);
    std::vector<float> fill = std::vector<float>(24);
    ar::BiquadFilterState taps[3]{};
    int16_t adpcm_ctx[3] = {0x23, 100, -100};
    std::vector<int32_t> aux_send = std::vector<int32_t>(1000), aux_ret = std::vector<int32_t>(1000);
    std::vector<uint8_t> sink = std::vector<uint8_t>(N * 2 * 8 + N * 2);
    uint64_t sink_offset = 0;
    ar::DelayParameter dp{};
    ar::ReverbParameter rp{}, rpl{};
    ar::Reverb3dParameter r3{};
    ar::LimiterParameter lp{};
    ar::CompressorParameter cp{};

    World() {
        for (auto& s : pcm) s = static_cast<int16_t>(r());
        for (size_t f = 0; f < adpcm.size() / 8; f++) {
            adpcm[f * 8] = static_cast<uint8_t>((r() % 8) << 4 | (r() % 12));
            for (int k = 1; k < 8; k++) adpcm[f * 8 + k] = static_cast<uint8_t>(r());
        }
        for (auto& c : coefs) c = static_cast<int16_t>(static_cast<int32_t>(r() % 4096) - 2048);
        for (int v = 0; v < 2; v++)
            for (int i = 0; i < 4; i++) voices[v].is_wave_buffer_valid[i] = true;
        for (auto& v : aux_ret) v = static_cast<int32_t>(r() % 60000) - 30000;
        auto io = [](auto& p, int base) {
            p.channel_count = p.channel_count_max = 2;
            p.input[0] = p.output[0] = static_cast<uint8_t>(base);
            p.input[1] = p.output[1] = static_cast<uint8_t>(base + 1);
        };
        io(dp, 2), io(rp, 4), io(r3, 6), io(lp, 8), io(cp, 10);
        dp.sample_rate = 48000u << 14, dp.delay_time_max = 40, dp.delay_time = 25, dp.in_gain = 12000, dp.feedback_gain = 9000,
        dp.out_gain = 10000, dp.dry_gain = 8000, dp.channel_spread = 4000, dp.low_pass_amount = 5000;
        rp.sample_rate = 48 << 14, rp.early_mode = ar::ReverbEarlyMode::Hall, rp.late_mode = ar::ReverbLateMode::Room,
        rp.early_gain = 9000, rp.pre_delay_time = 20 << 14, rp.late_gain = 9000, rp.decay_time = 2 << 14,
        rp.high_frequency_decay_ratio = 12000, rp.coloration = 3000, rp.reverb_gain = 12000, rp.out_gain = 12000, rp.dry_gain = 9000;
        r3.sample_rate = 48000, r3.room_hf = -500, r3.hf_reference = 5000, r3.decay_time = 1.5f, r3.hf_decay_ratio = 0.8f,
        r3.room_gain = -1000, r3.reflections_gain = -800, r3.reverb_gain = -300, r3.diffusion = 80, r3.reflection_delay = 0.02f,
        r3.reverb_delay_time = 0.04f, r3.density = 90, r3.dry_gain = 0.7f;
        lp.attack_coefficient = 0.3f, lp.release_coefficient = 0.01f, lp.threshold = 0.4f, lp.input_gain = 1.2f, lp.output_gain = 0.9f,
        lp.delay_buffer_sample_count_max = 240, lp.delay_buffer_sample_count_min = 96, lp.statistics_enabled = true;
        cp.threshold = -18, cp.ratio = 4, cp.input_gain = 0.1f, cp.attack_coefficient = 0.2f, cp.release_coefficient = 0.02f,
        cp.output_gain = 2, cp.makeup_gain_enabled = true, cp.statistics_enabled = true;
        dp.status = rp.status = r3.parameter_status = lp.status = cp.status = ar::UsageState::Invalid;
        delay.emplace(dp, 0);
        reverb.emplace(rp, 0, false);
        rpl = rp;
        rpl.pre_delay_time = 200 << 14;
        rpl.input[0] = rpl.output[0] = 12, rpl.input[1] = rpl.output[1] = 13;
        reverb_long.emplace(rpl, 0, true);
        reverb3d.emplace(r3, 0);
        limiter.emplace(lp, 0);
        compressor.emplace(cp);
    }

    ar::BiquadFilterParameter2 filter() {
        ar::BiquadFilterParameter2 f{};
        f.enable = true;
        f.numerator[0] = uni(r, 0.1f, 0.6f), f.numerator[1] = uni(r, -0.4f, 0.4f), f.numerator[2] = uni(r, 0.0f, 0.3f);
        f.denominator[0] = uni(r, 0.2f, 0.9f), f.denominator[1] = uni(r, -0.5f, -0.1f);
        return f;
    }

    void voice_cmd(ar::CommandList& list, int v) {
        auto c = std::make_unique<ar::DataSourceVersion2Command>();
        c->Enabled = true;
        c->SampleFormat_ = v == 0 ? ar::SampleFormat::PcmInt16 : ar::SampleFormat::Adpcm;
        c->CommandType_ = v == 0 ? ar::CommandType::PcmInt16DataSourceVersion2 : ar::CommandType::AdpcmDataSourceVersion2;
        c->SrcQuality = static_cast<ar::SampleRateConversionQuality>(r() % 3);
        c->OutputBufferIndex = static_cast<uint16_t>(kMix + v);
        c->SampleRate = v == 0 ? 32000 : 22050;
        c->Pitch = uni(r, 0.8f, 1.25f);
        c->ChannelIndex = 0;
        c->ChannelCount = 1;
        for (int i = 0; i < 4; i++) {
            ar::WaveBuffer& w = c->WaveBuffers[static_cast<size_t>(i)];
            w = {};
            if (v == 0) {
                w.buffer = reinterpret_cast<uint64_t>(pcm.data()) + static_cast<uint64_t>(i) * 24000;
                w.buffer_size = 24000;
                w.end_sample_offset = 12000;
            } else {
                w.buffer = reinterpret_cast<uint64_t>(adpcm.data()) + static_cast<uint64_t>(i) * 8000;
                w.buffer_size = 8000;
                w.end_sample_offset = 1000 * 14;
            }
            w.looping = i == 3;
            if (v == 1 && i == 2) {  // a loop context given with no size: the port still loads it
                w.context = reinterpret_cast<uint64_t>(adpcm_ctx);
                w.context_size = 0;
            }
            w.loop_count = -1;
        }
        if (v == 1) {
            c->ExtraParameter = reinterpret_cast<uint64_t>(coefs);
            c->ExtraParameterSize = sizeof(coefs);
        }
        c->State = ar::Span<ar::VoiceState>(&voices[v], 1);
        list.AddCommand(std::move(c));
    }

    template <class Cmd>
    Cmd& add(ar::CommandList& list) {
        auto c = std::make_unique<Cmd>();
        Cmd& ref = *c;
        list.AddCommand(std::move(c));
        return ref;
    }

    void build(ar::CommandList& list, int frame) {
        add<ar::ClearMixBufferCommand>(list).Enabled = true;
        voice_cmd(list, 0);
        voice_cmd(list, 1);
        const bool first = frame == 0;
        for (int v = 0; v < 2; v++) {
            add<ar::MixRampCommand>(list).Initialize(uni(r, 0, 1), uni(r, 0, 1), kMix + v, static_cast<uint32_t>(2 + v), v,
                                                       ar::Span<ar::VoiceState>(&voices[v], 1), 0);
            auto f = filter();
            add<ar::BiquadFilterAndMixCommand>(list).Initialize(uni(r, 0, 1), uni(r, 0, 1), kMix + v, static_cast<uint32_t>(4 + v), 2 + v,
                                                                  ar::Span<ar::VoiceState>(&voices[v], 1), f,
                                                                  ar::Span<ar::BiquadFilterState>(&bq[v], 1),
                                                                  ar::Span<ar::BiquadFilterState>(&bq[2 + v], 1), first, r() % 2, r() % 2, 0);
        }
        {
            auto f0 = filter(), f1 = filter();
            add<ar::MultiTapBiquadFilterAndMixCommand>(list).Initialize(
                uni(r, 0, 1), uni(r, 0, 1), kMix + 1, 6, 4, ar::Span<ar::VoiceState>(&voices[1], 1), f0, f1,
                ar::Span<ar::BiquadFilterState>(&bq[4], 1), ar::Span<ar::BiquadFilterState>(&bq[5], 1),
                ar::Span<ar::BiquadFilterState>(&bq[6], 1), ar::Span<ar::BiquadFilterState>(&bq[7], 1), first, first || frame % 7 == 3, r() % 2,
                r() % 2, 0);
        }
        {
            float v0[2] = {uni(r, 0, 1), 0}, v1[2] = {uni(r, 0, 1), r() % 2 ? 0.0f : 0.5f};
            add<ar::MixRampGroupedCommand>(list).Initialize(2, kMix, 12, ar::Span<const float>(v0, 2), ar::Span<const float>(v1, 2),
                                                              ar::Span<ar::VoiceState>(&voices[0], 1), 0);
        }
        add<ar::DepopPrepareCommand>(list).Initialize(ar::Span<ar::VoiceState>(&voices[1], 1), ar::Span<float>(depop.data(), depop.size()), 6, 0, 0,
                                                       r() % 3 == 0);
        add<ar::DepopForMixBuffersCommand>(list).Initialize(ar::Span<float>(depop.data(), depop.size()), 0, kMix, 0, 48000);
        add<ar::VolumeCommand>(list).Initialize(uni(r, 0, 2), 2, 0);
        add<ar::VolumeRampCommand>(list).Initialize(uni(r, 0, 2), uni(r, 0, 2), 3, 0);
        {
            auto f = filter();
            add<ar::BiquadFilterCommand>(list).Initialize(0, f, ar::Span<ar::BiquadFilterState>(&bq[0], 1), 4, 14, first, 0);
        }
        const auto status = first ? ar::UsageState::Invalid : (frame % 50 == 25 ? ar::UsageState::New : ar::UsageState::Enabled);
        dp.status = rp.status = r3.parameter_status = lp.status = cp.status = status;
        add<ar::DelayCommand>(list).Initialize(0, dp, ar::Span<ar::DelayState>(&*delay, 1), true, 0, 0, true);
        add<ar::ReverbCommand>(list).Initialize(0, rp, ar::Span<ar::ReverbState>(&*reverb, 1), true, 0, 0, false, false);
        rpl.status = status;
        add<ar::ReverbCommand>(list).Initialize(0, rpl, ar::Span<ar::ReverbState>(&*reverb_long, 1), true, 0, 0, true, false);
        add<ar::Reverb3dCommand>(list).Initialize(0, r3, ar::Span<ar::Reverb3dState>(&*reverb3d, 1), true, 0, 0, false);
        lp.statistics_reset = frame % 40 == 0;
        add<ar::LimiterCommandVersion2>(list).Initialize(0, lp, ar::Span<ar::LimiterState>(&*limiter, 1),
                                                          ar::Span<ar::EffectResultState>(&limiter_result, 1), true, 0, 0);
        cp.statistics_reset = frame % 40 == 0;
        add<ar::CompressorCommand>(list).Initialize(0, cp, ar::Span<ar::CompressorState>(&*compressor, 1),
                                                     ar::Span<ar::EffectResultState>(&compressor_result, 1), true, 0);
        {
            ar::AuxiliaryBufferAddresses a{};
            a.send_buffer_info = reinterpret_cast<uint64_t>(&aux_info[0]);
            a.return_buffer_info = reinterpret_cast<uint64_t>(&aux_info[1]);
            add<ar::AuxiliaryBufferCommand>(list).Initialize(0, 2, 16, a, frame % 30 != 29, 1000, reinterpret_cast<uint64_t>(aux_send.data()),
                                                              reinterpret_cast<uint64_t>(aux_ret.data()), N, 0, 0);
            add<ar::CaptureBufferCommand>(list).Initialize(0, 3, reinterpret_cast<uint64_t>(cap_mem.data()), true, 1000,
                                                            reinterpret_cast<uint64_t>(cap_mem.data() + 0x80 / 4), N, 0, 0);
        }
        {
            const uint8_t in6[6] = {2, 3, 4, 5, 6, 7}, out6[6] = {18, 19, 20, 21, 22, 23};
            const float coefs4[4] = {0.707f, 0.5f, 0.25f, 0.6f};
            add<ar::DownMixSurroundToStereoCommand>(list).Initialize(0, ar::Span<const uint8_t>(in6, 6), ar::Span<const uint8_t>(out6, 6),
                                                                      ar::Span<const float>(coefs4, 4), 0);
        }
        add<ar::CopyMixBufferCommand>(list).Initialize(18, 17, 0);
        {
            auto& f = add<ar::FillBufferCommand>(list);
            f.Enabled = true;
            f.PreviousMixBufferVolume = ar::Span<float>(fill.data(), fill.size());
            f.Length = static_cast<int32_t>(r() % 24);
            f.Value = uni(r, 0, 1);
        }
        {
            const ar::BiquadFilterParameter2 fs[3] = {filter(), filter(), filter()};
            const bool inited[3] = {!first, !first, frame % 7 != 0};
            add<ar::MultiTapBiquadFilterCommand>(list).Initialize(0, ar::Span<const ar::BiquadFilterParameter2>(fs, 3),
                                                                   ar::Span<ar::BiquadFilterState>(taps, 3), 5, 15, ar::Span<const bool>(inited, 3), 0);
        }
        {
            auto& s = add<ar::CircularBufferSinkCommand>(list);
            s.Enabled = true;
            s.InputCount = 3;  // three blocks of 480 bytes: the ring wraps inside a command now and then
            s.Input[0] = 18, s.Input[1] = 19, s.Input[2] = 17;
            s.CircularBuffer = reinterpret_cast<uint64_t>(sink.data());
            s.CircularBufferSize = N * 2 * 8;
            s.CurrentOffset = sink_offset;
            sink_offset = (sink_offset + N * 2 * 3) % (N * 2 * 8);
        }
    }
};

}  // namespace

NXTEST(native_bridge_shadow_matches_the_port_on_game_shaped_frames) {
    World w;
    an::NativeDsp dsp;
    for (int frame = 0; frame < 300; frame++) {
        ar::CommandList list(ar::Span<float>(w.mix.data(), w.mix.size()), N, 48000, kMix, kVoiceCh);
        w.build(list, frame);
        dsp.run(list, true);
    }
    const auto& s = dsp.stats();
    CHECK_EQ(s.frames, 300u);
    CHECK(s.commands >= 300u * 23);
    CHECK_EQ(s.mismatched_commands, 0u);
    CHECK_EQ(s.unsynced_effects, 0u);
    CHECK_EQ(s.merges, 0u);  // the capture ring and its info block share one copy
    if (s.mismatched_commands)
        for (int t = 0; t < 64; t++)
            if (s.by_type[t]) std::printf("  type %d: %llu mismatches\n", t, static_cast<unsigned long long>(s.by_type[t]));
    // The voices really played (not a silent pass).
    CHECK(w.voices[0].played_sample_count > 0);
    CHECK(w.voices[1].played_sample_count > 0);
}

namespace {
void native_mode_matches_the_port_run(bool fast) {
    // Two identical worlds: one run by the port's commands, one by ours alone (native mode, writing the real data).
    an::set_fast_dsp_for_tests(fast);
    World a, b;
    an::NativeDsp dsp;
    for (int frame = 0; frame < 200; frame++) {
        ar::CommandList la(ar::Span<float>(a.mix.data(), a.mix.size()), N, 48000, kMix, kVoiceCh);
        ar::CommandList lb(ar::Span<float>(b.mix.data(), b.mix.size()), N, 48000, kMix, kVoiceCh);
        a.build(la, frame);
        b.build(lb, frame);
        for (auto& c : la.Commands)
            if (c->Enabled) c->Process(la);
        dsp.run(lb, false);
        bool same = std::memcmp(a.mix.data(), b.mix.data(), a.mix.size() * sizeof(float)) == 0;
        same = same && std::memcmp(a.voices, b.voices, sizeof(a.voices)) == 0;
        same = same && std::memcmp(a.depop.data(), b.depop.data(), a.depop.size() * sizeof(float)) == 0;
        same = same && std::memcmp(a.bq, b.bq, sizeof(a.bq)) == 0;
        same = same && std::memcmp(&a.limiter_result, &b.limiter_result, sizeof(a.limiter_result)) == 0;
        same = same && std::memcmp(&a.compressor_result, &b.compressor_result, sizeof(a.compressor_result)) == 0;
        same = same && std::memcmp(a.aux_info, b.aux_info, sizeof(a.aux_info)) == 0 && a.aux_send == b.aux_send;
        same = same && a.cap_mem == b.cap_mem && a.fill == b.fill && std::memcmp(a.taps, b.taps, sizeof(a.taps)) == 0;
        same = same && a.sink == b.sink;
        CHECK(same);
        if (!same) {
            std::printf("native mode%s differs at frame %d\n", fast ? " (fast_dsp)" : "", frame);
            an::set_fast_dsp_for_tests(false);
            return;
        }
    }
    CHECK(a.voices[1].played_sample_count > 0);
    an::set_fast_dsp_for_tests(false);
}
}  // namespace

NXTEST(native_bridge_native_mode_matches_the_port_run) { native_mode_matches_the_port_run(false); }

// [audio] fast_dsp: the same frames with the fast voice sources and Reverb3d.
NXTEST(native_bridge_native_mode_fast_dsp_matches_the_port_run) { native_mode_matches_the_port_run(true); }
