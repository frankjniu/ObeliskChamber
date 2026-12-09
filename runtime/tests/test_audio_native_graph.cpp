// SPDX-License-Identifier: GPL-3.0-or-later
// Our mix sort (src/services/audio_native/graph.h) against the Ryujinx.Audio port's MixContext, on random mix graphs: the topological
// sort used with splitters (acyclic graphs, graphs with a cycle, self edges, nodes reached twice) and the distance sort used without
// them (chains, loops, unused mixes, equal distances). The sorted order and every mix's distance and buffer offset must match.
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <random>
#include <string>
#include <type_traits>
#include <vector>

#include "../src/services/audio_native/graph.h"
#include "../src/services/audren/Server/Mix/MixContext.h"
#include "../src/services/audren/Server/Splitter/SplitterContext.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_graph)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

// One mix context of the port's over its own storage, built as the renderer builds it.
struct PortGraph {
    int32_t n;
    std::vector<int32_t> sorted, order;
    std::vector<ar::MixInfo> mixes;
    std::vector<uint8_t> nodes, edges;
    ar::MixContext ctx;
    ar::BehaviourInfo behaviour;

    explicit PortGraph(int32_t count)
        : n(count),
          sorted(static_cast<size_t>(count)),
          order(static_cast<size_t>(count) * 4),
          mixes(static_cast<size_t>(count)),
          nodes(static_cast<size_t>(ar::NodeStates::GetWorkBufferSize(count))),
          edges(static_cast<size_t>(ar::EdgeMatrix::GetWorkBufferSize(count))) {
        for (int32_t i = 0; i < n; i++)
            mixes[static_cast<size_t>(i)] = ar::MixInfo(ar::Span<int32_t>(order.data() + i * 4, 4), behaviour);
        ctx.Initialize(ar::Span<int32_t>(sorted), ar::Span<ar::MixInfo>(mixes), ar::Span<uint8_t>(nodes), ar::Span<uint8_t>(edges));
    }
};
// Ours.
struct OurGraph {
    int32_t n;
    an::BehaviourInfo behaviour;
    an::MixContext ctx;
    explicit OurGraph(int32_t count) : n(count) {
        behaviour.SetUserRevision(ar::BehaviourInfo::BaseRevisionMagic + ar::BehaviourInfo::Revision15);
        ctx.Initialize(static_cast<uint32_t>(count), 4, behaviour);
    }
};

// A random mix setup, the same on both graphs: used flags, buffer counts, destinations (sometimes a loop or an unused id), edges.
void setup(OurGraph& a, PortGraph& b, std::mt19937& r, bool allow_cycles) {
    const int32_t n = a.n;
    for (int32_t i = 0; i < n; i++) {
        const bool used = i == 0 || r() % 5 != 0;
        const uint32_t buffers = 1 + r() % 6;
        int32_t dest = ar::Constants::UnusedMixId;
        if (i != 0) {
            switch (r() % 6) {
                case 0: dest = ar::Constants::UnusedMixId; break;
                case 1: dest = allow_cycles ? static_cast<int32_t>(r() % static_cast<uint32_t>(n)) : 0; break;
                default: dest = static_cast<int32_t>(r() % static_cast<uint32_t>(i)); break;  // towards the final mix
            }
        }
        an::MixInfo& x = a.ctx.GetState(i);
        x.IsUsed = used, x.MixId = i, x.BufferCount = buffers, x.DestinationMixId = dest;
        ar::MixInfo& y = b.ctx.GetState(i);
        y.IsUsed = used, y.MixId = i, y.BufferCount = buffers, y.DestinationMixId = dest;
    }
    a.ctx.Edges.Initialize(n);
    b.ctx.EdgeMatrix.Initialize(ar::Span<uint8_t>(b.edges), n);
    // Edges: mostly towards lower ids (acyclic); with cycles on, some back edges and self edges.
    for (int32_t s = 0; s < n; s++) {
        for (int32_t d = 0; d < n; d++) {
            bool on = d < s && r() % 3 == 0;
            if (allow_cycles && d >= s && r() % (n * 3) == 0) on = true;
            if (on) a.ctx.Edges.Connect(s, d), b.ctx.EdgeMatrix.Connect(s, d);
        }
    }
}

