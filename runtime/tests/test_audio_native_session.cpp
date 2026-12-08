// SPDX-License-Identifier: GPL-3.0-or-later
// Our renderer session (audio_native/session.h: state, update reader, command generator and DSP, none of the Ryujinx.Audio port's
// server objects) against a port session, at the level the game sees:
//   - the work buffer size for random configurations at every revision, and what Initialize answers for sizes around it;
//   - a game-shaped update stream (tests/audio_native_stream.h: PCM16 and ADPCM voices at 32, 44.1 and 48 kHz, sub mixes, splitters,
//     every effect kind, a 5.1 final mix down-mixed to a stereo device, a circular buffer sink) at revisions 1 to 15, sessions at
//     48 and 32 kHz, performance metrics off and on: every update's result code, reply bytes and performance history bytes (the
//     DSP clock is a fake one on both sides, so the timed entries match too; only each frame's start tick, a host time, is masked), and
//     every frame's device samples, circular buffer sink bytes and aux / capture ring bytes, frame by frame;
//   - broken updates (bad revision, section sizes, magic, a mix graph cycle, too many mix buffers) in the middle of the stream: the same
//     result codes and replies, then the same frames again once the updates are good;
//   - every frame's list: each record's command type, node, enabled flag and estimated console DSP time against the port's commands;
//   - voice dropping on, with rendering time limits low enough that the port drops voices, for each estimator version (revisions 1, 5,
//     9, 10 and 15) at 48 and 32 kHz: the voices dropped per frame as well as everything above.
// Error cases that make the port's BehaviourInfo::AppendError fire are left out: the port asserts on them in a test build.
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "../src/services/audio_native/session.h"
#include "audio_native_stream.h"
#include "test_framework.h"

namespace nxrt::audio_native {
struct SessionTestAccess {
    static void generate(Session& s, ar::IHardwareDevice* d) {
        std::lock_guard<std::mutex> hold(s.lock_);
        s.generate_locked(d);
    }
    static const std::vector<Record>& records(const Session& s) { return s.frame_.records; }
    static uint32_t voice_drop_count(const Session& s) { return s.voice_drop_count_; }  // the voices the last frame dropped
    static size_t retired(const Session& s) { return s.retired_.effects.size() + s.retired_.sinks.size(); }
};
}  // namespace nxrt::audio_native

NXTEST_GROUP(svc_audio_native_session)

