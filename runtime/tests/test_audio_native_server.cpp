// SPDX-License-Identifier: GPL-3.0-or-later
// Our command generator (audio_native/generator.h, server_hook.h) against the Ryujinx.Audio port's, on a real renderer session fed with
// game-shaped updates: PCM16 mono/stereo and ADPCM voices (looping and one-shot, pitched, with voice filters, starting, pausing and
// stopping), three sub mixes, two splitters (one per voice channel, with destination filters; one from a sub mix to the final mix),
// reverb, delay, aux, buffer mix, biquad (toggled), limiter with statistics, capture and compressor effects, a 5.1 final mix down-mixed
// to a stereo device, and a circular buffer sink. Frames are generated and rendered one at a time on this thread (no renderer threads).
//
//   shadow: every frame's two lists and two resulting states must match;
//   native: our generator + our DSP must give the device the same samples as the port's generator + the port's DSP.
// Plants (a wrong rule in the generator) are checked by hand, see the commit message.
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <memory>
#include <random>
#include <vector>

#include "../src/services/audren/Server/AudioRendererManager.h"
#include "../src/services/audio_native/audio_thread.h"
#include "../src/services/audio_native/dsp_switch.h"
#include "../src/services/audio_native/server_hook.h"
#include "../src/services/audio_native/update_hook.h"
#include "test_framework.h"

namespace nxrt::audren {
struct AudioRenderSystemTestAccess {
    static std::unique_ptr<CommandList> generate(AudioRenderSystem& r) { return r.GenerateCommandList(); }
};
}  // namespace nxrt::audren

NXTEST_GROUP(svc_audio_native_server)

