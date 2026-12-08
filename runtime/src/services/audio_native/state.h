// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer's server state: everything a session keeps between the game's updates and the frames it renders. The update
// reader (updater.h, graph.h) writes it, the command generator (generator.h) reads it and builds each frame's records, and our DSP
// (bridge.h) runs those records on the voice, filter, depop and effect-result memory kept here.
//
//   BehaviourInfo        the game's library revision and flags (which protocol features are on), and the errors reported back
//   MemoryPoolInfo       a guest range the game attached; AddressInfo is a buffer the game handed in, checked against the pools
//   VoiceInfo            a voice, its wave buffers, channel resources (per-channel mix volumes) and DSP voice states (VoiceContext)
//   MixInfo              a mix and its effect order; MixContext keeps the sorted order and the graph of mix-to-mix edges
//   SplitterState        a splitter and its linked list of destinations (SplitterContext)
//   BaseEffect + kinds   effect parameters, work buffers and result states (EffectContext); the effects' DSP state is our DSP's
//   BaseSink + kinds     circular buffer and device sinks (SinkContext); Upsampler for sessions below 48 kHz
//   PerformanceManager   the performance buffer the game reads back (frame headers, entries, details: protocol.h)
//
// The member names follow the Ryujinx.Audio port (audren/Server) so the reader and generator read the same way; the behaviour (initial
// values, play-state machine, effect status, sink offsets, performance history) follows Ryujinx.Audio's server objects (Ryujinx, MIT).
// Our code. Unlike the port, nothing lives in a work buffer: each table is a std::vector the session sizes once (session.h). The session
// is checked against the port, update for update and frame for frame, in tests/test_audio_native_session.cpp.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>
#include "../audren/Constants.h"
#include "../audren/Utils/BitUtils.h"
#include "../audren/audren_common.h"
#include "../audren/audren_types.h"
#include "protocol.h"

namespace nxrt::audio_native {
namespace ar = ::nxrt::audren;
using ar::Span;

// An index into one of the session's tables; a bad id from the game is fatal (the port reads past its array).
template <class V>
auto& checked(V& v, int64_t id) {
    if (id < 0 || static_cast<uint64_t>(id) >= v.size()) NXAUDREN_FATAL("audio_native: id out of range");
    return v[static_cast<size_t>(id)];
}

// ---- behaviour ----
class BehaviourInfo {
  public:
    static constexpr int32_t BaseRevisionMagic = ('R' << 0) | ('E' << 8) | ('V' << 16) | ('0' << 24);
    static constexpr int32_t NativeRevisionMagic = ('R' << 0) | ('E' << 8) | ('v' << 16) | ('0' << 24);
    static constexpr int32_t LastRevision = 15 << 24;
    static constexpr int32_t NativeLastRevision = 16 << 24;
    static constexpr int32_t Revision(int n) { return n << 24; }
    static constexpr bool IsNativeRevision(int32_t r) { return (r & 0xFFFFFF) == (NativeRevisionMagic & 0xFFFFFF); }
    static constexpr int32_t GetRevisionNumber(int32_t r) { return (r - (IsNativeRevision(r) ? NativeRevisionMagic : BaseRevisionMagic)) >> 24; }
    static bool CheckValidRevision(int32_t r) {
        return GetRevisionNumber(r) <= (IsNativeRevision(r) ? NativeLastRevision >> 24 : LastRevision >> 24);
    }
    // A revision number past the last known one counts as 1 (as the console does).
    static bool CheckFeatureSupported(int32_t revision, int32_t supported) {
        int32_t a = GetRevisionNumber(revision), b = GetRevisionNumber(supported);
        if (a > LastRevision) a = 1;
        if (b > LastRevision) b = 1;
        return a >= b;
    }

    int32_t UserRevision = 0;

    void SetUserRevision(int32_t r) { UserRevision = r; }
    void UpdateFlags(uint64_t f) { flags_ = f; }
    uint64_t GetFlags() const { return flags_; }

    bool IsMemoryPoolForceMappingEnabled() const { return (flags_ & 1) != 0; }
    bool IsAdpcmLoopContextBugFixed() const { return at(2); }
    bool IsSplitterSupported() const { return at(2); }
    bool IsLongSizePreDelaySupported() const { return at(3); }
    bool IsAudioUsbDeviceOutputSupported() const { return at(4); }
    float GetAudioRendererProcessingTimeLimit() const { return at(5) ? 0.80f : at(4) ? 0.75f : 0.70f; }
    bool IsFlushVoiceWaveBuffersSupported() const { return at(5); }
    bool IsSplitterBugFixed() const { return at(5); }
    bool IsElapsedFrameCountSupported() const { return at(5); }
    uint32_t GetPerformanceMetricsDataFormat() const { return at(5) ? 2 : 1; }
    bool IsDecodingBehaviourFlagSupported() const { return at(5); }
    bool IsBiquadFilterEffectStateClearBugFixed() const { return at(6); }
    bool IsMixInParameterDirtyOnlyUpdateSupported() const { return at(7); }
    bool IsWaveBufferVersion2Supported() const { return at(8); }
    bool IsEffectInfoVersion2Supported() const { return at(9); }
    bool UseMultiTapBiquadFilterProcessing() const { return at(10); }
    bool IsNewEffectChannelMappingSupported() const { return at(11); }
    bool IsBiquadFilterParameterForSplitterEnabled() const { return at(12); }
    bool IsSplitterPrevVolumeResetSupported() const { return at(13); }
    bool IsSplitterDepopBugFixEnabled() const { return at(14); }
    bool IsBiquadFilterParameterFloatSupported() const { return at(15); }

    // The errors of the current update. As the console, an error past the 10th is dropped and the reply copies all 10 slots (stale ones
    // past the count included).
    void AppendError(const ar::BehaviourParameter::ErrorInfo& e) {
        if (error_count_ < ar::MaxErrorInfos) errors_[error_count_++] = e;
    }
    void CopyErrorInfo(ar::BehaviourParameter::ErrorInfo* out, uint32_t& count) const {
        count = std::min<uint32_t>(error_count_, ar::MaxErrorInfos);
        std::memcpy(out, errors_.data(), sizeof(errors_));
    }
    void ClearError() { error_count_ = 0; }

  private:
    bool at(int n) const { return CheckFeatureSupported(UserRevision, BaseRevisionMagic + Revision(n)); }
    uint64_t flags_ = 0;
    std::array<ar::BehaviourParameter::ErrorInfo, ar::MaxErrorInfos> errors_{};
    uint32_t error_count_ = 0;
};

// ---- memory pools ----
struct MemoryPoolInfo {
    enum class LocationType : uint32_t { Cpu, Dsp };
    uint64_t CpuAddress = 0;
    uint64_t DspAddress = 0;  // the DSP shares the host's address space: the CPU address while attached, 0 otherwise
    uint64_t Size = 0;
    LocationType Location = LocationType::Cpu;
    bool IsUsed = false;  // a frame's commands read it (cleared before each frame); an attached pool in use can't be detached

