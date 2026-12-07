// SPDX-License-Identifier: GPL-3.0-or-later
// Step 1 of replacing the Ryujinx.Audio port with our own renderer: our own DSP (the other headers in this folder) runs the command list
// that the port's server still builds. Behind [audio] renderer (CONFIG_DEV.md):
//   ryujinx (default)  the port runs its own commands, as before;
//   native             our DSP runs the commands instead (performance markers, the device sink and the unused upsampler still
//                      go through the port);
//   shadow             both run every command: ours first, on private copies of everything it would change (mix buffers, voice and
//                      filter state, depop buffers, the game's aux/capture/sink memory), then the port's on the real data; after each
//                      command the two are compared and any difference is counted per command type and logged, and the copies are
//                      synced back to the real data so one difference doesn't hide the next. What the game hears is the port's.
// Voice, filter and depop state live where the port keeps them, so the port's server reads our results unchanged in native mode. Effect
// state is ours (keyed by the port's state address); a restart from the game ("invalid" status) rebuilds it.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "../audren/Dsp/Command/AdpcmDataSourceCommandVersion1.h"
#include "../audren/Dsp/Command/AuxiliaryBufferCommand.h"
#include "../audren/Dsp/Command/BiquadFilterAndMixCommand.h"
#include "../audren/Dsp/Command/BiquadFilterCommand.h"
#include "../audren/Dsp/Command/CaptureBufferCommand.h"
#include "../audren/Dsp/Command/CircularBufferSinkCommand.h"
#include "../audren/Dsp/Command/CommandList.h"
#include "../audren/Dsp/Command/CompressorCommand.h"
#include "../audren/Dsp/Command/CopyMixBufferCommand.h"
#include "../audren/Dsp/Command/DataSourceVersion2Command.h"
#include "../audren/Dsp/Command/DelayCommand.h"
#include "../audren/Dsp/Command/DepopForMixBuffersCommand.h"
#include "../audren/Dsp/Command/DepopPrepareCommand.h"
#include "../audren/Dsp/Command/DeviceSinkCommand.h"
#include "../audren/Dsp/Command/DownMixSurroundToStereoCommand.h"
#include "../audren/Dsp/Command/FillBufferCommand.h"
#include "../audren/Dsp/Command/LimiterCommandVersion1.h"
#include "../audren/Dsp/Command/LimiterCommandVersion2.h"
#include "../audren/Dsp/Command/MixCommand.h"
#include "../audren/Dsp/Command/MixRampCommand.h"
#include "../audren/Dsp/Command/MixRampGroupedCommand.h"
#include "../audren/Dsp/Command/MultiTapBiquadFilterAndMixCommand.h"
#include "../audren/Dsp/Command/MultiTapBiquadFilterCommand.h"
#include "../audren/Dsp/Command/PcmFloatDataSourceCommandVersion1.h"
#include "../audren/Dsp/Command/PcmInt16DataSourceCommandVersion1.h"
#include "../audren/Dsp/Command/Reverb3dCommand.h"
#include "../audren/Dsp/Command/ReverbCommand.h"
#include "../audren/Dsp/Command/VolumeCommand.h"
#include "../audren/Dsp/Command/VolumeRampCommand.h"
#include "aux_io.h"
#include "compressor.h"
#include "delay.h"
#include "limiter.h"
#include "mix.h"
#include "reverb.h"
#include "reverb3d.h"
#include "voice_source.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

// ---- memory our DSP writes: the real bytes (native) or private copies made on first touch (shadow) ----
class Memory {
  public:
    void set_shadow(bool on) { shadow_ = on; }
    bool shadow() const { return shadow_; }

    template <class T>
    T* at(T* real, size_t count = 1) {
        if (!shadow_ || !real || count == 0) return real;  // nothing to copy (a zero-length fill writes nothing)
        return reinterpret_cast<T*>(region(reinterpret_cast<uint8_t*>(real), count * sizeof(T)));
    }
    template <class T>
    T* at_addr(uint64_t guest, size_t count = 1) {
        return at(reinterpret_cast<T*>(static_cast<uintptr_t>(guest)), count);
    }

    // Make one copy cover [p, p + n) before smaller pieces of it are asked for (a later, larger request over an existing copy
    // otherwise has to merge, see region()).
    void reserve(const void* p, size_t n) {
        if (shadow_ && p && n) region(static_cast<uint8_t*>(const_cast<void*>(p)), n);
    }

