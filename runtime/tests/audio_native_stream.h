// SPDX-License-Identifier: GPL-3.0-or-later
// Shared by the audio renderer tests (test_audio_native_server.cpp, test_audio_native_session.cpp): a game-shaped update stream over a
// fake guest memory (voices in PCM16 and ADPCM at 32, 44.1 and 48 kHz, sub mixes, splitters, every effect kind, a device sink and a
// circular buffer sink), in the formats of any revision, plus a device and driver that keep what they are given.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "../src/services/audren/Server/AudioRendererManager.h"
#include "../src/services/audren/Integration/IHardwareDevice.h"
#include "../src/services/audren/Integration/IHardwareDeviceDriver.h"
#include "../src/services/audren/Integration/IWritableEvent.h"
#include "../src/services/audren/Server/BehaviourInfo.h"
#include "../src/services/audren/Constants.h"
#include "../src/services/audren/audren_types.h"
#include "test_framework.h"

namespace nxrt::audren {
struct AudioRenderSystemTestAccess {
    static std::unique_ptr<CommandList> generate(AudioRenderSystem& r) { return r.GenerateCommandList(); }
    static uint32_t voice_drop_count(AudioRenderSystem& r) { return r._voiceDropCount; }  // the voices the last frame dropped
};
}  // namespace nxrt::audren

