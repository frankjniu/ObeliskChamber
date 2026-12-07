// SPDX-License-Identifier: GPL-3.0-or-later
// Step 3 of replacing the Ryujinx.Audio port: our own update of the mix graph. It reads the splitter part of the game's update (splitter
// states and their destination lists), updates each mix's volumes, destination and effect order, keeps the mix graph's edges, and sorts
// the mixes (by distance from the final mix, or topologically when splitters are in use). The state stays in the port's objects in the
// work buffer, laid out byte for byte as the port lays it out, because the port's generator, its DSP and the shadow comparison read it;
// GraphAccess (a friend of MixContext, NodeStates and SplitterContext) reaches the parts the port keeps private.
//
// The rules follow Ryujinx.Audio's SplitterContext, SplitterState, SplitterDestination, MixInfo, MixContext and NodeStates (Ryujinx,
// MIT). Our code. On valid input the result is the same as the port's, checked in tests/test_audio_native_server.cpp and
// test_audio_native_graph.cpp and, in play, by [audio] updater = shadow. Deliberate differences, on bad game input only: a splitter
// destination id out of range is skipped (the port reads past its array), a splitter destination's mix id at or past the mix count adds
// no edge, and an effect whose processing order equals the order array's size ends the walk (the port writes the next mix's first slot).
// A mix's own id and its destination mix id are used unchecked, as in the port (the update's mix checks bound the destination).
#pragma once
#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "../audren/Server/StateUpdater.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

struct GraphAccess {
    static uint32_t splitter_count(const ar::SplitterContext& s) { return static_cast<uint32_t>(s._splitters.Length); }
    static uint32_t destination_total(const ar::SplitterContext& s) {
        return static_cast<uint32_t>(s._splitterDestinationsV2.IsEmpty() ? s._splitterDestinationsV1.Length : s._splitterDestinationsV2.Length);
    }
    static ar::Span<int32_t> sorted(ar::MixContext& m) { return m._sortedMixes; }
    // The sort's counters kept in the NodeStates object itself (not in the work buffer), for tests.
    static int32_t tsort_count(const ar::NodeStates& n) { return n._tsortResultIndex; }
    static int32_t stack_depth(const ar::NodeStates& n) { return n._stack.GetCurrentCount(); }

    // Depth-first topological sort of the mix graph into the node states' own storage (bit sets, result array and stack), so the work
    // buffer ends up as the port leaves it. Mixes are pushed in index order and finished after their destinations; a mix reached again
    // while still open is a cycle, which clears the result and fails.
    static bool tsort(ar::NodeStates& n, const ar::EdgeMatrix& edges) {
        auto reset = [&] {
            n._discovered.Reset();
            n._finished.Reset();
            n._tsortResultIndex = 0;
            n._resultArray.Fill(-1);
        };
        reset();
        if (n._nodeCount <= 0) return true;
        auto& open = n._discovered;
        auto& done = n._finished;
        auto& stack = n._stack;
        for (int32_t i = 0; i < n._nodeCount; i++) {
            if (!open.Test(i) && !done.Test(i)) stack.Push(i);
            while (stack.GetCurrentCount() > 0) {
                const int32_t top = stack.Top();
                if (open.Test(top)) {  // all its destinations are done
                    open.Reset(top);
                    done.Set(top);
                    n._resultArray[static_cast<size_t>(n._tsortResultIndex++)] = top;
                    stack.Pop();
                } else if (done.Test(top)) {  // pushed twice, finished through the other path
                    stack.Pop();
                } else {
                    open.Set(top);
                    for (int32_t j = 0; j < edges.GetNodeCount(); j++) {
                        if (!edges.Connected(top, j)) continue;
                        if (open.Test(j)) {
                            reset();
                            return false;
                        }
                        if (!done.Test(j)) stack.Push(j);
                    }
                }
            }
        }
        return true;
    }
};

// The splitter destination at `id`, or a null one when the id is out of range.
inline ar::SplitterDestination splitter_destination(ar::SplitterContext& sp, int32_t id) {
    if (id < 0 || static_cast<uint32_t>(id) >= GraphAccess::destination_total(sp)) return ar::SplitterDestination();
    return sp.GetDestination(id);
}