    void SetCpuAddress(uint64_t a, uint64_t s) { CpuAddress = a, Size = s; }
    bool Contains(uint64_t a, uint64_t s) const { return CpuAddress <= a && s + a <= Size + CpuAddress; }
    bool IsMapped() const { return DspAddress != 0; }
    uint64_t Translate(uint64_t a, uint64_t s) const { return Contains(a, s) && IsMapped() ? DspAddress + (a - CpuAddress) : 0; }
};

// A buffer the game handed in, and the pool it lies in (none: unmapped, or forced mapping).
struct AddressInfo {
    uint64_t CpuAddress = 0;
    uint64_t Size = 0;
    uint64_t ForceMappedDspAddress = 0;
    MemoryPoolInfo* Pool = nullptr;

    void Setup(uint64_t a, uint64_t s) { CpuAddress = a, Size = s, ForceMappedDspAddress = 0, Pool = nullptr; }
    void SetupMemoryPool(MemoryPoolInfo* p) { Pool = p; }
    bool HasMappedMemoryPool() const { return Pool != nullptr && Pool->IsMapped(); }
    // The address the DSP reads; `mark_used` marks the pool in use for this frame.
    uint64_t GetReference(bool mark_used) const {
        if (!HasMappedMemoryPool()) return ForceMappedDspAddress;
        if (mark_used) Pool->IsUsed = true;
        return Pool->Translate(CpuAddress, Size);
    }
};

// ---- voices ----
struct WaveBuffer {
    AddressInfo BufferAddressInfo;
    AddressInfo ContextAddressInfo;
    uint32_t StartSampleOffset = 0;
    uint32_t EndSampleOffset = 0;
    bool ShouldLoop = false;
    bool IsEndOfStream = false;
    bool IsSendToAudioProcessor = false;
    uint32_t LoopStartSampleOffset = 0;
    uint32_t LoopEndSampleOffset = 0;
    int32_t LoopCount = 0;

    // The DSP's view (version 2 carries the loop range and count).
    ar::WaveBuffer ToCommon(int32_t version) const {
        ar::WaveBuffer w{};
        w.buffer = BufferAddressInfo.GetReference(true);
        w.buffer_size = static_cast<uint32_t>(BufferAddressInfo.Size);
        if (ContextAddressInfo.CpuAddress != 0) {
            w.context = ContextAddressInfo.GetReference(true);
            w.context_size = static_cast<uint32_t>(ContextAddressInfo.Size);
        }
        w.start_sample_offset = StartSampleOffset;
        w.end_sample_offset = EndSampleOffset;
        w.looping = ShouldLoop;
        w.is_end_of_stream = IsEndOfStream;
        if (version == 2) {
            w.loop_count = LoopCount;
            w.loop_start_sample_offset = LoopStartSampleOffset;
            w.loop_end_sample_offset = LoopEndSampleOffset;
        } else {
            w.loop_count = -1;
        }
        return w;
    }
};

struct VoiceChannelResource {
    std::array<float, ar::MixBufferCountMax> Mix{};
    std::array<float, ar::MixBufferCountMax> PreviousMix{};
    uint32_t Id = 0;
    bool IsUsed = false;
    void UpdateState() { PreviousMix = Mix; }
};

class VoiceContext;

class VoiceInfo {
  public:
    bool InUse = false;
    bool IsNew = false;
    bool WasPlaying = false;
    ar::SampleFormat SampleFormat = ar::SampleFormat::Invalid;
    uint32_t SampleRate = 0;
    uint32_t ChannelsCount = 0;
    int32_t Id = 0;
    int32_t NodeId = 0;
    int32_t MixId = 0;
    ar::server::PlayState PlayState = ar::server::PlayState::Started;
    ar::server::PlayState PreviousPlayState = ar::server::PlayState::Started;
    uint32_t Priority = 0;
    uint32_t SortingOrder = 0;
    float Pitch = 0.0f;
    float Volume = 0.0f;
    float PreviousVolume = 0.0f;
    std::array<ar::BiquadFilterParameter2, ar::VoiceBiquadFilterCount> BiquadFilters{};
    uint32_t WaveBuffersCount = 0;
    uint32_t WaveBuffersIndex = 0;
    ar::DecodingBehaviour DecodingBehaviour = ar::DecodingBehaviour::Default;
    AddressInfo DataSourceStateAddressInfo;
    std::array<WaveBuffer, ar::VoiceWaveBufferCount> WaveBuffers{};
    std::array<int32_t, ar::VoiceChannelCountMax> ChannelResourceIds{};
    uint32_t SplitterId = 0;
    ar::SampleRateConversionQuality SrcQuality = ar::SampleRateConversionQuality::Default;
    bool VoiceDropFlag = false;
    bool DataSourceStateUnmapped = false;
    bool BufferInfoUnmapped = false;
    uint8_t FlushWaveBufferCount = 0;

    Span<bool> BiquadFilterNeedInitialization() { return Span<bool>(need_init_.data(), need_init_.size()); }

    // A voice the game marks new starts over (InUse, the sorting order and the rate are left as they were).
    void Initialize() {
        IsNew = false;
        VoiceDropFlag = false;
        DataSourceStateUnmapped = false;
        BufferInfoUnmapped = false;
        FlushWaveBufferCount = 0;
        PlayState = ar::server::PlayState::Stopped;
        Priority = static_cast<uint32_t>(ar::Constants::VoiceLowestPriority);
        Id = 0;
        NodeId = 0;
        SampleRate = 0;
        SampleFormat = ar::SampleFormat::Invalid;
        ChannelsCount = 0;
        Pitch = 0.0f;
        Volume = 0.0f;
        PreviousVolume = 0.0f;
        BiquadFilters.fill(ar::BiquadFilterParameter2{});
        WaveBuffersCount = 0;
        WaveBuffersIndex = 0;
        MixId = ar::Constants::UnusedMixId;
        SplitterId = ar::Constants::UnusedSplitterId;
        DataSourceStateAddressInfo.Setup(0, 0);
        for (WaveBuffer& w : WaveBuffers) {  // loop points and counts stay
            w.StartSampleOffset = w.EndSampleOffset = 0;
            w.ShouldLoop = w.IsEndOfStream = false;
            w.BufferAddressInfo.Setup(0, 0);
            w.ContextAddressInfo.Setup(0, 0);
            w.IsSendToAudioProcessor = true;
        }
    }

