// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer = shadow: each game session gets one of our sessions and one of the Ryujinx.Audio port's, fed the same updates and
// rendered in step on our audio thread (manager.h). The port's answers go to the game and the port's samples to the device; ours are
// compared with them:
//   per update  the result code and the reply bytes (with performance metrics on, the history size in the reply is left out: it counts
//               timed entries, and the two DSPs take different times; the performance history itself is not compared, for the same
//               reason; the tests compare it with a fake clock);
//   per frame   the samples the device sink sends to the device, and what our DSP would write to the game's memory (circular buffer
//               sinks, aux send rings, capture rings, their info blocks): ours runs first on private copies of that memory (bridge.h
//               Memory, guest mode), then the port's on the real memory, then the copies are compared and dropped.
// One `audren: shadow:` line every 10 s of audio sums what differed.
//
// The port session is opened without the port's manager threads (PortAccess, a friend of the port's classes): only our thread renders.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "../audren/Server/AudioRenderSystem.h"
#include "../audren/Server/AudioRendererManager.h"
#include "manager.h"
#include "audio_log.h"
#include "session.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

// The work buffer size our session asks for (session.h, layout) is written from the port's object sizes; they must stay the port's (the
// game sizes its buffer from the answer). Here, where both are visible, so every build that has the port checks them.
static_assert(layout::kVoiceInfo == sizeof(ar::VoiceInfo) && layout::kAlign == ar::VoiceInfo::Alignment);
static_assert(layout::kVoiceChannelResource == sizeof(ar::VoiceChannelResource) && layout::kAlign == ar::VoiceChannelResource::Alignment);
static_assert(layout::kVoiceState == sizeof(ar::VoiceState) && layout::kAlign == ar::VoiceState::Align);
static_assert(layout::kMixInfo == sizeof(ar::MixInfo) && layout::kAlign == ar::MixInfo::Alignment);
static_assert(layout::kMemoryPoolInfo == sizeof(ar::MemoryPoolInfo) && layout::kAlign == ar::MemoryPoolInfo::Alignment);
static_assert(layout::kSplitterState == sizeof(ar::SplitterState) && layout::kAlign == ar::SplitterState::Alignment);
static_assert(layout::kSplitterDestinationV1 == sizeof(ar::SplitterDestinationVersion1) && layout::kAlign == ar::SplitterDestinationVersion1::Alignment);
static_assert(layout::kSplitterDestinationV2 == sizeof(ar::SplitterDestinationVersion2) && layout::kAlign == ar::SplitterDestinationVersion2::Alignment);
static_assert(layout::kBiquadFilterState == sizeof(ar::BiquadFilterState));

// What the shadow needs of the port's private parts.
struct PortAccess {
    // A port session on `m` (whose threads never start): the id, the session, its Initialize. The processor gets devices that only report
    // their channel count (the port reads it when it builds a frame); the port renders to the device given to frame() instead.
    static ar::ResultCode open(ar::AudioRendererManager& m, std::unique_ptr<ar::AudioRenderSystem>& out, ar::AudioRendererConfiguration c,
                               uint64_t work_address, uint64_t work_size, uint64_t aruid, ar::IWritableEvent* event, uint32_t channels);
    // The port's SendCommands without the queue: the frame's command list when the session is active, else null.
    static std::unique_ptr<ar::CommandList> generate(ar::AudioRenderSystem& s) {
        std::lock_guard<std::mutex> hold(s._lock);
        if (!s._isActive) return nullptr;
        return s.GenerateCommandList();
    }
};

class ChannelsOnlyDevice : public ar::IHardwareDevice {
  public:
    explicit ChannelsOnlyDevice(uint32_t channels) : channels_(channels) {}
    void SetVolume(float) override {}
    float GetVolume() override { return 1.0f; }
    uint32_t GetSampleRate() override { return static_cast<uint32_t>(ar::Constants::TargetSampleRate); }
    uint32_t GetChannelCount() override { return channels_; }
    void AppendBuffer(ar::Span<const int16_t>, uint32_t) override {}

  private:
    uint32_t channels_;
};

