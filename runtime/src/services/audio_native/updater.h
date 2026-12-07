// SPDX-License-Identifier: GPL-3.0-or-later
// Step 2c of replacing the Ryujinx.Audio port: our own reader for the game's renderer updates (RequestUpdate). It reads the input
// buffer into the server's state and writes the reply the game reads back, in the same order and with the same results as the port's
// StateUpdater. The state is still the port's objects (voices, mixes, effects, splitters, sinks, memory pools); a later step replaces
// those with our own types once nothing of the port reads them.
//
// The rules here (validity checks, the play-state machine, wave-buffer attachment, effect resets, mix sorting, error reporting) follow
// Ryujinx.Audio's StateUpdater and the server objects' Update methods (Ryujinx, MIT). Our code; checked against the port in
// tests/test_audio_native_server.cpp and, in play, by [audio] updater = shadow (update_hook.h).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

#include "../audren/Server/StateUpdater.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

// Memory pools: which guest ranges the renderer may read. The DSP shares the host's address space, so mapping is the identity.
class Pools {
  public:
    Pools(ar::Span<ar::MemoryPoolInfo> pools, bool force_map) : pools_(pools), force_(force_map) {}

    // A pool's attach/detach request. Returns false for a malformed request (the update then fails).
    enum class Result { Ok, Bad, MapError, UnmapError };
    Result update(ar::MemoryPoolInfo& pool, const ar::MemoryPoolInParameter& in, ar::MemoryPoolOutStatus& out) const {
        constexpr uint64_t kPage = 0x1000;
        if (in.state != ar::MemoryPoolUserState::RequestAttach && in.state != ar::MemoryPoolUserState::RequestDetach) return Result::Ok;
        if (in.cpu_address == 0 || in.cpu_address % kPage != 0 || in.size == 0 || in.size % kPage != 0) return Result::Bad;
        if (in.state == ar::MemoryPoolUserState::RequestAttach) {
            pool.SetCpuAddress(in.cpu_address, in.size);
            pool.DspAddress = in.cpu_address;  // identity map (never 0 here: the address was checked above)
            out.state = ar::MemoryPoolUserState::Attached;
        } else {
            if (pool.CpuAddress != in.cpu_address || pool.Size != in.size) return Result::Bad;
            if (pool.IsUsed) {
                std::fprintf(stderr, "Unmap of memory pool (address: 0x%llx, size 0x%llx) failed!\n",
                             static_cast<unsigned long long>(pool.CpuAddress), static_cast<unsigned long long>(pool.Size));
                return Result::UnmapError;
            }
            pool.SetCpuAddress(0, 0);
            pool.DspAddress = 0;
            out.state = ar::MemoryPoolUserState::Detached;
        }
        return Result::Ok;
    }

    // Point `a` at [cpu, cpu + size). Succeeds when a pool holds the range; otherwise the error names the address and the attach still
    // counts as done when forced mapping is on.
    bool attach(ar::BehaviourParameter::ErrorInfo& err, ar::AddressInfo& a, uint64_t cpu, uint64_t size) const {
        err = ar::BehaviourParameter::ErrorInfo{};
        a.Setup(cpu, size);
        if (assign(a)) return true;
        err.error_code = ar::ResultCode::InvalidAddressInfo;
        err.extra_error_info = a.CpuAddress;
        return force_;
    }
    // Releasing a buffer has nothing to undo with identity mapping.
    void release(ar::AddressInfo&) const {}

    ar::Span<ar::MemoryPoolInfo> pools() const { return pools_; }
    bool force_map() const { return force_; }

  private:
    bool assign(ar::AddressInfo& a) const {
        if (a.CpuAddress == 0) return false;
        for (size_t i = 0; i < pools_.Length; i++)
            if (pools_.Data[i].Contains(a.CpuAddress, a.Size)) {
                a.SetupMemoryPool(pools_.Slice(i, 1));
                return true;
            }
        if (force_) a.ForceMappedDspAddress = a.CpuAddress;
        else a.SetupMemoryPool(ar::MemoryPoolInfo::Null());
        return false;
    }

    ar::Span<ar::MemoryPoolInfo> pools_;
    bool force_;
};


// The effects' work buffers are protected in the port's BaseEffect; our reader sets them.
struct EffectAccess {
    static std::vector<ar::AddressInfo>& work(ar::BaseEffect& e) { return e.WorkBuffers; }
};

// A circular sink's last written offset is private in the port; our reader reports it to the game.
struct SinkAccess {
    static uint32_t last_written(const ar::CircularBufferSink& k) { return k._lastWrittenOffset; }
};

// Objects an update replaced, kept alive (instead of destroyed) so that a shadow run can be undone.
struct Replaced {
    std::vector<std::unique_ptr<ar::BaseEffect>> effects;
    std::vector<std::unique_ptr<ar::BaseSink>> sinks;
};

// One update: reads `in` into the server state, writes the reply into `out`. Mirrors the port's StateUpdater call by call.
class Updater {
  public:
    Updater(ar::Span<const uint8_t> in, ar::Span<uint8_t> out, ar::BehaviourInfo& behaviour, Replaced* keep = nullptr)
        : in_(in), out_base_(out), out_(out), behaviour_(behaviour), keep_(keep) {
        hdr_ = in_.GetRefOrRefToCopy<ar::UpdateDataHeader>();
        out_hdr_ = &out_.GetWriteRef<ar::UpdateDataHeader>()[0];
        out_hdr_->revision = behaviour_.UserRevision;
        out_hdr_->total_size = static_cast<uint32_t>(sizeof(ar::UpdateDataHeader));
    }