    bool ShouldSkip() const { return !InUse || WaveBuffersCount == 0 || DataSourceStateUnmapped || BufferInfoUnmapped || VoiceDropFlag; }
    bool HasAnyDestination() const { return MixId != ar::Constants::UnusedMixId || SplitterId != ar::Constants::UnusedSplitterId; }

    // Before the frame's commands: a new voice clears its DSP state, then the play state moves the wave buffers. Returns whether the
    // voice renders this frame (or, stopping or paused, whether it was playing and needs its depop).
    inline bool UpdateForCommandGeneration(VoiceContext& context);

  private:
    bool update_for_frame(ar::VoiceState* const* states) {
        if (FlushWaveBufferCount != 0) {
            flush(FlushWaveBufferCount, states);
            FlushWaveBufferCount = 0;
        }
        switch (PlayState) {
            case ar::server::PlayState::Started: {
                for (size_t i = 0; i < WaveBuffers.size(); i++) {
                    WaveBuffer& w = WaveBuffers[i];
                    if (!w.IsSendToAudioProcessor) {
                        for (uint32_t c = 0; c < ChannelsCount; c++) states[c]->is_wave_buffer_valid[i] = true;
                        w.IsSendToAudioProcessor = true;
                    }
                }
                WasPlaying = false;
                for (uint32_t i = 0; i < ar::VoiceWaveBufferCount; i++)
                    if (states[0]->is_wave_buffer_valid[i]) return true;
                return false;
            }
            case ar::server::PlayState::Stopping: {
                for (size_t i = 0; i < WaveBuffers.size(); i++) {
                    WaveBuffers[i].IsSendToAudioProcessor = true;
                    for (uint32_t c = 0; c < ChannelsCount; c++) {
                        ar::VoiceState& s = *states[c];
                        if (s.is_wave_buffer_valid[i]) {
                            s.wave_buffer_index = (s.wave_buffer_index + 1) % ar::VoiceWaveBufferCount;
                            s.wave_buffer_consumed++;
                        }
                        s.is_wave_buffer_valid[i] = false;
                    }
                }
                for (uint32_t c = 0; c < ChannelsCount; c++) {
                    ar::VoiceState& s = *states[c];
                    s.offset = 0;
                    s.played_sample_count = 0;
                    std::memset(s.pitch, 0, sizeof(s.pitch));
                    s.fraction = 0;
                    s.loop_context = ar::AdpcmLoopContext{};
                }
                PlayState = ar::server::PlayState::Stopped;
                WasPlaying = PreviousPlayState == ar::server::PlayState::Started;
                return WasPlaying;
            }
            case ar::server::PlayState::Stopped:
            case ar::server::PlayState::Paused: {
                for (WaveBuffer& w : WaveBuffers) {  // the pools stay in use
                    w.BufferAddressInfo.GetReference(true);
                    w.ContextAddressInfo.GetReference(true);
                }
                if (SampleFormat == ar::SampleFormat::Adpcm && DataSourceStateAddressInfo.CpuAddress != 0) DataSourceStateAddressInfo.GetReference(true);
                WasPlaying = PreviousPlayState == ar::server::PlayState::Started;
                return WasPlaying;
            }
            default: NXAUDREN_FATAL("VoiceInfo: unhandled play state");
        }
    }
    // The game's flush: drop the next `count` wave buffers from the queue.
    void flush(uint32_t count, ar::VoiceState* const* states) {
        uint32_t index = WaveBuffersIndex;
        for (uint32_t i = 0; i < count; i++) {
            WaveBuffers[index].IsSendToAudioProcessor = true;
            for (uint32_t c = 0; c < ChannelsCount; c++) {
                ar::VoiceState& s = *states[c];
                if (s.is_wave_buffer_valid[index]) {
                    s.wave_buffer_index = (s.wave_buffer_index + 1) % ar::VoiceWaveBufferCount;
                    s.wave_buffer_consumed++;
                    s.is_wave_buffer_valid[index] = false;
                }
            }
            index = (index + 1) % ar::VoiceWaveBufferCount;
        }
    }
    std::array<bool, ar::VoiceBiquadFilterCount> need_init_{};
};

class VoiceContext {
  public:
    void Initialize(uint32_t count) {
        voices_.assign(count, VoiceInfo{});
        for (VoiceInfo& v : voices_) v.Initialize();
        sorted_.assign(count, -1);
        resources_.assign(count, VoiceChannelResource{});
        for (uint32_t i = 0; i < count; i++) resources_[i].Id = i;
        cpu_.assign(count, ar::VoiceState{});
        dsp_.assign(count, ar::VoiceState{});
    }
    uint32_t GetCount() const { return static_cast<uint32_t>(voices_.size()); }
    VoiceInfo& GetState(int32_t id) { return checked(voices_, id); }
    VoiceInfo& GetSortedState(int32_t i) { return GetState(checked(sorted_, i)); }
    VoiceChannelResource& GetChannelResource(int32_t id) { return checked(resources_, id); }
    // The voice states the update reads back (a copy of the DSP's, taken after each frame's commands were built) and the DSP's own.
    Span<ar::VoiceState> GetUpdateStateForCpu(int32_t id) { return Span<ar::VoiceState>(&checked(cpu_, id), 1); }
    Span<ar::VoiceState> GetUpdateStateForDsp(int32_t id) { return Span<ar::VoiceState>(&checked(dsp_, id), 1); }
    void UpdateForCommandGeneration() { cpu_ = dsp_; }
    // By priority, then sorting order (std::sort, as the port: equal keys come out in the order the library's sort leaves them).
    void Sort() {
        for (uint32_t i = 0; i < GetCount(); i++) sorted_[i] = static_cast<int32_t>(i);
        std::sort(sorted_.begin(), sorted_.end(), [this](int32_t a, int32_t b) {
            const VoiceInfo &x = voices_[static_cast<size_t>(a)], &y = voices_[static_cast<size_t>(b)];
            return x.Priority != y.Priority ? x.Priority < y.Priority : x.SortingOrder < y.SortingOrder;
        });
    }