// One splitter destination's volumes, destination mix and (version 2) filters.
template <class P>
void splitter_destination_update(ar::SplitterContext& sp, const P& p) {
    using I = ar::ISplitterDestinationInParameter<P>;
    ar::SplitterDestination d = splitter_destination(sp, I::Id(p));
    if (d.IsNull()) return;
    auto apply = [&](auto& dst) {
        if (dst.Id != I::Id(p)) return;
        dst.DestinationId = I::DestinationId(p);
        I::MixBufferVolume(p).CopyTo(dst.MixBufferVolume());
        if constexpr (std::is_same_v<std::decay_t<decltype(dst)>, ar::SplitterDestinationVersion2>) {
            const auto f = I::BiquadFilters2(p);
            dst.GetBiquadFilterParameter(0) = f[0];
            dst.GetBiquadFilterParameter(1) = f[1];
        }
        // Without the explicit reset flag, the ramp restarts when the destination comes into use.
        const bool reset = sp.IsSplitterPrevVolumeResetSupported ? I::ResetPrevVolume(p) : (!dst.IsUsed && I::IsUsed(p));
        if (reset) {
            dst.MixBufferVolume().CopyTo(dst.PreviousMixBufferVolume());
            dst.NeedToUpdateInternalState = false;
        }
        dst.IsUsed = I::IsUsed(p);
    };
    if (auto* v2 = d.GetV2RefOrNull()) apply(*v2);
    else apply(*d.GetV1RefOrNull());
}

// One splitter: its destination list is rebuilt from the ids that follow the parameter. Before the splitter bug fix revision, the
// count is capped at the destinations per splitter. A splitter given no destinations keeps its old count (as the port does).
inline void splitter_state_update(ar::SplitterContext& sp, ar::SplitterState& s, const ar::SplitterInParameter& p, ar::SequenceReader& in) {
    s.ClearLinks();
    const int32_t count = sp.IsBugFixed ? p.destination_count : std::min(sp.GetDestinationCountPerStateForCompatibility(), p.destination_count);
    if (count > 0) {
        ar::SplitterDestination prev;
        for (int32_t i = 0; i < count; i++) {
            int32_t id = 0;
            in.ReadLittleEndian(id);
            ar::SplitterDestination d = splitter_destination(sp, id);
            if (d.IsNull()) continue;
            if (prev.IsNull()) s.SetDestination(d);
            else if (auto* v2 = prev.GetV2RefOrNull()) v2->Link(*d.GetV2RefOrNull());
            else prev.GetV1RefOrNull()->Link(*d.GetV1RefOrNull());
            prev = d;
        }
        s.DestinationCount = count;
    }
    if (count < p.destination_count) in.Advance(static_cast<int64_t>(p.destination_count - count) * static_cast<int64_t>(sizeof(int32_t)));
    if (p.id == s.Id) {
        s.SampleRate = p.sample_rate;
        s.HasNewConnection = true;
    }
}

template <class P>
bool splitter_destination_read(ar::SplitterContext& sp, ar::SequenceReader& in) {
    const P p = in.GetRefOrRefToCopy<P>();
    if (!p.IsMagicValid()) {
        in.Rewind(static_cast<int64_t>(sizeof(P)));
        return false;
    }
    splitter_destination_update(sp, p);
    return true;
}

