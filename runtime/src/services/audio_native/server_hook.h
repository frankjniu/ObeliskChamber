// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] generator (CONFIG_DEV.md): who builds each frame's command list. The port's AudioRenderSystem::GenerateCommandList calls in
// here when it isn't `ryujinx`:
//   native  our generator (generator.h) builds the records, our DSP runs them; the port's command list stays empty. Voice dropping
//           (a console DSP-time budget, estimated by the port per command) is not done: the PC renders every voice.
//   shadow  first ours, on a snapshot of the server state, then the port's on the real state; the two lists (before voice dropping)
//           and the two resulting states are compared and differences counted, then the snapshot is thrown away. The port's list is
//           what runs. One `audren: generator shadow:` line is logged every 10 s of audio.
// Generation and the DSP never overlap (the renderer thread generates every session, then waits for the DSP), so the snapshot can
// copy and put back the whole server work buffer.
#pragma once
#include <cstring>
#include <memory>
#include <vector>

#include "generator.h"

namespace nxrt::audio_native {

enum class GenMode { Ryujinx, Native, Shadow };
GenMode gen_mode();  // [audio] generator, read once (dsp_switch.cpp)

// Everything the generators read and change.
struct ServerRefs {
    std::vector<uint8_t>& work;  // voices, channel resources, voice states, mixes, splitters, memory pools, mix and depop buffers
    ar::RendererSystemContext& ctx;
    ar::VoiceContext& voices;
    ar::MixContext& mixes;
    ar::EffectContext& effects;
    ar::SinkContext& sinks;
    ar::SplitterContext& splitters;
    ar::PerformanceManager* perf;
    uint32_t sample_count;
};

// The server state that command generation can change: the work buffer, and outside it each effect's usage, parameter status and
// statistics-reset flag, each sink, and the performance manager's entry cursors (the entries are in the work buffer).
class Snapshot {
  public:
    void take(ServerRefs& s) {
        work_.assign(s.work.begin(), s.work.end());
        perf_cursor_ = s.perf ? s.perf->GetEntryCursor() : 0;
        fx_.clear();
        for (uint32_t i = 0; i < s.effects.GetCount(); i++) {
            ar::BaseEffect& e = *s.effects.GetEffect(static_cast<int>(i));
            fx_.push_back({e.Type, e.UsageState, status_of(e), reset_of(e)});
        }
        circular_.clear();
        device_.clear();
        for (uint32_t i = 0; i < s.sinks.GetCount(); i++) {
            ar::BaseSink& k = s.sinks.GetSink(static_cast<int32_t>(i));
            if (k.Type == ar::SinkType::CircularBuffer) circular_.push_back(std::make_unique<ar::CircularBufferSink>(static_cast<ar::CircularBufferSink&>(k)));
            else circular_.push_back(nullptr);
            if (k.Type == ar::SinkType::Device) device_.push_back(static_cast<ar::DeviceSink&>(k).UpsamplerInfo);
            else device_.push_back(nullptr);
        }
    }
    void restore(ServerRefs& s) const {
        std::memcpy(s.work.data(), work_.data(), work_.size());
        if (s.perf) s.perf->SetEntryCursor(perf_cursor_);
        for (uint32_t i = 0; i < s.effects.GetCount() && i < fx_.size(); i++) {
            ar::BaseEffect& e = *s.effects.GetEffect(static_cast<int>(i));
            e.UsageState = fx_[i].usage;
            set_status(e, fx_[i].status);
            set_reset(e, fx_[i].reset);
        }
        for (uint32_t i = 0; i < s.sinks.GetCount() && i < circular_.size(); i++) {
            ar::BaseSink& k = s.sinks.GetSink(static_cast<int32_t>(i));
            if (k.Type == ar::SinkType::CircularBuffer && circular_[i]) static_cast<ar::CircularBufferSink&>(k) = *circular_[i];
            if (k.Type == ar::SinkType::Device) static_cast<ar::DeviceSink&>(k).UpsamplerInfo = device_[i];
        }
    }
    // Same state? On a difference, `where` says what differed first.
    bool same(const Snapshot& o, const char*& where) const {
        if (work_.size() != o.work_.size() || std::memcmp(work_.data(), o.work_.data(), work_.size()) != 0) return where = "work buffer", false;
        if (perf_cursor_ != o.perf_cursor_) return where = "performance entries", false;
        for (size_t i = 0; i < fx_.size() && i < o.fx_.size(); i++)
            if (fx_[i].usage != o.fx_[i].usage || fx_[i].status != o.fx_[i].status || fx_[i].reset != o.fx_[i].reset) return where = "effect status", false;
        for (size_t i = 0; i < circular_.size() && i < o.circular_.size(); i++) {
            if (!circular_[i] || !o.circular_[i]) continue;
            if (circular_[i]->CurrentWriteOffset != o.circular_[i]->CurrentWriteOffset) return where = "circular sink", false;
        }
        for (size_t i = 0; i < device_.size() && i < o.device_.size(); i++)
            if (device_[i] != o.device_[i]) return where = "device sink", false;
        return true;
    }