    ar::ResultCode behaviour() {
        const ar::BehaviourParameter p = in_.GetRefOrRefToCopy<ar::BehaviourParameter>();
        if (!ar::BehaviourInfo::CheckValidRevision(p.user_revision) ||
            ar::BehaviourInfo::GetRevisionNumber(p.user_revision) != ar::BehaviourInfo::GetRevisionNumber(behaviour_.UserRevision))
            return ar::ResultCode::InvalidUpdateInfo;
        behaviour_.ClearError();
        behaviour_.UpdateFlags(p.flags);
        return hdr_.behaviour_size == sizeof(ar::BehaviourParameter) ? ar::ResultCode::Success : ar::ResultCode::InvalidUpdateInfo;
    }

    ar::ResultCode memory_pools(ar::Span<ar::MemoryPoolInfo> pools) {
        if (pools.Length * sizeof(ar::MemoryPoolInParameter) != hdr_.memory_pools_size) return ar::ResultCode::InvalidUpdateInfo;
        const Pools mapper(ar::Span<ar::MemoryPoolInfo>(), behaviour_.IsMemoryPoolForceMappingEnabled());
        for (size_t i = 0; i < pools.Length; i++) {
            const ar::MemoryPoolInParameter p = in_.GetRefOrRefToCopy<ar::MemoryPoolInParameter>();
            ar::MemoryPoolOutStatus& st = out_.GetWriteRef<ar::MemoryPoolOutStatus>()[0];
            if (mapper.update(pools[i], p, st) == Pools::Result::Bad) return ar::ResultCode::InvalidUpdateInfo;
        }
        add_out(out_hdr_->memory_pools_size, sizeof(ar::MemoryPoolOutStatus) * pools.Length);
        return ar::ResultCode::Success;
    }

    ar::ResultCode channel_resources(ar::VoiceContext& voices) {
        if (static_cast<uint64_t>(voices.GetCount()) * sizeof(ar::VoiceChannelResourceInParameter) != hdr_.voice_resources_size)
            return ar::ResultCode::InvalidUpdateInfo;
        for (uint32_t i = 0; i < voices.GetCount(); i++) {
            const ar::VoiceChannelResourceInParameter p = in_.GetRefOrRefToCopy<ar::VoiceChannelResourceInParameter>();
            ar::VoiceChannelResource& r = voices.GetChannelResource(static_cast<int32_t>(i));
            r.Id = p.id;
            std::memcpy(r.Mix.data(), p.mix, sizeof(float) * r.Mix.size());
            r.IsUsed = p.is_used;
        }
        return ar::ResultCode::Success;
    }

    // Voices, in the layout the revision uses (version 2 has float biquad coefficients).
    template <class P>
    ar::ResultCode voices(ar::VoiceContext& voices, const Pools& pools) {
        if (static_cast<uint64_t>(voices.GetCount()) * sizeof(P) != hdr_.voices_size) return ar::ResultCode::InvalidUpdateInfo;
        const int64_t start = in_.Consumed();
        for (uint32_t i = 0; i < voices.GetCount(); i++) voices.GetState(static_cast<int32_t>(i)).InUse = false;
        for (uint32_t i = 0; i < voices.GetCount(); i++) {
            const P p = in_.GetRefOrRefToCopy<P>();
            ar::VoiceOutStatus& st = out_.GetWriteRef<ar::VoiceOutStatus>()[0];
            if (!p.in_use) continue;
            ar::VoiceInfo& v = voices.GetState(static_cast<int32_t>(i));
            ar::VoiceState* states[ar::VoiceChannelCountMax] = {};
            for (uint32_t c = 0; c < p.channel_count; c++) {
                const int32_t id = p.channel_resource_ids[c];
                NXAUDREN_ASSERT(id >= 0 && static_cast<uint32_t>(id) < voices.GetCount());
                NXAUDREN_ASSERT(c < ar::VoiceChannelCountMax);
                states[c] = &voices.GetUpdateStateForCpu(id)[0];
            }
            if (p.is_new) v.Initialize();
            ar::BehaviourParameter::ErrorInfo err{};
            voice_parameters(v, p, pools, err);
            if (err.error_code != ar::ResultCode::Success) behaviour_.AppendError(err);
            wave_buffers(v, p, states, pools);
            voice_status(v, p.is_new, states, st);
        }
        add_out(out_hdr_->voices_size, sizeof(ar::VoiceOutStatus) * voices.GetCount());
        in_.SetConsumed(start + hdr_.voices_size);
        return ar::ResultCode::Success;
    }

    // Effects, in the layout the revision uses. An effect whose type changed is replaced by a fresh one of the new type.
    template <class P, class O>
    ar::ResultCode effects(ar::EffectContext& fx, bool renderer_active, const Pools& pools) {
        if (static_cast<uint64_t>(fx.GetCount()) * sizeof(P) != hdr_.effects_size) return ar::ResultCode::InvalidUpdateInfo;
        const int64_t start = in_.Consumed();
        for (uint32_t i = 0; i < fx.GetCount(); i++) {
            const P p = in_.GetRefOrRefToCopy<P>();
            O& st = out_.GetWriteRef<O>()[0];
            std::unique_ptr<ar::BaseEffect>& slot = fx.GetEffect(static_cast<int32_t>(i));
            if (slot->Type != p.type) {
                if (keep_) keep_->effects.push_back(std::move(slot));  // shadow: the old object goes back on restore
                slot = make_effect(p.type);
            }
            ar::BehaviourParameter::ErrorInfo err{};
            effect_update(*slot, p, pools, err);
            if (err.error_code != ar::ResultCode::Success) behaviour_.AppendError(err);
            effect_status(*slot, st, renderer_active);
            if constexpr (std::is_same_v<P, ar::EffectInParameterVersion2>) {
                if (p.is_new) {
                    reset_result(*slot, fx.GetDspState(static_cast<int32_t>(i)));
                    reset_result(*slot, fx.GetState(static_cast<int32_t>(i)));
                }
                // Limiter and compressor statistics go back to the game.
                if (slot->Type == ar::EffectType::Limiter || slot->Type == ar::EffectType::Compressor)
                    st.result_state = fx.GetState(static_cast<int32_t>(i));
            }
        }
        add_out(out_hdr_->effects_size, sizeof(O) * fx.GetCount());
        in_.SetConsumed(start + hdr_.effects_size);
        return ar::ResultCode::Success;
    }