  private:
    std::vector<VoiceInfo> voices_;
    std::vector<int32_t> sorted_;
    std::vector<VoiceChannelResource> resources_;
    std::vector<ar::VoiceState> cpu_, dsp_;
};

inline bool VoiceInfo::UpdateForCommandGeneration(VoiceContext& context) {
    if (IsNew) {
        for (uint32_t i = 0; i < ChannelsCount; i++) {
            const int32_t id = ChannelResourceIds[i];
            context.GetUpdateStateForDsp(id)[0] = ar::VoiceState{};
            context.GetChannelResource(id).UpdateState();
        }
        PreviousVolume = Volume;
        IsNew = false;
    }
    if (ChannelsCount > ar::VoiceChannelCountMax) NXAUDREN_FATAL("VoiceInfo: too many channels");
    ar::VoiceState* states[ar::VoiceChannelCountMax] = {};
    for (uint32_t i = 0; i < ChannelsCount; i++) states[i] = &context.GetUpdateStateForDsp(ChannelResourceIds[i])[0];
    return update_for_frame(states);
}

// ---- splitters ----
// One destination of a splitter: volumes to a mix's buffers, the previous volumes (for the ramp), and (version 2) two filters.
struct SplitterDestinationData {
    int32_t Id = 0;
    int32_t DestinationId = ar::Constants::UnusedMixId;
    bool IsUsed = false;
    bool NeedToUpdateInternalState = false;
    std::array<float, ar::MixBufferCountMax> Mix{};
    std::array<float, ar::MixBufferCountMax> PreviousMix{};
    SplitterDestinationData* Next = nullptr;
    std::array<ar::BiquadFilterParameter2, 2> Filters{};
    std::array<bool, 2> FilterEnabledPrev{};
};

// A handle to a destination (null: none), with the operations the generator uses.
class SplitterDestination {
  public:
    SplitterDestination() = default;
    explicit SplitterDestination(SplitterDestinationData* d) : d_(d) {}
    bool IsNull() const { return d_ == nullptr; }
    SplitterDestinationData* Data() const { return d_; }
    int32_t Id() const { return d_->Id; }
    int32_t DestinationId() const { return d_->DestinationId; }
    SplitterDestination Next() const { return SplitterDestination(d_->Next); }
    bool IsConfigured() const { return d_->IsUsed && d_->DestinationId != ar::Constants::UnusedMixId; }
    Span<float> MixBufferVolume() const { return Span<float>(d_->Mix.data(), d_->Mix.size()); }
    Span<float> PreviousMixBufferVolume() const { return Span<float>(d_->PreviousMix.data(), d_->PreviousMix.size()); }
    float GetMixVolume(int32_t i) const { return d_->Mix[static_cast<size_t>(i)]; }
    void MarkAsNeedToUpdateInternalState() const { d_->NeedToUpdateInternalState = true; }
    bool IsBiquadFilterEnabled() const { return d_->Filters[0].enable || d_->Filters[1].enable; }
    bool IsBiquadFilterEnabledPrev() const { return d_->FilterEnabledPrev[0]; }
    ar::BiquadFilterParameter2& GetBiquadFilterParameter(int32_t i) const { return d_->Filters[static_cast<size_t>(i)]; }
    void UpdateBiquadFilterEnabledPrev(int32_t i) const { d_->FilterEnabledPrev[static_cast<size_t>(i)] = d_->Filters[static_cast<size_t>(i)].enable; }
    void UpdateInternalState() const {
        if (d_->IsUsed && d_->NeedToUpdateInternalState) d_->PreviousMix = d_->Mix;
        d_->NeedToUpdateInternalState = false;
    }
    void Link(SplitterDestination n) const { d_->Next = n.d_; }
    void Unlink() const { d_->Next = nullptr; }

  private:
    SplitterDestinationData* d_ = nullptr;
};

struct SplitterState {
    int32_t Id = 0;
    uint32_t SampleRate = 0;
    int32_t DestinationCount = 0;
    bool HasNewConnection = false;
    SplitterDestinationData* First = nullptr;

    SplitterDestination GetData(int32_t index) const {
        SplitterDestination d(First);
        for (int32_t i = 0; i < index && !d.IsNull(); i++) d = d.Next();
        return d;
    }
    void SetDestination(SplitterDestination d) { First = d.Data(); }
    void ClearNewConnectionFlag() { HasNewConnection = false; }
    // Unlinks the whole chain (a destination shared with another splitter's chain is unlinked there too, as on the console).
    void ClearLinks() {
        for (SplitterDestination d(First); !d.IsNull();) {
            const SplitterDestination next = d.Next();
            d.Unlink();
            d = next;
        }
        First = nullptr;
    }
    void UpdateInternalState() const {
        for (SplitterDestination d(First); !d.IsNull();) {
            const SplitterDestination next = d.Next();
            d.UpdateInternalState();
            d = next;
        }
    }
};

class SplitterContext {
  public:
    static constexpr int32_t BqfStatesPerDestination = 4;
    int32_t Version = 0;  // 1: no filters; 2: two filters per destination (revision 12)
    bool IsBugFixed = false;
    bool IsSplitterPrevVolumeResetSupported = false;
    bool IsBiquadFilterParameterFloatSupported = false;

    void Initialize(const BehaviourInfo& b, uint32_t splitters, uint32_t destinations) {
        states_.clear(), dests_.clear(), bqf_.clear();
        Version = 0, IsBugFixed = false;
        if (!b.IsSplitterSupported() || splitters == 0 || destinations == 0) return;
        states_.resize(splitters);
        for (uint32_t i = 0; i < splitters; i++) states_[i].Id = static_cast<int32_t>(i);
        dests_.resize(destinations);
        for (uint32_t i = 0; i < destinations; i++) dests_[i].Id = static_cast<int32_t>(i);
        Version = b.IsBiquadFilterParameterForSplitterEnabled() ? 2 : 1;
        if (Version == 2) bqf_.assign(static_cast<size_t>(destinations) * BqfStatesPerDestination, ar::BiquadFilterState{});
        IsSplitterPrevVolumeResetSupported = b.IsSplitterPrevVolumeResetSupported();
        IsBiquadFilterParameterFloatSupported = b.IsBiquadFilterParameterFloatSupported();
        IsBugFixed = b.IsSplitterBugFixed();
    }
    uint32_t splitter_count() const { return static_cast<uint32_t>(states_.size()); }
    uint32_t destination_total() const { return static_cast<uint32_t>(dests_.size()); }
    bool UsingSplitter() const { return !states_.empty() && !dests_.empty(); }
    int32_t GetDestinationCountPerStateForCompatibility() const {
        return states_.empty() ? 0 : static_cast<int32_t>(dests_.size()) / static_cast<int32_t>(states_.size());
    }
    SplitterState& GetState(int32_t id) { return checked(states_, id); }
    SplitterDestination GetDestination(int32_t id) { return SplitterDestination(&checked(dests_, id)); }
    SplitterDestination GetDestination(int32_t splitter, int32_t index) { return GetState(splitter).GetData(index); }
    Span<ar::BiquadFilterState> GetBiquadFilterState(SplitterDestination d) {
        const size_t at = static_cast<size_t>(d.Id()) * BqfStatesPerDestination;
        if (at + BqfStatesPerDestination > bqf_.size()) NXAUDREN_FATAL("audio_native: splitter filter state out of range");
        return Span<ar::BiquadFilterState>(bqf_.data() + at, BqfStatesPerDestination);
    }
    void UpdateInternalState() {
        for (SplitterState& s : states_) s.UpdateInternalState();
    }