    // Shadow: compare every copy with the real bytes; true when all match. Then drop the copies (the next touch re-copies).
    bool compare_and_drop() {
        bool same = true;
        for (auto& r : regions_) same = same && std::memcmp(r.copy.data(), r.base, r.copy.size()) == 0;
        regions_.clear();
        retired_.clear();
        return same;
    }

    // Copies replaced by a merge while a pointer into them may still be in use: writes through such a pointer are lost to the
    // comparison (a false difference, never a write to freed memory). Callers reserve() the whole range first to avoid them.
    uint64_t merges() const { return merges_; }

  private:
    struct Region {
        uint8_t* base;
        std::vector<uint8_t> copy;
    };
    uint8_t* region(uint8_t* p, size_t n) {
        for (auto& r : regions_)
            if (p >= r.base && p + n <= r.base + r.copy.size()) return r.copy.data() + (p - r.base);
        // New or partly overlapping: build one region over the union, keeping what the old copies hold.
        uint8_t* lo = p;
        uint8_t* hi = p + n;
        for (auto& r : regions_)
            if (r.base < hi && p < r.base + r.copy.size()) {
                lo = std::min(lo, r.base);
                hi = std::max(hi, r.base + r.copy.size());
            }
        Region merged{lo, std::vector<uint8_t>(lo, hi)};
        for (size_t i = 0; i < regions_.size();) {
            Region& r = regions_[i];
            if (r.base >= lo && r.base + r.copy.size() <= hi) {
                std::memcpy(merged.copy.data() + (r.base - lo), r.copy.data(), r.copy.size());
                merges_++;
                retired_.push_back(std::move(r.copy));  // kept alive until the end of the command
                regions_.erase(regions_.begin() + static_cast<long>(i));
            } else {
                i++;
            }
        }
        regions_.push_back(std::move(merged));
        return regions_.back().copy.data() + (p - lo);
    }
    bool shadow_ = false;
    std::vector<Region> regions_;
    std::vector<std::vector<uint8_t>> retired_;
    uint64_t merges_ = 0;
};