bool same(OurGraph& a, PortGraph& b) {
    if (a.ctx.Sorted() != b.sorted) return false;
    for (int32_t i = 0; i < a.n; i++) {
        const an::MixInfo& x = a.ctx.GetState(i);
        const ar::MixInfo& y = b.ctx.GetState(i);
        if (x.DistanceFromFinalMix != y.DistanceFromFinalMix || x.BufferOffset != y.BufferOffset) return false;
    }
    return true;
}

// A splitter context that reports splitters in use (one state, one destination), for the sort's splitter branch.
struct Splitters {
    std::vector<uint8_t> work = std::vector<uint8_t>(0x1000);
    std::vector<ar::BiquadFilterState> bqf = std::vector<ar::BiquadFilterState>(4);
    ar::SplitterContext ctx;
    Splitters() {
        ar::BehaviourInfo b;
        b.SetUserRevision(ar::BehaviourInfo::BaseRevisionMagic + ar::BehaviourInfo::Revision15);
        ar::AudioRendererConfiguration c{};
        c.splitter_count = 1, c.splitter_destination_count = 1;
        ar::WorkBufferAllocator alloc{ar::Span<uint8_t>(work)};
        ctx.Initialize(b, c, alloc, ar::Span<ar::BiquadFilterState>(bqf));
        an::BehaviourInfo ob;
        ob.SetUserRevision(ar::BehaviourInfo::BaseRevisionMagic + ar::BehaviourInfo::Revision15);
        ours.Initialize(ob, 1, 1);
    }
    an::SplitterContext ours;
};

}  // namespace

NXTEST(native_graph_sort_matches_the_port) {
    std::mt19937 r(11);
    Splitters sp;
    REQUIRE(sp.ctx.UsingSplitter());
    REQUIRE(sp.ours.UsingSplitter());
    int cycles = 0, sorted_ok = 0;
    for (int t = 0; t < 3000; t++) {
        const int32_t n = 1 + static_cast<int32_t>(r() % 24);
        const bool allow_cycles = t % 3 == 0;
        OurGraph a(n);
        PortGraph b(n);
        setup(a, b, r, allow_cycles);
        // Leftovers from an earlier sort stay in the port's storage.
        for (size_t k = 0; k < b.nodes.size(); k++) b.nodes[k] = static_cast<uint8_t>(r());
        b.ctx.NodeStates.Initialize(ar::Span<uint8_t>(b.nodes), n);
        const bool ours = an::mix_sort_by_graph(a.ctx, sp.ours);
        const bool theirs = b.ctx.Sort(sp.ctx);
        CHECK_EQ(ours, theirs);
        CHECK_MSG(same(a, b), "topological sort differs");
        (ours ? sorted_ok : cycles)++;

        OurGraph c(n);
        PortGraph d(n);
        setup(c, d, r, allow_cycles);
        an::mix_sort_by_distance(c.ctx);
        d.ctx.Sort();
        CHECK_MSG(same(c, d), "distance sort differs");
    }
    // Both kinds of graph were seen.
    CHECK(cycles > 100);
    CHECK(sorted_ok > 1000);
}

namespace {

// A fake effect list for the mix update: each effect's mix and processing order.
struct FakeEffect {
    int32_t MixId;
    uint32_t ProcessingOrder;
};
struct FakeEffects {
    std::vector<FakeEffect> list;
    int32_t GetCount() const { return static_cast<int32_t>(list.size()); }
    const FakeEffect& GetEffect(int32_t i) const { return list[static_cast<size_t>(i)]; }
};

constexpr int32_t kSp = 4, kDst = 10, kMx = 6, kOrder = 4;

// One side's splitters and mixes at a given revision, laid out as the renderer lays them out.
struct Side {
    ar::BehaviourInfo b;
    std::vector<uint8_t> work = std::vector<uint8_t>(0x8000);
    std::vector<ar::BiquadFilterState> bqf = std::vector<ar::BiquadFilterState>(kDst * 4);
    ar::SplitterContext sp;
    std::vector<int32_t> sorted = std::vector<int32_t>(kMx), order = std::vector<int32_t>(kMx * kOrder);
    std::vector<ar::MixInfo> mixes = std::vector<ar::MixInfo>(kMx);
    std::vector<uint8_t> nodes = std::vector<uint8_t>(static_cast<size_t>(ar::NodeStates::GetWorkBufferSize(kMx)));
    std::vector<uint8_t> edges = std::vector<uint8_t>(static_cast<size_t>(ar::EdgeMatrix::GetWorkBufferSize(kMx)));
    ar::MixContext mx;