inline ar::ResultCode PortAccess::open(ar::AudioRendererManager& m, std::unique_ptr<ar::AudioRenderSystem>& out, ar::AudioRendererConfiguration c,
                                       uint64_t work_address, uint64_t work_size, uint64_t aruid, ar::IWritableEvent* event, uint32_t channels) {
    out.reset();
    if (m.Processor.OutputDevices.size() < static_cast<size_t>(ar::Constants::AudioRendererSessionCountMax)) {
        m.Processor.OutputDevices.resize(static_cast<size_t>(ar::Constants::AudioRendererSessionCountMax));
        for (auto& d : m.Processor.OutputDevices) d = std::make_unique<ChannelsOnlyDevice>(channels);
    }
    const int32_t id = m.AcquireSessionId();
    auto s = std::make_unique<ar::AudioRenderSystem>(m, event);
    const ar::ResultCode r = s->Initialize(c, 0, std::vector<uint8_t>(static_cast<size_t>(work_size), 0), work_address, work_size, id, aruid);
    if (r != ar::ResultCode::Success) return r;  // the session's destructor gives the id back (as in the port's OpenAudioRenderer)
    out = std::move(s);
    return r;
}

// A device that keeps the last frame's samples and passes them on (or only keeps them, without a device).
class TeeDevice : public ar::IHardwareDevice {
  public:
    ar::IHardwareDevice* to = nullptr;
    std::vector<int16_t> samples;
    uint32_t channels = 2;
    void SetVolume(float v) override {
        if (to) to->SetVolume(v);
    }
    float GetVolume() override { return to ? to->GetVolume() : 1.0f; }
    uint32_t GetSampleRate() override { return to ? to->GetSampleRate() : static_cast<uint32_t>(ar::Constants::TargetSampleRate); }
    uint32_t GetChannelCount() override { return to ? to->GetChannelCount() : channels; }
    void AppendBuffer(ar::Span<const int16_t> data, uint32_t ch) override {
        samples.insert(samples.end(), data.begin(), data.end());
        if (to) to->AppendBuffer(data, ch);
    }
    int64_t GetQueuedNanoseconds() override { return to ? to->GetQueuedNanoseconds() : -1; }
};

// The comparison totals (all shadow sessions), logged every 10 s of audio.
struct ShadowStats {
    uint64_t updates = 0, results = 0, replies = 0, differ_updates = 0, frames = 0, outputs = 0, guest = 0, skipped = 0, differ_frames = 0;
};
inline std::mutex& shadow_stats_lock() {
    static std::mutex& m = *new std::mutex;  // never destroyed: the audio thread may log at exit
    return m;
}
inline ShadowStats& shadow_stats() {
    static ShadowStats s;
    return s;
}
inline ShadowStats shadow_stats_snapshot() {
    std::lock_guard<std::mutex> hold(shadow_stats_lock());
    return shadow_stats();
}

// One game session in shadow mode.
class ShadowSession : public Renderable {
  public:
    // Runs f with no frame or update of either side in between (the game's small setters, which change both sides).
    template <class F> void paired(F&& f) {
        std::lock_guard<std::mutex> pair(pair_lock_);
        f();
    }
    ShadowSession(std::unique_ptr<Session> ours, std::unique_ptr<ar::AudioRenderSystem> port, bool perf)
        : ours_(std::move(ours)), port_(std::move(port)), perf_(perf) {}

    Session& ours() { return *ours_; }
    ar::AudioRenderSystem& port() { return *port_; }

    // The game's update: ours first into private buffers, then the port's into the game's (its answer is the one returned). Both under
    // pair_lock_, so that no frame is built between the two sides' updates.
    ar::ResultCode Update(ar::Span<uint8_t> out, ar::Span<uint8_t> perf_out, ar::Span<const uint8_t> in) {
        std::lock_guard<std::mutex> pair(pair_lock_);
        my_out_.assign(out.Length, 0);
        my_perf_.assign(perf_out.Length, 0);
        const ar::ResultCode mine = ours_->Update(ar::Span<uint8_t>(my_out_.data(), my_out_.size()), ar::Span<uint8_t>(my_perf_.data(), my_perf_.size()), in);
        const ar::ResultCode theirs = port_->Update(out, perf_out, in);
        const bool result_differs = mine != theirs;
        bool reply_differs = false;
        if (!result_differs && out.Length) {
            if (perf_) mask_history_size(out.Data);
            reply_differs = std::memcmp(my_out_.data(), out.Data, out.Length) != 0;
            if (perf_) restore_history_size(out.Data);
        }
        std::lock_guard<std::mutex> hold(shadow_stats_lock());
        ShadowStats& s = shadow_stats();
        s.updates++;
        s.results += result_differs;
        s.replies += reply_differs;
        s.differ_updates += result_differs || reply_differs;
        return theirs;
    }