  private:
    std::vector<SplitterState> states_;
    std::vector<SplitterDestinationData> dests_;
    std::vector<ar::BiquadFilterState> bqf_;
};

// ---- mixes ----
class MixInfo {
  public:
    static constexpr uint32_t InvalidDistanceFromFinalMix = 0x80000000u;
    float Volume = 0.0f;
    uint32_t SampleRate = 0;
    uint32_t BufferCount = 0;
    bool IsUsed = false;
    int32_t MixId = ar::Constants::UnusedMixId;
    int32_t NodeId = 0;
    uint32_t BufferOffset = 0;
    uint32_t DistanceFromFinalMix = InvalidDistanceFromFinalMix;
    uint32_t EffectProcessingOrderArrayMaxCount = 0;
    int32_t DestinationMixId = ar::Constants::UnusedMixId;
    uint32_t DestinationSplitterId = ar::Constants::UnusedSplitterId;
    bool IsLongSizePreDelaySupported = false;

    MixInfo() = default;
    MixInfo(uint32_t effects, const BehaviourInfo& b) : EffectProcessingOrderArrayMaxCount(effects), order_(effects, -1) {
        IsLongSizePreDelaySupported = b.IsLongSizePreDelaySupported();
    }
    Span<float> MixBufferVolume() { return Span<float>(volume_.data(), volume_.size()); }
    float GetMixBufferVolume(int32_t src, int32_t dst) const {
        return volume_[static_cast<size_t>(src * static_cast<int32_t>(ar::MixBufferCountMax) + dst)];
    }
    Span<int32_t> EffectProcessingOrderArray() { return Span<int32_t>(order_.data(), order_.size()); }
    void ClearDistanceFromFinalMix() { DistanceFromFinalMix = InvalidDistanceFromFinalMix; }
    void ClearEffectProcessingOrder() { std::fill(order_.begin(), order_.end(), -1); }
    bool HasAnyDestination() const { return DestinationMixId != ar::Constants::UnusedMixId || DestinationSplitterId != ar::Constants::UnusedSplitterId; }

  private:
    std::array<float, ar::MixBufferCountMax * ar::MixBufferCountMax> volume_{};
    std::vector<int32_t> order_;
};

// Which mix sends to which (with splitters): an n x n bit matrix. Its storage is rounded up as the console's is, so a destination id
// one past the last mix (which the update lets through) sets the next row's first bit, as there.
class EdgeMatrix {
  public:
    void Initialize(int32_t n) {
        n_ = n;
        bits_.assign(static_cast<size_t>(ar::BitUtils::AlignUp(n * n, ar::Constants::BufferAlignment)) * 8, false);
    }
    int32_t GetNodeCount() const { return n_; }
    void Connect(int32_t s, int32_t d) { bit(s, d) = true; }
    bool Connected(int32_t s, int32_t d) const { return bits_[index(s, d)]; }
    void RemoveEdges(int32_t s) {
        for (int32_t i = 0; i < n_; i++) bit(s, i) = false;
    }

  private:
    size_t index(int32_t s, int32_t d) const {
        const int64_t i = static_cast<int64_t>(n_) * s + d;
        if (i < 0 || static_cast<uint64_t>(i) >= bits_.size()) NXAUDREN_FATAL("audio_native: mix edge out of range");
        return static_cast<size_t>(i);
    }
    std::vector<bool>::reference bit(int32_t s, int32_t d) { return bits_[index(s, d)]; }
    int32_t n_ = 0;
    std::vector<bool> bits_;
};

class MixContext {
  public:
    EdgeMatrix Edges;
    // Scratch of the topological sort (graph.h): which mixes are open or done, the finished order, the walk's stack.
    std::vector<uint8_t> NodeState;
    std::vector<int32_t> TsortResult, Stack;

    void Initialize(uint32_t count, uint32_t effects, const BehaviourInfo& b) {
        mixes_.assign(count, MixInfo(effects, b));
        if (count > 0) mixes_[0].MixId = ar::Constants::FinalMixId;
        sorted_.resize(count);
        for (uint32_t i = 0; i < count; i++) sorted_[i] = static_cast<int32_t>(i);
        if (b.IsSplitterSupported()) Edges.Initialize(static_cast<int32_t>(count));
    }
    uint32_t GetCount() const { return static_cast<uint32_t>(mixes_.size()); }
    MixInfo& GetState(int32_t id) { return checked(mixes_, id); }
    MixInfo& GetFinalState() { return GetState(ar::Constants::FinalMixId); }
    MixInfo& GetSortedState(int32_t i) { return GetState(checked(sorted_, i)); }
    std::vector<int32_t>& Sorted() { return sorted_; }

  private:
    std::vector<MixInfo> mixes_;
    std::vector<int32_t> sorted_;
};

// ---- effects ----
class BaseEffect {
  public:
    ar::EffectType Type = ar::EffectType::Invalid;
    bool IsEnabled = false;
    bool BufferUnmapped = false;
    ar::UsageState UsageState = ar::UsageState::Invalid;
    int32_t MixId = ar::Constants::UnusedMixId;
    uint32_t ProcessingOrder = std::numeric_limits<uint32_t>::max();
    std::array<AddressInfo, 2> WorkBuffers{};

    BaseEffect() = default;
    BaseEffect(const BaseEffect&) = delete;
    BaseEffect& operator=(const BaseEffect&) = delete;
    virtual ~BaseEffect() = default;

    bool ShouldSkip() const { return BufferUnmapped; }
    // After the frame's commands: the game reads the effect as on or off from now on, and its parameter status turns Enabled.
    virtual void UpdateForCommandGeneration() {}
    // Limiter and compressor statistics: the CPU copy takes the DSP's after each frame.
    virtual void UpdateResultState(ar::EffectResultState&, const ar::EffectResultState&) {}
    // Our DSP keeps each effect's state (delay lines, reverb state) under this key.
    const void* key() const { return &key_; }
    // The work buffer of a single-buffer effect: marks its pool in use while the effect is on.
    uint64_t GetSingleBuffer() { return IsEnabled ? WorkBuffers[0].GetReference(true) : 0; }
    uint64_t GetWorkBuffer(int index) { return WorkBuffers[static_cast<size_t>(index)].GetReference(true); }
    ar::PerformanceDetailType GetPerformanceDetailType() const {
        switch (Type) {
            case ar::EffectType::BiquadFilter: return ar::PerformanceDetailType::BiquadFilter;
            case ar::EffectType::AuxiliaryBuffer: return ar::PerformanceDetailType::Aux;
            case ar::EffectType::Delay: return ar::PerformanceDetailType::Delay;
            case ar::EffectType::Reverb: return ar::PerformanceDetailType::Reverb;
            case ar::EffectType::Reverb3d: return ar::PerformanceDetailType::Reverb3d;
            case ar::EffectType::BufferMix: return ar::PerformanceDetailType::Mix;
            case ar::EffectType::Limiter: return ar::PerformanceDetailType::Limiter;
            case ar::EffectType::CaptureBuffer: return ar::PerformanceDetailType::CaptureBuffer;
            case ar::EffectType::Compressor: return ar::PerformanceDetailType::Compressor;
            default: NXAUDREN_FATAL("EffectType has no PerformanceDetailType");
        }
    }

