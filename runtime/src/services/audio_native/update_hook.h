// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] updater (CONFIG_DEV.md): who reads the game's renderer updates. The port's AudioRenderSystem::Update calls in here when it
// isn't `ryujinx`:
//   native  our reader (updater.h) reads the update and writes the reply.
//   shadow  ours first, on the real state with a private reply buffer, then the state is put back and the port's reader runs on it
//           as before; the two resulting states and replies are compared and differences counted. The port's result is what the game
//           sees. One `audren: updater shadow:` line is logged every 600 updates. While a shadow update runs, the DSP waits (it
//           only runs between frames' updates, as before, but a frame can start a little late: testing only).
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "updater.h"

namespace nxrt::audio_native {

enum class UpdMode { Ryujinx, Native, Shadow };
UpdMode upd_mode();  // dsp_switch.cpp
// Held by the renderer thread while the DSP runs a frame, and by a shadow update for its whole length (the DSP writes the work buffer
// without the session's lock, and a shadow update copies and puts back all of it).
std::mutex& shadow_dsp_gate();  // dsp_switch.cpp

// Everything an update can change, to undo a shadow run and to compare two runs.
class UpdateSnapshot {
  public:
    void take(UpdateRefs& r) {
        work_.assign(r.work.begin(), r.work.end());
        flags_ = r.behaviour.GetFlags();
        revision_ = r.behaviour.UserRevision;
        r.behaviour.CopyErrorInfo(ar::Span<ar::BehaviourParameter::ErrorInfo>(errors_, ar::MaxErrorInfos), error_count_);
        behaviour_ = std::make_unique<ar::BehaviourInfo>(r.behaviour);
        perf_entry_ = r.perf ? r.perf->GetEntryCursor() : 0;
        perf_update_ = r.perf ? r.perf->GetUpdateCursor() : 0;
        fx_.clear();
        const bool results = r.behaviour.IsEffectInfoVersion2Supported();  // result states exist only then
        for (uint32_t i = 0; i < r.effects.GetCount(); i++) fx_.push_back(Fx::of(r.effects, i, results));
        sinks_.clear();
        for (uint32_t i = 0; i < r.sinks.GetCount(); i++) sinks_.push_back(Sink::of(*r.sinks.GetSinkSlot(static_cast<int32_t>(i))));
        mixes_ = std::make_unique<ar::MixContext>(r.mixes);
    }

    // Put the state back. Objects the run replaced come back from `replaced`; the replacements are destroyed.
    void restore(UpdateRefs& r, Replaced& replaced) const {
        std::memcpy(r.work.Data, work_.data(), work_.size());
        r.behaviour = *behaviour_;
        if (r.perf) r.perf->SetEntryCursor(perf_entry_), r.perf->SetUpdateCursor(perf_update_);
        for (uint32_t i = 0; i < r.effects.GetCount() && i < fx_.size(); i++) {
            std::unique_ptr<ar::BaseEffect>& slot = r.effects.GetEffect(static_cast<int>(i));
            if (slot.get() != fx_[i].object) slot = take_back(replaced.effects, fx_[i].object);
            fx_[i].put(r.effects, i);
        }
        for (uint32_t i = 0; i < r.sinks.GetCount() && i < sinks_.size(); i++) {
            std::unique_ptr<ar::BaseSink>& slot = r.sinks.GetSinkSlot(static_cast<int32_t>(i));
            if (slot.get() != sinks_[i].object) slot = take_back(replaced.sinks, sinks_[i].object);
            sinks_[i].put(*slot);
        }
        r.mixes = *mixes_;
    }