    // Splitters. Their destination links live in the port's splitter objects until our own server types replace them (the next
    // step), so the port's splitter update reads this part.
    ar::ResultCode splitters(ar::SplitterContext& sp) {
        const int64_t start = in_.Consumed();
        if (!sp.Update(in_)) return ar::ResultCode::InvalidUpdateInfo;
        in_.SetConsumed(start + hdr_.splitter_size);
        return ar::ResultCode::Success;
    }

    // Mixes. The mix graph (destinations, splitter edges, the sort) also stays in the port's objects until the next step; the checks,
    // the use flags and when to re-sort are ours.
    ar::ResultCode mixes(ar::MixContext& mixes, uint32_t buffer_count, ar::EffectContext& fx, ar::SplitterContext& sp) {
        const bool dirty_only = behaviour_.IsMixInParameterDirtyOnlyUpdateSupported();
        uint32_t count = mixes.GetCount(), size = 0;
        if (dirty_only) {
            count = in_.GetRefOrRefToCopy<ar::MixInParameterDirtyOnlyUpdate>().mix_count;
            size += static_cast<uint32_t>(sizeof(ar::MixInParameterDirtyOnlyUpdate));
        }
        const uint32_t mix_bytes = count * static_cast<uint32_t>(sizeof(ar::MixParameter));
        if (size + mix_bytes != hdr_.mixes_size) return ar::ResultCode::InvalidUpdateInfo;
        const int64_t start = in_.Consumed();
        if (!mixes_valid(mixes.GetCount(), buffer_count, count, in_)) return ar::ResultCode::InvalidUpdateInfo;
        bool dirty = false;
        ar::EffectContextForMixUpdate view(fx);
        for (uint32_t i = 0; i < mix_bytes / sizeof(ar::MixParameter); i++) {
            const ar::MixParameter p = in_.GetRefOrRefToCopy<ar::MixParameter>();
            ar::MixInfo& m = mixes.GetState(dirty_only ? p.mix_id : static_cast<int32_t>(i));
            if (p.is_used != m.IsUsed) {
                m.IsUsed = p.is_used;
                if (p.is_used) m.ClearEffectProcessingOrder();
                dirty = true;
            }
            if (m.IsUsed) dirty |= m.Update(mixes.EdgeMatrix, p, view, sp, behaviour_);
        }
        if (dirty) {
            if (behaviour_.IsSplitterSupported() && sp.UsingSplitter()) {
                if (!mixes.Sort(sp)) return ar::ResultCode::InvalidMixSorting;
            } else {
                mixes.Sort();
            }
        }
        in_.SetConsumed(start + mix_bytes);
        return ar::ResultCode::Success;
    }

    // Sinks. A sink whose type changed is cleaned up and replaced.
    ar::ResultCode sinks(ar::SinkContext& sinks, const Pools& pools) {
        if (static_cast<uint64_t>(sinks.GetCount()) * sizeof(ar::SinkInParameter) != hdr_.sinks_size) return ar::ResultCode::InvalidUpdateInfo;
        const int64_t start = in_.Consumed();
        for (uint32_t i = 0; i < sinks.GetCount(); i++) {
            const ar::SinkInParameter p = in_.GetRefOrRefToCopy<ar::SinkInParameter>();
            ar::SinkOutStatus& st = out_.GetWriteRef<ar::SinkOutStatus>()[0];
            std::unique_ptr<ar::BaseSink>& slot = sinks.GetSinkSlot(static_cast<int32_t>(i));
            if (slot->Type != p.type) {
                if (keep_) keep_->sinks.push_back(std::move(slot));  // shadow: kept as it was (its clean-up is the port's run's job)
                else slot->CleanUp();
                switch (p.type) {
                    case ar::SinkType::Invalid: slot = std::make_unique<ar::BaseSink>(); break;
                    case ar::SinkType::CircularBuffer: slot = std::make_unique<ar::CircularBufferSink>(); break;
                    case ar::SinkType::Device: slot = std::make_unique<ar::DeviceSink>(); break;
                    default: NXAUDREN_FATAL("StateUpdater::ResetSink: SinkType not implemented");
                }
            }
            ar::BehaviourParameter::ErrorInfo err{};
            sink_update(*slot, p, st, pools, err);
            if (err.error_code != ar::ResultCode::Success) behaviour_.AppendError(err);
        }
        add_out(out_hdr_->sinks_size, sizeof(ar::SinkOutStatus) * sinks.GetCount());
        in_.SetConsumed(start + hdr_.sinks_size);
        return ar::ResultCode::Success;
    }