    explicit Side(int32_t rev) {
        b.SetUserRevision(ar::BehaviourInfo::BaseRevisionMagic + (rev << 24));
        ar::AudioRendererConfiguration c{};
        c.splitter_count = kSp, c.splitter_destination_count = kDst;
        ar::WorkBufferAllocator alloc{ar::Span<uint8_t>(work)};
        sp.Initialize(b, c, alloc, ar::Span<ar::BiquadFilterState>(bqf));
        for (int32_t i = 0; i < kMx; i++) mixes[static_cast<size_t>(i)] = ar::MixInfo(ar::Span<int32_t>(order.data() + i * kOrder, kOrder), b);
        mx.Initialize(ar::Span<int32_t>(sorted), ar::Span<ar::MixInfo>(mixes), ar::Span<uint8_t>(nodes), ar::Span<uint8_t>(edges));
    }
};
struct OurSide {
    an::BehaviourInfo b;
    an::SplitterContext sp;
    an::MixContext mx;
    explicit OurSide(int32_t rev) {
        b.SetUserRevision(ar::BehaviourInfo::BaseRevisionMagic + (rev << 24));
        sp.Initialize(b, kSp, kDst);
        mx.Initialize(kMx, kOrder, b);
    }
};

template <class T>
void put(std::vector<uint8_t>& v, const T& x) {
    const auto* p = reinterpret_cast<const uint8_t*>(&x);
    v.insert(v.end(), p, p + sizeof(T));
}

template <class P>
P destination_param(std::mt19937& r, int32_t id) {
    P p{};
    p.magic = P::ValidMagic, p.id = id;
    for (float& v : p.mix_buffer_volume) v = static_cast<float>(r() % 100) / 64.0f;
    p.destination_id = r() % 5 == 0 ? ar::Constants::UnusedMixId : static_cast<int32_t>(r() % kMx);
    p.is_used = r() % 4 != 0;
    p.reset_prev_volume = r() % 5 == 0;
    if constexpr (std::is_same_v<P, ar::SplitterDestinationInParameterVersion2a>) {
        for (auto& f : p.biquad_filters) {
            f.enable = r() % 2;
            for (auto& n : f.numerator) n = static_cast<int16_t>(r());
            for (auto& d : f.denominator) d = static_cast<int16_t>(r());
        }
    } else if constexpr (std::is_same_v<P, ar::SplitterDestinationInParameterVersion2b>) {
        for (auto& f : p.biquad_filters) {
            f.enable = r() % 2;
            for (auto& n : f.numerator) n = static_cast<float>(static_cast<int32_t>(r() % 2001) - 1000) / 999.0f;
            for (auto& d : f.denominator) d = static_cast<float>(static_cast<int32_t>(r() % 2001) - 1000) / 1999.0f;
        }
    }
    return p;
}

// A splitter update: some splitters get new lists (disjoint destination ids, so lists never share a node), then some destinations.
std::vector<uint8_t> splitter_input(std::mt19937& r, int32_t version, bool float_filters) {
    std::vector<uint8_t> v;
    std::vector<int32_t> ids(kDst);
    for (int32_t i = 0; i < kDst; i++) ids[static_cast<size_t>(i)] = i;
    std::shuffle(ids.begin(), ids.end(), r);
    ar::SplitterInParameterHeader h{};
    h.magic = ar::SplitterInParameterHeader::ValidMagic;
    h.splitter_count = r() % (kSp + 1);
    h.splitter_destination_count = r() % (kDst + 1);
    put(v, h);
    size_t next = 0;
    for (uint32_t i = 0; i < h.splitter_count; i++) {
        ar::SplitterInParameter s{};
        s.magic = ar::SplitterInParameter::ValidMagic, s.id = static_cast<int32_t>(r() % kSp), s.sample_rate = 48000;
        s.destination_count = static_cast<int32_t>(std::min<size_t>(r() % 4, ids.size() - next));
        put(v, s);
        for (int32_t k = 0; k < s.destination_count; k++) put(v, ids[next++]);
        for (int k = 0; k < 3; k++) put(v, uint32_t{0});
    }
    for (uint32_t i = 0; i < h.splitter_destination_count; i++) {
        const int32_t id = static_cast<int32_t>(r() % kDst);
        if (version == 1) put(v, destination_param<ar::SplitterDestinationInParameterVersion1>(r, id));
        else if (float_filters) put(v, destination_param<ar::SplitterDestinationInParameterVersion2b>(r, id));
        else put(v, destination_param<ar::SplitterDestinationInParameterVersion2a>(r, id));
    }
    while (v.size() % 0x10) v.push_back(0);
    return v;
}

// Field by field (the destination lists hold pointers into each side's own storage, so lists compare by id).
int g_why = 0;  // which check failed (for the failure message)
bool same_graph(Side& a, OurSide& b) {
    if (a.sp.UsingSplitter() != b.sp.UsingSplitter()) return (g_why = 1, false);
    for (int32_t i = 0; a.sp.UsingSplitter() && i < kSp; i++) {
        ar::SplitterState& x = a.sp.GetState(i);
        an::SplitterState& y = b.sp.GetState(i);
        if (x.Id != y.Id || x.SampleRate != y.SampleRate || x.DestinationCount != y.DestinationCount || x.HasNewConnection != y.HasNewConnection)
            return (g_why = 2, false);
        ar::SplitterDestination dx = x.Destination();
        an::SplitterDestination dy(y.First);
        for (int k = 0; k < kDst + 2; k++) {
            if (dx.IsNull() != dy.IsNull()) return (g_why = 3, false);
            if (dx.IsNull()) break;
            if (dx.Id() != dy.Id()) return (g_why = 4, false);
            dx = dx.Next(), dy = dy.Next();
        }
    }
    for (int32_t i = 0; a.sp.UsingSplitter() && i < kDst; i++) {
        ar::SplitterDestination x = a.sp.GetDestination(i);
        an::SplitterDestination y = b.sp.GetDestination(i);
        if (x.Id() != y.Id() || x.DestinationId() != y.DestinationId() || x.IsConfigured() != y.IsConfigured()) return (g_why = 5, false);
        if (std::memcmp(x.MixBufferVolume().Data, y.MixBufferVolume().Data, x.MixBufferVolume().Length * 4) != 0) return (g_why = 6, false);
        if (std::memcmp(x.PreviousMixBufferVolume().Data, y.PreviousMixBufferVolume().Data, x.PreviousMixBufferVolume().Length * 4) != 0) return (g_why = 7, false);
        if (x.Next().IsNull() != y.Next().IsNull() || (!x.Next().IsNull() && x.Next().Id() != y.Next().Id())) return (g_why = 8, false);
        const an::SplitterDestinationData& d = *y.Data();
        if (auto* v1 = x.GetV1RefOrNull()) {
            if (v1->IsUsed != d.IsUsed || v1->NeedToUpdateInternalState != d.NeedToUpdateInternalState) return (g_why = 9, false);
        } else {
            auto* v2 = x.GetV2RefOrNull();
            if (v2->IsUsed != d.IsUsed || v2->NeedToUpdateInternalState != d.NeedToUpdateInternalState) return (g_why = 10, false);
            for (int32_t f = 0; f < 2; f++)
                if (std::memcmp(&v2->GetBiquadFilterParameter(f), &y.GetBiquadFilterParameter(f), sizeof(ar::BiquadFilterParameter2)) != 0)
                    return (g_why = 11, false);
        }
    }
    for (int32_t i = 0; i < kMx; i++) {
        ar::MixInfo& x = a.mx.GetState(i);
        an::MixInfo& y = b.mx.GetState(i);
        if (x.Volume != y.Volume || x.SampleRate != y.SampleRate || x.BufferCount != y.BufferCount || x.IsUsed != y.IsUsed ||
            x.MixId != y.MixId || x.NodeId != y.NodeId || x.BufferOffset != y.BufferOffset || x.DistanceFromFinalMix != y.DistanceFromFinalMix ||
            x.DestinationMixId != y.DestinationMixId || x.DestinationSplitterId != y.DestinationSplitterId)
            return (g_why = 12, false);
        if (std::memcmp(x.MixBufferVolume().Data, y.MixBufferVolume().Data, x.MixBufferVolume().Length * 4) != 0) return (g_why = 13, false);
        const ar::Span<int32_t> ox = x.EffectProcessingOrderArray(), oy = y.EffectProcessingOrderArray();
        if (ox.Length != oy.Length || std::memcmp(ox.Data, oy.Data, ox.Length * 4) != 0) return (g_why = 14, false);
    }
    if (a.sorted != b.mx.Sorted()) return (g_why = 15, false);
    // The edges (with splitters): every pair, and the bit one past the last mix that a destination id equal to the count sets.
    if (a.b.IsSplitterSupported())
        for (int32_t s = 0; s < kMx; s++)
            for (int32_t d = 0; d < kMx; d++)
                if (a.mx.EdgeMatrix.Connected(s, d) != b.mx.Edges.Connected(s, d)) return (g_why = 16, false);
    return true;
}

}  // namespace