// The splitter part of the update. Returns false when the header's magic is wrong (the update then fails).
inline bool splitters_update(ar::SplitterContext& sp, ar::SequenceReader& in) {
    if (!sp.UsingSplitter()) return true;
    const ar::SplitterInParameterHeader h = in.GetRefOrRefToCopy<ar::SplitterInParameterHeader>();
    if (!h.IsMagicValid()) {
        in.Rewind(static_cast<int64_t>(sizeof(h)));
        return false;
    }
    const uint32_t states = GraphAccess::splitter_count(sp);
    for (uint32_t i = 0; i < states; i++) sp.GetState(static_cast<int32_t>(i)).ClearNewConnectionFlag();
    for (uint32_t i = 0; i < h.splitter_count; i++) {
        const ar::SplitterInParameter p = in.GetRefOrRefToCopy<ar::SplitterInParameter>();
        if (!p.IsMagicValid()) {
            in.Rewind(static_cast<int64_t>(sizeof(p)));
            break;
        }
        // An id out of range leaves its destination ids in the input: the port reads on from there too.
        if (p.id >= 0 && static_cast<uint32_t>(p.id) < states) splitter_state_update(sp, sp.GetState(p.id), p, in);
        in.Advance(0xC);  // 12 unused bytes after each splitter
    }
    for (uint32_t i = 0; i < h.splitter_destination_count; i++) {
        bool ok = false;
        if (sp.Version == 1) ok = splitter_destination_read<ar::SplitterDestinationInParameterVersion1>(sp, in);
        else if (sp.Version == 2 && sp.IsBiquadFilterParameterFloatSupported) ok = splitter_destination_read<ar::SplitterDestinationInParameterVersion2b>(sp, in);
        else if (sp.Version == 2) ok = splitter_destination_read<ar::SplitterDestinationInParameterVersion2a>(sp, in);
        if (!ok) break;
    }
    in.SetConsumed(ar::BitUtils::AlignUp(in.Consumed(), static_cast<int64_t>(0x10)));
    return true;
}

// Point the mix at its destination (a mix, or a splitter's destination mixes) in the graph. Returns true when the graph changed:
// another destination, or the splitter it sends to was given a new destination list this update.
inline bool mix_connect(ar::MixInfo& m, ar::EdgeMatrix& edges, const ar::MixParameter& p, ar::SplitterContext& sp) {
    const uint32_t splitters = GraphAccess::splitter_count(sp);
    const bool relinked = m.DestinationSplitterId < splitters && sp.GetState(static_cast<int32_t>(m.DestinationSplitterId)).HasNewConnection;
    if (m.DestinationMixId == p.destination_mix_id && m.DestinationSplitterId == p.destination_splitter_id && !relinked) return false;
    edges.RemoveEdges(m.MixId);
    const int32_t nodes = edges.GetNodeCount();
    if (p.destination_mix_id != ar::Constants::UnusedMixId) {
        edges.Connect(m.MixId, p.destination_mix_id);
    } else if (p.destination_splitter_id < splitters) {
        ar::SplitterState& s = sp.GetState(static_cast<int32_t>(p.destination_splitter_id));
        for (int32_t i = 0; i < s.DestinationCount; i++) {
            const ar::SplitterDestination d = s.GetData(i);
            if (d.IsNull()) continue;
            const int32_t to = d.DestinationId();
            if (to != ar::Constants::UnusedMixId && to >= 0 && to < nodes) edges.Connect(m.MixId, to);
        }
    }
    m.DestinationMixId = p.destination_mix_id;
    m.DestinationSplitterId = p.destination_splitter_id;
    return true;
}

// One used mix's update. Returns true when the mix graph changed (so the mixes are sorted again).
template <class Effects>
bool mix_update(ar::MixInfo& m, ar::EdgeMatrix& edges, const ar::MixParameter& p, Effects& fx, ar::SplitterContext& sp, ar::BehaviourInfo& b) {
    m.Volume = p.volume;
    m.SampleRate = p.sample_rate;
    m.BufferCount = p.buffer_count;
    m.IsUsed = p.is_used;
    m.MixId = p.mix_id;
    m.NodeId = p.node_id;
    ar::Span<const float>(p.mix_buffer_volume, m.MixBufferVolume().Length).CopyTo(m.MixBufferVolume());
    bool changed;
    if (b.IsSplitterSupported()) {
        changed = mix_connect(m, edges, p, sp);
    } else {
        changed = m.DestinationMixId != p.destination_mix_id;
        m.DestinationMixId = p.destination_mix_id;
        m.DestinationSplitterId = ar::Constants::UnusedSplitterId;
    }
    // The effects on this mix, by processing order. An order past the array stops the walk.
    m.ClearEffectProcessingOrder();
    const ar::Span<int32_t> order = m.EffectProcessingOrderArray();
    for (int32_t i = 0; i < fx.GetCount(); i++) {
        const auto& e = fx.GetEffect(i);
        if (e.MixId != m.MixId) continue;
        if (e.ProcessingOrder >= m.EffectProcessingOrderArrayMaxCount) break;
        order[static_cast<size_t>(e.ProcessingOrder)] = i;
    }
    return changed;
}