    ar::ResultCode performance(ar::PerformanceManager* perf, ar::Span<uint8_t> perf_out) {
        if (sizeof(ar::PerformanceInParameter) != hdr_.performance_buffer_size) return ar::ResultCode::InvalidUpdateInfo;
        const ar::PerformanceInParameter p = in_.GetRefOrRefToCopy<ar::PerformanceInParameter>();
        ar::PerformanceOutStatus& st = out_.GetWriteRef<ar::PerformanceOutStatus>()[0];
        if (perf) {
            st.history_size = perf->CopyHistories(perf_out);
            perf->SetTargetNodeId(p.target_node_id);
        } else {
            st.history_size = 0;
        }
        add_out(out_hdr_->performance_buffer_size, sizeof(ar::PerformanceOutStatus));
        return ar::ResultCode::Success;
    }

    ar::ResultCode errors() {
        ar::BehaviourErrorInfoOutStatus& st = out_.GetWriteRef<ar::BehaviourErrorInfoOutStatus>()[0];
        behaviour_.CopyErrorInfo(ar::Span<ar::BehaviourParameter::ErrorInfo>(st.error_infos, ar::MaxErrorInfos), st.error_infos_count);
        add_out(out_hdr_->behaviour_size, sizeof(ar::BehaviourErrorInfoOutStatus));
        return ar::ResultCode::Success;
    }

    ar::ResultCode renderer_info(uint64_t elapsed_frames) {
        out_.GetWriteRef<ar::RendererInfoOutStatus>()[0].elapsed_frame_count = elapsed_frames;
        add_out(out_hdr_->render_info_size, sizeof(ar::RendererInfoOutStatus));
        return ar::ResultCode::Success;
    }

    // Did the update read exactly what its header says, and does the reply's header match what was written?
    ar::ResultCode sizes() const {
        const int64_t read = in_.Consumed();
        const int64_t written = static_cast<int64_t>(out_base_.Length) - static_cast<int64_t>(out_.Remaining().Length);
        if (read != static_cast<int64_t>(hdr_.total_size)) {
            std::fprintf(stderr, "Consumed input size mismatch (got %lld expected %u)\n", static_cast<long long>(read), hdr_.total_size);
            return ar::ResultCode::InvalidUpdateInfo;
        }
        if (written != static_cast<int64_t>(out_hdr_->total_size)) {
            std::fprintf(stderr, "Consumed output size mismatch (got %lld expected %u)\n", static_cast<long long>(written), out_hdr_->total_size);
            return ar::ResultCode::InvalidUpdateInfo;
        }
        return ar::ResultCode::Success;
    }

  private:
    void add_out(uint32_t& field, size_t size) {
        field = static_cast<uint32_t>(size);
        out_hdr_->total_size += field;
    }

    static ar::BiquadFilterParameter2 biquad2(const ar::BiquadFilterParameter2& f) { return f; }
    static ar::BiquadFilterParameter2 biquad2(const ar::BiquadFilterParameter1& f) {
        ar::BiquadFilterParameter2 r{};
        r.enable = f.enable;
        for (int k = 0; k < 3; k++) r.numerator[k] = static_cast<float>(f.numerator[k]) / 16384.0f;  // Q14
        for (int k = 0; k < 2; k++) r.denominator[k] = static_cast<float>(f.denominator[k]) / 16384.0f;
        return r;
    }

    template <class P>
    void voice_parameters(ar::VoiceInfo& v, const P& p, const Pools& pools, ar::BehaviourParameter::ErrorInfo& err) {
        v.InUse = p.in_use;
        v.Id = p.id;
        v.NodeId = p.node_id;
        play_state(v, p.play_state);
        v.SrcQuality = p.src_quality;
        v.Priority = p.priority;
        v.SortingOrder = p.sorting_order;
        v.SampleRate = p.sample_rate;
        v.SampleFormat = p.sample_format;
        v.ChannelsCount = p.channel_count;
        v.Pitch = p.pitch;
        v.Volume = p.volume;
        for (size_t k = 0; k < v.BiquadFilters.size(); k++) v.BiquadFilters[k] = biquad2(p.biquad_filters[k]);
        v.WaveBuffersCount = p.wave_buffers_count;
        v.WaveBuffersIndex = p.wave_buffers_index;
        if (behaviour_.IsFlushVoiceWaveBuffersSupported()) v.FlushWaveBufferCount = static_cast<uint8_t>(v.FlushWaveBufferCount + p.flush_wave_buffer_count);
        v.MixId = p.mix_id;
        v.SplitterId = behaviour_.IsSplitterSupported() ? p.splitter_id : static_cast<uint32_t>(ar::Constants::UnusedSplitterId);
        std::copy(std::begin(p.channel_resource_ids), std::end(p.channel_resource_ids), v.ChannelResourceIds.begin());
        v.DecodingBehaviour = behaviour_.IsDecodingBehaviourFlagSupported() ? p.decoding_behaviour_flags : ar::DecodingBehaviour::Default;
        if (p.reset_voice_drop_flag) v.VoiceDropFlag = false;
        // Re-attach the ADPCM context only when its address or size changed (as the port: a failed attach at the same place is not
        // retried).
        const ar::AddressInfo& ds = v.DataSourceStateAddressInfo;
        if (ds.CpuAddress != p.data_source_state_address || ds.Size != p.data_source_state_size)
            v.DataSourceStateUnmapped = !pools.attach(err, v.DataSourceStateAddressInfo, p.data_source_state_address, p.data_source_state_size);
        else
            err = ar::BehaviourParameter::ErrorInfo{};
    }