    // Same state? On a difference, `where` names the first part that differed.
    bool same(const UpdateSnapshot& o, const char*& where) const {
        if (work_ != o.work_) return where = "work buffer", false;
        if (flags_ != o.flags_ || revision_ != o.revision_ || error_count_ != o.error_count_ ||
            std::memcmp(errors_, o.errors_, sizeof(errors_)) != 0)
            return where = "behaviour and errors", false;
        if (perf_entry_ != o.perf_entry_ || perf_update_ != o.perf_update_) return where = "performance", false;
        if (fx_.size() != o.fx_.size()) return where = "effects", false;
        for (size_t i = 0; i < fx_.size(); i++)
            if (!fx_[i].same(o.fx_[i])) return where = "effects", false;
        if (sinks_.size() != o.sinks_.size()) return where = "sinks", false;
        for (size_t i = 0; i < sinks_.size(); i++)
            if (!sinks_[i].same(o.sinks_[i])) return where = "sinks", false;
        return true;
    }

  private:
    template <class T>
    static std::unique_ptr<T> take_back(std::vector<std::unique_ptr<T>>& kept, const T* object) {
        for (auto& k : kept)
            if (k.get() == object) return std::move(k);
        NXAUDREN_FATAL("audio_native: shadow restore lost an object");
    }

    // An effect's update-visible fields. Its DSP state (reverb lines etc.) belongs to the DSP and is not touched by an update.
    struct Fx {
        const ar::BaseEffect* object = nullptr;
        ar::EffectType type{};
        bool enabled = false, unmapped = false;
        ar::UsageState usage{};
        int32_t mix = 0;
        uint32_t order = 0;
        std::vector<ar::AddressInfo> work;
        uint8_t param[0xA0] = {};
        ar::AuxiliaryBufferAddresses aux{};
        ar::EffectResultState cpu{}, dsp{};
        bool results = false;