namespace {
using namespace nxrt::audren;
using namespace audio_stream;
namespace an = nxrt::audio_native;

// ---- the fake DSP clock (both sides) ----
uint64_t g_clock = 0;
uint64_t fake_now() { return g_clock += 7000; }
struct FakeClock {
    FakeClock() {
        an::set_dsp_clock_for_tests(fake_now);
        CommandList::TestNowNs = fake_now;
    }
    ~FakeClock() {
        an::set_dsp_clock_for_tests(nullptr);
        CommandList::TestNowNs = nullptr;
    }
};

AudioRendererConfiguration config(uint32_t perf_frames, uint32_t rate, int32_t rev, bool voice_drop = false) {
    AudioRendererConfiguration c{};
    c.sample_rate = rate, c.sample_count = rate / 200, c.mix_buffer_count = kMixBuffers, c.sub_mix_buffer_count = kSubMixes;
    c.voice_count = kVoices, c.sink_count = kSinks, c.effect_count = kEffects, c.performance_metric_frames_count = perf_frames;
    c.voice_drop_enabled = voice_drop;
    c.rendering_device = server::AudioRendererRenderingDevice::Dsp;
    c.execution_mode = server::AudioRendererExecutionMode::Auto;
    c.splitter_count = kSplitters, c.splitter_destination_count = kDestinations;
    c.revision = BehaviourInfo::BaseRevisionMagic + (rev << 24);
    return c;
}

// Our session with its own device.
struct OurSession {
    NoEvent event;
    Device device;
    an::Session session{0, &event};
    std::vector<uint8_t> output = std::vector<uint8_t>(0x20000);
    std::vector<uint8_t> perf = std::vector<uint8_t>(0x10000);
    OurSession(uint32_t perf_frames, uint32_t rate, int32_t rev, bool voice_drop = false) {
        const AudioRendererConfiguration c = config(perf_frames, rate, rev, voice_drop);
        REQUIRE(session.Initialize(c, an::Session::GetWorkBufferSize(c), 0) == ResultCode::Success);
    }
};

// One command of a frame's list, as the voice drop sees it.
struct Listed {
    uint8_t type = 0;
    int32_t node = 0;
    bool enabled = false;
    uint32_t estimate = 0;
    bool operator==(const Listed&) const = default;
};

// What one side gave the game and the device.
struct Trace {
    std::vector<ResultCode> results;
    std::vector<std::vector<uint8_t>> replies, perf;
    std::vector<std::vector<int16_t>> frames;        // device samples per frame
    std::vector<std::vector<uint8_t>> circular, rings;  // the circular sink's buffer; the aux and capture rings (and their info blocks)
    std::vector<std::vector<Listed>> lists;          // each frame's commands
    std::vector<uint32_t> drops;                     // voices each frame dropped
};

// Voice dropping in a run: the session is configured with it, and before each update the rendering time limit and the voice drop
// parameter are set (on both sides alike).
struct DropSetup {
    std::function<uint32_t(uint32_t frame)> limit;
    std::function<float(uint32_t frame)> parameter;
};

// The performance history with each frame header's start tick (a host time) zeroed. Version 2 headers only carry it.
void mask_perf(std::vector<uint8_t>& p, int32_t rev) {
    an::BehaviourInfo b;
    b.SetUserRevision(BehaviourInfo::BaseRevisionMagic + (rev << 24));
    const bool v2 = b.GetPerformanceMetricsDataFormat() == 2;
    const size_t hs = v2 ? sizeof(an::PerfHeaderV2) : sizeof(an::PerfHeaderV1);
    const size_t es = v2 ? sizeof(an::PerfEntryV2) : sizeof(an::PerfEntryV1);
    const size_t ds = v2 ? sizeof(an::PerfDetailV2) : sizeof(an::PerfDetailV1);
    size_t off = 0;
    while (off + hs <= p.size()) {
        an::PerfHeaderV1 h;
        std::memcpy(&h, p.data() + off, sizeof(h));
        if (h.Magic != an::kPerfMagic || h.EntryCount < 0 || h.EntryDetailCount < 0) break;
        if (v2) std::memset(p.data() + off + offsetof(an::PerfHeaderV2, StartRenderingTicks), 0, 8);
        off += hs + es * static_cast<size_t>(h.EntryCount) + ds * static_cast<size_t>(h.EntryDetailCount);
    }
}

using Mutate = std::function<void(uint32_t frame, std::vector<uint8_t>& update)>;

void snapshot(Trace& t, std::vector<int16_t>& device_out, size_t& taken) {
    t.frames.emplace_back(device_out.begin() + static_cast<std::ptrdiff_t>(taken), device_out.end());
    taken = device_out.size();
    t.circular.emplace_back(gArena + kCircular, gArena + kCircular + kCircularSize);
    t.rings.emplace_back(gArena + kAuxSend, gArena + kAuxSend + 0x30000);
}

template <class Before, class Update, class Render>
void record(Trace& t, uint32_t frames, int32_t rev, std::vector<uint8_t>& out, std::vector<uint8_t>& perf, const Mutate& mutate, Before&& before,
            Update&& update, Render&& render, std::vector<int16_t>& device_out) {
    size_t taken = 0;
    for (uint32_t f = 0; f < frames; f++) {
        before(f);
        std::vector<uint8_t> in = build_update(f, rev);
        if (mutate) mutate(f, in);
        std::fill(perf.begin(), perf.end(), uint8_t{0});
        const ResultCode r = update(in);
        t.results.push_back(r);
        t.replies.push_back(out);
        t.perf.push_back(perf);
        mask_perf(t.perf.back(), rev);
        g_clock = 0;
        render();
        snapshot(t, device_out, taken);
    }
}

Trace run_port(uint32_t frames, uint32_t perf_frames, uint32_t rate, int32_t rev, const Mutate& mutate = {}, const DropSetup* drop = nullptr) {
    fill_guest();
    FakeClock clock;
    PortSession s(perf_frames, rate, rev, drop != nullptr);
    Trace t;
    record(
        t, frames, rev, s.output, s.perf, mutate,
        [&](uint32_t f) {
            if (!drop) return;
            s.renderer->SetRenderingTimeLimitPercent(drop->limit(f));
            s.renderer->SetVoiceDropParameter(drop->parameter(f));
        },
        [&](std::vector<uint8_t>& in) {
            return s.renderer->Update(Span<uint8_t>(s.output.data(), s.output.size()), Span<uint8_t>(s.perf.data(), s.perf.size()),
                                      Span<const uint8_t>(in.data(), in.size()));
        },
        [&] {
            std::unique_ptr<CommandList> list = AudioRenderSystemTestAccess::generate(*s.renderer);
            std::vector<Listed> l;
            for (const auto& c : list->Commands)
                l.push_back({static_cast<uint8_t>(c->GetCommandType()), c->GetNodeId(), c->Enabled, c->GetEstimatedProcessingTime()});
            t.lists.push_back(std::move(l));
            t.drops.push_back(AudioRenderSystemTestAccess::voice_drop_count(*s.renderer));
            list->Process(s.device);
        },
        s.device->out);
    return t;
}

Trace run_ours(uint32_t frames, uint32_t perf_frames, uint32_t rate, int32_t rev, const Mutate& mutate = {}, const DropSetup* drop = nullptr) {
    fill_guest();
    FakeClock clock;
    OurSession s(perf_frames, rate, rev, drop != nullptr);
    Trace t;
    record(
        t, frames, rev, s.output, s.perf, mutate,
        [&](uint32_t f) {
            if (!drop) return;
            s.session.SetRenderingTimeLimitPercent(drop->limit(f));
            s.session.SetVoiceDropParameter(drop->parameter(f));
        },
        [&](std::vector<uint8_t>& in) {
            return s.session.Update(Span<uint8_t>(s.output.data(), s.output.size()), Span<uint8_t>(s.perf.data(), s.perf.size()),
                                    Span<const uint8_t>(in.data(), in.size()));
        },
        [&] {
            an::SessionTestAccess::generate(s.session, &s.device);
            std::vector<Listed> l;
            for (const an::Record& r : an::SessionTestAccess::records(s.session)) l.push_back({r.port_type, r.node, r.enabled, r.estimate});
            t.lists.push_back(std::move(l));
            t.drops.push_back(an::SessionTestAccess::voice_drop_count(s.session));
            s.session.render(&s.device);
        },
        s.device.out);
    return t;
}

// Frame by frame; reports the first few differences. Returns the number of frames that differed.
int compare(const Trace& port, const Trace& ours, const std::string& what) {
    int bad = 0;
    auto report = [&](size_t f, const char* part) {
        if (bad++ < 4) CHECK_MSG(false, what + ": frame " + std::to_string(f) + ": " + part + " differs");
    };
    if (port.results.size() != ours.results.size()) return 1000;
    for (size_t f = 0; f < port.results.size(); f++) {
        if (port.results[f] != ours.results[f]) report(f, "result code");
        else if (port.replies[f] != ours.replies[f]) report(f, "reply");
        else if (port.perf[f] != ours.perf[f]) report(f, "performance history");
        else if (port.frames[f] != ours.frames[f]) report(f, "device output");
        else if (port.circular[f] != ours.circular[f]) report(f, "circular buffer sink");
        else if (port.rings[f] != ours.rings[f]) report(f, "aux / capture rings");
        else if (port.lists[f] != ours.lists[f]) report(f, "command list (type, node, enabled or estimate)");
        else if (port.drops[f] != ours.drops[f]) report(f, "voices dropped");
    }
    return bad;
}

size_t loud(const Trace& t) {
    size_t n = 0;
    for (const auto& f : t.frames)
        for (int16_t v : f) n += v > 500 || v < -500;
    return n;
}

}  // namespace