    // The game's play state (start/stop/pause) to the server's; a stop of a stopped voice keeps it stopped (the previous state is still
    // recorded).
    static void play_state(ar::VoiceInfo& v, ar::PlayState user) {
        const ar::server::PlayState old = v.PlayState;
        v.PreviousPlayState = old;
        switch (user) {
            case ar::PlayState::Start: v.PlayState = ar::server::PlayState::Started; break;
            case ar::PlayState::Stop:
                if (old != ar::server::PlayState::Stopped) v.PlayState = ar::server::PlayState::Stopping;
                break;
            case ar::PlayState::Pause: v.PlayState = ar::server::PlayState::Paused; break;
            default: NXAUDREN_FATAL("Unhandled PlayState");
        }
    }

    // Are a wave buffer's start and end inside its data?
    static bool offsets_valid(const ar::WaveBufferInternal& w, ar::SampleFormat f) {
        auto bytes = [&](uint32_t samples) -> uint64_t {
            switch (f) {
                case ar::SampleFormat::PcmInt16: return uint64_t(samples) * 2;
                case ar::SampleFormat::PcmFloat: return uint64_t(samples) * 4;
                case ar::SampleFormat::Adpcm: {  // 8-byte frames of 14 samples (header byte + 7 bytes); a partial frame keeps its header
                    const int32_t n = static_cast<int32_t>(samples), rest = n % 14;
                    return static_cast<uint32_t>(8 * (n / 14) + (rest != 0 ? rest / 2 + 1 + rest % 2 : 0));
                }
                default: NXAUDREN_FATAL("IsSampleOffsetValid: sample format not implemented");
            }
        };
        return bytes(w.start_sample_offset) <= w.size && bytes(w.end_sample_offset) <= w.size;
    }

    template <class P>
    void wave_buffers(ar::VoiceInfo& v, const P& p, ar::VoiceState* const* states, const Pools& pools) {
        if (p.is_new) {
            for (ar::server::WaveBuffer& w : v.WaveBuffers) {  // loop points and counts are left as they were (as the port)
                w.StartSampleOffset = w.EndSampleOffset = 0;
                w.ShouldLoop = w.IsEndOfStream = false;
                w.BufferAddressInfo.Setup(0, 0);
                w.ContextAddressInfo.Setup(0, 0);
                w.IsSendToAudioProcessor = true;
            }
            for (uint32_t c = 0; c < p.channel_count; c++) std::fill(std::begin(states[c]->is_wave_buffer_valid), std::end(states[c]->is_wave_buffer_valid), false);
        }
        const ar::VoiceState& first = *states[0];
        for (size_t i = 0; i < ar::VoiceWaveBufferCount; i++) {
            ar::server::WaveBuffer& w = v.WaveBuffers[i];
            const ar::WaveBufferInternal& in = p.wave_buffers[i];
            // A buffer the DSP finished with is let go.
            if (!first.is_wave_buffer_valid[i] && w.IsSendToAudioProcessor && w.BufferAddressInfo.CpuAddress != 0) {
                pools.release(w.BufferAddressInfo);
                w.BufferAddressInfo.Setup(0, 0);
            }
            if (in.sent_to_server && !v.BufferInfoUnmapped) continue;
            if (!offsets_valid(in, p.sample_format)) {
                ar::BehaviourParameter::ErrorInfo e{};
                e.error_code = ar::ResultCode::InvalidAddressInfo;
                e.extra_error_info = in.address;
                behaviour_.AppendError(e);
                continue;
            }
            NXAUDREN_ASSERT(w.IsSendToAudioProcessor);
            w.IsSendToAudioProcessor = false;
            w.StartSampleOffset = in.start_sample_offset;
            w.EndSampleOffset = in.end_sample_offset;
            w.ShouldLoop = in.should_loop;
            w.IsEndOfStream = in.is_end_of_stream;
            w.LoopStartSampleOffset = in.loop_first_sample_offset;
            w.LoopEndSampleOffset = in.loop_last_sample_offset;
            w.LoopCount = in.loop_count;
            ar::BehaviourParameter::ErrorInfo e{};
            v.BufferInfoUnmapped = !pools.attach(e, w.BufferAddressInfo, in.address, in.size);
            if (e.error_code != ar::ResultCode::Success) behaviour_.AppendError(e);
            if (p.sample_format == ar::SampleFormat::Adpcm && behaviour_.IsAdpcmLoopContextBugFixed() && in.context_address != 0) {
                ar::BehaviourParameter::ErrorInfo ce{};
                const bool mapped = pools.attach(ce, w.ContextAddressInfo, in.context_address, in.context_size);
                if (ce.error_code != ar::ResultCode::Success) behaviour_.AppendError(ce);
                v.BufferInfoUnmapped = !mapped || v.BufferInfoUnmapped;
            } else {
                w.ContextAddressInfo.Setup(0, 0);
            }
        }
    }

    static void voice_status(ar::VoiceInfo& v, bool is_new, ar::VoiceState* const* states, ar::VoiceOutStatus& st) {
        if (is_new || v.IsNew) {
            v.IsNew = true;
            st.voice_drop_flag = false;
            st.played_wave_buffers_count = 0;
            st.played_sample_count = 0;
        } else {
            st.voice_drop_flag = v.VoiceDropFlag;
            st.played_wave_buffers_count = states[0]->wave_buffer_consumed;
            st.played_sample_count = states[0]->played_sample_count;
        }
    }