namespace {
using namespace nxrt::audren;
namespace an = nxrt::audio_native;

const int32_t kRev = BehaviourInfo::BaseRevisionMagic + BehaviourInfo::Revision15;
constexpr uint32_t kVoices = 12, kActive = 8, kMixBuffers = 24, kSubMixes = 3, kMixes = kSubMixes + 1, kSinks = 2, kEffects = 8, kSplitters = 2,
                   kDestinations = 6, kPools = kEffects + kVoices * 4;

// Guest memory (host memory here), page aligned for the memory pool.
constexpr size_t kArena = 4u << 20;
alignas(0x1000) uint8_t gArena[kArena];
uint64_t at(size_t off) { return reinterpret_cast<uint64_t>(gArena + off); }

// Arena layout.
constexpr size_t kPcmMono = 0x10000, kPcmStereo = 0x30000, kAdpcm = 0x50000, kAdpcmCoefs = 0x58000, kAdpcmCtx = 0x58100,
                 kAuxSend = 0x60000, kAuxRet = 0x70000, kCapture = 0x80000, kCircular = 0x90000, kFxWork = 0x100000;
constexpr uint32_t kAuxStorage = 4096, kCircularSize = 240 * 2 * 2 * 8;

class Device : public IHardwareDevice {
  public:
    std::vector<int16_t> out;
    void SetVolume(float) override {}
    float GetVolume() override { return 1.0f; }
    uint32_t GetSampleRate() override { return 48000; }
    uint32_t GetChannelCount() override { return 2; }
    void AppendBuffer(Span<const int16_t> data, uint32_t) override { out.insert(out.end(), data.begin(), data.end()); }
};

class Driver : public IHardwareDeviceDriver {
  public:
    std::unique_ptr<IHardwareDevice> OpenHardwareDevice(uint32_t, uint32_t) override { return std::make_unique<Device>(); }
};

class NoEvent : public IWritableEvent {
  public:
    void Signal() override {}
    void Clear() override {}
};

void fill_guest() {
    std::mt19937 r(7);
    auto* mono = reinterpret_cast<int16_t*>(gArena + kPcmMono);
    for (int i = 0; i < 0x8000; i++) mono[i] = static_cast<int16_t>(static_cast<int>(r() % 20000) - 10000);
    auto* st = reinterpret_cast<int16_t*>(gArena + kPcmStereo);
    for (int i = 0; i < 0x10000; i++) st[i] = static_cast<int16_t>(static_cast<int>(r() % 16000) - 8000);
    // ADPCM: 8-byte frames (header: predictor < 8, scale < 12), 14 samples each.
    for (size_t f = 0; f < 0x800 / 8; f++) {
        gArena[kAdpcm + f * 8] = static_cast<uint8_t>(((r() % 8) << 4) | (r() % 12));
        for (int k = 1; k < 8; k++) gArena[kAdpcm + f * 8 + k] = static_cast<uint8_t>(r());
    }
    auto* coefs = reinterpret_cast<int16_t*>(gArena + kAdpcmCoefs);
    const int16_t c[16] = {2048, 0, 4096, -2048, 0, 0, 3072, -1024, 1536, 256, 3584, -1792, 2560, -512, 1024, 512};
    std::memcpy(coefs, c, sizeof(c));
    auto* ctx = reinterpret_cast<int16_t*>(gArena + kAdpcmCtx);
    ctx[0] = 0x23, ctx[1] = 300, ctx[2] = -200;
    std::memset(gArena + kAuxSend, 0, 0x30000);
    std::memset(gArena + kCircular, 0, kCircularSize);
}

BiquadFilterParameter2 lowpass(float k) {
    BiquadFilterParameter2 f{};
    f.enable = true;
    f.numerator[0] = 0.2f * k, f.numerator[1] = 0.4f * k, f.numerator[2] = 0.2f * k;
    f.denominator[0] = -0.3f, f.denominator[1] = 0.1f;
    return f;
}

int32_t node(uint32_t type, uint32_t base) { return static_cast<int32_t>((type << 28) | (base << 16)); }

template <class T>
void put(std::vector<uint8_t>& v, const T& x) {
    const size_t o = v.size();
    v.resize(o + sizeof(T));
    std::memcpy(v.data() + o, &x, sizeof(T));
}
template <class T>
void specific(uint8_t* dst, const T& p) {
    std::memcpy(dst, &p, sizeof(T));
}

// One update. `frame` drives the changes over time.
std::vector<uint8_t> build_update(uint32_t frame) {
    std::vector<uint8_t> body;
    const bool first = frame == 0;
    UpdateDataHeader h{};
    h.revision = kRev;

    BehaviourParameter b{};
    b.user_revision = kRev;
    put(body, b);
    h.behaviour_size = sizeof(b);

    for (uint32_t i = 0; i < kPools; i++) {
        MemoryPoolInParameter p{};
        if (i == 0) p.cpu_address = at(0), p.size = kArena, p.state = first ? MemoryPoolUserState::RequestAttach : MemoryPoolUserState::Attached;
        put(body, p);
    }
    h.memory_pools_size = kPools * sizeof(MemoryPoolInParameter);

    // Channel resources: voice v uses resources 2v (and 2v+1 for stereo voices). Volumes to mix 1 (2 buffers) ramp over time.
    for (uint32_t i = 0; i < kVoices; i++) {
        VoiceChannelResourceInParameter c{};
        c.id = i;
        c.is_used = true;
        c.mix[0] = 0.5f + 0.01f * static_cast<float>((frame + i) % 20);
        c.mix[1] = i % 2 ? 0.0f : 0.3f;
        put(body, c);
    }
    h.voice_resources_size = kVoices * sizeof(VoiceChannelResourceInParameter);

    // Voices: 8 in use (channel resources handed out in order), the rest unused.
    int32_t next_resource = 0;
    for (uint32_t i = 0; i < kVoices; i++) {
        VoiceInParameter2 v{};
        if (i >= kActive) {
            put(body, v);
            continue;
        }
        v.id = static_cast<int32_t>(i);
        v.node_id = node(1, i);
        v.is_new = first;
        v.in_use = i != 7 || frame < 40;  // voice 7 is freed at frame 40
        v.flush_wave_buffer_count = i == 5 && (frame == 70 || frame == 71) ? 1 : 0;  // voice 5 drops queued buffers twice in a row
        const uint32_t phase = (frame / 25 + i) % 4;
        v.play_state = phase == 3 && i % 3 == 1 ? PlayState::Pause : (frame >= 60 && i == 6 ? PlayState::Stop : PlayState::Start);
        v.priority = i == 0 ? 0 : 8;
        v.sorting_order = i % 3;
        v.pitch = 1.0f + 0.13f * static_cast<float>(i % 4) - 0.2f * static_cast<float>(i % 2);
        v.volume = 0.6f + 0.05f * static_cast<float>((frame / 7 + i) % 5);
        v.wave_buffers_count = 1;
        v.mix_id = Constants::UnusedMixId;
        v.splitter_id = Constants::UnusedSplitterId;
        v.decoding_behaviour_flags = i == 3 ? DecodingBehaviour::PlayedSampleCountResetWhenLooping : DecodingBehaviour::Default;
        v.src_quality = static_cast<SampleRateConversionQuality>(i % 3);
        auto& w = v.wave_buffers[0];
        w.sent_to_server = !first;
        for (int k = 1; k < 4; k++) v.wave_buffers[k].sent_to_server = true;
        if (i == 2 || i == 5) {  // ADPCM mono
            v.sample_format = SampleFormat::Adpcm;
            v.sample_rate = 32000;
            v.channel_count = 1;
            v.data_source_state_address = at(kAdpcmCoefs);
            v.data_source_state_size = 0x20;
            w.address = at(kAdpcm), w.size = 0x800, w.end_sample_offset = (0x800 / 8) * 14, w.should_loop = i == 2, w.loop_count = -1;
            w.context_address = at(kAdpcmCtx), w.context_size = 0xE;
            if (i == 2) w.loop_first_sample_offset = 14 * 4, w.loop_last_sample_offset = (0x800 / 8) * 14;
        } else if (i == 4 || i == 6) {  // PCM16 stereo
            v.sample_format = SampleFormat::PcmInt16;
            v.sample_rate = 48000;
            v.channel_count = 2;
            w.address = at(kPcmStereo), w.size = 0x20000, w.end_sample_offset = 0x8000, w.should_loop = true, w.loop_count = -1;
        } else {  // PCM16 mono
            v.sample_format = SampleFormat::PcmInt16;
            v.sample_rate = i == 1 ? 44100 : 48000;
            v.channel_count = 1;
            w.address = at(kPcmMono), w.size = 0x10000, w.end_sample_offset = i == 0 ? 0x8000 : 2000 + 300 * i, w.should_loop = i != 1;
            w.loop_count = i == 3 ? 2 : -1;
        }
        for (uint32_t c = 0; c < v.channel_count; c++) v.channel_resource_ids[c] = next_resource++;
        // Routing: voices 4 and 6 (stereo) through splitter 0; odd voices to sub mix 1, others to sub mix 2 or the final mix.
        if (i == 4 || i == 6) v.splitter_id = 0;
        else v.mix_id = i % 2 ? 1 : (i == 0 ? 0 : 2);
        if (i % 3 == 0) v.biquad_filters[0] = lowpass(1.0f);
        if (i == 3 && frame % 30 < 15) v.biquad_filters[1] = lowpass(0.8f);
        put(body, v);
    }
    h.voices_size = kVoices * sizeof(VoiceInParameter2);

    // Effects.
    auto fx_base = [&](EffectInParameterVersion2& e, EffectType t, int32_t mix, uint32_t order, size_t work) {
        e.type = t;
        e.is_new = first;
        e.is_enabled = true;
        e.mix_id = mix;
        e.processing_order = order;
        e.buffer_base = at(kFxWork + work * 0x40000);
        e.buffer_size = 0x40000;
    };
    for (uint32_t i = 0; i < kEffects; i++) {
        EffectInParameterVersion2 e{};
        switch (i) {
            case 0: {
                // 6 channels on the final mix: the port remaps 5.1 effect channels (legacy order), so the remap gets exercised.
                fx_base(e, EffectType::Reverb, 0, 3, 0);
                ReverbParameter p{};
                for (uint8_t c = 0; c < 6; c++) p.input[c] = p.output[c] = c;
                p.channel_count = p.channel_count_max = 6;
                p.sample_rate = 48 << 14, p.early_mode = ReverbEarlyMode::Hall, p.late_mode = ReverbLateMode::Room;
                p.early_gain = 9000, p.pre_delay_time = 20 << 14, p.late_gain = 9000, p.decay_time = 2 << 14;
                p.high_frequency_decay_ratio = 12000, p.coloration = 3000, p.reverb_gain = 12000, p.out_gain = 12000, p.dry_gain = 9000;
                p.status = first ? UsageState::Invalid : UsageState::Enabled;
                specific(e.specific_data, p);
                break;
            }
            case 1: {
                fx_base(e, EffectType::Delay, 0, 4, 1);
                DelayParameter p{};
                for (uint8_t c = 0; c < 6; c++) p.input[c] = p.output[c] = c;
                p.channel_count = p.channel_count_max = 6;
                p.sample_rate = 48000u << 14, p.delay_time_max = 40, p.delay_time = 25, p.in_gain = 12000, p.feedback_gain = 9000;
                p.out_gain = 10000, p.dry_gain = 8000, p.channel_spread = 4000, p.low_pass_amount = 5000;
                p.status = first ? UsageState::Invalid : UsageState::Enabled;
                specific(e.specific_data, p);
                e.is_enabled = frame < 50 || frame >= 70;
                break;
            }
            case 2: {
                fx_base(e, EffectType::AuxiliaryBuffer, 2, 0, 2);
                AuxiliaryBufferParameter p{};
                p.input[0] = 0, p.input[1] = 1, p.output[0] = 0, p.output[1] = 1, p.channel_count = p.channel_count_max = 2;
                p.sample_rate = 48000, p.buffer_storage_size = kAuxStorage;
                p.send_buffer_info_address = at(kAuxSend), p.return_buffer_info_address = at(kAuxRet);
                specific(e.specific_data, p);
                e.is_enabled = frame % 40 < 30;
                break;
            }
            case 3: {
                fx_base(e, EffectType::BufferMix, 2, 1, 3);
                BufferMixParameter p{};
                p.input[0] = 0, p.output[0] = 1, p.volumes[0] = 0.25f, p.input[1] = 1, p.output[1] = 0, p.volumes[1] = frame % 20 < 10 ? 0.5f : 0.0f;
                p.mixes_count = 2;
                specific(e.specific_data, p);
                break;
            }
            case 4: {
                fx_base(e, EffectType::BiquadFilter, 0, 0, 4);
                BiquadFilterEffectParameter2 p{};
                for (int c = 0; c < 6; c++) p.input[c] = static_cast<uint8_t>(c), p.output[c] = static_cast<uint8_t>(c < 2 ? c : c);
                p.input[2] = 2, p.output[2] = 3;  // one channel copies when off
                p.numerator[0] = 0.3f, p.numerator[1] = 0.3f, p.numerator[2] = 0.1f, p.denominator[0] = -0.2f, p.denominator[1] = 0.05f;
                p.channel_count = 3;
                p.status = first ? UsageState::Invalid : (frame == 33 ? UsageState::New : UsageState::Enabled);
                specific(e.specific_data, p);
                e.is_enabled = frame % 24 < 16;
                break;
            }
            case 5: {
                fx_base(e, EffectType::Limiter, 0, 1, 5);
                LimiterParameter p{};
                for (int c = 0; c < 6; c++) p.input[c] = p.output[c] = static_cast<uint8_t>(c);
                p.channel_count = p.channel_count_max = 6;
                p.sample_rate = 48000;
                p.attack_coefficient = 0.3f, p.release_coefficient = 0.01f, p.threshold = 0.4f, p.input_gain = 1.2f, p.output_gain = 0.9f;
                p.delay_buffer_sample_count_max = 240, p.delay_buffer_sample_count_min = 96, p.statistics_enabled = true;
                p.statistics_reset = frame == 20;
                p.status = first ? UsageState::Invalid : UsageState::Enabled;
                specific(e.specific_data, p);
                break;
            }
            case 6: {
                fx_base(e, EffectType::CaptureBuffer, 0, 2, 6);
                AuxiliaryBufferParameter p{};
                p.input[0] = 0, p.input[1] = 1, p.channel_count = p.channel_count_max = 2;
                p.sample_rate = 48000, p.buffer_storage_size = kAuxStorage, p.send_buffer_info_address = at(kCapture);
                specific(e.specific_data, p);
                break;
            }
            case 7: {
                fx_base(e, EffectType::Compressor, 3, 0, 7);
                CompressorParameter p{};
                p.input[0] = p.output[0] = 0, p.input[1] = p.output[1] = 1, p.channel_count = p.channel_count_max = 2;
                p.sample_rate = 48000;
                p.threshold = -18, p.ratio = 4, p.input_gain = 0.1f, p.attack_coefficient = 0.2f, p.release_coefficient = 0.02f;
                p.output_gain = 2, p.makeup_gain_enabled = true, p.statistics_enabled = true;
                p.status = first ? UsageState::Invalid : UsageState::Enabled;
                specific(e.specific_data, p);
                break;
            }
        }
        // The buffer mix turns into an empty slot for frames 80-84 (the server replaces the effect object), then comes back new.
        if (i == 3 && frame >= 80 && frame < 85) {
            e = EffectInParameterVersion2{};
            e.type = EffectType::Invalid;
            e.mix_id = Constants::UnusedMixId;
        }
        if (i == 3 && frame == 85) e.is_new = true;
        put(body, e);
    }
    h.effects_size = kEffects * sizeof(EffectInParameterVersion2);

    // Splitters: 0 = two destinations per voice channel (to sub mixes 1 and 3; filters on some), 1 = sub mix 2 to the final mix.
    {
        const size_t start = body.size();
        SplitterInParameterHeader sh{};
        sh.magic = SplitterInParameterHeader::ValidMagic, sh.splitter_count = kSplitters, sh.splitter_destination_count = kDestinations;
        put(body, sh);
        SplitterInParameter s0{};
        // Frames 115-119: splitter 0 has three destinations (its list is rebuilt shorter).
        s0.magic = SplitterInParameter::ValidMagic, s0.id = 0, s0.sample_rate = 48000, s0.destination_count = frame >= 115 ? 3 : 4;
        put(body, s0);
        for (int32_t d = 0; d < s0.destination_count; d++) put(body, d);
        for (int k = 0; k < 3; k++) put(body, uint32_t{0});
        SplitterInParameter s1{};
        s1.magic = SplitterInParameter::ValidMagic, s1.id = 1, s1.sample_rate = 48000, s1.destination_count = 2;
        put(body, s1);
        // Frames 100-104: splitter 1 lists its destinations in the other order.
        if (frame >= 100 && frame < 105) for (int32_t d : {5, 4}) put(body, d);
        else for (int32_t d : {4, 5}) put(body, d);
        for (int k = 0; k < 3; k++) put(body, uint32_t{0});
        for (int32_t d = 0; d < static_cast<int32_t>(kDestinations); d++) {
            SplitterDestinationInParameterVersion2b p{};
            p.magic = SplitterDestinationInParameterVersion2b::ValidMagic;
            p.id = d;
            p.is_used = true;
            if (d < 4) {
                p.destination_id = d % 2 ? 3 : 1;
                p.mix_buffer_volume[0] = 0.4f + 0.02f * static_cast<float>(frame % 10);
                p.mix_buffer_volume[1] = d == 1 ? 0.0f : 0.2f;
                if (d == 0) p.biquad_filters[0] = lowpass(0.9f);
                if (d == 1 && frame % 40 < 25) p.biquad_filters[0] = lowpass(0.7f), p.biquad_filters[1] = lowpass(1.1f);
                if (d == 2 && frame >= 30) p.biquad_filters[1] = lowpass(1.0f);
                p.reset_prev_volume = frame == 45;
            } else {
                p.destination_id = d == 4 && frame >= 105 && frame < 110 ? 3 : 0;  // for a while sub mix 2 also feeds sub mix 3
                for (int k = 0; k < 6; k++) p.mix_buffer_volume[k] = (k + d) % 2 ? 0.5f : 0.25f;
                if (d == 5) p.biquad_filters[0] = lowpass(0.95f);
            }
            put(body, p);
        }
        while ((body.size() - start) % 0x10) body.push_back(0);
        h.splitter_size = static_cast<uint32_t>(body.size() - start);
    }

    // Mixes (dirty-only form): 0 final (6 buffers), 1 and 3 send to the final mix by volume, 2 sends through splitter 1.
    {
        MixInParameterDirtyOnlyUpdate d{};
        d.mix_count = kMixes;
        put(body, d);
        for (uint32_t m = 0; m < kMixes; m++) {
            MixParameter p{};
            p.mix_id = static_cast<int32_t>(m);
            p.node_id = node(2, m);
            p.is_used = !(m == 3 && frame >= 90 && frame < 95);  // mix 3 is unused for a while (the mixes get sorted again)
            p.is_dirty = true;
            p.sample_rate = 48000;
            p.volume = m == 0 ? (frame % 50 < 25 ? 1.0f : 0.8f) : 0.9f;
            p.buffer_count = m == 0 ? 6 : 2;
            p.effect_count = kEffects;
            p.destination_mix_id = m == 0 || m == 2 ? Constants::UnusedMixId : 0;
            p.destination_splitter_id = m == 2 ? 1u : Constants::UnusedSplitterId;
            // The graph changes: sub mix 2 sends straight to the final mix (frames 60-64), sub mix 1 goes through sub mix 3 (110-114).
            if (m == 2 && frame >= 60 && frame < 65) p.destination_mix_id = 0, p.destination_splitter_id = Constants::UnusedSplitterId;
            if (m == 1 && frame >= 110 && frame < 115) p.destination_mix_id = 3;
            if (m == 1 || m == 3)
                for (uint32_t s = 0; s < 2; s++)
                    for (uint32_t t = 0; t < 6; t++) p.mix_buffer_volume[s * 24 + t] = (s + t) % 3 == 0 ? 0.7f : (t < 2 ? 0.3f : 0.0f);
            put(body, p);
        }
        h.mixes_size = sizeof(d) + kMixes * sizeof(MixParameter);
    }

    // Sinks: a 5.1 device down-mixed to stereo (custom coefficients from frame 30), and a circular buffer of final buffers 0 and 1.
    {
        SinkInParameter s{};
        s.type = SinkType::Device, s.is_used = true, s.magic = 0xCAFE, s.node_id = node(3, 0);
        DeviceParameter d{};
        d.input_count = 6;
        for (int k = 0; k < 6; k++) d.input[k] = static_cast<uint8_t>(k);
        d.down_mix_parameter_enabled = frame >= 30;
        d.down_mix_parameter[0] = 0.9f, d.down_mix_parameter[1] = 0.6f, d.down_mix_parameter[2] = 0.3f, d.down_mix_parameter[3] = 0.5f;
        specific(s.specific_data, d);
        put(body, s);
        SinkInParameter c{};
        c.type = SinkType::CircularBuffer, c.is_used = true, c.magic = 0xCAFE, c.node_id = node(3, 1);
        CircularBufferParameter p{};
        p.buffer_address = at(kCircular), p.buffer_size = kCircularSize, p.input_count = 2, p.sample_count = 240;
        p.sample_format = SampleFormat::PcmInt16, p.input[0] = 0, p.input[1] = 1;
        specific(c.specific_data, p);
        put(body, c);
        h.sinks_size = kSinks * sizeof(SinkInParameter);
    }

    PerformanceInParameter perf{};
    put(body, perf);
    h.performance_buffer_size = sizeof(perf);

    h.total_size = static_cast<uint32_t>(sizeof(h) + body.size());
    std::vector<uint8_t> out;
    put(out, h);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// A session on a manager with our device, never started.
struct Session {
    NoEvent events[4];
    Driver driver;
    AudioRendererManager manager;
    std::unique_ptr<AudioRenderSystem> renderer;
    Device* device = nullptr;
    std::vector<uint8_t> output = std::vector<uint8_t>(0x20000);
    std::vector<uint8_t> perf = std::vector<uint8_t>(0x10000);

    // rate 32000 renders 160-sample frames that our upsampler (or the port's) brings to the device's 48 kHz.
    explicit Session(uint32_t perf_frames = 0, uint32_t rate = 48000) {
        std::vector<IWritableEvent*> ev = {&events[0], &events[1], &events[2], &events[3]};
        manager.Initialize(ev, &driver);
        AudioRendererConfiguration c{};
        c.sample_rate = rate, c.sample_count = rate / 200, c.mix_buffer_count = kMixBuffers, c.sub_mix_buffer_count = kSubMixes;
        c.voice_count = kVoices, c.sink_count = kSinks, c.effect_count = kEffects, c.performance_metric_frames_count = perf_frames;
        c.voice_drop_enabled = false;
        c.rendering_device = server::AudioRendererRenderingDevice::Dsp;
        c.execution_mode = server::AudioRendererExecutionMode::Auto;
        c.splitter_count = kSplitters, c.splitter_destination_count = kDestinations;
        c.revision = kRev;
        const uint64_t size = AudioRendererManager::GetWorkBufferSize(c);
        REQUIRE(manager.OpenAudioRenderer(renderer, c, 0, at(kArena - 0x1000), size, 0x1234) == ResultCode::Success);
        // Opening may start the processor, which opens its devices through our driver; otherwise put one in place.
        if (manager.Processor.OutputDevices.size() < 2) manager.Processor.OutputDevices.resize(2);
        if (!manager.Processor.OutputDevices[0]) manager.Processor.OutputDevices[0] = std::make_unique<Device>();
        device = static_cast<Device*>(manager.Processor.OutputDevices[0].get());
    }
    // One game update then one rendered frame.
    bool frame(uint32_t f) {
        std::vector<uint8_t> in = build_update(f);
        const ResultCode r = renderer->Update(Span<uint8_t>(output.data(), output.size()), Span<uint8_t>(perf.data(), perf.size()),
                                             Span<const uint8_t>(in.data(), in.size()));
        if (r != ResultCode::Success) return false;
        std::unique_ptr<CommandList> list = AudioRenderSystemTestAccess::generate(*renderer);
        list->Process(device);
        return true;
    }
};

// Sets the renderer, generator and updater modes for one test and puts them back however the test ends.
struct Modes {
    Modes(an::DspMode d, an::GenMode g, an::UpdMode u = an::UpdMode::Ryujinx) {
        an::set_modes_for_tests(d, g);
        an::set_updater_mode_for_tests(u);
    }
    ~Modes() {
        an::set_modes_for_tests(an::DspMode::Ryujinx, an::GenMode::Ryujinx);
        an::set_updater_mode_for_tests(an::UpdMode::Ryujinx);
    }
};

}  // namespace

NXTEST(native_generator_shadow_matches_the_port_on_game_shaped_updates) {
    // Without and with performance metrics (their entries are written during generation, so the shadow must undo them too).
    // Shadow covers 48 kHz sessions only (the game's rate): at 32 kHz every frame is counted as skipped, and the native-vs-port test
    // below covers the upsampler.
    for (uint32_t rate : {48000u, 32000u})
    for (uint32_t perf_frames : {0u, 4u}) {
        fill_guest();
        Modes modes(an::DspMode::Ryujinx, an::GenMode::Shadow);
        const an::GenStats before = an::generator_stats();
        {
            Session s(perf_frames, rate);
            for (uint32_t f = 0; f < 120; f++) REQUIRE(s.frame(f));
            CHECK(s.device->out.size() == 120u * 240 * 2);
        }
        const an::GenStats after = an::generator_stats();
        CHECK_EQ(after.frames - before.frames, 120u);
        CHECK_EQ(after.skipped - before.skipped, rate == 48000 ? 0u : 120u);
        CHECK_EQ(after.list_differs - before.list_differs, 0u);
        CHECK_EQ(after.state_differs - before.state_differs, 0u);
        for (int t = 0; t < 64; t++)
            CHECK_MSG(after.by_type[t] == before.by_type[t], "a list first differed at a command of type " + std::to_string(t));
    }
}

NXTEST(native_generator_and_dsp_match_the_port_on_game_shaped_updates) {
    for (uint32_t perf_frames : {0u, 4u}) {
        std::vector<int16_t> port_out, native_out;
        std::vector<uint8_t> port_circular, native_circular;
        for (int pass = 0; pass < 2; pass++) {
            fill_guest();
            Modes modes(an::DspMode::Ryujinx, pass ? an::GenMode::Native : an::GenMode::Ryujinx);
            Session s(perf_frames);
            for (uint32_t f = 0; f < 120; f++) REQUIRE(s.frame(f));
            (pass ? native_out : port_out) = s.device->out;
            (pass ? native_circular : port_circular).assign(gArena + kCircular, gArena + kCircular + kCircularSize);
        }
        REQUIRE(port_out.size() == 120u * 240 * 2);
        CHECK(port_out == native_out);
        CHECK(port_circular == native_circular);
        size_t loud = 0;
        for (int16_t v : port_out) loud += v > 500 || v < -500;
        CHECK_MSG(loud > port_out.size() / 4, "the test mix is mostly silent");
    }
}

// [audio] profile (with fast_dsp): the timing and silence counters only watch; the output stays the port's. (This session has no
// Reverb3d; its fast path is checked in test_audio_native_reverb3d.cpp and test_audio_native_bridge.cpp.)
NXTEST(native_generator_with_profile_matches_the_port) {
    std::vector<int16_t> out[2];
    for (int pass = 0; pass < 2; pass++) {
        fill_guest();
        Modes modes(an::DspMode::Ryujinx, pass ? an::GenMode::Native : an::GenMode::Ryujinx);
        an::set_profile_seconds_for_tests(pass ? 1 : 0);
        an::set_fast_dsp_for_tests(pass == 1);
        Session s(0);
        for (uint32_t f = 0; f < 210; f++) REQUIRE(s.frame(f));  // past 200 frames: one profile window logs
        out[pass] = s.device->out;
    }
    an::set_profile_seconds_for_tests(-1);
    an::set_fast_dsp_for_tests(false);
    REQUIRE(out[0].size() == 210u * 240 * 2);
    CHECK(out[0] == out[1]);
}

NXTEST(native_updater_shadow_matches_the_port_on_game_shaped_updates) {
    for (uint32_t perf_frames : {0u, 4u}) {
        fill_guest();
        Modes modes(an::DspMode::Ryujinx, an::GenMode::Ryujinx, an::UpdMode::Shadow);
        const an::UpdStats before = an::updater_stats();
        {
            Session s(perf_frames);
            for (uint32_t f = 0; f < 120; f++) REQUIRE(s.frame(f));
        }
        const an::UpdStats after = an::updater_stats();
        CHECK_EQ(after.updates - before.updates, 120u);
        CHECK_EQ(after.result_differs - before.result_differs, 0u);
        CHECK_EQ(after.reply_differs - before.reply_differs, 0u);
        CHECK_EQ(after.state_differs - before.state_differs, 0u);
        if (after.state_differs != before.state_differs) CHECK_MSG(false, std::string("state first differed in the ") + after.last_state_where);
    }
}

// Our whole server path (reader, generator, DSP) against the port's: same replies to the game, same sound.
NXTEST(native_updater_generator_and_dsp_match_the_port_on_game_shaped_updates) {
    // 32 kHz runs our upsampler; 48 kHz has none.
    for (uint32_t rate : {48000u, 32000u})
    for (uint32_t perf_frames : {0u, 4u}) {
        std::vector<int16_t> out[2];
        std::vector<uint8_t> circular[2], replies[2];
        for (int pass = 0; pass < 2; pass++) {
            fill_guest();
            Modes modes(an::DspMode::Ryujinx, pass ? an::GenMode::Native : an::GenMode::Ryujinx, pass ? an::UpdMode::Native : an::UpdMode::Ryujinx);
            Session s(perf_frames, rate);
            for (uint32_t f = 0; f < 120; f++) {
                REQUIRE(s.frame(f));
                replies[pass].insert(replies[pass].end(), s.output.begin(), s.output.end());
            }
            out[pass] = s.device->out;
            circular[pass].assign(gArena + kCircular, gArena + kCircular + kCircularSize);
        }
        REQUIRE(out[0].size() == 120u * 240 * 2);  // the device gets 48 kHz frames at either rate
        size_t loud = 0;
        for (int16_t v : out[0]) loud += v > 500 || v < -500;
        CHECK_MSG(loud > out[0].size() / 4, "the test mix is mostly silent");
        CHECK(replies[0] == replies[1]);
        CHECK(out[0] == out[1]);
        CHECK(circular[0] == circular[1]);
    }
}

// The port's server and generator with our DSP: its upsample, device sink and performance commands become our records (bridge.h).
NXTEST(native_dsp_runs_the_port_list_like_the_port_at_48_and_32_khz) {
    for (uint32_t rate : {48000u, 32000u})
    for (uint32_t perf_frames : {0u, 4u}) {
        std::vector<int16_t> out[2];
        std::vector<uint8_t> circular[2];
        for (int pass = 0; pass < 2; pass++) {
            fill_guest();
            Modes modes(pass ? an::DspMode::Native : an::DspMode::Ryujinx, an::GenMode::Ryujinx);
            Session s(perf_frames, rate);
            for (uint32_t f = 0; f < 120; f++) REQUIRE(s.frame(f));
            out[pass] = s.device->out;
            circular[pass].assign(gArena + kCircular, gArena + kCircular + kCircularSize);
        }
        REQUIRE(out[0].size() == 120u * 240 * 2);
        CHECK(out[0] == out[1]);
        CHECK(circular[0] == circular[1]);
    }
}

namespace {

// A device whose samples outlive it (the processor destroys its devices when it stops).
std::mutex g_threadOutLock;
std::vector<int16_t> g_threadOut;

class KeptDevice : public Device {
  public:
    void AppendBuffer(Span<const int16_t> data, uint32_t) override {
        std::lock_guard<std::mutex> hold(g_threadOutLock);
        g_threadOut.insert(g_threadOut.end(), data.begin(), data.end());
    }
};

class KeptDriver : public IHardwareDeviceDriver {
  public:
    std::unique_ptr<IHardwareDevice> OpenHardwareDevice(uint32_t, uint32_t) override { return std::make_unique<KeptDevice>(); }
};

struct ThreadModeGuard {
    explicit ThreadModeGuard(an::ThreadMode m) { an::set_thread_mode_for_tests(m); }
    ~ThreadModeGuard() { an::set_thread_mode_for_tests(an::ThreadMode::Ryujinx); }
};

// One update, then the renderer runs on its own threads (the port's two, or our one) for a while; returns what the device got.
void run_threads(an::ThreadMode mode, std::vector<int16_t>& out, int64_t& ran_ms, bool& dsp_thread) {
    fill_guest();
    {
        std::lock_guard<std::mutex> hold(g_threadOutLock);
        g_threadOut.clear();
    }
    ThreadModeGuard guard(mode);
    NoEvent events[4];
    KeptDriver driver;
    AudioRendererManager manager;
    std::vector<IWritableEvent*> ev = {&events[0], &events[1], &events[2], &events[3]};
    manager.Initialize(ev, &driver);
    AudioRendererConfiguration c{};
    c.sample_rate = 48000, c.sample_count = 240, c.mix_buffer_count = kMixBuffers, c.sub_mix_buffer_count = kSubMixes;
    c.voice_count = kVoices, c.sink_count = kSinks, c.effect_count = kEffects;
    c.rendering_device = server::AudioRendererRenderingDevice::Dsp;
    c.execution_mode = server::AudioRendererExecutionMode::Auto;
    c.splitter_count = kSplitters, c.splitter_destination_count = kDestinations;
    c.revision = kRev;
    std::unique_ptr<AudioRenderSystem> renderer;
    REQUIRE(manager.OpenAudioRenderer(renderer, c, 0, at(kArena - 0x1000), AudioRendererManager::GetWorkBufferSize(c), 0x1234) ==
            ResultCode::Success);
    std::vector<uint8_t> output(0x20000), perf(0x10000);
    // One update only: a second one before any frame is rendered would mark effects as running that never ran (not a game sequence).
    for (uint32_t f = 0; f < 1; f++) {
        const std::vector<uint8_t> in = build_update(f);
        REQUIRE(renderer->Update(Span<uint8_t>(output.data(), output.size()), Span<uint8_t>(perf.data(), perf.size()),
                                 Span<const uint8_t>(in.data(), in.size())) == ResultCode::Success);
    }
    const auto start = std::chrono::steady_clock::now();
    renderer->Start();
    dsp_thread = an::ThreadAccess::has_dsp_thread(manager.Processor);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));  // about 50 frames at 5 ms
    renderer.reset();  // stops the session, then the threads
    ran_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::lock_guard<std::mutex> hold(g_threadOutLock);
    out = g_threadOut;
}

}  // namespace