// The work buffer size: ours is computed without the port's server objects; it must equal the port's for any configuration.
NXTEST(native_session_work_buffer_size_matches_the_port) {
    std::mt19937 r(5);
    int checked = 0;
    for (int t = 0; t < 6000; t++) {
        AudioRendererConfiguration c{};
        const int32_t rev = 1 + t % 15;
        c.revision = BehaviourInfo::BaseRevisionMagic + (rev << 24);
        c.sample_rate = r() % 2 ? 48000 : 32000;
        c.sample_count = r() % 4 ? c.sample_rate / 200 : 1 + r() % 512;
        c.mix_buffer_count = r() % 8 == 0 ? 0 : 1 + r() % 200;
        c.sub_mix_buffer_count = r() % 8 == 0 ? 0 : r() % 64;
        c.voice_count = r() % 8 == 0 ? 0 : 1 + r() % 1024;
        c.sink_count = r() % 8 == 0 ? 0 : 1 + r() % 16;
        c.effect_count = r() % 8 == 0 ? 0 : r() % 64;
        c.performance_metric_frames_count = r() % 3 ? 0 : r() % 9;
        c.voice_drop_enabled = r() % 2;
        c.splitter_count = r() % 3 ? 0 : r() % 64;
        c.splitter_destination_count = r() % 3 ? 0 : r() % 300;
        c.external_context_size = r() % 4 == 0 ? r() % 0x1000 : 0;
        const uint64_t port = AudioRenderSystem::GetWorkBufferSize(c), ours = an::Session::GetWorkBufferSize(c);
        if (port != ours && checked++ < 5)
            CHECK_MSG(false, "revision " + std::to_string(rev) + ": port " + std::to_string(port) + ", ours " + std::to_string(ours));
    }
    CHECK_EQ(checked, 0);
}