    std::unique_ptr<ar::BaseEffect> make_effect(ar::EffectType t) const {
        switch (t) {
            case ar::EffectType::Invalid: return std::make_unique<ar::BaseEffect>();
            case ar::EffectType::BufferMix: return std::make_unique<ar::BufferMixEffect>();
            case ar::EffectType::AuxiliaryBuffer: return std::make_unique<ar::AuxiliaryBufferEffect>();
            case ar::EffectType::Delay: return std::make_unique<ar::DelayEffect>();
            case ar::EffectType::Reverb: return std::make_unique<ar::ReverbEffect>();
            case ar::EffectType::Reverb3d: return std::make_unique<ar::Reverb3dEffect>();
            case ar::EffectType::BiquadFilter: return std::make_unique<ar::BiquadFilterEffect>(behaviour_.IsBiquadFilterParameterFloatSupported() ? 2 : 1);
            case ar::EffectType::Limiter: return std::make_unique<ar::LimiterEffect>();
            case ar::EffectType::CaptureBuffer: return std::make_unique<ar::CaptureBufferEffect>();
            case ar::EffectType::Compressor: return std::make_unique<ar::CompressorEffect>();
            default: NXAUDREN_FATAL("StateUpdater::ResetEffect: EffectType not implemented");
        }
    }

    template <class T, class P>
    static T specific(const P& p) {
        T v{};
        std::memcpy(&v, p.specific_data, sizeof(T));
        return v;
    }
    static bool valid_channels(uint32_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }

    // Delay, Reverb and I3DL2 reverb: a parameter with a bad channel maximum is ignored whole; a bad channel count keeps the new
    // parameter but not the enable flag or the buffer. A new effect (or one whose buffer failed) restarts its DSP state.
    template <class E, class Prm, class P>
    static void reverb_like(E& e, const P& p, const Pools& pools, ar::BehaviourParameter::ErrorInfo& err, ar::UsageState Prm::*status) {
        const Prm prm = specific<Prm>(p);
        if (!valid_channels(prm.channel_count_max)) return;
        e.MixId = p.mix_id, e.ProcessingOrder = p.processing_order;
        const ar::UsageState old = e.Parameter.*status;
        e.Parameter = prm;
        if (!valid_channels(prm.channel_count)) return;
        e.IsEnabled = p.is_enabled;
        if (old != ar::UsageState::Enabled) e.Parameter.*status = old;
        if (e.BufferUnmapped || p.is_new) {
            e.UsageState = ar::UsageState::New;
            e.Parameter.*status = ar::UsageState::Invalid;
            e.BufferUnmapped = !pools.attach(err, EffectAccess::work(e)[0], p.buffer_base, p.buffer_size);
        }
    }