// Each mix's first buffer: the mixes' buffers follow each other in mix id order.
inline void mix_buffer_offsets(ar::MixContext& mixes) {
    uint32_t offset = 0;
    for (uint32_t i = 0; i < mixes.GetCount(); i++) {
        ar::MixInfo& m = mixes.GetState(static_cast<int32_t>(i));
        m.BufferOffset = offset;
        offset += m.BufferCount;
    }
}

// Without splitters: each used mix's distance from the final mix (along destination mixes), then the mixes farthest first. Equal
// distances keep .NET Array.Sort's order (ArraySortHelper, a port of .NET's introsort), as the port's order of commands depends on it.
inline void mix_sort_by_distance(ar::MixContext& mixes) {
    const uint32_t n = mixes.GetCount();
    const ar::Span<int32_t> sorted = GraphAccess::sorted(mixes);
    for (uint32_t i = 0; i < n; i++) mixes.GetState(static_cast<int32_t>(i)).ClearDistanceFromFinalMix();
    for (uint32_t i = 0; i < n; i++) {
        ar::MixInfo& m = mixes.GetState(static_cast<int32_t>(i));
        sorted[i] = static_cast<int32_t>(i);
        if (!m.IsUsed) continue;
        uint32_t distance = ar::MixInfo::InvalidDistanceFromFinalMix;
        if (m.MixId != ar::Constants::FinalMixId) {
            // Walk towards the final mix until a mix with a known distance; a walk longer than the mix count is a loop.
            int32_t id = m.MixId;
            for (distance = 0; distance < n; distance++) {
                if (id == ar::Constants::UnusedMixId) {
                    distance = ar::MixInfo::InvalidDistanceFromFinalMix;
                    break;
                }
                const ar::MixInfo& step = mixes.GetState(id);
                if (step.DistanceFromFinalMix != ar::MixInfo::InvalidDistanceFromFinalMix) {
                    distance = step.DistanceFromFinalMix + 1;
                    break;
                }
                id = step.DestinationMixId;
                if (id == ar::Constants::FinalMixId) break;
            }
            if (distance > n) distance = ar::MixInfo::InvalidDistanceFromFinalMix;
        }
        m.DistanceFromFinalMix = distance;
    }
    std::vector<int32_t> order(sorted.Data, sorted.Data + n);
    ar::ArraySortHelper::IntrospectiveSort(ar::Span<int32_t>(order), [&](int32_t a, int32_t b) {
        const uint32_t da = mixes.GetState(a).DistanceFromFinalMix, db = mixes.GetState(b).DistanceFromFinalMix;
        return db < da ? -1 : (db > da ? 1 : 0);
    });
    ar::Span<int32_t>(order).CopyTo(sorted);
    mix_buffer_offsets(mixes);
}

// With splitters: the topological order of the graph, sources first. Returns false for a graph with a cycle (the update then fails and
// the old order stays).
inline bool mix_sort_by_graph(ar::MixContext& mixes, ar::SplitterContext& sp) {
    if (sp.UsingSplitter()) {
        if (!GraphAccess::tsort(mixes.NodeStates, mixes.EdgeMatrix)) return false;
        const ar::Span<const int32_t> done = mixes.NodeStates.GetTsortResult();
        const ar::Span<int32_t> sorted = GraphAccess::sorted(mixes);
        for (size_t i = 0; i < done.Length; i++) sorted[i] = done[done.Length - 1 - i];
    }
    mix_buffer_offsets(mixes);
    return true;
}

}  // namespace nxrt::audio_native