    // Both sides' frames under pair_lock_ (no update comes between them).
    bool generate(ar::IHardwareDevice* device) override {
        capture_.samples.clear();
        capture_.channels = device != nullptr ? device->GetChannelCount() : 2;
        std::lock_guard<std::mutex> pair(pair_lock_);
        mine_ = ours_->generate(&capture_);
        list_ = PortAccess::generate(*port_);
        return mine_ || list_ != nullptr;
    }

    void render(ar::IHardwareDevice* device) override {
        if (mine_) ours_->render(&capture_, /*guest_shadow=*/true);
        tee_.to = device;
        tee_.samples.clear();
        const bool theirs = list_ != nullptr;
        if (theirs) list_->Process(&tee_);
        list_.reset();
        const bool guest_same = ours_->dsp().guest_compare_and_drop();
        std::lock_guard<std::mutex> hold(shadow_stats_lock());
        ShadowStats& s = shadow_stats();
        s.frames++;
        if (mine_ != theirs) {
            s.skipped++;  // the game started or stopped the session between the two sides' frames
        } else {
            const bool output = capture_.samples != tee_.samples;
            s.outputs += output;
            s.guest += !guest_same;
            s.differ_frames += output || !guest_same;
        }
        log_locked(s);
    }

  private:
    // The reply's performance status (history size): after the pool, voice, effect, mix and sink statuses.
    size_t history_size_offset(const uint8_t* out) const {
        ar::UpdateDataHeader h;
        std::memcpy(&h, out, sizeof(h));
        return sizeof(h) + h.memory_pools_size + h.voices_size + h.effects_size + h.mixes_size + h.sinks_size;
    }
    void mask_history_size(uint8_t* out) {
        const size_t at = history_size_offset(out);
        if (at + 4 > my_out_.size()) return;
        std::memcpy(&saved_, out + at, 4);
        std::memcpy(out + at, my_out_.data() + at, 4);
        masked_at_ = at;
    }
    void restore_history_size(uint8_t* out) {
        if (masked_at_ != SIZE_MAX) std::memcpy(out + masked_at_, &saved_, 4);
        masked_at_ = SIZE_MAX;
    }

    static void log_locked(ShadowStats& s) {
        static ShadowStats last;
        if (s.frames - last.frames < 2000) return;  // 10 s of 5 ms frames
        audio_logf(nxrt::LogLevel::Info, "audren",
                   "shadow: %llu updates (%llu result codes, %llu replies differed), %llu frames (%llu device outputs, %llu game-memory writes "
                   "differed, %llu with one side stopped); since start %llu of %llu updates and %llu of %llu frames differed",
                   static_cast<unsigned long long>(s.updates - last.updates), static_cast<unsigned long long>(s.results - last.results),
                   static_cast<unsigned long long>(s.replies - last.replies), static_cast<unsigned long long>(s.frames - last.frames),
                   static_cast<unsigned long long>(s.outputs - last.outputs), static_cast<unsigned long long>(s.guest - last.guest),
                   static_cast<unsigned long long>(s.skipped - last.skipped), static_cast<unsigned long long>(s.differ_updates),
                   static_cast<unsigned long long>(s.updates), static_cast<unsigned long long>(s.differ_frames),
                   static_cast<unsigned long long>(s.frames));
        last = s;
    }

    std::mutex pair_lock_;  // one side's update or frame never runs alone: held across both sides' Update, and across both generates
    std::unique_ptr<Session> ours_;
    std::unique_ptr<ar::AudioRenderSystem> port_;
    bool perf_;
    std::vector<uint8_t> my_out_, my_perf_;
    uint32_t saved_ = 0;
    size_t masked_at_ = SIZE_MAX;
    TeeDevice capture_, tee_;
    std::unique_ptr<ar::CommandList> list_;
    bool mine_ = false;
};

}  // namespace nxrt::audio_native