    template <class P>
    void effect_update(ar::BaseEffect& base, const P& p, const Pools& pools, ar::BehaviourParameter::ErrorInfo& err) const {
        NXAUDREN_ASSERT(p.type == base.Type);
        err = ar::BehaviourParameter::ErrorInfo{};
        auto common = [&](ar::BaseEffect& e) {
            e.MixId = p.mix_id, e.ProcessingOrder = p.processing_order;
            e.IsEnabled = p.is_enabled;
        };
        switch (base.Type) {
            case ar::EffectType::Invalid: break;
            case ar::EffectType::BufferMix: {
                auto& e = static_cast<ar::BufferMixEffect&>(base);
                common(e);
                e.Parameter = specific<ar::BufferMixParameter>(p);
                break;
            }
            case ar::EffectType::AuxiliaryBuffer:
            case ar::EffectType::CaptureBuffer: {
                // Both keep an AuxiliaryBufferParameter and AuxiliaryBufferAddresses; aux maps a send and a return ring, capture a send.
                const bool aux = base.Type == ar::EffectType::AuxiliaryBuffer;
                auto& prm = aux ? static_cast<ar::AuxiliaryBufferEffect&>(base).Parameter : static_cast<ar::CaptureBufferEffect&>(base).Parameter;
                auto& state = aux ? static_cast<ar::AuxiliaryBufferEffect&>(base).State : static_cast<ar::CaptureBufferEffect&>(base).State;
                common(base);
                prm = specific<ar::AuxiliaryBufferParameter>(p);
                if (!(base.BufferUnmapped || p.is_new)) break;
                const uint64_t size = sizeof(int32_t) * uint64_t(prm.buffer_storage_size) + sizeof(ar::AuxiliaryBufferHeader);
                std::vector<ar::AddressInfo>& wb = EffectAccess::work(base);
                if (aux) {
                    ar::BehaviourParameter::ErrorInfo send_err{};  // the port reports only the return ring's error
                    const bool send_off = !pools.attach(send_err, wb[0], prm.send_buffer_info_address, size);
                    const bool ret_off = !pools.attach(err, wb[1], prm.return_buffer_info_address, size);
                    base.BufferUnmapped = send_off && ret_off;
                    if (!base.BufferUnmapped) {
                        const ar::DspAddress s = wb[0].GetReference(false), r = wb[1].GetReference(false);
                        state.send_buffer_info = s + sizeof(ar::AuxiliaryBufferHeader::AuxiliaryBufferInfo);
                        state.send_buffer_info_base = s + sizeof(ar::AuxiliaryBufferHeader);
                        state.return_buffer_info = r + sizeof(ar::AuxiliaryBufferHeader::AuxiliaryBufferInfo);
                        state.return_buffer_info_base = r + sizeof(ar::AuxiliaryBufferHeader);
                    }
                } else {
                    base.BufferUnmapped = !pools.attach(err, wb[0], prm.send_buffer_info_address, size);
                    if (!base.BufferUnmapped) {
                        const ar::DspAddress s = wb[0].GetReference(false);
                        state.send_buffer_info = s;
                        state.send_buffer_info_base = s + sizeof(ar::AuxiliaryBufferHeader);
                        state.return_buffer_info = 0;
                        state.return_buffer_info_base = 0;
                    }
                }
                break;
            }
            case ar::EffectType::Delay:
                reverb_like<ar::DelayEffect, ar::DelayParameter>(static_cast<ar::DelayEffect&>(base), p, pools, err, &ar::DelayParameter::status);
                break;
            case ar::EffectType::Reverb:
                reverb_like<ar::ReverbEffect, ar::ReverbParameter>(static_cast<ar::ReverbEffect&>(base), p, pools, err, &ar::ReverbParameter::status);
                break;
            case ar::EffectType::Reverb3d:
                reverb_like<ar::Reverb3dEffect, ar::Reverb3dParameter>(static_cast<ar::Reverb3dEffect&>(base), p, pools, err,
                                                                         &ar::Reverb3dParameter::parameter_status);
                break;
            case ar::EffectType::BiquadFilter: {
                auto& e = static_cast<ar::BiquadFilterEffect&>(base);
                e.MixId = p.mix_id, e.ProcessingOrder = p.processing_order;
                if (e.BiquadFilterEffectVersion == 2) {
                    e.Parameter = specific<ar::BiquadFilterEffectParameter2>(p);
                } else {  // fixed-point Q14 coefficients
                    const auto v1 = specific<ar::BiquadFilterEffectParameter1>(p);
                    ar::BiquadFilterEffectParameter2 v2{};
                    std::memcpy(v2.input, v1.input, sizeof(v2.input));
                    std::memcpy(v2.output, v1.output, sizeof(v2.output));
                    v2.channel_count = v1.channel_count;
                    v2.status = v1.status;
                    for (int k = 0; k < 3; k++) v2.numerator[k] = static_cast<float>(v1.numerator[k]) / 16384.0f;
                    for (int k = 0; k < 2; k++) v2.denominator[k] = static_cast<float>(v1.denominator[k]) / 16384.0f;
                    e.Parameter = v2;
                }
                e.IsEnabled = p.is_enabled;
                break;
            }
            case ar::EffectType::Limiter: {
                auto& e = static_cast<ar::LimiterEffect&>(base);
                common(e);
                e.Parameter = specific<ar::LimiterParameter>(p);
                if (e.BufferUnmapped || p.is_new) {
                    e.UsageState = ar::UsageState::New;
                    e.Parameter.status = ar::UsageState::Invalid;
                    e.BufferUnmapped = !pools.attach(err, EffectAccess::work(e)[0], p.buffer_base, p.buffer_size);
                }
                break;
            }
            case ar::EffectType::Compressor: {
                // Only the version 2 layout carries a compressor; a version 1 update leaves it as it was.
                if constexpr (std::is_same_v<P, ar::EffectInParameterVersion2>) {
                    auto& e = static_cast<ar::CompressorEffect&>(base);
                    common(e);
                    e.Parameter = specific<ar::CompressorParameter>(p);
                }
                break;
            }
            default: NXAUDREN_FATAL("unsupported effect type");
        }
    }

    // What the game reads back: whether the effect is on. While the renderer is stopped, only a new effect reads as on.
    template <class O>
    static void effect_status(const ar::BaseEffect& e, O& st, bool renderer_active) {
        const bool on = renderer_active ? e.UsageState != ar::UsageState::Disabled : e.UsageState == ar::UsageState::New;
        st.state = on ? ar::EffectState::Enabled : ar::EffectState::Disabled;
    }

    // A new limiter or compressor starts its statistics over.
    static void reset_result(const ar::BaseEffect& e, ar::EffectResultState& r) {
        if (e.Type == ar::EffectType::Limiter) {
            ar::LimiterStatistics s;
            std::memcpy(&s, r.specific_data, sizeof(s));
            for (float& v : s.input_max) v = 0.0f;
            for (float& v : s.compression_gain_min) v = 1.0f;
            std::memcpy(r.specific_data, &s, sizeof(s));
        } else if (e.Type == ar::EffectType::Compressor) {
            const uint16_t channels = static_cast<const ar::CompressorEffect&>(e).Parameter.channel_count;
            if (channels > 6) NXAUDREN_FATAL("CompressorStatistics.Reset: channelCount above the 6 last samples");
            ar::CompressorStatistics s;
            std::memcpy(&s, r.specific_data, sizeof(s));
            s.maximum_mean = 0.0f;
            s.minimum_gain = 1.0f;
            for (uint16_t c = 0; c < channels; c++) s.last_samples[c] = 0.0f;
            std::memcpy(r.specific_data, &s, sizeof(s));
        }
    }

    // A mix that sends to a mix past the last one, or mixes needing more buffers than the renderer has, fail the update. Reads a copy
    // of the input cursor.
    static bool mixes_valid(uint32_t mix_states, uint32_t buffers, uint32_t count, ar::SequenceReader r) {
        uint32_t needed = 0;
        for (uint32_t i = 0; i < count; i++) {
            const ar::MixParameter p = r.GetRefOrRefToCopy<ar::MixParameter>();
            if (!p.is_used) continue;
            if (p.destination_mix_id != ar::Constants::UnusedMixId && static_cast<int64_t>(p.destination_mix_id) > static_cast<int64_t>(mix_states) &&
                p.mix_id != ar::Constants::FinalMixId)
                return false;
            needed += p.buffer_count;
        }
        return needed <= buffers;
    }