namespace audio_stream {
using namespace nxrt::audren;

inline const int32_t kRev = BehaviourInfo::BaseRevisionMagic + BehaviourInfo::Revision15;
constexpr uint32_t kVoices = 12, kActive = 8, kMixBuffers = 24, kSubMixes = 3, kMixes = kSubMixes + 1, kSinks = 2, kEffects = 9, kSplitters = 2,
                   kDestinations = 6, kPools = kEffects + kVoices * 4;

// Guest memory (host memory here), page aligned for the memory pool.
constexpr size_t kArena = 4u << 20;
alignas(0x1000) inline uint8_t gArena[kArena];
inline uint64_t at(size_t off) { return reinterpret_cast<uint64_t>(gArena + off); }

// Arena layout.
constexpr size_t kPcmMono = 0x10000, kPcmStereo = 0x30000, kAdpcm = 0x50000, kAdpcmCoefs = 0x58000, kAdpcmCtx = 0x58100,
                 kAuxSend = 0x60000, kAuxRet = 0x70000, kCapture = 0x80000, kCircular = 0x90000, kPcmFloat = 0xA0000, kFxWork = 0x100000;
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

inline void fill_guest() {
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
    auto* fl = reinterpret_cast<float*>(gArena + kPcmFloat);  // mono float samples (tests that turn a voice into PCM float)
    for (int i = 0; i < 0x8000; i++) fl[i] = static_cast<float>(static_cast<int>(r() % 20000) - 10000) / 32768.0f;
    auto* coefs = reinterpret_cast<int16_t*>(gArena + kAdpcmCoefs);
    const int16_t c[16] = {2048, 0, 4096, -2048, 0, 0, 3072, -1024, 1536, 256, 3584, -1792, 2560, -512, 1024, 512};
    std::memcpy(coefs, c, sizeof(c));
    auto* ctx = reinterpret_cast<int16_t*>(gArena + kAdpcmCtx);
    ctx[0] = 0x23, ctx[1] = 300, ctx[2] = -200;
    std::memset(gArena + kAuxSend, 0, 0x30000);
    std::memset(gArena + kCircular, 0, kCircularSize);
}

inline BiquadFilterParameter2 lowpass(float k) {
    BiquadFilterParameter2 f{};
    f.enable = true;
    f.numerator[0] = 0.2f * k, f.numerator[1] = 0.4f * k, f.numerator[2] = 0.2f * k;
    f.denominator[0] = -0.3f, f.denominator[1] = 0.1f;
    return f;
}

inline int32_t node(uint32_t type, uint32_t base) { return static_cast<int32_t>((type << 28) | (base << 16)); }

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

// Fixed point (Q14) form of a filter, for revisions before 15.
inline BiquadFilterParameter1 fixed(const BiquadFilterParameter2& f) {
    BiquadFilterParameter1 o{};
    o.enable = f.enable;
    for (int k = 0; k < 3; k++) o.numerator[k] = static_cast<int16_t>(f.numerator[k] * 16384.0f);
    for (int k = 0; k < 2; k++) o.denominator[k] = static_cast<int16_t>(f.denominator[k] * 16384.0f);
    return o;
}

// One update. `frame` drives the changes over time; `rev` (the revision number, 1-15) picks the formats: voices with fixed-point filters
// before 15, version 1 effects before 9, mixes without the dirty-only header before 7, splitter destinations version 1 before 12 and 2a
// before 15, and no splitters at revision 1 (their voices and mix go straight to mixes there).
inline std::vector<uint8_t> build_update(uint32_t frame, int32_t rev = 15) {
    std::vector<uint8_t> body;
    const bool first = frame == 0;
    const int32_t revision = BehaviourInfo::BaseRevisionMagic + (rev << 24);
    const bool splitters = rev >= 2;
    UpdateDataHeader h{};
    h.revision = revision;

    BehaviourParameter b{};
    b.user_revision = revision;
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
        auto put_voice = [&] {
            if (rev >= 15) return put(body, v);
            VoiceInParameter1 o{};
            std::memcpy(&o, &v, offsetof(VoiceInParameter1, biquad_filters));
            for (int k = 0; k < 2; k++) o.biquad_filters[k] = fixed(v.biquad_filters[k]);
            std::memcpy(reinterpret_cast<uint8_t*>(&o) + offsetof(VoiceInParameter1, wave_buffers_count),
                        reinterpret_cast<const uint8_t*>(&v) + offsetof(VoiceInParameter2, wave_buffers_count),
                        sizeof(VoiceInParameter1) - offsetof(VoiceInParameter1, wave_buffers_count));
            put(body, o);
        };
        if (i >= kActive) {
            put_voice();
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
        if ((i == 4 || i == 6) && splitters) v.splitter_id = 0;
        else v.mix_id = i % 2 || i == 4 || i == 6 ? 1 : (i == 0 ? 0 : 2);
        if (i % 3 == 0) v.biquad_filters[0] = lowpass(1.0f);
        if (i == 3 && frame % 30 < 15) v.biquad_filters[1] = lowpass(0.8f);
        put_voice();
    }
    h.voices_size = static_cast<uint32_t>(kVoices * (rev >= 15 ? sizeof(VoiceInParameter2) : sizeof(VoiceInParameter1)));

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
                if (rev >= 15) {
                    specific(e.specific_data, p);
                } else {
                    BiquadFilterEffectParameter1 o{};
                    std::memcpy(o.input, p.input, 6), std::memcpy(o.output, p.output, 6);
                    for (int k = 0; k < 3; k++) o.numerator[k] = static_cast<int16_t>(p.numerator[k] * 16384.0f);
                    for (int k = 0; k < 2; k++) o.denominator[k] = static_cast<int16_t>(p.denominator[k] * 16384.0f);
                    o.channel_count = p.channel_count, o.status = p.status;
                    specific(e.specific_data, o);
                }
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
            case 8: {
                fx_base(e, EffectType::Reverb3d, 3, 1, 8);
                Reverb3dParameter p{};
                p.input[0] = p.output[0] = 0, p.input[1] = p.output[1] = 1, p.channel_count = p.channel_count_max = 2;
                p.sample_rate = 48000, p.room_hf = -500, p.hf_reference = 5000, p.decay_time = 1.5f, p.hf_decay_ratio = 0.8f;
                p.room_gain = -1000, p.reflections_gain = -800, p.reverb_gain = -300, p.diffusion = 80, p.reflection_delay = 0.02f;
                p.reverb_delay_time = 0.04f, p.density = 90, p.dry_gain = 0.7f;
                p.parameter_status = first ? UsageState::Invalid : UsageState::Enabled;
                specific(e.specific_data, p);
                e.is_enabled = frame % 50 < 40;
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

    // Splitters (revision 2 on; before, the section isn't read): 0 = two destinations per voice channel (to sub mixes 1 and 3; filters
    // on some), 1 = sub mix 2 to the final mix.
    if (splitters) {
        const size_t start = body.size();
        SplitterInParameterHeader sh{};
        sh.magic = SplitterInParameterHeader::ValidMagic, sh.splitter_count = kSplitters, sh.splitter_destination_count = kDestinations;
        put(body, sh);
        auto put_destination = [&](const SplitterDestinationInParameterVersion2b& p) {
            if (rev >= 15) return put(body, p);
            if (rev >= 12) {
                SplitterDestinationInParameterVersion2a o{};
                o.magic = p.magic, o.id = p.id, o.destination_id = p.destination_id, o.is_used = p.is_used, o.reset_prev_volume = p.reset_prev_volume;
                std::memcpy(o.mix_buffer_volume, p.mix_buffer_volume, sizeof(o.mix_buffer_volume));
                for (int k = 0; k < 2; k++) o.biquad_filters[k] = fixed(p.biquad_filters[k]);
                return put(body, o);
            }
            SplitterDestinationInParameterVersion1 o{};
            o.magic = p.magic, o.id = p.id, o.destination_id = p.destination_id, o.is_used = p.is_used, o.reset_prev_volume = p.reset_prev_volume;
            std::memcpy(o.mix_buffer_volume, p.mix_buffer_volume, sizeof(o.mix_buffer_volume));
            put(body, o);
        };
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
            put_destination(p);
        }
        while ((body.size() - start) % 0x10) body.push_back(0);
        h.splitter_size = static_cast<uint32_t>(body.size() - start);
    }

    // Mixes (dirty-only form from revision 7): 0 final (6 buffers), 1 and 3 send to the final mix by volume, 2 sends through splitter 1.
    {
        MixInParameterDirtyOnlyUpdate d{};
        d.mix_count = kMixes;
        if (rev >= 7) put(body, d);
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
            p.destination_mix_id = m == 0 || (m == 2 && splitters) ? Constants::UnusedMixId : 0;
            p.destination_splitter_id = m == 2 && splitters ? 1u : Constants::UnusedSplitterId;
            // The graph changes: sub mix 2 sends straight to the final mix (frames 60-64), sub mix 1 goes through sub mix 3 (110-114).
            if (m == 2 && frame >= 60 && frame < 65) p.destination_mix_id = 0, p.destination_splitter_id = Constants::UnusedSplitterId;
            if (m == 1 && frame >= 110 && frame < 115) p.destination_mix_id = 3;
            if (m == 1 || m == 3)
                for (uint32_t s = 0; s < 2; s++)
                    for (uint32_t t = 0; t < 6; t++) p.mix_buffer_volume[s * 24 + t] = (s + t) % 3 == 0 ? 0.7f : (t < 2 ? 0.3f : 0.0f);
            put(body, p);
        }
        h.mixes_size = static_cast<uint32_t>((rev >= 7 ? sizeof(d) : 0) + kMixes * sizeof(MixParameter));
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
struct PortSession {
    NoEvent events[4];
    Driver driver;
    AudioRendererManager manager;
    std::unique_ptr<AudioRenderSystem> renderer;
    Device* device = nullptr;
    std::vector<uint8_t> output = std::vector<uint8_t>(0x20000);
    std::vector<uint8_t> perf = std::vector<uint8_t>(0x10000);
    int32_t rev = 15;

    // rate 32000 renders 160-sample frames that our upsampler (or the port's) brings to the device's 48 kHz.
    explicit PortSession(uint32_t perf_frames = 0, uint32_t rate = 48000, int32_t rev = 15, bool voice_drop = false) {
        std::vector<IWritableEvent*> ev = {&events[0], &events[1], &events[2], &events[3]};
        manager.Initialize(ev, &driver);
        AudioRendererConfiguration c{};
        c.sample_rate = rate, c.sample_count = rate / 200, c.mix_buffer_count = kMixBuffers, c.sub_mix_buffer_count = kSubMixes;
        c.voice_count = kVoices, c.sink_count = kSinks, c.effect_count = kEffects, c.performance_metric_frames_count = perf_frames;
        c.voice_drop_enabled = voice_drop;
        c.rendering_device = server::AudioRendererRenderingDevice::Dsp;
        c.execution_mode = server::AudioRendererExecutionMode::Auto;
        c.splitter_count = kSplitters, c.splitter_destination_count = kDestinations;
        c.revision = BehaviourInfo::BaseRevisionMagic + (rev << 24);
        this->rev = rev;
        const uint64_t size = AudioRendererManager::GetWorkBufferSize(c);
        REQUIRE(manager.OpenAudioRenderer(renderer, c, 0, at(kArena - 0x1000), size, 0x1234) == ResultCode::Success);
        // Opening may start the processor, which opens its devices through our driver; otherwise put one in place.
        if (manager.Processor.OutputDevices.size() < 2) manager.Processor.OutputDevices.resize(2);
        if (!manager.Processor.OutputDevices[0]) manager.Processor.OutputDevices[0] = std::make_unique<Device>();
        device = static_cast<Device*>(manager.Processor.OutputDevices[0].get());
    }
    // One game update then one rendered frame.
    bool frame(uint32_t f) {
        std::vector<uint8_t> in = build_update(f, rev);
        const ResultCode r = renderer->Update(Span<uint8_t>(output.data(), output.size()), Span<uint8_t>(perf.data(), perf.size()),
                                             Span<const uint8_t>(in.data(), in.size()));
        if (r != ResultCode::Success) return false;
        std::unique_ptr<CommandList> list = AudioRenderSystemTestAccess::generate(*renderer);
        list->Process(device);
        return true;
    }
};

}  // namespace audio_stream