  private:
    struct Fx {
        ar::EffectType type;
        ar::UsageState usage;
        ar::UsageState status;
        bool reset;  // Limiter/Compressor Parameter.statistics_reset (cleared by UpdateForCommandGeneration)
    };
    static bool reset_of(ar::BaseEffect& e) {
        switch (e.Type) {
            case ar::EffectType::Limiter: return static_cast<ar::LimiterEffect&>(e).Parameter.statistics_reset;
            case ar::EffectType::Compressor: return static_cast<ar::CompressorEffect&>(e).Parameter.statistics_reset;
            default: return false;
        }
    }
    static void set_reset(ar::BaseEffect& e, bool r) {
        switch (e.Type) {
            case ar::EffectType::Limiter: static_cast<ar::LimiterEffect&>(e).Parameter.statistics_reset = r; break;
            case ar::EffectType::Compressor: static_cast<ar::CompressorEffect&>(e).Parameter.statistics_reset = r; break;
            default: break;
        }
    }
    static ar::UsageState status_of(ar::BaseEffect& e) {
        switch (e.Type) {
            case ar::EffectType::Delay: return static_cast<ar::DelayEffect&>(e).Parameter.status;
            case ar::EffectType::Reverb: return static_cast<ar::ReverbEffect&>(e).Parameter.status;
            case ar::EffectType::Reverb3d: return static_cast<ar::Reverb3dEffect&>(e).Parameter.parameter_status;
            case ar::EffectType::BiquadFilter: return static_cast<ar::BiquadFilterEffect&>(e).Parameter.status;
            case ar::EffectType::Limiter: return static_cast<ar::LimiterEffect&>(e).Parameter.status;
            case ar::EffectType::Compressor: return static_cast<ar::CompressorEffect&>(e).Parameter.status;
            default: return ar::UsageState::Invalid;
        }
    }
    static void set_status(ar::BaseEffect& e, ar::UsageState s) {
        switch (e.Type) {
            case ar::EffectType::Delay: static_cast<ar::DelayEffect&>(e).Parameter.status = s; break;
            case ar::EffectType::Reverb: static_cast<ar::ReverbEffect&>(e).Parameter.status = s; break;
            case ar::EffectType::Reverb3d: static_cast<ar::Reverb3dEffect&>(e).Parameter.parameter_status = s; break;
            case ar::EffectType::BiquadFilter: static_cast<ar::BiquadFilterEffect&>(e).Parameter.status = s; break;
            case ar::EffectType::Limiter: static_cast<ar::LimiterEffect&>(e).Parameter.status = s; break;
            case ar::EffectType::Compressor: static_cast<ar::CompressorEffect&>(e).Parameter.status = s; break;
            default: break;
        }
    }
    std::vector<uint8_t> work_;
    uint64_t perf_cursor_ = 0;
    std::vector<Fx> fx_;
    std::vector<std::unique_ptr<ar::CircularBufferSink>> circular_;
    std::vector<ar::UpsamplerInfo*> device_;
};

// Our generator over the whole frame (the port's order: clear, voices, sub mixes, final mix, sinks).
inline void generate(ServerRefs& s, ar::CommandList& list, Frame& out) {
    out.clear();
    s.voices.Sort();
    Generator g(out, s.sample_count, s.ctx, s.voices, s.mixes, s.effects, s.sinks, s.splitters, s.perf);
    g.voices();
    g.sub_mixes();
    g.final_mixes();
    g.sinks(list);
}

// The shadow needs every state change to be undoable: not at another output rate (the upsampler allocation lives outside the work
// buffer). Performance entries live in the work buffer and their cursors are in the snapshot.
inline bool shadow_supported(const ServerRefs&, const ar::CommandList& list) { return list.SampleRate == 48000; }

// Compare our frame with the port's list (before voice dropping). Returns the index of the first record that differs, or -1.
inline int64_t first_difference(const Frame& ours, const ar::CommandList& theirs) {
    Record r;
    const size_t n = std::max(ours.records.size(), theirs.Commands.size());
    for (size_t i = 0; i < n; i++) {
        if (i >= ours.records.size() || i >= theirs.Commands.size()) return static_cast<int64_t>(i);
        to_record(*theirs.Commands[i], r);
        const Record& o = ours.records[i];
        if (o.node != r.node || o.port_type != r.port_type || o.enabled != r.enabled || !(o.cmd == r.cmd)) return static_cast<int64_t>(i);
    }
    return -1;
}

// Shadow results, logged by dsp_switch.cpp.
struct GenStats {
    uint64_t frames = 0, skipped = 0, list_differs = 0, state_differs = 0, differ_frames = 0;
    uint64_t by_type[64] = {};  // first differing record's port type
    const char* last_state_where = "";
};
GenStats generator_stats();  // a copy, for tests
void note_generator_shadow(bool skipped, int64_t first_diff, uint8_t diff_type, const char* state_where, const ar::CommandList& list);

}  // namespace nxrt::audio_native