    static void sink_update(ar::BaseSink& base, const ar::SinkInParameter& p, ar::SinkOutStatus& st, const Pools& pools,
                            ar::BehaviourParameter::ErrorInfo& err) {
        NXAUDREN_ASSERT(base.Type == p.type);
        err = ar::BehaviourParameter::ErrorInfo{};
        auto standard = [&] {  // the node id only changes with the use flag
            if (base.IsUsed != p.is_used) base.IsUsed = p.is_used, base.NodeId = p.node_id;
        };
        switch (base.Type) {
            case ar::SinkType::Invalid: break;
            case ar::SinkType::CircularBuffer: {
                auto& k = static_cast<ar::CircularBufferSink&>(base);
                st = ar::SinkOutStatus{};
                ar::CircularBufferParameter prm{};
                std::memcpy(&prm, p.specific_data, sizeof(prm));
                if (p.is_used != k.IsUsed || k.ShouldSkip) {
                    standard();
                    if (p.is_used) {
                        NXAUDREN_ASSERT(k.CircularBufferAddressInfo.CpuAddress == 0);
                        k.ShouldSkip = !pools.attach(err, k.CircularBufferAddressInfo, prm.buffer_address, prm.buffer_size);
                    }
                    k.Parameter = prm;
                }
                st.last_written_offset = SinkAccess::last_written(k);
                break;
            }
            case ar::SinkType::Device: {
                auto& d = static_cast<ar::DeviceSink&>(base);
                ar::DeviceParameter prm{};
                std::memcpy(&prm, p.specific_data, sizeof(prm));
                if (p.is_used != d.IsUsed) {
                    standard();
                    d.Parameter = prm;
                    if (p.is_used)
                        NXLOG_I("AudioRenderer", "device sink: %u inputs, downmix parameter %s", static_cast<unsigned>(d.Parameter.input_count),
                                d.Parameter.down_mix_parameter_enabled ? "on" : "off");
                } else {  // while in use, only the downmix can change
                    d.Parameter.down_mix_parameter_enabled = prm.down_mix_parameter_enabled;
                    std::memcpy(d.Parameter.down_mix_parameter, prm.down_mix_parameter, sizeof(prm.down_mix_parameter));
                }
                std::copy(std::begin(d.Parameter.down_mix_parameter), std::end(d.Parameter.down_mix_parameter), d.DownMixCoefficients.begin());
                st = ar::SinkOutStatus{};
                break;
            }
            default: NXAUDREN_FATAL("unsupported sink type");
        }
    }

    ar::SequenceReader in_;
    ar::Span<uint8_t> out_base_;
    ar::SpanIOHelper<uint8_t> out_;
    ar::BehaviourInfo& behaviour_;
    ar::UpdateDataHeader hdr_{};
    ar::UpdateDataHeader* out_hdr_ = nullptr;
    Replaced* keep_ = nullptr;
};

// What one renderer session's update reads and writes.
struct UpdateRefs {
    ar::Span<uint8_t> work;  // the work buffer (voices, voice states, mixes, splitters, memory pools, performance frames)
    ar::BehaviourInfo& behaviour;
    ar::Span<ar::MemoryPoolInfo> pools;
    ar::VoiceContext& voices;
    ar::MixContext& mixes;
    ar::EffectContext& effects;
    ar::SinkContext& sinks;
    ar::SplitterContext& splitters;
    ar::PerformanceManager* perf;
    uint32_t mix_buffer_count;
    bool active;
    uint64_t elapsed_frames;
};

// The whole update, in the port's order (AudioRenderSystem::Update). The output must be cleared by the caller.
inline ar::ResultCode update(UpdateRefs& r, ar::Span<const uint8_t> in, ar::Span<uint8_t> out, ar::Span<uint8_t> perf_out, Replaced* keep = nullptr) {
    Updater u(in, out, r.behaviour, keep);
    ar::ResultCode rc;
#define NXAN_STEP(x)                                       \
    do {                                                   \
        if ((rc = (x)) != ar::ResultCode::Success) return rc; \
    } while (0)
    NXAN_STEP(u.behaviour());
    NXAN_STEP(u.memory_pools(r.pools));
    NXAN_STEP(u.channel_resources(r.voices));
    const Pools pools(r.pools, r.behaviour.IsMemoryPoolForceMappingEnabled());
    if (r.behaviour.IsBiquadFilterParameterFloatSupported()) NXAN_STEP(u.voices<ar::VoiceInParameter2>(r.voices, pools));
    else NXAN_STEP(u.voices<ar::VoiceInParameter1>(r.voices, pools));
    if (r.behaviour.IsEffectInfoVersion2Supported())
        NXAN_STEP((u.effects<ar::EffectInParameterVersion2, ar::EffectOutStatusVersion2>(r.effects, r.active, pools)));
    else
        NXAN_STEP((u.effects<ar::EffectInParameterVersion1, ar::EffectOutStatusVersion1>(r.effects, r.active, pools)));
    if (r.behaviour.IsSplitterSupported()) NXAN_STEP(u.splitters(r.splitters));
    NXAN_STEP(u.mixes(r.mixes, r.mix_buffer_count, r.effects, r.splitters));
    NXAN_STEP(u.sinks(r.sinks, pools));
    NXAN_STEP(u.performance(r.perf, perf_out));
    NXAN_STEP(u.errors());
    if (r.behaviour.IsElapsedFrameCountSupported()) NXAN_STEP(u.renderer_info(r.elapsed_frames));
#undef NXAN_STEP
    return u.sizes();
}

}  // namespace nxrt::audio_native