// Initialize: the revision check and the size check answer as the port's do (a port session is opened for each, so fewer cases).
NXTEST(native_session_initialize_answers_as_the_port) {
    std::mt19937 r(9);
    NoEvent events[4];
    Driver driver;
    AudioRendererManager manager;
    std::vector<IWritableEvent*> ev = {&events[0], &events[1], &events[2], &events[3]};
    manager.Initialize(ev, &driver);
    int successes = 0, failures = 0;
    for (int t = 0; t < 120; t++) {
        AudioRendererConfiguration c = config(r() % 3, r() % 2 ? 48000 : 32000, 1 + static_cast<int32_t>(r() % 15));
        c.voice_count = 1 + r() % 64, c.effect_count = r() % 12, c.sub_mix_buffer_count = r() % 8, c.mix_buffer_count = 1 + r() % 48;
        c.splitter_count = r() % 4, c.splitter_destination_count = r() % 12, c.sink_count = 1 + r() % 4;
        if (t % 10 == 3) c.revision = BehaviourInfo::BaseRevisionMagic + (40 << 24);  // past the last revision
        if (t % 10 == 7) c.revision = 0x12345678;                                     // not a revision at all
        const uint64_t size = AudioRendererManager::GetWorkBufferSize(c);
        for (uint64_t give : {size, size - 1, size - 0x40, size / 2, uint64_t{0}}) {
            std::unique_ptr<AudioRenderSystem> port;
            const ResultCode a = manager.OpenAudioRenderer(port, c, 0, at(kArena - 0x1000), give, 0x1234);
            port.reset();
            NoEvent e;
            an::Session ours(0, &e);
            const ResultCode b = ours.Initialize(c, give, 0);
            CHECK_EQ(static_cast<uint32_t>(a), static_cast<uint32_t>(b));
            (a == ResultCode::Success ? successes : failures)++;
        }
    }
    CHECK(successes > 50);
    CHECK(failures > 200);
}

// The whole session against the port's on the game-shaped stream, frame by frame, at revisions with different formats and rules.
NXTEST(native_session_matches_the_port_at_every_revision) {
    for (int32_t rev : {15, 14, 12, 11, 9, 7, 5, 2, 1})
        for (uint32_t perf_frames : {0u, 4u}) {
            const Trace port = run_port(130, perf_frames, 48000, rev), ours = run_ours(130, perf_frames, 48000, rev);
            const std::string what = "revision " + std::to_string(rev) + (perf_frames ? " with performance metrics" : "");
            CHECK_EQ(compare(port, ours, what), 0);
            CHECK_MSG(loud(port) > 130u * 480 / 4, what + ": the test mix is mostly silent");
            for (ResultCode c : port.results) CHECK_EQ(static_cast<uint32_t>(c), static_cast<uint32_t>(ResultCode::Success));
            if (perf_frames) {
                // The history really carries timed entries.
                size_t nonzero = 0;
                for (const auto& p : port.perf) nonzero += std::count_if(p.begin(), p.end(), [](uint8_t v) { return v != 0; });
                CHECK(nonzero > 1000);
            }
        }
}

// 32 kHz sessions: our upsampler and the device sink after it.
NXTEST(native_session_matches_the_port_at_32_khz) {
    for (int32_t rev : {15, 9, 5})
        for (uint32_t perf_frames : {0u, 4u}) {
            const Trace port = run_port(130, perf_frames, 32000, rev), ours = run_ours(130, perf_frames, 32000, rev);
            CHECK_EQ(compare(port, ours, "32 kHz, revision " + std::to_string(rev)), 0);
            REQUIRE(port.frames.size() == 130u);
            CHECK_EQ(port.frames[5].size(), 480u);  // 48 kHz frames on the device
        }
}

// [audio] fast_dsp and [audio] profile change nothing the game or the device sees.
NXTEST(native_session_with_fast_dsp_and_profile_matches_the_port) {
    const Trace port = run_port(210, 4, 48000, 15);
    an::set_fast_dsp_for_tests(true);
    an::set_profile_seconds_for_tests(1);  // past 200 frames: one profile window logs
    const Trace ours = run_ours(210, 4, 48000, 15);
    an::set_fast_dsp_for_tests(false);
    an::set_profile_seconds_for_tests(-1);
    CHECK_EQ(compare(port, ours, "fast_dsp and profile"), 0);
}

namespace {

// Offsets into an update built by build_update().
size_t section(const std::vector<uint8_t>& u, int which) {
    UpdateDataHeader h;
    std::memcpy(&h, u.data(), sizeof(h));
    const uint32_t sizes[] = {h.behaviour_size, h.memory_pools_size, h.voice_resources_size, h.voices_size, h.effects_size, h.splitter_size,
                              h.mixes_size, h.sinks_size, h.performance_buffer_size};
    size_t off = sizeof(h);
    for (int i = 0; i < which; i++) off += sizes[i];
    return off;
}
enum Section { kBehaviourSection, kPoolsSection, kResourcesSection, kVoicesSection, kEffectsSection, kSplittersSection, kMixesSection, kSinksSection, kPerfSection };

template <class T>
void edit(std::vector<uint8_t>& u, size_t off, const std::function<void(T&)>& f) {
    T x;
    std::memcpy(&x, u.data() + off, sizeof(T));
    f(x);
    std::memcpy(u.data() + off, &x, sizeof(T));
}
void header(std::vector<uint8_t>& u, const std::function<void(UpdateDataHeader&)>& f) { edit<UpdateDataHeader>(u, 0, f); }
// Mix m's parameters (revision 7 and later: after the dirty-only header).
size_t mix_at(const std::vector<uint8_t>& u, uint32_t m) { return section(u, kMixesSection) + sizeof(MixInParameterDirtyOnlyUpdate) + m * sizeof(MixParameter); }

struct Broken {
    const char* name;
    Mutate mutate;
};

}  // namespace