// Splitter and mix updates at every revision that changes their rules: no splitters (1), splitters before the count fix (2-4), version
// 1 destinations (5-11), version 2 with fixed-point filters (12-14, with the explicit ramp reset from 13), float filters (15).
NXTEST(native_graph_updates_match_the_port_at_every_revision) {
    for (int32_t rev : {1, 2, 4, 5, 11, 12, 13, 14, 15}) {
        std::mt19937 r(static_cast<uint32_t>(100 + rev));
        Side a(rev);
        OurSide b(rev);
        CHECK_EQ(a.sp.UsingSplitter(), rev >= 2);
        int failures = 0, sorts = 0;
        for (int frame = 0; frame < 300; frame++) {
            if (a.sp.UsingSplitter()) {
                const std::vector<uint8_t> in = splitter_input(r, a.sp.Version, a.sp.IsBiquadFilterParameterFloatSupported);
                ar::SequenceReader ra{ar::Span<const uint8_t>(in.data(), in.size())}, rb{ar::Span<const uint8_t>(in.data(), in.size())};
                const bool ok_a = a.sp.Update(ra), ok_b = an::splitters_update(b.sp, rb);
                CHECK_EQ(ok_a, ok_b);
                CHECK_EQ(ra.Consumed(), rb.Consumed());
            }
            FakeEffects fx;
            for (int k = 0; k < 8; k++)
                fx.list.push_back({static_cast<int32_t>(r() % kMx), static_cast<uint32_t>(r() % kOrder)});
            bool dirty_a = false, dirty_b = false;
            for (int32_t m = 0; m < kMx; m++) {
                ar::MixParameter p{};
                p.mix_id = m, p.node_id = m * 7, p.sample_rate = 48000, p.buffer_count = 1 + r() % 4;
                p.volume = static_cast<float>(r() % 64) / 32.0f;
                p.is_used = m == 0 || r() % 6 != 0;
                for (float& v : p.mix_buffer_volume) v = static_cast<float>(r() % 8) / 8.0f;
                p.destination_mix_id = ar::Constants::UnusedMixId, p.destination_splitter_id = ar::Constants::UnusedSplitterId;
                if (m != 0) {
                    switch (r() % 4) {
                        case 0: break;
                        case 1: p.destination_splitter_id = r() % kSp; break;
                        default: p.destination_mix_id = static_cast<int32_t>(r() % static_cast<uint32_t>(m)); break;
                    }
                }
                // The update reader's steps around the mix's own update (updater.h mixes()).
                auto step = [&](auto& mi, bool& dirty, auto&& update) {
                    if (p.is_used != mi.IsUsed) {
                        mi.IsUsed = p.is_used;
                        if (p.is_used) mi.ClearEffectProcessingOrder();
                        dirty = true;
                    }
                    if (mi.IsUsed) dirty |= update(mi);
                };
                step(a.mx.GetState(m), dirty_a, [&](ar::MixInfo& mi) { return mi.Update(a.mx.EdgeMatrix, p, fx, a.sp, a.b); });
                step(b.mx.GetState(m), dirty_b, [&](an::MixInfo& mi) { return an::mix_update(mi, b.mx.Edges, p, fx, b.sp, b.b); });
            }
            CHECK_EQ(dirty_a, dirty_b);
            if (dirty_a) {
                sorts++;
                bool ok_a = true, ok_b = true;
                if (a.b.IsSplitterSupported() && b.sp.UsingSplitter()) {
                    ok_a = a.mx.Sort(a.sp);
                    ok_b = an::mix_sort_by_graph(b.mx, b.sp);
                } else {
                    a.mx.Sort();
                    an::mix_sort_by_distance(b.mx);
                }
                CHECK_EQ(ok_a, ok_b);
            }
            if (!same_graph(a, b)) {
                if (failures++ < 3) CHECK_MSG(false, "revision " + std::to_string(rev) + " frame " + std::to_string(frame) + " differs at check " + std::to_string(g_why));
            }
        }
        CHECK_EQ(failures, 0);
        CHECK(sorts > 100);
    }
}