// ---- parameter conversions from the port's wire structs ----
inline DelayParams to_params(const ar::DelayParameter& p) {
    DelayParams d;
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
inline ReverbParams to_params(const ar::ReverbParameter& p) {
    ReverbParams d;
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
inline Reverb3dParams to_params(const ar::Reverb3dParameter& p) {
    Reverb3dParams d;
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
inline LimiterParams to_params(const ar::LimiterParameter& p) {
    LimiterParams d;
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
inline CompressorParams to_params(const ar::CompressorParameter& p) {
    CompressorParams d;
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
inline Biquad to_biquad(const ar::BiquadFilterParameter2& p) {
    Biquad q;
    q.b0 = p.numerator[0];
    q.b1 = p.numerator[1];
    q.b2 = p.numerator[2];
    q.a1 = p.denominator[0];
    q.a2 = p.denominator[1];
    return q;
}
inline WaveBufferDesc to_desc(const ar::WaveBuffer& w) {
    WaveBufferDesc d;
    d.buffer = w.buffer;
    d.context = w.context;  // the port loads it whenever the address is set, whatever context_size says
    d.buffer_size = w.buffer_size;
    d.start = w.start_sample_offset;
    d.end = w.end_sample_offset;
    d.loop_start = w.loop_start_sample_offset;
    d.loop_end = w.loop_end_sample_offset;
    d.loop_count = w.loop_count;
    d.looping = w.looping;
    d.end_of_stream = w.is_end_of_stream;
    return d;
}

// The port's voice state <-> ours (same fields).
inline SourceState from_port(const ar::VoiceState& v) {
    SourceState s;
    s.fraction = v.fraction;
    s.index = v.wave_buffer_index;
    s.offset = v.offset;
    s.played = v.played_sample_count;
    s.consumed = v.wave_buffer_consumed;
    s.loops = v.loop_count;
    for (int i = 0; i < 4; i++) s.valid[i] = v.is_wave_buffer_valid[i];
    for (int i = 0; i < 8; i++) s.history[i] = v.pitch[i];
    s.adpcm.header = v.loop_context.pred_scale;
    s.adpcm.hist0 = v.loop_context.history0;
    s.adpcm.hist1 = v.loop_context.history1;
    return s;
}
inline void to_port(const SourceState& s, ar::VoiceState& v) {
    v.fraction = s.fraction;
    v.wave_buffer_index = s.index;
    v.offset = s.offset;
    v.played_sample_count = s.played;
    v.wave_buffer_consumed = s.consumed;
    v.loop_count = s.loops;
    for (int i = 0; i < 4; i++) v.is_wave_buffer_valid[i] = s.valid[i];
    for (int i = 0; i < 8; i++) v.pitch[i] = s.history[i];
    v.loop_context.pred_scale = s.adpcm.header;
    v.loop_context.history0 = s.adpcm.hist0;
    v.loop_context.history1 = s.adpcm.hist1;
}

static_assert(sizeof(BiquadState) == 4 * sizeof(float));
inline BiquadState* as_ours(ar::BiquadFilterState* s) { return reinterpret_cast<BiquadState*>(s); }  // state0..3 = s0..s3

// ---- the executor ----
class NativeDsp {
  public:
    struct Stats {
        uint64_t frames = 0, commands = 0, mismatched_commands = 0, mismatched_frames = 0;
        uint64_t by_type[64] = {};  // mismatches per command type
        uint64_t unsynced_effects = 0;  // effects first seen without a restart (shadow started mid-stream)
        uint64_t merges = 0;            // shadow copies merged while in use (see Memory::merges)
    };

    // Run one frame. shadow: compare against the port command by command (the port's results stay the real ones).
    void run(ar::CommandList& list, bool shadow) {
        mem_.set_shadow(shadow);
        stats_.frames++;
        bool frame_differs = false;
        if (shadow) mix_.assign(list.Buffers.Data, list.Buffers.Data + list.Buffers.Length);
        for (auto& cmd : list.Commands) {
            if (!cmd->Enabled) continue;
            stats_.commands++;
            if (!shadow) {
                execute(*cmd, list, list.Buffers.Data);
                continue;
            }
            execute(*cmd, list, mix_.data());
            cmd->Process(list);
            const bool same_mix = std::memcmp(mix_.data(), list.Buffers.Data, mix_.size() * sizeof(float)) == 0;
            const bool same_mem = mem_.compare_and_drop();
            if (!same_mix || !same_mem) {
                frame_differs = true;
                stats_.mismatched_commands++;
                stats_.by_type[static_cast<uint8_t>(cmd->GetCommandType()) & 63]++;
                std::memcpy(mix_.data(), list.Buffers.Data, mix_.size() * sizeof(float));  // resync
            }
        }
        if (frame_differs) stats_.mismatched_frames++;
        stats_.merges = mem_.merges();
        if (stats_.frames % 200 == 0) {
            sweep(delays_), sweep(reverbs_), sweep(reverbs3d_), sweep(limiters_), sweep(compressors_);
        }
        mem_.set_shadow(false);
    }

    const Stats& stats() const { return stats_; }

  private:
    float* buf(ar::CommandList& list, float* base, int32_t index) {
        if (index < 0 || static_cast<uint32_t>(index) >= list.BufferCount) return nullptr;
        return base + static_cast<size_t>(index) * list.SampleCount;
    }

    // Our state for one of the port's effects, keyed by the address of the port's state. The port frees effects (and sessions) and
    // can reuse an address for a new one, so: slots not seen for 2 s of frames are dropped (sweep()), and a slot that was restarted
    // ("invalid" status) while the effect was off, or whose channel count changed, is rebuilt from the current parameters the next
    // time it runs (`stale`), so stale lines are never read or indexed past their size.
    template <class E>
    struct Slot {
        E fx;
        uint64_t seen = 0;
        uint16_t channels = 0;
        bool stale = true;
    };

    // Applies the game's status the way the port's command does, plus the slot rules above. `reset`/`update` are the effect's.
    template <class E, class Reset, class Update>
    E& effect(std::unordered_map<const void*, Slot<E>>& map, const void* key, bool enabled, ar::UsageState status, uint16_t channels,
              Reset&& reset, Update&& update) {
        auto it = map.find(key);
        if (it == map.end()) {
            if (status != ar::UsageState::Invalid) stats_.unsynced_effects++;
            it = map.emplace(key, Slot<E>{}).first;
        }
        Slot<E>& slot = it->second;
        slot.seen = stats_.frames;
        if (enabled) {
            if (status == ar::UsageState::Invalid || slot.stale || slot.channels != channels) {
                reset(slot.fx);
                slot.stale = false;
                slot.channels = channels;
            } else if (status == ar::UsageState::New) {
                update(slot.fx);
            }
        } else if (status == ar::UsageState::Invalid) {
            slot.stale = true;
        }
        return slot.fx;
    }

    template <class E>
    void sweep(std::unordered_map<const void*, Slot<E>>& map) {
        for (auto it = map.begin(); it != map.end();) it = stats_.frames - it->second.seen > 400 ? map.erase(it) : std::next(it);
    }

    void source(ar::CommandList& list, float* base, uint16_t out_index, const std::vector<ar::WaveBuffer>& wbs, ar::VoiceState* real,
                const SourceParams& p) {
        ar::VoiceState* v = mem_.at(real);
        SourceState st = from_port(*v);
        WaveBufferDesc d[kWaveBuffers];
        for (uint32_t i = 0; i < kWaveBuffers && i < wbs.size(); i++) d[i] = to_desc(wbs[i]);
        float* out = buf(list, base, out_index);
        if (!out) return;
        render_source(out, static_cast<int32_t>(list.SampleCount), list.SampleRate, p, d, st);
        to_port(st, *v);
    }

    // An effect over its channel buffers, or (off, or a channel count it doesn't take) a copy of each input to its output.
    template <class F>
    void run_effect(ar::CommandList& list, float* base, bool on, uint16_t channels, const std::vector<uint16_t>& ins,
                    const std::vector<uint16_t>& outs, F&& f) {
        if (on) {
            float* o[6] = {};
            const float* i[6] = {};
            for (uint16_t c = 0; c < channels && c < 6; c++) {
                o[c] = buf(list, base, outs[c]);
                i[c] = buf(list, base, ins[c]);
            }
            for (uint16_t c = 0; c < channels && c < 6; c++)
                if (!o[c] || !i[c]) return;
            f(o, i);
            return;
        }
        for (uint16_t c = 0; c < channels && c < 6; c++) {
            float* o = buf(list, base, outs[c]);
            const float* i = buf(list, base, ins[c]);
            if (ins[c] != outs[c] && o && i) std::memcpy(o, i, list.SampleCount * sizeof(float));
        }
    }

    void execute(ar::ICommand& c, ar::CommandList& list, float* base);

    Memory mem_;
    std::vector<float> mix_;
    std::unordered_map<const void*, Slot<DelayEffect>> delays_;
    std::unordered_map<const void*, Slot<ReverbEffect>> reverbs_;
    std::unordered_map<const void*, Slot<Reverb3dEffect>> reverbs3d_;
    std::unordered_map<const void*, Slot<LimiterEffect>> limiters_;
    std::unordered_map<const void*, Slot<CompressorEffect>> compressors_;
    Stats stats_;
};

}  // namespace nxrt::audio_native

namespace nxrt::audio_native {

inline void NativeDsp::execute(ar::ICommand& c, ar::CommandList& list, float* base) {
    using T = ar::CommandType;
    const int32_t n = static_cast<int32_t>(list.SampleCount);
    const bool shadow = mem_.shadow();
    switch (c.GetCommandType()) {
        case T::PcmInt16DataSourceVersion1:
        case T::PcmFloatDataSourceVersion1: {
            const bool is16 = c.GetCommandType() == T::PcmInt16DataSourceVersion1;
            SourceParams p;
            uint16_t out = 0;
            const std::vector<ar::WaveBuffer>* wbs = nullptr;
            ar::VoiceState* st = nullptr;
            if (is16) {
                auto& d = static_cast<ar::PcmInt16DataSourceCommandVersion1&>(c);
                p.rate = d.SampleRate, p.pitch = d.Pitch, p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
                p.channel = static_cast<int32_t>(d.ChannelIndex), p.channels = static_cast<int32_t>(d.ChannelCount);
                out = d.OutputBufferIndex, wbs = &d.WaveBuffers, st = &d.State[0];
            } else {
                auto& d = static_cast<ar::PcmFloatDataSourceCommandVersion1&>(c);
                p.rate = d.SampleRate, p.pitch = d.Pitch, p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
                p.channel = static_cast<int32_t>(d.ChannelIndex), p.channels = static_cast<int32_t>(d.ChannelCount);
                out = d.OutputBufferIndex, wbs = &d.WaveBuffers, st = &d.State[0];
            }
            p.format = is16 ? SourceFormat::Pcm16 : SourceFormat::Float;
            source(list, base, out, *wbs, st, p);
            return;
        }
        case T::AdpcmDataSourceVersion1: {
            auto& d = static_cast<ar::AdpcmDataSourceCommandVersion1&>(c);
            SourceParams p;
            p.rate = d.SampleRate, p.pitch = d.Pitch, p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            p.format = SourceFormat::Adpcm;
            p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(d.AdpcmParameter));
            p.ncoefs = static_cast<size_t>(d.AdpcmParameterSize / 2);
            source(list, base, d.OutputBufferIndex, d.WaveBuffers, &d.State[0], p);
            return;
        }
        case T::PcmInt16DataSourceVersion2:
        case T::PcmFloatDataSourceVersion2:
        case T::AdpcmDataSourceVersion2: {
            auto& d = static_cast<ar::DataSourceVersion2Command&>(c);
            SourceParams p;
            p.rate = d.SampleRate, p.pitch = d.Pitch, p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            p.format = static_cast<SourceFormat>(d.SampleFormat_);
            p.quality = static_cast<SrcQuality>(d.SrcQuality);
            p.channel = static_cast<int32_t>(d.ChannelIndex), p.channels = static_cast<int32_t>(d.ChannelCount);
            p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(d.ExtraParameter));
            p.ncoefs = static_cast<size_t>(d.ExtraParameterSize / 2);
            source(list, base, d.OutputBufferIndex, d.WaveBuffers, &d.State[0], p);
            return;
        }
        case T::Volume: {
            auto& d = static_cast<ar::VolumeCommand&>(c);
            float* b = buf(list, base, d.OutputBufferIndex);
            if (b) apply_volume(b, buf(list, base, d.InputBufferIndex), d.Volume, n);
            return;
        }
        case T::VolumeRamp: {
            auto& d = static_cast<ar::VolumeRampCommand&>(c);
            float* b = buf(list, base, d.OutputBufferIndex);
            if (b) apply_volume_ramp(b, buf(list, base, d.InputBufferIndex), d.Volume0, d.Volume1, n);
            return;
        }
        case T::Mix: {
            auto& d = static_cast<ar::MixCommand&>(c);
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (o && i) mix_into(o, i, d.Volume, n);
            return;
        }
        case T::MixRamp: {
            auto& d = static_cast<ar::MixRampCommand&>(c);
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (o && i) mem_.at(&d.State[0])->last_samples[d.LastSampleIndex] = mix_ramp_into(o, i, d.Volume0, d.Volume1, n);
            return;
        }
        case T::MixRampGrouped: {
            auto& d = static_cast<ar::MixRampGroupedCommand&>(c);
            ar::VoiceState* v = mem_.at(&d.State[0]);
            for (uint32_t k = 0; k < d.MixBufferCount; k++) {
                float* o = buf(list, base, d.OutputBufferIndices[k]);
                const float* i = buf(list, base, d.InputBufferIndices[k]);
                const float v0 = d.Volume0[k], v1 = d.Volume1[k];
                v->last_samples[k] = (v0 != 0 || v1 != 0) && o && i ? mix_ramp_into(o, i, v0, v1, n) : 0.0f;
            }
            return;
        }
        case T::DepopPrepare: {
            auto& d = static_cast<ar::DepopPrepareCommand&>(c);
            ar::VoiceState* v = mem_.at(&d.State[0]);
            for (uint32_t k = 0; k < d.MixBufferCount; k++) {
                if (v->last_samples[k] != 0) {
                    *mem_.at(&d.DepopBuffer[d.OutputBufferIndices[k]]) += v->last_samples[k];
                    v->last_samples[k] = 0;
                }
            }
            return;
        }
        case T::DepopForMixBuffers: {
            auto& d = static_cast<ar::DepopForMixBuffersCommand&>(c);
            const uint32_t end = std::min(d.MixBufferOffset + d.MixBufferCount, list.BufferCount);
            for (uint32_t k = d.MixBufferOffset; k < end; k++) {
                float* depop = mem_.at(&d.DepopBuffer[k]);
                if (*depop != 0) *depop = depop_fade(buf(list, base, static_cast<int32_t>(k)), *depop, d.Decay, n);
            }
            return;
        }
        case T::DownMixSurroundToStereo: {
            auto& d = static_cast<ar::DownMixSurroundToStereoCommand&>(c);
            float* in[6];
            float* out[6];
            for (int k = 0; k < 6; k++) {
                in[k] = buf(list, base, d.InputBufferIndices[k]);
                out[k] = buf(list, base, d.OutputBufferIndices[k]);
            }
            for (int k = 0; k < 6; k++)
                if (!in[k] || !out[k]) return;
            const float coefs[4] = {d.Coefficients[0], d.Coefficients[1], d.Coefficients[2], d.Coefficients[3]};
            downmix_to_stereo(in, out, coefs, n);
            return;
        }
        case T::BiquadFilter:
        case T::BiquadFilterFloatCoeff: {
            auto& d = static_cast<ar::BiquadFilterCommand&>(c);
            ar::BiquadFilterState* s = mem_.at(&d.BiquadFilterState[0]);
            if (d.NeedInitialization) *s = ar::BiquadFilterState{};
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (o && i) biquad_tdf2(to_biquad(d.Filter()), *as_ours(s), o, i, n);
            return;
        }
        case T::MultiTapBiquadFilter:
        case T::MultiTapBiquadFilterFloatCoeff: {
            auto& d = static_cast<ar::MultiTapBiquadFilterCommand&>(c);
            const size_t stages = d.Parameters.size();
            ar::BiquadFilterState* s = mem_.at(d.BiquadFilterStates.Data, stages);
            for (size_t k = 0; k < stages; k++)
                if (!d.IsInitialized[k]) s[k] = ar::BiquadFilterState{};
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (!o || !i) return;
            if (stages == 1) {
                biquad_tdf2(to_biquad(d.Parameters[0]), *as_ours(s), o, i, n);
            } else {
                // The port's filter state is 8 floats, ours 4: copy each stage in and out.
                std::vector<Biquad> q(stages);
                std::vector<BiquadState> st(stages);
                for (size_t k = 0; k < stages; k++) {
                    q[k] = to_biquad(d.Parameters[k]);
                    st[k] = *as_ours(&s[k]);
                }
                biquad_df1_stages(q.data(), st.data(), static_cast<int32_t>(stages), o, i, n);
                for (size_t k = 0; k < stages; k++) *as_ours(&s[k]) = st[k];
            }
            return;
        }
        case T::BiquadFilterAndMix:
        case T::BiquadFilterAndMixFloatCoeff: {
            auto& d = static_cast<ar::BiquadFilterAndMixCommand&>(c);
            ar::VoiceState* v = mem_.at(&d.State[0]);  // first: the voice's filter states can live inside it
            ar::BiquadFilterState* s = mem_.at(&d.BiquadFilterState[0]);
            ar::BiquadFilterState* prev = mem_.at(&d.PreviousBiquadFilterState[0]);
            if (d.NeedInitialization) *s = ar::BiquadFilterState{};
            else if (d.IsFirstMixBuffer) *prev = *s;
            else *s = *prev;
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (!o || !i) return;
            const Biquad q = to_biquad(d.Filter());
            if (d.HasVolumeRamp) {
                const float step = (d.Volume1 - d.Volume0) / static_cast<float>(n);
                v->last_samples[d.LastSampleIndex] = biquad_mix_ramp(&q, as_ours(s), 1, o, i, d.Volume0, step, n);
            } else {
                biquad_mix(&q, as_ours(s), 1, o, i, d.Volume1, n);
            }
            return;
        }
        case T::MultiTapBiquadFilterAndMix:
        case T::MultiTapBiquadFilterAndMixFloatCoef: {
            auto& d = static_cast<ar::MultiTapBiquadFilterAndMixCommand&>(c);
            ar::VoiceState* v = mem_.at(&d.State[0]);  // first, as above
            ar::BiquadFilterState* s[2] = {mem_.at(&d.BiquadFilterState0[0]), mem_.at(&d.BiquadFilterState1[0])};
            ar::BiquadFilterState* prev[2] = {mem_.at(&d.PreviousBiquadFilterState0[0]), mem_.at(&d.PreviousBiquadFilterState1[0])};
            const bool init[2] = {d.NeedInitialization0, d.NeedInitialization1};
            for (int k = 0; k < 2; k++) {
                if (init[k]) *s[k] = ar::BiquadFilterState{};
                else if (d.IsFirstMixBuffer) *prev[k] = *s[k];
                else *s[k] = *prev[k];
            }
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (!o || !i) return;
            const Biquad q[2] = {to_biquad(d.Filter0()), to_biquad(d.Filter1())};
            BiquadState st[2] = {*as_ours(s[0]), *as_ours(s[1])};
            if (d.HasVolumeRamp) {
                const float step = (d.Volume1 - d.Volume0) / static_cast<float>(n);
                v->last_samples[d.LastSampleIndex] = biquad_mix_ramp(q, st, 2, o, i, d.Volume0, step, n);
            } else {
                biquad_mix(q, st, 2, o, i, d.Volume1, n);
            }
            *as_ours(s[0]) = st[0];
            *as_ours(s[1]) = st[1];
            return;
        }
        case T::ClearMixBuffer:
            std::memset(base, 0, static_cast<size_t>(list.BufferCount) * list.SampleCount * sizeof(float));
            return;
        case T::CopyMixBuffer: {
            auto& d = static_cast<ar::CopyMixBufferCommand&>(c);
            float* o = buf(list, base, d.OutputBufferIndex);
            const float* i = buf(list, base, d.InputBufferIndex);
            if (o && i) std::memcpy(o, i, static_cast<size_t>(n) * sizeof(float));
            return;
        }
        case T::FillBuffer: {
            auto& d = static_cast<ar::FillBufferCommand&>(c);
            float* v = mem_.at(d.PreviousMixBufferVolume.Data, static_cast<size_t>(std::max(d.Length, 0)));
            for (int32_t k = 0; k < d.Length; k++) v[k] = d.Value;
            return;
        }
        case T::Delay: {
            auto& d = static_cast<ar::DelayCommand&>(c);
            const ar::DelayParameter p = d.Parameter();
            const DelayParams mp = to_params(p);
            DelayEffect& fx = effect(delays_, d.State.Data, d.IsEffectEnabled, p.status, p.channel_count, [&](DelayEffect& e) { e.reset(mp); },
                                     [&](DelayEffect& e) { e.update(mp); });
            run_effect(list, base, d.IsEffectEnabled && DelayEffect::valid_channels(p.channel_count), p.channel_count, d.InputBufferIndices,
                       d.OutputBufferIndices, [&](float* const* o, const float* const* i) { fx.process(mp, o, i, list.SampleCount); });
            return;
        }
        case T::Reverb: {
            auto& d = static_cast<ar::ReverbCommand&>(c);
            const ar::ReverbParameter p = d.Parameter();
            const ReverbParams mp = to_params(p);
            ReverbEffect& fx = effect(reverbs_, d.State.Data, d.IsEffectEnabled, p.status, p.channel_count,
                                      [&](ReverbEffect& e) { e.reset(mp, d.IsLongSizePreDelaySupported); }, [&](ReverbEffect& e) { e.update(mp); });
            run_effect(list, base, d.IsEffectEnabled && ReverbEffect::valid_channels(p.channel_count), p.channel_count, d.InputBufferIndices,
                       d.OutputBufferIndices, [&](float* const* o, const float* const* i) { fx.process(mp, o, i, list.SampleCount); });
            return;
        }
        case T::Reverb3d: {
            auto& d = static_cast<ar::Reverb3dCommand&>(c);
            const ar::Reverb3dParameter p = d.Parameter();
            const Reverb3dParams mp = to_params(p);
            Reverb3dEffect& fx = effect(reverbs3d_, d.State.Data, d.IsEffectEnabled, p.parameter_status, p.channel_count,
                                        [&](Reverb3dEffect& e) { e.reset(mp); }, [&](Reverb3dEffect& e) { e.update(mp); });
            run_effect(list, base, d.IsEffectEnabled && Reverb3dEffect::valid_channels(p.channel_count), p.channel_count, d.InputBufferIndices,
                       d.OutputBufferIndices, [&](float* const* o, const float* const* i) { fx.process(p.channel_count, o, i, list.SampleCount); });
            return;
        }
        case T::LimiterVersion1:
        case T::LimiterVersion2: {
            const bool v2 = c.GetCommandType() == T::LimiterVersion2;
            ar::LimiterParameter p;
            const void* key;
            bool enabled;
            const std::vector<uint16_t>* ins;
            const std::vector<uint16_t>* outs;
            ar::EffectResultState* result = nullptr;
            if (v2) {
                auto& d = static_cast<ar::LimiterCommandVersion2&>(c);
                p = d.Parameter(), key = d.State.Data, enabled = d.IsEffectEnabled, ins = &d.InputBufferIndices, outs = &d.OutputBufferIndices;
                if (!d.ResultState.IsEmpty()) result = &d.ResultState[0];
            } else {
                auto& d = static_cast<ar::LimiterCommandVersion1&>(c);
                p = d.Parameter(), key = d.State.Data, enabled = d.IsEffectEnabled, ins = &d.InputBufferIndices, outs = &d.OutputBufferIndices;
            }
            const LimiterParams mp = to_params(p);
            LimiterEffect& fx = effect(limiters_, key, enabled, p.status, p.channel_count, [&](LimiterEffect& e) { e.reset(mp); },
                                       [](LimiterEffect&) {});
            const bool on = enabled && LimiterEffect::valid_channels(p.channel_count);
            LimiterStats* stats = nullptr;
            if (on && result) {
                stats = reinterpret_cast<LimiterStats*>(mem_.at(result)->specific_data);
                if (p.statistics_reset) stats->reset();
            }
            run_effect(list, base, on, p.channel_count, *ins, *outs,
                       [&](float* const* o, const float* const* i) { fx.process(mp, o, i, list.SampleCount, stats); });
            return;
        }
        case T::Compressor: {
            auto& d = static_cast<ar::CompressorCommand&>(c);
            const ar::CompressorParameter p = d.Parameter();
            const CompressorParams mp = to_params(p);
            CompressorEffect& fx = effect(compressors_, d.State.Data, d.IsEffectEnabled, p.status, p.channel_count,
                                          [&](CompressorEffect& e) { e.reset(mp); }, [&](CompressorEffect& e) { e.update(mp); });
            const bool on = d.IsEffectEnabled && CompressorEffect::valid_channels(p.channel_count);
            CompressorStats* stats = nullptr;
            if (on && !d.ResultState.IsEmpty()) {
                stats = reinterpret_cast<CompressorStats*>(mem_.at(&d.ResultState[0])->specific_data);
                if (p.statistics_reset) stats->reset(p.channel_count);
            }
            run_effect(list, base, on, p.channel_count, d.InputBufferIndices, d.OutputBufferIndices,
                       [&](float* const* o, const float* const* i) { fx.process(mp, o, i, list.SampleCount, stats); });
            return;
        }
        case T::AuxiliaryBuffer: {
            auto& d = static_cast<ar::AuxiliaryBufferCommand&>(c);
            float* in = buf(list, base, static_cast<int32_t>(d.InputBufferIndex));
            float* out = buf(list, base, static_cast<int32_t>(d.OutputBufferIndex));
            RingInfo* send = mem_.at_addr<RingInfo>(d.BufferInfo.send_buffer_info);
            RingInfo* ret = mem_.at_addr<RingInfo>(d.BufferInfo.return_buffer_info);
            int32_t* send_ring = d.CountMax && d.OutputBuffer ? mem_.at_addr<int32_t>(d.OutputBuffer, d.CountMax) : nullptr;
            const int32_t* ret_ring = d.CountMax && d.InputBuffer ? reinterpret_cast<const int32_t*>(static_cast<uintptr_t>(d.InputBuffer)) : nullptr;
            aux_process(out, in, list.SampleCount, d.IsEffectEnabled, send, ret, send_ring, ret_ring, d.CountMax, d.WriteOffset, d.UpdateCount);
            return;
        }
        case T::CaptureBuffer: {
            auto& d = static_cast<ar::CaptureBufferCommand&>(c);
            float* in = buf(list, base, static_cast<int32_t>(d.InputBufferIndex));
            const RingInfo* cpu = reinterpret_cast<const RingInfo*>(static_cast<uintptr_t>(d.CpuBufferInfoAddress));
            // The server puts the DSP info block at the ring's start (both at the send address + 0x80): one copy over both.
            if (d.CountMax && d.OutputBuffer) {
                const uint64_t lo = std::min<uint64_t>(d.DspBufferInfoAddress, d.OutputBuffer);
                const uint64_t hi = std::max<uint64_t>(d.DspBufferInfoAddress + sizeof(RingInfo), d.OutputBuffer + uint64_t{d.CountMax} * 4);
                if (d.DspBufferInfoAddress < d.OutputBuffer + uint64_t{d.CountMax} * 4 && d.OutputBuffer < d.DspBufferInfoAddress + sizeof(RingInfo))
                    mem_.reserve(reinterpret_cast<void*>(static_cast<uintptr_t>(lo)), static_cast<size_t>(hi - lo));
            }
            RingInfo* dsp = mem_.at_addr<RingInfo>(d.DspBufferInfoAddress);
            int32_t* ring = d.CountMax && d.OutputBuffer ? mem_.at_addr<int32_t>(d.OutputBuffer, d.CountMax) : nullptr;
            capture_process(in, list.SampleCount, d.IsEffectEnabled, cpu, dsp, ring, d.CountMax, d.WriteOffset, d.UpdateCount);
            return;
        }
        case T::CircularBufferSink: {
            auto& d = static_cast<ar::CircularBufferSinkCommand&>(c);
            if (d.CircularBufferSize == 0) return;
            uint64_t offset = d.CurrentOffset;
            for (uint32_t k = 0; k < d.InputCount; k++) {
                const float* in = buf(list, base, d.Input[k]);
                int16_t* dst = mem_.at_addr<int16_t>(d.CircularBuffer + offset, list.SampleCount);
                for (uint32_t s = 0; s < list.SampleCount; s++) dst[s] = to_int16_sat(in[s]);
                offset += static_cast<uint64_t>(list.SampleCount) * 2;
                if (offset >= d.CircularBufferSize) offset = 0;
            }
            return;
        }
        default:
            // Performance markers, the device sink and the upsampler: bookkeeping and output, not DSP. Native mode lets the port run
            // them on the real buffers; shadow mode leaves them to the port's pass.
            if (!shadow) c.Process(list);
            return;
    }
}

}  // namespace nxrt::audio_native