// Our audio thread ([audio] thread = native) gives the device the same samples, frame by frame, as the port's two threads.
NXTEST(native_audio_thread_renders_what_the_port_threads_render) {
    std::vector<int16_t> port, ours;
    int64_t port_ms = 0, ours_ms = 0;
    bool port_dsp = false, ours_dsp = true;
    run_threads(an::ThreadMode::Ryujinx, port, port_ms, port_dsp);
    run_threads(an::ThreadMode::Native, ours, ours_ms, ours_dsp);
    CHECK(port_dsp);   // the port renders on its DSP thread
    CHECK(!ours_dsp);  // ours starts none
    constexpr size_t kFrameSamples = 240 * 2;
    const size_t frames = std::min(port.size(), ours.size()) / kFrameSamples;
    CHECK_MSG(frames >= 10, "the threads rendered " + std::to_string(port.size() / kFrameSamples) + " and " +
                                std::to_string(ours.size() / kFrameSamples) + " frames");
    CHECK(port.size() % kFrameSamples == 0 && ours.size() % kFrameSamples == 0);
    CHECK(std::equal(port.begin(), port.begin() + static_cast<std::ptrdiff_t>(frames * kFrameSamples), ours.begin()));
    size_t loud = 0;
    for (size_t i = 0; i < frames * kFrameSamples; i++) loud += port[i] > 500 || port[i] < -500;
    CHECK_MSG(loud > frames * kFrameSamples / 8, "the threaded mix is mostly silent");
    // Both paced at most one frame per 5 ms (no device clock here), plus the few frames the schedule may run ahead.
    CHECK(static_cast<int64_t>(ours.size() / kFrameSamples) <= ours_ms / 5 + 6);
    CHECK(static_cast<int64_t>(port.size() / kFrameSamples) <= port_ms / 5 + 6);
}