  protected:
    void update_usage() { UsageState = IsEnabled ? ar::UsageState::Enabled : ar::UsageState::Disabled; }
    template <class P>
    static void enable_status(P& p) {
        p.status = ar::UsageState::Enabled;
    }

  private:
    uint8_t key_ = 0;
};

template <class P, ar::EffectType T>
class SimpleEffect : public BaseEffect {
  public:
    P Parameter{};
    SimpleEffect() { Type = T; }
    void UpdateForCommandGeneration() override {
        update_usage();
        if constexpr (std::is_same_v<P, ar::Reverb3dParameter>) Parameter.parameter_status = ar::UsageState::Enabled;
        else if constexpr (!std::is_same_v<P, ar::BufferMixParameter>) Parameter.status = ar::UsageState::Enabled;
        if constexpr (std::is_same_v<P, ar::LimiterParameter> || std::is_same_v<P, ar::CompressorParameter>) Parameter.statistics_reset = false;
    }
    void UpdateResultState(ar::EffectResultState& dst, const ar::EffectResultState& src) override {
        if constexpr (std::is_same_v<P, ar::LimiterParameter> || std::is_same_v<P, ar::CompressorParameter>) dst = src;
    }
};
using BufferMixEffectInfo = SimpleEffect<ar::BufferMixParameter, ar::EffectType::BufferMix>;
using DelayEffectInfo = SimpleEffect<ar::DelayParameter, ar::EffectType::Delay>;
using ReverbEffectInfo = SimpleEffect<ar::ReverbParameter, ar::EffectType::Reverb>;
using Reverb3dEffectInfo = SimpleEffect<ar::Reverb3dParameter, ar::EffectType::Reverb3d>;
using LimiterEffectInfo = SimpleEffect<ar::LimiterParameter, ar::EffectType::Limiter>;
using CompressorEffectInfo = SimpleEffect<ar::CompressorParameter, ar::EffectType::Compressor>;

// Aux (a send and a return ring) and capture (a send ring): the parameter and the rings' DSP addresses.
template <ar::EffectType T>
class RingEffect : public BaseEffect {
  public:
    ar::AuxiliaryBufferParameter Parameter{};
    ar::AuxiliaryBufferAddresses State{};
    RingEffect() { Type = T; }
    void UpdateForCommandGeneration() override { update_usage(); }
};
using AuxiliaryBufferEffectInfo = RingEffect<ar::EffectType::AuxiliaryBuffer>;
using CaptureBufferEffectInfo = RingEffect<ar::EffectType::CaptureBuffer>;

class BiquadFilterEffectInfo : public BaseEffect {
  public:
    ar::BiquadFilterEffectParameter2 Parameter{};
    std::array<ar::BiquadFilterState, ar::ChannelCountMax> State{};  // the DSP's filter state, one per channel
    int32_t BiquadFilterEffectVersion = 0;  // 1: Q14 coefficients from the game; 2: float
    explicit BiquadFilterEffectInfo(int32_t version) : BiquadFilterEffectVersion(version) {
        Type = ar::EffectType::BiquadFilter;
        Parameter.status = ar::UsageState::Invalid;
    }
    void UpdateForCommandGeneration() override {
        update_usage();
        Parameter.status = ar::UsageState::Enabled;
    }
};

class EffectContext {
  public:
    void Initialize(uint32_t count, uint32_t result_states) {
        effects_.clear();
        for (uint32_t i = 0; i < count; i++) effects_.push_back(std::make_unique<BaseEffect>());
        cpu_.assign(result_states, ar::EffectResultState{});
        dsp_.assign(result_states, ar::EffectResultState{});
    }
    uint32_t GetCount() const { return static_cast<uint32_t>(effects_.size()); }
    std::unique_ptr<BaseEffect>& GetEffect(int32_t i) { return checked(effects_, i); }
    ar::EffectResultState& GetState(int32_t i) { return checked(cpu_, i); }
    ar::EffectResultState& GetDspState(int32_t i) { return checked(dsp_, i); }
    void UpdateResultStateForCommandGeneration() {
        for (size_t i = 0; i < cpu_.size(); i++) checked(effects_, static_cast<int64_t>(i))->UpdateResultState(cpu_[i], dsp_[i]);
    }

  private:
    std::vector<std::unique_ptr<BaseEffect>> effects_;
    std::vector<ar::EffectResultState> cpu_, dsp_;
};

// ---- upsampler (sessions below 48 kHz) ----
class UpsamplerManager;
class Upsampler {
  public:
    float* OutputBuffer = nullptr;  // UpSampleEntrySize floats: up to 6 channels of 240 samples at 48 kHz
    size_t OutputLength = 0;
    uint32_t SampleCount = 0;
    uint32_t SourceSampleCount = 0;
    std::vector<uint16_t> InputBufferIndices;
    std::vector<UpsamplerChannelState> BufferStates;
    Upsampler(UpsamplerManager& m, int32_t index, float* out, size_t len, uint32_t samples)
        : OutputBuffer(out), OutputLength(len), SampleCount(samples), index_(index), manager_(&m) {}
    inline void Release();

  private:
    int32_t index_;
    UpsamplerManager* manager_;
};

class UpsamplerManager {
  public:
    explicit UpsamplerManager(uint32_t count)
        : work_(static_cast<size_t>(count) * ar::Constants::UpSampleEntrySize, 0.0f), slots_(count) {}
    Upsampler* Allocate() {
        std::lock_guard<std::mutex> hold(lock_);
        for (size_t i = 0; i < slots_.size(); i++) {
            if (slots_[i]) continue;
            float* out = work_.data() + i * ar::Constants::UpSampleEntrySize;
            slots_[i] = std::make_unique<Upsampler>(*this, static_cast<int32_t>(i), out, ar::Constants::UpSampleEntrySize,
                                                    static_cast<uint32_t>(ar::Constants::TargetSampleCount));
            return slots_[i].get();
        }
        return nullptr;
    }
    // A released upsampler is kept until collect() (the frame being rendered may still use its history).
    void Free(int32_t index) {
        std::lock_guard<std::mutex> hold(lock_);
        retired_.push_back(std::move(slots_[static_cast<size_t>(index)]));
    }
    void collect() {
        std::lock_guard<std::mutex> hold(lock_);
        retired_.clear();
    }