// Broken updates in the middle of the stream: the same answers, and the sessions stay the same afterwards.
NXTEST(native_session_answers_broken_updates_as_the_port) {
    auto at_frames = [](uint32_t from, uint32_t to, std::function<void(std::vector<uint8_t>&)> f) {
        return [=](uint32_t frame, std::vector<uint8_t>& u) {
            if (frame >= from && frame < to) f(u);
        };
    };
    const std::vector<Broken> cases = {
        {"header revision", at_frames(20, 23, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.revision -= 1 << 24; }); })},
        {"behaviour revision", at_frames(20, 23, [](auto& u) {
             edit<BehaviourParameter>(u, section(u, kBehaviourSection), [](BehaviourParameter& b) { b.user_revision -= 1 << 24; });
         })},
        {"total size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.total_size += 0x10; }); })},
        {"memory pool size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.memory_pools_size -= 0x20; }); })},
        {"voice resource size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.voice_resources_size += 4; }); })},
        {"voice size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.voices_size -= 8; }); })},
        {"effect size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.effects_size += 0x40; }); })},
        {"mix size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.mixes_size -= 4; }); })},
        {"sink size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.sinks_size += 0x10; }); })},
        {"performance size", at_frames(20, 22, [](auto& u) { header(u, [](UpdateDataHeader& h) { h.performance_buffer_size = 0; }); })},
        {"splitter magic", at_frames(20, 22, [](auto& u) { edit<uint32_t>(u, section(u, kSplittersSection), [](uint32_t& m) { m ^= 1; }); })},
        {"mix buffer count past the session's",
         at_frames(30, 33, [](auto& u) { edit<MixParameter>(u, mix_at(u, 1), [](MixParameter& p) { p.buffer_count = kMixBuffers; }); })},
        {"mix graph cycle", at_frames(40, 44, [](auto& u) {
             edit<MixParameter>(u, mix_at(u, 3), [](MixParameter& p) { p.destination_mix_id = 1; });
             edit<MixParameter>(u, mix_at(u, 1), [](MixParameter& p) { p.destination_mix_id = 3; });
         })},
        {"effect on an unknown mix", at_frames(25, 28, [](auto& u) {
             edit<EffectInParameterVersion2>(u, section(u, kEffectsSection) + 3 * sizeof(EffectInParameterVersion2),
                                             [](EffectInParameterVersion2& e) { e.mix_id = 77; });
         })},
        {"voice resource id past the count", at_frames(25, 27, [](auto& u) {
             edit<VoiceChannelResourceInParameter>(u, section(u, kResourcesSection), [](VoiceChannelResourceInParameter& c) { c.id = 5000; });
         })},
        {"memory pool detach and attach", at_frames(60, 62, [](auto& u) {
             edit<MemoryPoolInParameter>(u, section(u, kPoolsSection) + sizeof(MemoryPoolInParameter),
                                         [](MemoryPoolInParameter& p) { p.state = MemoryPoolUserState::RequestDetach; });
         })},
    };
    for (const Broken& b : cases) {
        const Trace port = run_port(80, 4, 48000, 15, b.mutate), ours = run_ours(80, 4, 48000, 15, b.mutate);
        CHECK_EQ(compare(port, ours, b.name), 0);
        size_t errors = 0;
        for (ResultCode c : port.results) errors += c != ResultCode::Success;
        // Every case but these is refused at least once (these just have to answer the same).
        const std::string n = b.name;
        if (n != "header revision" && n != "memory pool detach and attach" && n != "effect on an unknown mix" && n != "voice resource id past the count")
            CHECK_MSG(errors > 0, std::string(b.name) + ": the port accepted every update");
    }
}

namespace {

// For the voice drop runs: voice priorities that change over the stream (voice 0 has the highest priority, 0, in frames 40-59 only: the
// drop stops at the first voice in the frame's order then, so nothing is dropped), and the game resetting each voice's drop flag every
// 9 frames (a dropped voice is skipped until then). Voice 3 plays PCM float samples (the float sources' estimates).
template <class P>
void vary_priorities(std::vector<uint8_t>& u, uint32_t frame) {
    const size_t base = section(u, kVoicesSection);
    for (uint32_t i = 0; i < kActive; i++)
        edit<P>(u, base + i * sizeof(P), [&](P& v) {
            v.priority = i == 0 && frame >= 40 && frame < 60 ? 0u : 1u + (i * 5 + frame / 16) % 7;
            v.reset_voice_drop_flag = (frame + i) % 9 == 0;
            if (i == 3) {
                v.sample_format = SampleFormat::PcmFloat;
                v.wave_buffers[0].address = at(kPcmFloat), v.wave_buffers[0].size = 0x20000;
            }
        });
}

}  // namespace

// Voice dropping on: rendering time limits from 5% to 49% (and 100% now and then) with the voice drop parameter at 0.6, 1 and 2.5, so
// that the port drops all, some or none of the voices from frame to frame. For each estimator version, at 48 and 32 kHz: the same
// command lists (estimates and enabled flags included), voices dropped, replies (the voices' drop flags), performance history (the
// voices dropped in each frame header) and output.
NXTEST(native_session_drops_voices_as_the_port) {
    DropSetup drop;
    drop.limit = [](uint32_t f) -> uint32_t { return f % 13 == 0 ? 100u : 5u + (f * 7) % 45; };
    drop.parameter = [](uint32_t f) { return f % 17 < 12 ? 1.0f : (f % 2 ? 0.6f : 2.5f); };
    for (uint32_t rate : {48000u, 32000u})
        for (int32_t rev : {15, 10, 9, 5, 1})
            for (uint32_t perf_frames : {0u, 4u}) {
                const Mutate vary = [rev](uint32_t f, std::vector<uint8_t>& u) {
                    if (rev >= 15) vary_priorities<VoiceInParameter2>(u, f);
                    else vary_priorities<VoiceInParameter1>(u, f);
                };
                const Trace port = run_port(130, perf_frames, rate, rev, vary, &drop), ours = run_ours(130, perf_frames, rate, rev, vary, &drop);
                const std::string what = "voice drop, revision " + std::to_string(rev) + ", " + std::to_string(rate) + " Hz" +
                                         (perf_frames ? " with performance metrics" : "");
                CHECK_EQ(compare(port, ours, what), 0);
                for (ResultCode c : port.results) CHECK_EQ(static_cast<uint32_t>(c), static_cast<uint32_t>(ResultCode::Success));
                size_t dropping = 0, some = 0, none = 0;
                for (size_t f = 0; f < port.drops.size(); f++) {
                    dropping += port.drops[f] > 0;
                    some += port.drops[f] > 0 && port.drops[f] < 5;
                    none += port.drops[f] == 0;
                }
                CHECK_MSG(dropping >= 20, what + ": the port dropped voices in " + std::to_string(dropping) + " frames");
                CHECK_MSG(some >= 5, what + ": the port dropped 1 to 4 voices in " + std::to_string(some) + " frames");
                CHECK_MSG(none >= 20, what + ": the port dropped nothing in " + std::to_string(none) + " frames");
            }
}

// The session's own answers: rendering time limit, voice drop parameter, system event, elapsed frames, the unsupported manual mode.
NXTEST(native_session_small_calls_answer_as_the_port) {
    fill_guest();
    PortSession p(0, 48000, 15);
    OurSession o(0, 48000, 15);
    for (float v : {-1.0f, 0.0f, 0.5f, 2.5f, 4.0f, 9.0f}) {
        p.renderer->SetVoiceDropParameter(v);
        o.session.SetVoiceDropParameter(v);
        CHECK_EQ(p.renderer->GetVoiceDropParameter(), o.session.GetVoiceDropParameter());
    }
    for (uint32_t v : {0u, 30u, 100u}) {
        p.renderer->SetRenderingTimeLimitPercent(v);
        o.session.SetRenderingTimeLimitPercent(v);
        CHECK_EQ(p.renderer->GetRenderingTimeLimit(), o.session.GetRenderingTimeLimit());
    }
    o.session.SetRenderingTimeLimitPercent(150);  // stored as given, as the port's release build does (its debug build asserts)
    CHECK_EQ(o.session.GetRenderingTimeLimit(), 150u);
    IWritableEvent *pe = nullptr, *oe = nullptr;
    CHECK_EQ(static_cast<uint32_t>(p.renderer->QuerySystemEvent(pe)), static_cast<uint32_t>(o.session.QuerySystemEvent(oe)));
    CHECK(pe != nullptr && oe == &o.event);
    CHECK_EQ(static_cast<uint32_t>(p.renderer->ExecuteAudioRendererRendering()), static_cast<uint32_t>(o.session.ExecuteAudioRendererRendering()));
    CHECK_EQ(p.renderer->GetSampleRate(), o.session.GetSampleRate());
    CHECK_EQ(p.renderer->GetSampleCount(), o.session.GetSampleCount());
    CHECK_EQ(p.renderer->GetMixBufferCount(), o.session.GetMixBufferCount());
    // Elapsed frames reach the game in the reply (revision 5 and later): checked with the stream above. Start resets the count.
    o.session.Start();
    CHECK(o.session.IsActive());
    for (int i = 0; i < 3; i++) {
        CHECK(o.session.generate(&o.device));
        o.session.render(&o.device);
    }
    CHECK_EQ(o.session.elapsed_frames(), 3u);
    o.session.Stop();
    CHECK(!o.session.generate(&o.device));
    o.session.Start();
    CHECK_EQ(o.session.elapsed_frames(), 0u);
}

// A stopped session builds no frame (as the port), but what its updates retired is still freed on the audio thread's next turn.
NXTEST(native_session_frees_retired_objects_while_stopped) {
    fill_guest();
    OurSession o(0, 48000, 15);
    auto update = [&](uint32_t f) {
        std::vector<uint8_t> in = build_update(f);
        return o.session.Update(Span<uint8_t>(o.output.data(), o.output.size()), Span<uint8_t>(o.perf.data(), o.perf.size()),
                                Span<const uint8_t>(in.data(), in.size()));
    };
    REQUIRE(update(0) == ResultCode::Success);
    o.session.Start();
    REQUIRE(o.session.generate(&o.device));
    o.session.render(&o.device);
    o.session.Stop();
    REQUIRE(update(80) == ResultCode::Success);  // the buffer mix's slot turns empty: the effect object is replaced
    CHECK(an::SessionTestAccess::retired(o.session) > 0u);
    CHECK(!o.session.generate(&o.device));
    CHECK_EQ(an::SessionTestAccess::retired(o.session), 0u);
    CHECK_EQ(o.session.elapsed_frames(), 1u);  // no frame built
}

// ---- the manager's audio thread and [audio] renderer = shadow ----

#include "../src/services/audio_native/manager.h"
#include "../src/services/audio_native/port_shadow.h"

namespace {

// Devices whose samples outlive them (the manager closes its devices when its thread stops).
std::mutex g_keptLock;
std::vector<int16_t> g_kept;
class KeptDevice : public Device {
  public:
    void AppendBuffer(Span<const int16_t> data, uint32_t) override {
        std::lock_guard<std::mutex> hold(g_keptLock);
        g_kept.insert(g_kept.end(), data.begin(), data.end());
    }
};
class KeptDriver : public IHardwareDeviceDriver {
  public:
    std::unique_ptr<IHardwareDevice> OpenHardwareDevice(uint32_t, uint32_t) override { return std::make_unique<KeptDevice>(); }
};
std::vector<int16_t> take_kept() {
    std::lock_guard<std::mutex> hold(g_keptLock);
    std::vector<int16_t> v;
    v.swap(g_kept);
    return v;
}

class CountingEvent : public IWritableEvent {
  public:
    std::atomic<int> signals{0};
    void Signal() override { signals++; }
    void Clear() override {}
};

}  // namespace

// Our manager: one update, Start, then its audio thread renders on its own. The device gets what the port's renderer, frame by frame
// in the same thread arrangement, gives it; the session's event is signalled per frame; Close stops the thread.
NXTEST(native_manager_thread_renders_the_session_like_the_port) {
    // The port's frames, one at a time on this thread.
    fill_guest();
    std::vector<int16_t> port;
    {
        PortSession p(0, 48000, 15);
        std::vector<uint8_t> in = build_update(0);
        REQUIRE(p.renderer->Update(Span<uint8_t>(p.output.data(), p.output.size()), Span<uint8_t>(p.perf.data(), p.perf.size()),
                                   Span<const uint8_t>(in.data(), in.size())) == ResultCode::Success);
        for (int f = 0; f < 60; f++) AudioRenderSystemTestAccess::generate(*p.renderer)->Process(p.device);
        port = p.device->out;
    }
    // Ours on its thread.
    fill_guest();
    take_kept();
    CountingEvent events[2];
    KeptDriver driver;
    int signals = 0;
    {
        an::Manager m;
        m.Initialize({&events[0], &events[1]}, &driver);
        std::unique_ptr<an::Session> s;
        REQUIRE(m.Open(s, config(0, 48000, 15), an::Manager::GetWorkBufferSize(config(0, 48000, 15)), 0) == ResultCode::Success);
        CHECK_EQ(s->GetSessionId(), 0);
        std::vector<uint8_t> out(0x20000), perf(0x10000), in = build_update(0);
        REQUIRE(s->Update(Span<uint8_t>(out.data(), out.size()), Span<uint8_t>(perf.data(), perf.size()), Span<const uint8_t>(in.data(), in.size())) ==
                ResultCode::Success);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(take_kept().empty());  // not started: nothing rendered
        s->Start();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        m.Close(*s);
        signals = events[0].signals.load();
    }
    const std::vector<int16_t> ours = take_kept();
    constexpr size_t kFrame = 240 * 2;
    const size_t frames = std::min(port.size(), ours.size()) / kFrame;
    CHECK_MSG(frames >= 10, "our thread rendered " + std::to_string(ours.size() / kFrame) + " frames");
    CHECK(std::equal(port.begin(), port.begin() + static_cast<std::ptrdiff_t>(frames * kFrame), ours.begin()));
    CHECK_EQ(static_cast<size_t>(signals), ours.size() / kFrame);
    CHECK(ours.size() / kFrame <= 250 / 5 + 8);  // paced (no device clock: one frame per 5 ms, a few ahead)
}

namespace {

// A shadow session as audio.cpp builds it, run one frame at a time on this thread.
struct Shadow {
    NoEvent ev, port_ev;
    an::Manager mgr;
    AudioRendererManager port_mgr;
    std::unique_ptr<an::ShadowSession> s;
    Device device;
    std::vector<uint8_t> output = std::vector<uint8_t>(0x20000), perf = std::vector<uint8_t>(0x10000);
    Shadow(uint32_t perf_frames, uint32_t rate) {
        mgr.Initialize({&ev, &ev}, nullptr);
        const AudioRendererConfiguration c = config(perf_frames, rate, 15);
        const uint64_t size = an::Manager::GetWorkBufferSize(c);
        auto ours = std::make_unique<an::Session>(0, &ev);
        REQUIRE(ours->Initialize(c, size, 0) == ResultCode::Success);
        std::unique_ptr<AudioRenderSystem> port;
        REQUIRE(an::PortAccess::open(port_mgr, port, c, at(kArena - 0x1000), size, 0, &port_ev, 2) == ResultCode::Success);
        s = std::make_unique<an::ShadowSession>(std::move(ours), std::move(port), perf_frames > 0);
        s->ours().Start();
        s->port().Start();
    }
    ResultCode frame(uint32_t f, const Mutate& mutate = {}) {
        std::vector<uint8_t> in = build_update(f);
        if (mutate) mutate(f, in);
        const ResultCode r = s->Update(Span<uint8_t>(output.data(), output.size()), Span<uint8_t>(perf.data(), perf.size()),
                                       Span<const uint8_t>(in.data(), in.size()));
        if (s->generate(&device)) s->render(&device);
        return r;
    }
};

}  // namespace

// [audio] renderer = shadow: on the stream, nothing differs; the device gets the port's samples (the same as a port session alone).
NXTEST(native_shadow_finds_no_difference_on_the_stream) {
    for (uint32_t rate : {48000u, 32000u})
        for (uint32_t perf_frames : {0u, 4u}) {
            const Trace port = run_port(120, perf_frames, rate, 15);
            fill_guest();
            const an::ShadowStats before = an::shadow_stats_snapshot();
            std::vector<uint8_t> circular;
            {
                Shadow sh(perf_frames, rate);
                for (uint32_t f = 0; f < 120; f++) REQUIRE(sh.frame(f) == ResultCode::Success);
                std::vector<int16_t> all;
                for (const auto& fr : port.frames) all.insert(all.end(), fr.begin(), fr.end());
                CHECK(sh.device.out == all);
                circular.assign(gArena + kCircular, gArena + kCircular + kCircularSize);
            }
            CHECK(circular == port.circular.back());
            const an::ShadowStats after = an::shadow_stats_snapshot();
            const std::string what = std::to_string(rate) + " Hz" + (perf_frames ? " with performance metrics" : "");
            CHECK_EQ(after.updates - before.updates, 120u);
            CHECK_EQ(after.frames - before.frames, 120u);
            CHECK_MSG(after.results == before.results && after.replies == before.replies, what + ": an update differed");
            CHECK_MSG(after.outputs == before.outputs && after.guest == before.guest, what + ": a frame differed");
            CHECK_EQ(after.skipped - before.skipped, 0u);
        }
}

// The shadow reports differences: frames where only one side rendered (ours stopped), and replies that differ (ours restarted: its
// elapsed frame count, which the reply carries, starts again from 0).
NXTEST(native_shadow_reports_differences) {
    fill_guest();
    const an::ShadowStats before = an::shadow_stats_snapshot();
    {
        Shadow sh(0, 48000);
        for (uint32_t f = 0; f < 20; f++) sh.frame(f);
        sh.s->ours().Stop();
        for (uint32_t f = 20; f < 30; f++) sh.frame(f);
        sh.s->ours().Start();
        for (uint32_t f = 30; f < 40; f++) sh.frame(f);
    }
    const an::ShadowStats after = an::shadow_stats_snapshot();
    CHECK_EQ(after.skipped - before.skipped, 10u);
    CHECK(after.replies - before.replies >= 9u);
    CHECK_EQ(after.results - before.results, 0u);
}