// The pacer's two rules, on a fake clock.
NXTEST(native_audio_thread_pacing_follows_the_port_rules) {
    using an::Pacer;
    int64_t t = 1000000000;
    auto now = [&] { return t; };
    auto sleep = [&] { t += 1000000; };
    // With a device clock: wait while more than 40 ms is queued (the queue drains 1 ms per ms here), at most 8 frames (40 ms).
    {
        Pacer p(t);
        int64_t queued = 52000000;
        const int64_t start = t;
        p.wait([&] { return queued - (t - start); }, now, sleep);
        CHECK_EQ(t - start, 12000000);
        const int64_t start2 = t;
        p.wait([] { return int64_t{500000000}; }, now, sleep);  // a queue that never drains: give up after 8 frames
        CHECK_EQ(t - start2, 40000000);
        const int64_t start3 = t;
        p.wait([] { return int64_t{0}; }, now, sleep);  // under the target: no wait
        CHECK_EQ(t - start3, 0);
    }
    // Without one: one frame per 5 ms of host time.
    {
        Pacer p(t);
        const int64_t start = t;
        for (int i = 0; i < 10; i++) p.wait([] { return int64_t{-1}; }, now, sleep);
        CHECK_EQ(t - start, 50000000);
        // After a 100 ms stall the schedule doesn't render the 20 missed frames back to back: it drops to 3 frames behind, so two
        // frames go at once and then it is back to one per 5 ms (worked out by hand from the port's AudioProcessor::Wait).
        t += 100000000;
        std::vector<int64_t> waited;
        for (int i = 0; i < 6; i++) {
            const int64_t before = t;
            p.wait([] { return int64_t{-1}; }, now, sleep);
            waited.push_back((t - before) / 1000000);
        }
        CHECK(waited == (std::vector<int64_t>{0, 0, 5, 5, 5, 5}));
    }
}