  private:
    std::vector<float> work_;
    std::mutex lock_;
    std::vector<std::unique_ptr<Upsampler>> slots_, retired_;
};
inline void Upsampler::Release() { manager_->Free(index_); }

// ---- sinks ----
class BaseSink {
  public:
    ar::SinkType Type = ar::SinkType::Invalid;
    bool IsUsed = false;
    bool ShouldSkip = false;
    int32_t NodeId = 0;
    BaseSink() = default;
    BaseSink(const BaseSink&) = delete;
    BaseSink& operator=(const BaseSink&) = delete;
    virtual ~BaseSink() = default;
    virtual void CleanUp() { IsUsed = false, ShouldSkip = false; }
    virtual void UpdateForCommandGeneration() {}
};

class CircularBufferSink : public BaseSink {
  public:
    ar::CircularBufferParameter Parameter{};
    uint32_t CurrentWriteOffset = 0;
    AddressInfo CircularBufferAddressInfo;
    uint32_t LastWrittenOffset = 0;  // what the game reads back: where the frame before last was written
    uint32_t OldWrittenOffset = 0;
    CircularBufferSink() { Type = ar::SinkType::CircularBuffer; }
    void UpdateForCommandGeneration() override {
        if (!IsUsed) return;
        const uint32_t frame = static_cast<uint32_t>(ar::Constants::TargetSampleSize) * Parameter.sample_count * Parameter.input_count;
        LastWrittenOffset = OldWrittenOffset;
        OldWrittenOffset = CurrentWriteOffset;
        CurrentWriteOffset += frame;
        if (Parameter.buffer_size > 0) CurrentWriteOffset %= Parameter.buffer_size;
    }
    void CleanUp() override {
        CircularBufferAddressInfo = AddressInfo{};
        LastWrittenOffset = OldWrittenOffset = CurrentWriteOffset = 0;
        BaseSink::CleanUp();
    }
};

class DeviceSink : public BaseSink {
  public:
    ar::DeviceParameter Parameter{};
    std::array<float, 4> DownMixCoefficients{};
    Upsampler* UpsamplerInfo = nullptr;  // allocated at the first frame of a session below 48 kHz
    DeviceSink() { Type = ar::SinkType::Device; }
    ~DeviceSink() override { release(); }
    void CleanUp() override {
        release();
        BaseSink::CleanUp();
    }

  private:
    void release() {
        if (UpsamplerInfo != nullptr) UpsamplerInfo->Release();
        UpsamplerInfo = nullptr;
    }
};

class SinkContext {
  public:
    void Initialize(uint32_t count) {
        sinks_.clear();
        for (uint32_t i = 0; i < count; i++) sinks_.push_back(std::make_unique<BaseSink>());
    }
    uint32_t GetCount() const { return static_cast<uint32_t>(sinks_.size()); }
    BaseSink& GetSink(int32_t i) { return *checked(sinks_, i); }
    std::unique_ptr<BaseSink>& GetSinkSlot(int32_t i) { return checked(sinks_, i); }

  private:
    std::vector<std::unique_ptr<BaseSink>> sinks_;
};

// ---- performance ----
// Where the DSP writes one node's times: the frame's buffer (int32 units), the header's entry count, the entry's start and duration.
struct PerfEntryAddresses {
    int32_t* BaseMemory = nullptr;
    uint32_t StartTimeOffset = 0, EntryCountOffset = 0, ProcessingTimeOffset = 0;
};

// The performance buffer: the frame being built, then a ring of finished frames the game copies out with each update. Generation asks
// for an entry per voice, mix and sink (and detail entries for the node the game targets); the DSP fills in the times.
class PerformanceManager {
  public:
    virtual ~PerformanceManager() = default;
    virtual uint32_t CopyHistories(Span<uint8_t> out) = 0;
    virtual void SetTargetNodeId(int32_t target) = 0;
    virtual bool IsTargetNodeId(int32_t target) const = 0;
    virtual bool GetNextEntry(PerfEntryAddresses& e, ar::PerformanceEntryType type, int32_t node) = 0;
    virtual bool GetNextEntry(PerfEntryAddresses& e, ar::PerformanceDetailType detail, ar::PerformanceEntryType type, int32_t node) = 0;
    virtual void TapFrame(bool dsp_behind, uint32_t voices_dropped, uint64_t start_ticks) = 0;

