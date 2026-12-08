// SPDX-License-Identifier: GPL-3.0-or-later
// Our own update of the mix graph. It reads the splitter part of the game's update (splitter states and their destination lists), updates
// each mix's volumes, destination and effect order, keeps the mix graph's edges, and sorts the mixes (by distance from the final mix, or
// topologically when splitters are in use). The state is our own (state.h).
//
// The rules follow Ryujinx.Audio's SplitterContext, SplitterState, SplitterDestination, MixInfo, MixContext and NodeStates (Ryujinx,
// MIT). Our code. On valid input the result is the same as the port's, checked in tests/test_audio_native_graph.cpp and, update for
// update, in tests/test_audio_native_session.cpp. Deliberate differences, on bad game input only: a splitter destination id out of range
// is skipped (the port reads past its array), a splitter destination's mix id at or past the mix count adds no edge, and an effect whose
// processing order equals the order array's size ends the walk (the port writes the next mix's first slot). A mix's own id and its
// destination mix id are used unchecked, as in the port (the update's mix checks bound the destination).
#pragma once
#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "../audren/Server/Splitter/SequenceReader.h"
#include "../audren/Utils/BitUtils.h"
#include "sort.h"
#include "state.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

// Depth-first topological sort of the mix graph. Mixes are pushed in index order and finished after their destinations; a mix reached
// again while still open is a cycle, which clears the result and fails. The result lists the mixes in the order they finished. As on the
// console (and in Ryujinx's NodeStates), the walk's stack is not emptied when a cycle stops it: the next sort starts with what was left.
inline bool tsort(MixContext& m) {
    const int32_t n = m.Edges.GetNodeCount();
    enum : uint8_t { Unknown, Open, Done };
    std::vector<uint8_t>& state = m.NodeState;
    std::vector<int32_t>& result = m.TsortResult;
    std::vector<int32_t>& stack = m.Stack;
    if (n <= 0) {
        state.clear(), result.clear();
        return true;
    }
    state.assign(static_cast<size_t>(n), Unknown);
    result.clear();
    for (int32_t i = 0; i < n; i++) {
        if (state[static_cast<size_t>(i)] == Unknown) stack.push_back(i);
        while (!stack.empty()) {
            const int32_t top = stack.back();
            uint8_t& st = state[static_cast<size_t>(top)];
            if (st == Open) {  // all its destinations are done
                st = Done;
                result.push_back(top);
                stack.pop_back();
            } else if (st == Done) {  // pushed twice, finished through the other path
                stack.pop_back();
            } else {
                st = Open;
                for (int32_t j = 0; j < n; j++) {
                    if (!m.Edges.Connected(top, j)) continue;
                    if (state[static_cast<size_t>(j)] == Open) {
                        state.assign(static_cast<size_t>(n), Unknown);
                        result.clear();
                        return false;
                    }
                    if (state[static_cast<size_t>(j)] != Done) stack.push_back(j);
                }
            }
        }
    }
    return true;
}

// The splitter destination at `id`, or a null one when the id is out of range.
inline SplitterDestination splitter_destination(SplitterContext& sp, int32_t id) {
    if (id < 0 || static_cast<uint32_t>(id) >= sp.destination_total()) return SplitterDestination();
    return sp.GetDestination(id);
}

