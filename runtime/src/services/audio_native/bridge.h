// SPDX-License-Identifier: GPL-3.0-or-later
// Step 1 of replacing the Ryujinx.Audio port with our own renderer: our own DSP (the other headers in this folder) runs the command list
// that the port's server still builds. Behind [audio] renderer (CONFIG_DEV.md):
//   ryujinx (default)  the port runs its own commands, as before;
//   native             our DSP runs the commands instead (since step 5 also the performance markers, the upsampler and the device
//                      sink, upsample.h);
//   shadow             both run every command: ours first, on private copies of everything it would change (mix buffers, voice and
//                      filter state, depop buffers, the game's aux/capture/sink memory), then the port's on the real data; after each
//                      command the two are compared and any difference is counted per command type and logged, and the copies are
//                      synced back to the real data so one difference doesn't hide the next. What the game hears is the port's.
// Voice, filter and depop state live where the port keeps them, so the port's server reads our results unchanged in native mode. Effect
// state is ours (keyed by the port's state address); a restart from the game ("invalid" status) rebuilds it.
#pragma once
#include <chrono>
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
#include "../audren/Dsp/Command/PerformanceCommand.h"
#include "../audren/Dsp/Command/UpsampleCommand.h"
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
#include "cmd.h"
#include "compressor.h"
#include "delay.h"
#include "dsp_switch.h"
#include "limiter.h"
#include "mix.h"
#include "reverb.h"
#include "reverb3d.h"
#include "upsample.h"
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

// ---- the port's command list -> our records ----
template <size_t N, class V>
inline void copy_indices(uint16_t (&dst)[N], const V& src) {
    for (size_t k = 0; k < N && k < src.size(); k++) dst[k] = static_cast<uint16_t>(src[k]);
}