        // The effect's Parameter (and aux/capture addresses), by type.
        template <class F>
        static void visit(ar::BaseEffect& e, F&& f) {
            switch (e.Type) {
                case ar::EffectType::BufferMix: f(static_cast<ar::BufferMixEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::AuxiliaryBuffer: {
                    auto& a = static_cast<ar::AuxiliaryBufferEffect&>(e);
                    f(a.Parameter, &a.State);
                    break;
                }
                case ar::EffectType::CaptureBuffer: {
                    auto& a = static_cast<ar::CaptureBufferEffect&>(e);
                    f(a.Parameter, &a.State);
                    break;
                }
                case ar::EffectType::Delay: f(static_cast<ar::DelayEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::Reverb: f(static_cast<ar::ReverbEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::Reverb3d: f(static_cast<ar::Reverb3dEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::BiquadFilter: f(static_cast<ar::BiquadFilterEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::Limiter: f(static_cast<ar::LimiterEffect&>(e).Parameter, nullptr); break;
                case ar::EffectType::Compressor: f(static_cast<ar::CompressorEffect&>(e).Parameter, nullptr); break;
                default: break;
            }
        }
        static Fx of(ar::EffectContext& c, uint32_t i, bool results) {
            ar::BaseEffect& e = *c.GetEffect(static_cast<int>(i));
            Fx f;
            f.object = &e, f.type = e.Type, f.enabled = e.IsEnabled, f.unmapped = e.BufferUnmapped, f.usage = e.UsageState;
            f.mix = e.MixId, f.order = e.ProcessingOrder, f.work = EffectAccess::work(e);
            visit(e, [&](auto& prm, ar::AuxiliaryBufferAddresses* aux) {
                static_assert(sizeof(prm) <= sizeof(f.param));
                std::memcpy(f.param, &prm, sizeof(prm));
                if (aux) f.aux = *aux;
            });
            f.results = results;
            if (results) f.cpu = c.GetState(static_cast<int>(i)), f.dsp = c.GetDspState(static_cast<int>(i));
            return f;
        }
        void put(ar::EffectContext& c, uint32_t i) const {
            ar::BaseEffect& e = *c.GetEffect(static_cast<int>(i));
            e.IsEnabled = enabled, e.BufferUnmapped = unmapped, e.UsageState = usage, e.MixId = mix, e.ProcessingOrder = order;
            EffectAccess::work(e) = work;
            visit(e, [&](auto& prm, ar::AuxiliaryBufferAddresses* a) {
                std::memcpy(&prm, param, sizeof(prm));
                if (a) *a = aux;
            });
            if (results) c.GetState(static_cast<int>(i)) = cpu, c.GetDspState(static_cast<int>(i)) = dsp;
        }
        bool same(const Fx& o) const {
            if (type != o.type || enabled != o.enabled || unmapped != o.unmapped || usage != o.usage || mix != o.mix || order != o.order)
                return false;
            if (work.size() != o.work.size() || std::memcmp(work.data(), o.work.data(), work.size() * sizeof(ar::AddressInfo)) != 0) return false;
            return std::memcmp(param, o.param, sizeof(param)) == 0 && std::memcmp(&aux, &o.aux, sizeof(aux)) == 0 &&
                   std::memcmp(&cpu, &o.cpu, sizeof(cpu)) == 0 && std::memcmp(&dsp, &o.dsp, sizeof(dsp)) == 0;
        }
    };

    struct Sink {
        const ar::BaseSink* object = nullptr;
        std::unique_ptr<ar::BaseSink> copy;
        static Sink of(ar::BaseSink& k) {
            Sink s;
            s.object = &k;
            if (k.Type == ar::SinkType::CircularBuffer) s.copy = std::make_unique<ar::CircularBufferSink>(static_cast<ar::CircularBufferSink&>(k));
            else if (k.Type == ar::SinkType::Device) s.copy = std::make_unique<ar::DeviceSink>(static_cast<ar::DeviceSink&>(k));
            else s.copy = std::make_unique<ar::BaseSink>(k);
            return s;
        }
        void put(ar::BaseSink& k) const {
            if (k.Type == ar::SinkType::CircularBuffer) static_cast<ar::CircularBufferSink&>(k) = static_cast<const ar::CircularBufferSink&>(*copy);
            else if (k.Type == ar::SinkType::Device) static_cast<ar::DeviceSink&>(k) = static_cast<const ar::DeviceSink&>(*copy);
            else k = *copy;
        }
        bool same(const Sink& o) const {
            const ar::BaseSink &a = *copy, &b = *o.copy;
            if (a.Type != b.Type || a.IsUsed != b.IsUsed || a.ShouldSkip != b.ShouldSkip || a.NodeId != b.NodeId) return false;
            if (a.Type == ar::SinkType::CircularBuffer) {
                auto &x = static_cast<const ar::CircularBufferSink&>(a), &y = static_cast<const ar::CircularBufferSink&>(b);
                return std::memcmp(&x.Parameter, &y.Parameter, sizeof(x.Parameter)) == 0 && x.CurrentWriteOffset == y.CurrentWriteOffset &&
                       std::memcmp(&x.CircularBufferAddressInfo, &y.CircularBufferAddressInfo, sizeof(ar::AddressInfo)) == 0 &&
                       SinkAccess::last_written(x) == SinkAccess::last_written(y);
            }
            if (a.Type == ar::SinkType::Device) {
                auto &x = static_cast<const ar::DeviceSink&>(a), &y = static_cast<const ar::DeviceSink&>(b);
                return std::memcmp(&x.Parameter, &y.Parameter, sizeof(x.Parameter)) == 0 && x.DownMixCoefficients == y.DownMixCoefficients &&
                       x.UpsamplerInfo == y.UpsamplerInfo;
            }
            return true;
        }
    };

    std::vector<uint8_t> work_;
    uint64_t flags_ = 0;
    int32_t revision_ = 0;
    ar::BehaviourParameter::ErrorInfo errors_[ar::MaxErrorInfos] = {};
    uint32_t error_count_ = 0;
    std::unique_ptr<ar::BehaviourInfo> behaviour_;
    uint64_t perf_entry_ = 0, perf_update_ = 0;
    std::vector<Fx> fx_;
    std::vector<Sink> sinks_;
    std::unique_ptr<ar::MixContext> mixes_;
};

struct UpdStats {
    uint64_t updates = 0, result_differs = 0, reply_differs = 0, state_differs = 0, differ_updates = 0;
    const char* last_state_where = "";
};
UpdStats updater_stats();
void note_updater_shadow(bool result_differs, bool reply_differs, bool state_differs, const char* where);

}  // namespace nxrt::audio_native