// One splitter destination's volumes, destination mix and (version 2) filters.
template <class P>
void splitter_destination_update(SplitterContext& sp, const P& p) {
    using I = DestinationParam<P>;
    SplitterDestination d = splitter_destination(sp, I::id(p));
    if (d.IsNull()) return;
    SplitterDestinationData& dst = *d.Data();
    if (dst.Id != I::id(p)) return;
    dst.DestinationId = I::destination(p);
    std::copy(I::volumes(p), I::volumes(p) + ar::MixBufferCountMax, dst.Mix.begin());
    if (sp.Version == 2) dst.Filters = I::filters(p);
    // Without the explicit reset flag, the ramp restarts when the destination comes into use.
    const bool reset = sp.IsSplitterPrevVolumeResetSupported ? I::reset_prev_volume(p) : (!dst.IsUsed && I::used(p));
    if (reset) {
        dst.PreviousMix = dst.Mix;
        dst.NeedToUpdateInternalState = false;
    }
    dst.IsUsed = I::used(p);
}
// One splitter: its destination list is rebuilt from the ids that follow the parameter. Before the splitter bug fix revision, the
// count is capped at the destinations per splitter. A splitter given no destinations keeps its old count (as the port does).
inline void splitter_state_update(SplitterContext& sp, SplitterState& s, const ar::SplitterInParameter& p, ar::SequenceReader& in) {
    s.ClearLinks();
    const int32_t count = sp.IsBugFixed ? p.destination_count : std::min(sp.GetDestinationCountPerStateForCompatibility(), p.destination_count);
    if (count > 0) {
        SplitterDestination prev;
        for (int32_t i = 0; i < count; i++) {
            int32_t id = 0;
            in.ReadLittleEndian(id);
            SplitterDestination d = splitter_destination(sp, id);
            if (d.IsNull()) continue;
            if (prev.IsNull()) s.SetDestination(d);
            else prev.Link(d);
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
bool splitter_destination_read(SplitterContext& sp, ar::SequenceReader& in) {
    const P p = in.GetRefOrRefToCopy<P>();
    if (!p.IsMagicValid()) {
        in.Rewind(static_cast<int64_t>(sizeof(P)));
        return false;
    }
    splitter_destination_update(sp, p);
    return true;
}

// The splitter part of the update. Returns false when the header's magic is wrong (the update then fails).
inline bool splitters_update(SplitterContext& sp, ar::SequenceReader& in) {
    if (!sp.UsingSplitter()) return true;
    const ar::SplitterInParameterHeader h = in.GetRefOrRefToCopy<ar::SplitterInParameterHeader>();
    if (!h.IsMagicValid()) {
        in.Rewind(static_cast<int64_t>(sizeof(h)));
        return false;
    }
    const uint32_t states = sp.splitter_count();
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
inline bool mix_connect(MixInfo& m, EdgeMatrix& edges, const ar::MixParameter& p, SplitterContext& sp) {
    const uint32_t splitters = sp.splitter_count();
    const bool relinked = m.DestinationSplitterId < splitters && sp.GetState(static_cast<int32_t>(m.DestinationSplitterId)).HasNewConnection;
    if (m.DestinationMixId == p.destination_mix_id && m.DestinationSplitterId == p.destination_splitter_id && !relinked) return false;
    edges.RemoveEdges(m.MixId);
    const int32_t nodes = edges.GetNodeCount();
    if (p.destination_mix_id != ar::Constants::UnusedMixId) {
        edges.Connect(m.MixId, p.destination_mix_id);
    } else if (p.destination_splitter_id < splitters) {
        SplitterState& s = sp.GetState(static_cast<int32_t>(p.destination_splitter_id));
        for (int32_t i = 0; i < s.DestinationCount; i++) {
            const SplitterDestination d = s.GetData(i);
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
bool mix_update(MixInfo& m, EdgeMatrix& edges, const ar::MixParameter& p, Effects& fx, SplitterContext& sp, BehaviourInfo& b) {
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
inline void mix_buffer_offsets(MixContext& mixes) {
    uint32_t offset = 0;
    for (uint32_t i = 0; i < mixes.GetCount(); i++) {
        MixInfo& m = mixes.GetState(static_cast<int32_t>(i));
        m.BufferOffset = offset;
        offset += m.BufferCount;
    }
}

// Without splitters: each used mix's distance from the final mix (along destination mixes), then the mixes farthest first. Equal
// distances keep .NET Array.Sort's order (ArraySortHelper, a port of .NET's introsort), as the port's order of commands depends on it.
inline void mix_sort_by_distance(MixContext& mixes) {
    const uint32_t n = mixes.GetCount();
    std::vector<int32_t>& sorted = mixes.Sorted();
    for (uint32_t i = 0; i < n; i++) mixes.GetState(static_cast<int32_t>(i)).ClearDistanceFromFinalMix();
    for (uint32_t i = 0; i < n; i++) {
        MixInfo& m = mixes.GetState(static_cast<int32_t>(i));
        sorted[i] = static_cast<int32_t>(i);
        if (!m.IsUsed) continue;
        uint32_t distance = MixInfo::InvalidDistanceFromFinalMix;
        if (m.MixId != ar::Constants::FinalMixId) {
            // Walk towards the final mix until a mix with a known distance; a walk longer than the mix count is a loop.
            int32_t id = m.MixId;
            for (distance = 0; distance < n; distance++) {
                if (id == ar::Constants::UnusedMixId) {
                    distance = MixInfo::InvalidDistanceFromFinalMix;
                    break;
                }
                const MixInfo& step = mixes.GetState(id);
                if (step.DistanceFromFinalMix != MixInfo::InvalidDistanceFromFinalMix) {
                    distance = step.DistanceFromFinalMix + 1;
                    break;
                }
                id = step.DestinationMixId;
                if (id == ar::Constants::FinalMixId) break;
            }
            if (distance > n) distance = MixInfo::InvalidDistanceFromFinalMix;
        }
        m.DistanceFromFinalMix = distance;
    }
    std::vector<int32_t> order(sorted.begin(), sorted.begin() + n);
    netsort::sort(order.data(), static_cast<int32_t>(n), [&](int32_t a, int32_t b) {
        const uint32_t da = mixes.GetState(a).DistanceFromFinalMix, db = mixes.GetState(b).DistanceFromFinalMix;
        return db < da ? -1 : (db > da ? 1 : 0);
    });
    std::copy(order.begin(), order.end(), sorted.begin());
    mix_buffer_offsets(mixes);
}

// With splitters: the topological order of the graph, sources first. Returns false for a graph with a cycle (the update then fails and
// the old order stays).
inline bool mix_sort_by_graph(MixContext& mixes, SplitterContext& sp) {
    if (sp.UsingSplitter()) {
        if (!tsort(mixes)) return false;
        const std::vector<int32_t>& done = mixes.TsortResult;
        std::vector<int32_t>& sorted = mixes.Sorted();
        for (size_t i = 0; i < done.size(); i++) sorted[i] = done[done.size() - 1 - i];
    }
    mix_buffer_offsets(mixes);
    return true;
}

}  // namespace nxrt::audio_native