inline void to_record(ar::ICommand& c, Record& r) {
    using T = ar::CommandType;
    r.node = c.GetNodeId();
    r.enabled = c.Enabled;
    r.port_type = static_cast<uint8_t>(c.GetCommandType());
    auto source_from = [](SourceCmd& s, const std::vector<ar::WaveBuffer>& wbs, ar::VoiceState* state, uint16_t out) {
        s.count = static_cast<uint32_t>(std::min<size_t>(kWaveBuffers, wbs.size()));
        for (uint32_t i = 0; i < kWaveBuffers; i++) s.wb[i] = i < s.count ? to_desc(wbs[i]) : WaveBufferDesc{};
        s.state = state;
        s.out = out;
    };
    switch (c.GetCommandType()) {
        case T::PcmInt16DataSourceVersion1: {
            auto& d = static_cast<ar::PcmInt16DataSourceCommandVersion1&>(c);
            SourceCmd s;
            s.p.rate = d.SampleRate, s.p.pitch = d.Pitch, s.p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            s.p.channel = static_cast<int32_t>(d.ChannelIndex), s.p.channels = static_cast<int32_t>(d.ChannelCount);
            s.p.format = SourceFormat::Pcm16;
            source_from(s, d.WaveBuffers, d.State.Data, d.OutputBufferIndex);
            r.cmd = s;
            return;
        }
        case T::PcmFloatDataSourceVersion1: {
            auto& d = static_cast<ar::PcmFloatDataSourceCommandVersion1&>(c);
            SourceCmd s;
            s.p.rate = d.SampleRate, s.p.pitch = d.Pitch, s.p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            s.p.channel = static_cast<int32_t>(d.ChannelIndex), s.p.channels = static_cast<int32_t>(d.ChannelCount);
            s.p.format = SourceFormat::Float;
            source_from(s, d.WaveBuffers, d.State.Data, d.OutputBufferIndex);
            r.cmd = s;
            return;
        }
        case T::AdpcmDataSourceVersion1: {
            auto& d = static_cast<ar::AdpcmDataSourceCommandVersion1&>(c);
            SourceCmd s;
            s.p.rate = d.SampleRate, s.p.pitch = d.Pitch, s.p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            s.p.format = SourceFormat::Adpcm;
            s.p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(d.AdpcmParameter));
            s.p.ncoefs = static_cast<size_t>(d.AdpcmParameterSize / 2);
            source_from(s, d.WaveBuffers, d.State.Data, d.OutputBufferIndex);
            r.cmd = s;
            return;
        }
        case T::PcmInt16DataSourceVersion2:
        case T::PcmFloatDataSourceVersion2:
        case T::AdpcmDataSourceVersion2: {
            auto& d = static_cast<ar::DataSourceVersion2Command&>(c);
            SourceCmd s;
            s.p.rate = d.SampleRate, s.p.pitch = d.Pitch, s.p.behaviour = static_cast<uint16_t>(d.DecodingBehaviour_);
            s.p.format = static_cast<SourceFormat>(d.SampleFormat_);
            s.p.quality = static_cast<SrcQuality>(d.SrcQuality);
            s.p.channel = static_cast<int32_t>(d.ChannelIndex), s.p.channels = static_cast<int32_t>(d.ChannelCount);
            s.p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(d.ExtraParameter));
            s.p.ncoefs = static_cast<size_t>(d.ExtraParameterSize / 2);
            source_from(s, d.WaveBuffers, d.State.Data, d.OutputBufferIndex);
            r.cmd = s;
            return;
        }
        case T::Volume: {
            auto& d = static_cast<ar::VolumeCommand&>(c);
            r.cmd = VolumeCmd{d.InputBufferIndex, d.OutputBufferIndex, 0.0f, d.Volume, false};
            return;
        }
        case T::VolumeRamp: {
            auto& d = static_cast<ar::VolumeRampCommand&>(c);
            r.cmd = VolumeCmd{d.InputBufferIndex, d.OutputBufferIndex, d.Volume0, d.Volume1, true};
            return;
        }
        case T::Mix: {
            auto& d = static_cast<ar::MixCommand&>(c);
            r.cmd = MixCmd{static_cast<int32_t>(d.InputBufferIndex), static_cast<int32_t>(d.OutputBufferIndex), d.Volume};
            return;
        }
        case T::MixRamp: {
            auto& d = static_cast<ar::MixRampCommand&>(c);
            r.cmd = MixRampCmd{static_cast<int32_t>(d.InputBufferIndex), static_cast<int32_t>(d.OutputBufferIndex), d.Volume0, d.Volume1, d.State.Data,
                               d.LastSampleIndex};
            return;
        }
        case T::MixRampGrouped: {
            auto& d = static_cast<ar::MixRampGroupedCommand&>(c);
            MixRampGroupedCmd g;
            g.count = std::min<uint32_t>(d.MixBufferCount, 24);
            copy_indices(g.in, d.InputBufferIndices);
            copy_indices(g.out, d.OutputBufferIndices);
            for (uint32_t k = 0; k < g.count; k++) g.v0[k] = d.Volume0[k], g.v1[k] = d.Volume1[k];
            g.state = d.State.Data;
            r.cmd = g;
            return;
        }
        case T::DepopPrepare: {
            auto& d = static_cast<ar::DepopPrepareCommand&>(c);
            DepopPrepareCmd g;
            g.count = std::min<uint32_t>(d.MixBufferCount, 24);
            copy_indices(g.out, d.OutputBufferIndices);
            g.state = d.State.Data;
            g.depop = d.DepopBuffer.Data;
            r.cmd = g;
            return;
        }
        case T::DepopForMixBuffers: {
            auto& d = static_cast<ar::DepopForMixBuffersCommand&>(c);
            r.cmd = DepopForMixCmd{d.MixBufferOffset, d.MixBufferCount, d.Decay, d.DepopBuffer.Data};
            return;
        }
        case T::DownMixSurroundToStereo: {
            auto& d = static_cast<ar::DownMixSurroundToStereoCommand&>(c);
            DownMixCmd g;
            copy_indices(g.in, d.InputBufferIndices);
            copy_indices(g.out, d.OutputBufferIndices);
            for (size_t k = 0; k < 4 && k < d.Coefficients.size(); k++) g.coefs[k] = d.Coefficients[k];
            r.cmd = g;
            return;
        }
        case T::BiquadFilter:
        case T::BiquadFilterFloatCoeff: {
            auto& d = static_cast<ar::BiquadFilterCommand&>(c);
            BiquadCmd g;
            g.in = d.InputBufferIndex, g.out = d.OutputBufferIndex, g.stages = 1;
            g.filter[0] = d.Filter();
            g.init[0] = d.NeedInitialization;
            g.state = d.BiquadFilterState.Data;
            r.cmd = g;
            return;
        }
        case T::MultiTapBiquadFilter:
        case T::MultiTapBiquadFilterFloatCoeff: {
            auto& d = static_cast<ar::MultiTapBiquadFilterCommand&>(c);
            if (d.Parameters.size() > 4) break;  // never built by the server (2 voice filters); left to the port
            BiquadCmd g;
            g.in = d.InputBufferIndex, g.out = d.OutputBufferIndex, g.stages = static_cast<uint32_t>(d.Parameters.size());
            for (uint32_t k = 0; k < g.stages; k++) g.filter[k] = d.Parameters[k], g.init[k] = !d.IsInitialized[k];
            g.state = d.BiquadFilterStates.Data;
            r.cmd = g;
            return;
        }
        case T::BiquadFilterAndMix:
        case T::BiquadFilterAndMixFloatCoeff: {
            auto& d = static_cast<ar::BiquadFilterAndMixCommand&>(c);
            BiquadMixCmd g;
            g.in = static_cast<int32_t>(d.InputBufferIndex), g.out = static_cast<int32_t>(d.OutputBufferIndex), g.taps = 1;
            g.filter[0] = d.Filter();
            g.state[0] = d.BiquadFilterState.Data, g.prev[0] = d.PreviousBiquadFilterState.Data;
            g.init[0] = d.NeedInitialization;
            g.first = d.IsFirstMixBuffer, g.ramp = d.HasVolumeRamp, g.v0 = d.Volume0, g.v1 = d.Volume1;
            g.voice = d.State.Data, g.last = d.LastSampleIndex;
            r.cmd = g;
            return;
        }
        case T::MultiTapBiquadFilterAndMix:
        case T::MultiTapBiquadFilterAndMixFloatCoef: {
            auto& d = static_cast<ar::MultiTapBiquadFilterAndMixCommand&>(c);
            BiquadMixCmd g;
            g.in = static_cast<int32_t>(d.InputBufferIndex), g.out = static_cast<int32_t>(d.OutputBufferIndex), g.taps = 2;
            g.filter[0] = d.Filter0(), g.filter[1] = d.Filter1();
            g.state[0] = d.BiquadFilterState0.Data, g.state[1] = d.BiquadFilterState1.Data;
            g.prev[0] = d.PreviousBiquadFilterState0.Data, g.prev[1] = d.PreviousBiquadFilterState1.Data;
            g.init[0] = d.NeedInitialization0, g.init[1] = d.NeedInitialization1;
            g.first = d.IsFirstMixBuffer, g.ramp = d.HasVolumeRamp, g.v0 = d.Volume0, g.v1 = d.Volume1;
            g.voice = d.State.Data, g.last = d.LastSampleIndex;
            r.cmd = g;
            return;
        }
        case T::ClearMixBuffer:
            r.cmd = ClearCmd{};
            return;
        case T::CopyMixBuffer: {
            auto& d = static_cast<ar::CopyMixBufferCommand&>(c);
            r.cmd = CopyCmd{static_cast<int32_t>(d.InputBufferIndex), static_cast<int32_t>(d.OutputBufferIndex)};
            return;
        }
        case T::FillBuffer: {
            auto& d = static_cast<ar::FillBufferCommand&>(c);
            r.cmd = FillCmd{d.PreviousMixBufferVolume.Data, d.Length, d.Value};
            return;
        }
        case T::Delay: {
            auto& d = static_cast<ar::DelayCommand&>(c);
            EffectCmd e;
            e.kind = FxKind::Delay, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.delay = d.Parameter();
            e.channels = e.delay.channel_count;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::Reverb: {
            auto& d = static_cast<ar::ReverbCommand&>(c);
            EffectCmd e;
            e.kind = FxKind::Reverb, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.reverb = d.Parameter();
            e.long_pre_delay = d.IsLongSizePreDelaySupported;
            e.channels = e.reverb.channel_count;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::Reverb3d: {
            auto& d = static_cast<ar::Reverb3dCommand&>(c);
            EffectCmd e;
            e.kind = FxKind::Reverb3d, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.reverb3d = d.Parameter();
            e.channels = e.reverb3d.channel_count;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::LimiterVersion1: {
            auto& d = static_cast<ar::LimiterCommandVersion1&>(c);
            EffectCmd e;
            e.kind = FxKind::LimiterV1, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.limiter = d.Parameter();
            e.channels = e.limiter.channel_count;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::LimiterVersion2: {
            auto& d = static_cast<ar::LimiterCommandVersion2&>(c);
            EffectCmd e;
            e.kind = FxKind::LimiterV2, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.limiter = d.Parameter();
            e.channels = e.limiter.channel_count;
            e.result = d.ResultState.IsEmpty() ? nullptr : d.ResultState.Data;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::Compressor: {
            auto& d = static_cast<ar::CompressorCommand&>(c);
            EffectCmd e;
            e.kind = FxKind::Compressor, e.key = d.State.Data, e.enabled = d.IsEffectEnabled, e.compressor = d.Parameter();
            e.channels = e.compressor.channel_count;
            e.result = d.ResultState.IsEmpty() ? nullptr : d.ResultState.Data;
            copy_indices(e.in, d.InputBufferIndices), copy_indices(e.out, d.OutputBufferIndices);
            r.cmd = e;
            return;
        }
        case T::AuxiliaryBuffer: {
            auto& d = static_cast<ar::AuxiliaryBufferCommand&>(c);
            AuxCmd a;
            a.in = static_cast<int32_t>(d.InputBufferIndex), a.out = static_cast<int32_t>(d.OutputBufferIndex);
            a.info = d.BufferInfo, a.ret_ring = d.InputBuffer, a.send_ring = d.OutputBuffer;
            a.size = d.CountMax, a.update = d.UpdateCount, a.offset = d.WriteOffset, a.enabled = d.IsEffectEnabled;
            r.cmd = a;
            return;
        }
        case T::CaptureBuffer: {
            auto& d = static_cast<ar::CaptureBufferCommand&>(c);
            CaptureCmd a;
            a.in = static_cast<int32_t>(d.InputBufferIndex);
            a.cpu_info = d.CpuBufferInfoAddress, a.dsp_info = d.DspBufferInfoAddress, a.ring = d.OutputBuffer;
            a.size = d.CountMax, a.update = d.UpdateCount, a.offset = d.WriteOffset, a.enabled = d.IsEffectEnabled;
            r.cmd = a;
            return;
        }
        case T::CircularBufferSink: {
            auto& d = static_cast<ar::CircularBufferSinkCommand&>(c);
            CircularSinkCmd a;
            a.count = std::min<uint32_t>(d.InputCount, 6);
            copy_indices(a.in, d.Input);
            a.buffer = d.CircularBuffer, a.size = d.CircularBufferSize, a.offset = d.CurrentOffset;
            r.cmd = a;
            return;
        }
        case T::Upsample: {
            auto& d = static_cast<ar::UpsampleCommand&>(c);
            UpsampleCmd a;
            a.info = d.UpsamplerInfo_, a.buffer_count = d.BufferCount, a.in_samples = d.InputSampleCount;
            if (a.info != nullptr) {
                a.count = std::min<uint32_t>(static_cast<uint32_t>(a.info->InputBufferIndices.size()), 6);
                for (uint32_t i = 0; i < a.count; i++) a.in[i] = a.info->InputBufferIndices[i];
            }
            r.cmd = a;
            return;
        }
        case T::DeviceSink: {
            auto& d = static_cast<ar::DeviceSinkCommand&>(c);
            DeviceSinkCmd a;
            a.buffers = d.Buffers.Data, a.buffers_len = d.Buffers.Length;
            a.count = std::min<uint32_t>(d.InputCount, 6);
            for (uint32_t i = 0; i < a.count; i++) a.in[i] = d.InputBufferIndices[i];
            r.cmd = a;
            return;
        }
        case T::Performance: {
            auto& d = static_cast<ar::PerformanceCommand&>(c);
            PerfCmd a;
            a.base = d.PerformanceEntryAddresses_.BaseMemory.Data;
            a.start = d.PerformanceEntryAddresses_.StartTimeOffset, a.entries = d.PerformanceEntryAddresses_.EntryCountOffset;
            a.time = d.PerformanceEntryAddresses_.ProcessingTimeOffset;
            a.kind = d.PerformanceType == ar::PerformanceCommand::Type::Start ? 1 : d.PerformanceType == ar::PerformanceCommand::Type::End ? 2 : 0;
            r.cmd = a;
            return;
        }
        default:
            break;
    }
    r.cmd = PortCmd{&c};
}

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
            to_record(*cmd, rec_);
            if (!shadow) {
                execute(rec_, list, list.Buffers.Data);
                continue;
            }
            execute(rec_, list, mix_.data());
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

    // Time spent per command type ([audio] profile, dsp_switch.cpp), in host nanoseconds.
    struct Profile {
        uint64_t frames = 0;
        uint64_t ns[64] = {}, count[64] = {};
        // Commands whose mix-buffer inputs were all zero before they ran, and whose outputs were all zero after (types with
        // inputs / outputs only): how much work a skip for silence could save.
        uint64_t silent_in[64] = {}, silent_out[64] = {}, has_in[64] = {}, has_out[64] = {};
        // The Reverb3d effects seen (latest settings each), for process_fast()'s block lengths.
        struct Reverb3dSeen {
            const void* key = nullptr;
            uint16_t channels = 0;
            uint32_t rate = 0, min_tap = 0, max_tap = 0, reflection_tap = 0, line_max = 0;
            uint64_t runs = 0;
        };
        Reverb3dSeen r3[4];
        uint32_t r3_count = 0;
    };

    // Run a frame our generator built (native only: there is no port list to compare with). With `prof`, each record is timed.
    void run_records(ar::CommandList& list, const std::vector<Record>& records, Profile* prof = nullptr) {
        mem_.set_shadow(false);
        stats_.frames++;
        if (prof) prof->frames++;
        for (const Record& r : records) {
            if (!r.enabled) continue;
            stats_.commands++;
            if (!prof) {
                execute(r, list, list.Buffers.Data);
                continue;
            }
            const BufRefs refs = buf_refs(r.cmd);
            const uint8_t t = r.port_type & 63;
            if (refs.nin) {
                prof->has_in[t]++;
                prof->silent_in[t] += all_zero(list, list.Buffers.Data, refs.in, refs.nin);
            }
            prof_ = prof;
            const auto t0 = std::chrono::steady_clock::now();
            execute(r, list, list.Buffers.Data);
            const auto dt = std::chrono::steady_clock::now() - t0;
            prof_ = nullptr;
            prof->ns[t] += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(dt).count());
            prof->count[t]++;
            if (refs.nout) {
                prof->has_out[t]++;
                prof->silent_out[t] += all_zero(list, list.Buffers.Data, refs.out, refs.nout);
            }
        }
        if (stats_.frames % 200 == 0) {
            sweep(delays_), sweep(reverbs_), sweep(reverbs3d_), sweep(limiters_), sweep(compressors_);
        }
    }

    const Stats& stats() const { return stats_; }

  private:
    // [audio] profile: the mix buffers a record reads and writes (types that name them).
    struct BufRefs {
        int32_t in[24], out[24];
        int nin = 0, nout = 0;
        void add_in(int32_t i) { if (nin < 24) in[nin++] = i; }
        void add_out(int32_t o) { if (nout < 24) out[nout++] = o; }
    };
    static BufRefs buf_refs(const Cmd& cmd) {
        BufRefs b;
        if (auto* c = std::get_if<SourceCmd>(&cmd)) b.add_out(c->out);
        else if (auto* c = std::get_if<VolumeCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<MixCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<MixRampCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<MixRampGroupedCmd>(&cmd))
            for (uint32_t k = 0; k < c->count && k < 24; k++) b.add_in(c->in[k]), b.add_out(c->out[k]);
        else if (auto* c = std::get_if<DownMixCmd>(&cmd))
            for (int k = 0; k < 6; k++) b.add_in(c->in[k]), b.add_out(c->out[k]);
        else if (auto* c = std::get_if<BiquadCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<BiquadMixCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<CopyCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<EffectCmd>(&cmd))
            for (uint16_t k = 0; k < c->channels && k < 6; k++) b.add_in(c->in[k]), b.add_out(c->out[k]);
        else if (auto* c = std::get_if<AuxCmd>(&cmd)) b.add_in(c->in), b.add_out(c->out);
        else if (auto* c = std::get_if<CircularSinkCmd>(&cmd))
            for (uint32_t k = 0; k < c->count && k < 6; k++) b.add_in(c->in[k]);
        return b;
    }
    bool all_zero(ar::CommandList& list, float* base, const int32_t* idx, int count) {
        for (int k = 0; k < count; k++) {
            const float* p = buf(list, base, idx[k]);
            if (!p) continue;
            for (uint32_t s = 0; s < list.SampleCount; s++)
                if (p[s] != 0.0f) return false;
        }
        return true;
    }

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

    void source(ar::CommandList& list, float* base, const SourceCmd& c) {
        ar::VoiceState* v = mem_.at(c.state);
        if (!v) return;
        SourceState st = from_port(*v);
        float* out = buf(list, base, c.out);
        if (!out) return;
        render_source(out, static_cast<int32_t>(list.SampleCount), list.SampleRate, c.p, c.wb, st);
        to_port(st, *v);
    }

    // An effect over its channel buffers, or (off, or a channel count it doesn't take) a copy of each input to its output.
    template <class F>
    void run_effect(ar::CommandList& list, float* base, bool on, uint16_t channels, const uint16_t* ins, const uint16_t* outs, F&& f) {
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

    void note_reverb3d(const void* key, const ar::Reverb3dParameter& p, const Reverb3dEffect& fx) {
        Profile::Reverb3dSeen* e = nullptr;
        for (uint32_t k = 0; k < prof_->r3_count; k++)
            if (prof_->r3[k].key == key) e = &prof_->r3[k];
        if (!e && prof_->r3_count < 4) e = &prof_->r3[prof_->r3_count++];
        if (!e) return;
        e->key = key;
        e->channels = p.channel_count;
        e->rate = p.sample_rate;
        e->min_tap = fx.min_early_tap();
        e->max_tap = fx.max_early_tap();
        e->reflection_tap = fx.reflection_tap();
        e->line_max = fx.pre_delay_max();
        e->runs++;
    }

    void execute(const Record& r, ar::CommandList& list, float* base);
    void effect_cmd(const EffectCmd& c, ar::CommandList& list, float* base);

    Profile* prof_ = nullptr;  // while run_records() runs a record with [audio] profile on
    Memory mem_;
    Record rec_;
    std::vector<float> mix_;
    std::vector<int16_t> sink_scratch_;                                   // the device sink's interleaved samples, kept between frames
    static inline const float silence_[ar::Constants::TargetSampleCount] = {};  // a sink input past the buffers reads silence
    std::unordered_map<const void*, Slot<DelayEffect>> delays_;
    std::unordered_map<const void*, Slot<ReverbEffect>> reverbs_;
    std::unordered_map<const void*, Slot<Reverb3dEffect>> reverbs3d_;
    std::unordered_map<const void*, Slot<LimiterEffect>> limiters_;
    std::unordered_map<const void*, Slot<CompressorEffect>> compressors_;
    Stats stats_;
};

}  // namespace nxrt::audio_native

namespace nxrt::audio_native {

inline void NativeDsp::execute(const Record& r, ar::CommandList& list, float* base) {
    const int32_t n = static_cast<int32_t>(list.SampleCount);
    const Cmd& cmd = r.cmd;
    if (auto* c = std::get_if<SourceCmd>(&cmd)) {
        source(list, base, *c);
    } else if (auto* c = std::get_if<VolumeCmd>(&cmd)) {
        float* b = buf(list, base, c->out);
        if (!b) return;
        if (c->ramp) apply_volume_ramp(b, buf(list, base, c->in), c->v0, c->v1, n);
        else apply_volume(b, buf(list, base, c->in), c->v1, n);
    } else if (auto* c = std::get_if<MixCmd>(&cmd)) {
        float* o = buf(list, base, c->out);
        const float* i = buf(list, base, c->in);
        if (o && i) mix_into(o, i, c->volume, n);
    } else if (auto* c = std::get_if<MixRampCmd>(&cmd)) {
        float* o = buf(list, base, c->out);
        const float* i = buf(list, base, c->in);
        if (o && i && c->state) mem_.at(c->state)->last_samples[c->last] = mix_ramp_into(o, i, c->v0, c->v1, n);
    } else if (auto* c = std::get_if<MixRampGroupedCmd>(&cmd)) {
        ar::VoiceState* v = mem_.at(c->state);
        if (!v) return;
        for (uint32_t k = 0; k < c->count; k++) {
            float* o = buf(list, base, c->out[k]);
            const float* i = buf(list, base, c->in[k]);
            const float v0 = c->v0[k], v1 = c->v1[k];
            v->last_samples[k] = (v0 != 0 || v1 != 0) && o && i ? mix_ramp_into(o, i, v0, v1, n) : 0.0f;
        }
    } else if (auto* c = std::get_if<DepopPrepareCmd>(&cmd)) {
        ar::VoiceState* v = mem_.at(c->state);
        if (!v || !c->depop) return;
        for (uint32_t k = 0; k < c->count; k++) {
            if (v->last_samples[k] != 0) {
                *mem_.at(c->depop + c->out[k]) += v->last_samples[k];
                v->last_samples[k] = 0;
            }
        }
    } else if (auto* c = std::get_if<DepopForMixCmd>(&cmd)) {
        if (!c->depop) return;
        const uint32_t end = std::min(c->offset + c->count, list.BufferCount);
        for (uint32_t k = c->offset; k < end; k++) {
            float* depop = mem_.at(c->depop + k);
            if (*depop != 0) *depop = depop_fade(buf(list, base, static_cast<int32_t>(k)), *depop, c->decay, n);
        }
    } else if (auto* c = std::get_if<DownMixCmd>(&cmd)) {
        float* in[6];
        float* out[6];
        for (int k = 0; k < 6; k++) {
            in[k] = buf(list, base, c->in[k]);
            out[k] = buf(list, base, c->out[k]);
        }
        for (int k = 0; k < 6; k++)
            if (!in[k] || !out[k]) return;
        downmix_to_stereo(in, out, c->coefs, n);
    } else if (auto* c = std::get_if<BiquadCmd>(&cmd)) {
        ar::BiquadFilterState* s = mem_.at(c->state, c->stages);
        if (!s) return;
        for (uint32_t k = 0; k < c->stages; k++)
            if (c->init[k]) s[k] = ar::BiquadFilterState{};
        float* o = buf(list, base, c->out);
        const float* i = buf(list, base, c->in);
        if (!o || !i) return;
        if (c->stages == 1) {
            biquad_tdf2(to_biquad(c->filter[0]), *as_ours(s), o, i, n);
        } else {
            // The port's filter state is 8 floats, ours 4: copy each stage in and out.
            Biquad q[4];
            BiquadState st[4];
            for (uint32_t k = 0; k < c->stages; k++) q[k] = to_biquad(c->filter[k]), st[k] = *as_ours(&s[k]);
            biquad_df1_stages(q, st, static_cast<int32_t>(c->stages), o, i, n);
            for (uint32_t k = 0; k < c->stages; k++) *as_ours(&s[k]) = st[k];
        }
    } else if (auto* c = std::get_if<BiquadMixCmd>(&cmd)) {
        ar::VoiceState* v = mem_.at(c->voice);  // first: the voice's filter states can live inside it
        ar::BiquadFilterState* s[2] = {};
        ar::BiquadFilterState* prev[2] = {};
        for (uint32_t k = 0; k < c->taps; k++) {
            s[k] = mem_.at(c->state[k]);
            prev[k] = mem_.at(c->prev[k]);
            if (!s[k] || !prev[k]) return;
        }
        for (uint32_t k = 0; k < c->taps; k++) {
            if (c->init[k]) *s[k] = ar::BiquadFilterState{};
            else if (c->first) *prev[k] = *s[k];
            else *s[k] = *prev[k];
        }
        float* o = buf(list, base, c->out);
        const float* i = buf(list, base, c->in);
        if (!o || !i) return;
        Biquad q[2];
        BiquadState st[2];
        for (uint32_t k = 0; k < c->taps; k++) q[k] = to_biquad(c->filter[k]), st[k] = *as_ours(s[k]);
        const int32_t taps = static_cast<int32_t>(c->taps);
        if (c->ramp) {
            const float step = (c->v1 - c->v0) / static_cast<float>(n);
            const float last = biquad_mix_ramp(q, st, taps, o, i, c->v0, step, n);
            if (v) v->last_samples[c->last] = last;
        } else {
            biquad_mix(q, st, taps, o, i, c->v1, n);
        }
        for (uint32_t k = 0; k < c->taps; k++) *as_ours(s[k]) = st[k];
    } else if (std::holds_alternative<ClearCmd>(cmd)) {
        std::memset(base, 0, static_cast<size_t>(list.BufferCount) * list.SampleCount * sizeof(float));
    } else if (auto* c = std::get_if<CopyCmd>(&cmd)) {
        float* o = buf(list, base, c->out);
        const float* i = buf(list, base, c->in);
        if (o && i) std::memcpy(o, i, static_cast<size_t>(n) * sizeof(float));
    } else if (auto* c = std::get_if<FillCmd>(&cmd)) {
        float* v = mem_.at(c->dst, static_cast<size_t>(std::max(c->length, 0)));
        for (int32_t k = 0; v && k < c->length; k++) v[k] = c->value;
    } else if (auto* c = std::get_if<EffectCmd>(&cmd)) {
        effect_cmd(*c, list, base);
    } else if (auto* c = std::get_if<AuxCmd>(&cmd)) {
        float* in = buf(list, base, c->in);
        float* out = buf(list, base, c->out);
        RingInfo* send = mem_.at_addr<RingInfo>(c->info.send_buffer_info);
        RingInfo* ret = mem_.at_addr<RingInfo>(c->info.return_buffer_info);
        int32_t* send_ring = c->size && c->send_ring ? mem_.at_addr<int32_t>(c->send_ring, c->size) : nullptr;
        const int32_t* ret_ring = c->size && c->ret_ring ? reinterpret_cast<const int32_t*>(static_cast<uintptr_t>(c->ret_ring)) : nullptr;
        aux_process(out, in, list.SampleCount, c->enabled, send, ret, send_ring, ret_ring, c->size, c->offset, c->update);
    } else if (auto* c = std::get_if<CaptureCmd>(&cmd)) {
        float* in = buf(list, base, c->in);
        const RingInfo* cpu = reinterpret_cast<const RingInfo*>(static_cast<uintptr_t>(c->cpu_info));
        // The server puts the DSP info block at the ring's start (both at the send address + 0x80): one copy over both.
        if (c->size && c->ring) {
            const uint64_t lo = std::min<uint64_t>(c->dsp_info, c->ring);
            const uint64_t hi = std::max<uint64_t>(c->dsp_info + sizeof(RingInfo), c->ring + uint64_t{c->size} * 4);
            if (c->dsp_info < c->ring + uint64_t{c->size} * 4 && c->ring < c->dsp_info + sizeof(RingInfo))
                mem_.reserve(reinterpret_cast<void*>(static_cast<uintptr_t>(lo)), static_cast<size_t>(hi - lo));
        }
        RingInfo* dsp = mem_.at_addr<RingInfo>(c->dsp_info);
        int32_t* ring = c->size && c->ring ? mem_.at_addr<int32_t>(c->ring, c->size) : nullptr;
        capture_process(in, list.SampleCount, c->enabled, cpu, dsp, ring, c->size, c->offset, c->update);
    } else if (auto* c = std::get_if<CircularSinkCmd>(&cmd)) {
        if (c->size == 0) return;
        uint64_t offset = c->offset;
        for (uint32_t k = 0; k < c->count; k++) {
            const float* in = buf(list, base, c->in[k]);
            int16_t* dst = mem_.at_addr<int16_t>(c->buffer + offset, list.SampleCount);
            for (uint32_t s = 0; in && s < list.SampleCount; s++) dst[s] = to_int16_sat(in[s]);
            offset += static_cast<uint64_t>(list.SampleCount) * 2;
            if (offset >= c->size) offset = 0;
        }
    } else if (auto* c = std::get_if<UpsampleCmd>(&cmd)) {
        // Output and bookkeeping (upsample.h): in shadow mode the port's pass runs them (they advance state and feed the device once).
        if (mem_.shadow() || c->info == nullptr) return;
        ar::UpsamplerInfo& info = *c->info;
        const uint32_t channels = std::min(c->buffer_count, info.SourceSampleCount);
        for (uint32_t i = 0; i < channels && i < info.InputBufferIndices.size() && i < info.BufferStates.size(); i++) {
            const uint32_t idx = info.InputBufferIndices[i];
            const float* in = buf(list, base, static_cast<int32_t>(idx));
            const size_t at = static_cast<size_t>(idx) * info.SampleCount;
            if (in == nullptr || at + info.SampleCount > info.OutputBuffer.Length) continue;
            upsample(info.OutputBuffer.Data + at, in, static_cast<int>(info.SampleCount), static_cast<int>(c->in_samples), info.BufferStates[i]);
        }
    } else if (auto* c = std::get_if<DeviceSinkCmd>(&cmd)) {
        if (mem_.shadow() || list.OutputDevice == nullptr) return;
        constexpr uint32_t kSamples = ar::Constants::TargetSampleCount;  // 48 kHz frames (the upsampler's output when there is one)
        const float* inputs[6] = {};
        for (uint32_t i = 0; i < c->count; i++) {
            const size_t at = static_cast<size_t>(c->in[i]) * kSamples;
            inputs[i] = at + kSamples <= c->buffers_len ? c->buffers + at : silence_;
        }
        device_sink(*list.OutputDevice, inputs, c->count, kSamples, sink_scratch_);
    } else if (auto* c = std::get_if<PerfCmd>(&cmd)) {
        if (mem_.shadow() || c->base == nullptr) return;
        const int32_t us = static_cast<int32_t>(list.GetTimeElapsedSinceDspStartedProcessing() / 1000);
        if (c->kind == 1) {
            c->base[c->start / 4] = us;
        } else if (c->kind == 2) {
            c->base[c->time / 4] = us - c->base[c->start / 4];
            c->base[c->entries / 4]++;
        }
    } else if (auto* c = std::get_if<PortCmd>(&cmd)) {
        if (!mem_.shadow()) c->cmd->Process(list);
    }
}

inline void NativeDsp::effect_cmd(const EffectCmd& c, ar::CommandList& list, float* base) {
    const uint32_t n = list.SampleCount;
    switch (c.kind) {
        case FxKind::Delay: {
            const ar::DelayParameter& p = c.delay;
            const DelayParams mp = to_params(p);
            DelayEffect& fx = effect(delays_, c.key, c.enabled, p.status, p.channel_count, [&](DelayEffect& e) { e.reset(mp); },
                                     [&](DelayEffect& e) { e.update(mp); });
            run_effect(list, base, c.enabled && DelayEffect::valid_channels(p.channel_count), p.channel_count, c.in, c.out,
                       [&](float* const* o, const float* const* i) {
                           if (fast_dsp())
                               fx.process_fast(mp, o, i, n);  // same bits ([audio] fast_dsp)
                           else
                               fx.process(mp, o, i, n);
                       });
            return;
        }
        case FxKind::Reverb: {
            const ar::ReverbParameter& p = c.reverb;
            const ReverbParams mp = to_params(p);
            ReverbEffect& fx = effect(reverbs_, c.key, c.enabled, p.status, p.channel_count, [&](ReverbEffect& e) { e.reset(mp, c.long_pre_delay); },
                                      [&](ReverbEffect& e) { e.update(mp); });
            run_effect(list, base, c.enabled && ReverbEffect::valid_channels(p.channel_count), p.channel_count, c.in, c.out,
                       [&](float* const* o, const float* const* i) { fx.process(mp, o, i, n); });
            return;
        }
        case FxKind::Reverb3d: {
            const ar::Reverb3dParameter& p = c.reverb3d;
            const Reverb3dParams mp = to_params(p);
            Reverb3dEffect& fx = effect(reverbs3d_, c.key, c.enabled, p.parameter_status, p.channel_count, [&](Reverb3dEffect& e) { e.reset(mp); },
                                        [&](Reverb3dEffect& e) { e.update(mp); });
            run_effect(list, base, c.enabled && Reverb3dEffect::valid_channels(p.channel_count), p.channel_count, c.in, c.out,
                       [&](float* const* o, const float* const* i) {
                           if (prof_) note_reverb3d(c.key, p, fx);
                           if (fast_dsp())
                               fx.process_fast(p.channel_count, o, i, n);  // same bits ([audio] fast_dsp)
                           else
                               fx.process(p.channel_count, o, i, n);
                       });
            return;
        }
        case FxKind::LimiterV1:
        case FxKind::LimiterV2: {
            const ar::LimiterParameter& p = c.limiter;
            const LimiterParams mp = to_params(p);
            LimiterEffect& fx = effect(limiters_, c.key, c.enabled, p.status, p.channel_count, [&](LimiterEffect& e) { e.reset(mp); },
                                       [](LimiterEffect&) {});
            const bool on = c.enabled && LimiterEffect::valid_channels(p.channel_count);
            LimiterStats* stats = nullptr;
            if (on && c.result) {
                stats = reinterpret_cast<LimiterStats*>(mem_.at(c.result)->specific_data);
                if (p.statistics_reset) stats->reset();
            }
            run_effect(list, base, on, p.channel_count, c.in, c.out, [&](float* const* o, const float* const* i) { fx.process(mp, o, i, n, stats); });
            return;
        }
        case FxKind::Compressor: {
            const ar::CompressorParameter& p = c.compressor;
            const CompressorParams mp = to_params(p);
            CompressorEffect& fx = effect(compressors_, c.key, c.enabled, p.status, p.channel_count, [&](CompressorEffect& e) { e.reset(mp); },
                                          [&](CompressorEffect& e) { e.update(mp); });
            const bool on = c.enabled && CompressorEffect::valid_channels(p.channel_count);
            CompressorStats* stats = nullptr;
            if (on && c.result) {
                stats = reinterpret_cast<CompressorStats*>(mem_.at(c.result)->specific_data);
                if (p.statistics_reset) stats->reset(p.channel_count);
            }
            run_effect(list, base, on, p.channel_count, c.in, c.out, [&](float* const* o, const float* const* i) { fx.process(mp, o, i, n, stats); });
            return;
        }
    }
}

}  // namespace nxrt::audio_native
