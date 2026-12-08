// SPDX-License-Identifier: GPL-3.0-or-later
// The Ryujinx.Audio port's command lists on our DSP: each port command becomes one of our records (cmd.h) and our DSP (bridge.h) runs it,
// or, with `shadow`, runs it on private copies and compares the result with the port's own command's. For the DSP-level tests
// (tests/test_audio_native_*.cpp), which check our DSP command by command against the port's. The renderer itself does not use this:
// [audio] renderer = native runs our own session (session.h), ryujinx the port as it is.
// The port's command fields follow Ryujinx.Audio (Ryujinx, MIT).
#pragma once
#include <algorithm>
#include <variant>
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
#include "../audren/Server/Upsampler/UpsamplerInfo.h"
#include "bridge.h"

namespace nxrt::audio_native {

// The port's upsampler history has our layout.
static_assert(sizeof(ar::UpsamplerBufferState) == sizeof(UpsamplerChannelState));
static_assert(offsetof(ar::UpsamplerBufferState, Phase) == offsetof(UpsamplerChannelState, Phase));
inline UpsamplerChannelState* as_ours(ar::UpsamplerBufferState* s) { return reinterpret_cast<UpsamplerChannelState*>(s); }

// The port's command -> our record.
template <size_t N, class V>
inline void copy_indices(uint16_t (&dst)[N], const V& src) {
    for (size_t k = 0; k < N && k < src.size(); k++) dst[k] = static_cast<uint16_t>(src[k]);
}

inline void to_record(ar::ICommand& c, Record& r) {
    using T = ar::CommandType;
    static_assert(static_cast<int>(T::FillBuffer) == static_cast<int>(CommandType::FillBuffer));
    r.node = c.GetNodeId();
    r.enabled = c.Enabled;
    r.port_type = static_cast<uint8_t>(c.GetCommandType());
    r.estimate = c.GetEstimatedProcessingTime();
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
            a.buffer_count = d.BufferCount, a.in_samples = d.InputSampleCount;
            if (ar::UpsamplerInfo* info = d.UpsamplerInfo_) {
                a.out = info->OutputBuffer.Data, a.out_len = info->OutputBuffer.Length, a.out_samples = info->SampleCount;
                a.source_count = info->SourceSampleCount;
                a.indices = info->InputBufferIndices.data(), a.indices_len = info->InputBufferIndices.size();
                a.states = as_ours(info->BufferStates.data()), a.states_len = info->BufferStates.size();
                a.count = std::min<uint32_t>(static_cast<uint32_t>(info->InputBufferIndices.size()), 6);
                for (uint32_t i = 0; i < a.count; i++) a.in[i] = info->InputBufferIndices[i];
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

inline void NativeDsp::run(ar::CommandList& port, bool shadow) {
FrameBuffers list;
list.Buffers = port.Buffers, list.SampleCount = port.SampleCount, list.SampleRate = port.SampleRate, list.BufferCount = port.BufferCount;
list.OutputDevice = port.OutputDevice, list.StartTime = dsp_now_ns();
    mem_.set_shadow(shadow);
    stats_.frames++;
    bool frame_differs = false;
    if (shadow) mix_.assign(list.Buffers.Data, list.Buffers.Data + list.Buffers.Length);
    for (auto& cmd : port.Commands) {
        if (!cmd->Enabled) continue;
        stats_.commands++;
        to_record(*cmd, rec_);
        if (std::holds_alternative<PortCmd>(rec_.cmd)) {  // a command we have no record for: the port's own
            if (!shadow) cmd->Process(port);
            continue;
        }
        if (!shadow) {
            execute(rec_, list, list.Buffers.Data);
            continue;
        }
        execute(rec_, list, mix_.data());
        cmd->Process(port);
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


}  // namespace nxrt::audio_native