    static uint32_t EntryCount(const ar::AudioRendererConfiguration& c) {
        return c.voice_count + c.effect_count + c.sub_mix_buffer_count + c.sink_count + 1;
    }
    static uint64_t FrameSize(const ar::AudioRendererConfiguration& c, uint32_t format) {
        const uint64_t entry = format == 2 ? sizeof(PerfEntryV2) : sizeof(PerfEntryV1);
        const uint64_t detail = format == 2 ? sizeof(PerfDetailV2) : sizeof(PerfDetailV1);
        const uint64_t header = format == 2 ? sizeof(PerfHeaderV2) : sizeof(PerfHeaderV1);
        return entry * EntryCount(c) + detail * kPerfMaxFrameDetails + header;
    }
    // The whole buffer: a frame being built, `frames` finished ones, and 12 bytes the console keeps after them.
    static uint64_t BufferSize(const ar::AudioRendererConfiguration& c, uint32_t format) {
        return FrameSize(c, format) * (static_cast<uint64_t>(c.performance_metric_frames_count) + 1) + 0xC;
    }
    static std::unique_ptr<PerformanceManager> Create(const ar::AudioRendererConfiguration& c, uint32_t format);
};

template <class H, class E, class D>
class PerformanceManagerOf : public PerformanceManager {
  public:
    explicit PerformanceManagerOf(const ar::AudioRendererConfiguration& c)
        : buffer_(static_cast<size_t>(BufferSize(c, sizeof(H) == sizeof(PerfHeaderV2) ? 2 : 1)), 0) {
        frame_size_ = static_cast<int32_t>(sizeof(E) * EntryCount(c) + sizeof(D) * kPerfMaxFrameDetails + sizeof(H));
        entries_per_frame_ = static_cast<int32_t>(EntryCount(c));
        frames_ = static_cast<int32_t>(buffer_.size() / static_cast<size_t>(frame_size_)) - 1;
        new_frame();
    }
    uint32_t CopyHistories(Span<uint8_t> out) override {
        if (out.IsEmpty()) return 0;
        int32_t next = 0;
        while (read_ != write_) {
            if (static_cast<size_t>(next) >= out.Length) break;
            uint8_t* in = history(read_);
            H in_h;
            std::memcpy(&in_h, in, sizeof(H));
            const int32_t need = static_cast<int32_t>(sizeof(H) + sizeof(E) * in_h.EntryCount + sizeof(D) * in_h.EntryDetailCount + sizeof(H));
            if (out.Length - static_cast<size_t>(next) < static_cast<size_t>(need)) break;
            const size_t header_at = static_cast<size_t>(next);
            next += static_cast<int32_t>(sizeof(H));
            int32_t total = 0, entries = 0, details = 0;
            for (int32_t i = 0; i < in_h.EntryCount; i++) {
                E e;
                std::memcpy(&e, in + sizeof(H) + sizeof(E) * static_cast<size_t>(i), sizeof(E));
                if (e.ProcessingTime == 0 && e.StartTime == 0) continue;  // a node the DSP never timed (it did not run)
                std::memcpy(out.Data + next, &e, sizeof(E));
                next += static_cast<int32_t>(sizeof(E));
                total += e.ProcessingTime;
                entries++;
            }
            for (int32_t i = 0; i < in_h.EntryDetailCount; i++) {
                D d;
                std::memcpy(&d, in + sizeof(H) + entries_size() + sizeof(D) * static_cast<size_t>(i), sizeof(D));
                if (d.ProcessingTime == 0 && d.StartTime == 0) continue;
                std::memcpy(out.Data + next, &d, sizeof(D));
                next += static_cast<int32_t>(sizeof(D));
                details++;
            }
            H h = in_h;
            h.Magic = kPerfMagic;
            h.TotalProcessingTime = total;
            h.NextOffset = next;
            h.EntryCount = entries;
            h.EntryDetailCount = details;
            std::memcpy(out.Data + header_at, &h, sizeof(H));
            read_ = (read_ + 1) % frames_;
        }
        if (static_cast<size_t>(next) < out.Length && out.Length - static_cast<size_t>(next) >= sizeof(H)) std::memset(out.Data + next, 0, sizeof(H));
        return static_cast<uint32_t>(next);
    }
    void SetTargetNodeId(int32_t t) override { target_ = t; }
    bool IsTargetNodeId(int32_t t) const override { return target_ == t; }
    bool GetNextEntry(PerfEntryAddresses& a, ar::PerformanceEntryType type, int32_t node) override {
        a = PerfEntryAddresses{};
        if (entry_ >= entries_per_frame_) return false;
        const size_t at = sizeof(H) + sizeof(E) * static_cast<size_t>(entry_);
        fill(a, at);
        E e{};
        e.EntryType = type;
        e.NodeId = node;
        std::memcpy(buffer_.data() + at, &e, sizeof(E));
        entry_++;
        return true;
    }
    bool GetNextEntry(PerfEntryAddresses& a, ar::PerformanceDetailType detail, ar::PerformanceEntryType type, int32_t node) override {
        a = PerfEntryAddresses{};
        if (detail_ >= kPerfMaxFrameDetails) return false;
        const size_t at = sizeof(H) + entries_size() + sizeof(D) * static_cast<size_t>(detail_);
        fill(a, at);
        D d{};
        d.DetailType = detail;
        d.EntryType = type;
        d.NodeId = node;
        std::memcpy(buffer_.data() + at, &d, sizeof(D));
        detail_++;
        return true;
    }
    // The frame just built goes into the history ring, with the frame's flags; a new frame starts.
    void TapFrame(bool behind, uint32_t dropped, uint64_t ticks) override {
        if (frames_ <= 0) return;
        const int32_t target = write_;
        write_ = (write_ + 1) % frames_;
        uint8_t* dst = history(target);
        std::memcpy(dst, buffer_.data(), static_cast<size_t>(frame_size_));
        const uint32_t index = history_index_;
        history_index_ = history_index_ == UINT32_MAX ? 0 : history_index_ + 1;
        H h;
        std::memcpy(&h, dst, sizeof(H));
        h.SetDspRunningBehind(behind);
        h.VoiceDropCount = dropped;
        h.SetStartRenderingTicks(ticks);
        h.SetIndex(index);
        std::memcpy(dst, &h, sizeof(H));
        new_frame();
    }

  private:
    size_t entries_size() const { return sizeof(E) * static_cast<size_t>(entries_per_frame_); }
    uint8_t* history(int32_t i) { return buffer_.data() + static_cast<size_t>(frame_size_) * static_cast<size_t>(i + 1); }
    void fill(PerfEntryAddresses& a, size_t at) {
        a.BaseMemory = reinterpret_cast<int32_t*>(buffer_.data());
        a.EntryCountOffset = kPerfEntryCountOffset;
        a.StartTimeOffset = static_cast<uint32_t>(at) + kPerfStartTimeOffset;
        a.ProcessingTimeOffset = static_cast<uint32_t>(at) + kPerfProcessingTimeOffset;
    }
    void new_frame() {
        entry_ = detail_ = 0;
        H h;
        std::memcpy(&h, buffer_.data(), sizeof(H));
        h.EntryCount = 0;
        h.EntryDetailCount = 0;
        std::memcpy(buffer_.data(), &h, sizeof(H));
    }
    std::vector<uint8_t> buffer_;  // the frame being built, then the history ring
    int32_t frame_size_ = 0, frames_ = 0, entries_per_frame_ = 0;
    int32_t target_ = 0, entry_ = 0, detail_ = 0, write_ = 0, read_ = 0;
    uint32_t history_index_ = 0;
};

inline std::unique_ptr<PerformanceManager> PerformanceManager::Create(const ar::AudioRendererConfiguration& c, uint32_t format) {
    if (format == 2) return std::make_unique<PerformanceManagerOf<PerfHeaderV2, PerfEntryV2, PerfDetailV2>>(c);
    if (format == 1) return std::make_unique<PerformanceManagerOf<PerfHeaderV1, PerfEntryV1, PerfDetailV1>>(c);
    NXAUDREN_FATAL("Unknown performance metrics data format version");
}

// What the generator reads besides the tables.
struct RendererContext {
    uint32_t ChannelCount = 2;  // the output device's
    BehaviourInfo* Behaviour = nullptr;
    Span<float> DepopBuffer;
    uint32_t MixBufferCount = 0;
    int32_t SessionId = 0;
    UpsamplerManager* Upsamplers = nullptr;
};

}  // namespace nxrt::audio_native
