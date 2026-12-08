// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer (see dsp_switch.h): one NativeDsp for all renderer sessions (its effect state is keyed by the port's state addresses,
// which differ between sessions), behind a lock in case two sessions render on different threads. Shadow mode logs one
// `audren: shadow:` line every 10 s of audio with the frames and commands compared, the commands that differed by type, and the effects
// first seen mid-stream (their state can't match the port's until the game restarts them).
#include "dsp_switch.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "audio_thread.h"
#include "bridge.h"
#include "server_hook.h"
#include "update_hook.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

namespace {
std::atomic<int> g_test_dsp{-1}, g_test_gen{-1}, g_test_upd{-1};  // set_modes_for_tests, set_updater_mode_for_tests
}  // namespace

void set_modes_for_tests(DspMode dsp, GenMode gen) {
    g_test_dsp.store(static_cast<int>(dsp));
    g_test_gen.store(static_cast<int>(gen));
}

void set_updater_mode_for_tests(UpdMode upd) { g_test_upd.store(static_cast<int>(upd)); }

namespace {
std::atomic<int> g_test_fast{-1};  // set_fast_dsp_for_tests
}  // namespace

void set_fast_dsp_for_tests(bool on) { g_test_fast.store(on ? 1 : 0); }

bool fast_dsp() {
    if (const int t = g_test_fast.load(std::memory_order_relaxed); t >= 0) return t != 0;
    static const bool on = nxrt::config_get_bool("audio", "fast_dsp", false);
    return on;
}

std::mutex& shadow_dsp_gate() {
    static std::mutex& gate = *new std::mutex;  // never destroyed: the renderer thread may hold it at exit
    return gate;
}

namespace {
std::atomic<int> g_test_thread{-1};  // set_thread_mode_for_tests
}  // namespace

void set_thread_mode_for_tests(ThreadMode mode) { g_test_thread.store(static_cast<int>(mode)); }

ThreadMode thread_mode() {
    if (const int t = g_test_thread.load(std::memory_order_relaxed); t >= 0) return static_cast<ThreadMode>(t);
    static const ThreadMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "thread", "ryujinx");
        if (v == "native") return ThreadMode::Native;
        if (v != "ryujinx") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] thread = %s: unknown, using ryujinx", v.c_str());
        return ThreadMode::Ryujinx;
    }();
    return mode;
}

UpdMode upd_mode() {
    if (const int t = g_test_upd.load(std::memory_order_relaxed); t >= 0) return static_cast<UpdMode>(t);
    static const UpdMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "updater", "ryujinx");
        if (v == "native") return UpdMode::Native;
        if (v == "shadow") return UpdMode::Shadow;
        if (v != "ryujinx") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] updater = %s: unknown, using ryujinx", v.c_str());
        return UpdMode::Ryujinx;
    }();
    return mode;
}

namespace {
std::mutex& g_upd_lock = *new std::mutex;
UpdStats g_upd{}, g_upd_last{};
}  // namespace

UpdStats updater_stats() {
    std::lock_guard<std::mutex> hold(g_upd_lock);
    return g_upd;
}

// The game sends about one update per rendered frame of its own (30-60 a second), so the summary goes out every 600 updates.
void note_updater_shadow(bool result_differs, bool reply_differs, bool state_differs, const char* where) {
    std::lock_guard<std::mutex> hold(g_upd_lock);
    g_upd.updates++;
    g_upd.result_differs += result_differs;
    g_upd.reply_differs += reply_differs;
    if (state_differs) g_upd.state_differs++, g_upd.last_state_where = where;
    g_upd.differ_updates += result_differs || reply_differs || state_differs;
    if (g_upd.updates - g_upd_last.updates < 600) return;
    const uint64_t sd = g_upd.state_differs - g_upd_last.state_differs;
    nxrt::logf(nxrt::LogLevel::Info, "audren",
               "updater shadow: %llu updates, %llu results differed, %llu replies differed, %llu states differed%s%s; since start %llu of %llu updates differed",
               static_cast<unsigned long long>(g_upd.updates - g_upd_last.updates),
               static_cast<unsigned long long>(g_upd.result_differs - g_upd_last.result_differs),
               static_cast<unsigned long long>(g_upd.reply_differs - g_upd_last.reply_differs), static_cast<unsigned long long>(sd),
               sd ? ", last in the " : "", sd ? g_upd.last_state_where : "", static_cast<unsigned long long>(g_upd.differ_updates),
               static_cast<unsigned long long>(g_upd.updates));
    g_upd_last = g_upd;
}

DspMode dsp_mode() {
    if (const int t = g_test_dsp.load(std::memory_order_relaxed); t >= 0) return static_cast<DspMode>(t);
    static const DspMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "renderer", "ryujinx");
        if (v == "native") return DspMode::Native;
        if (v == "shadow") return DspMode::Shadow;
        if (v != "ryujinx") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] renderer = %s: unknown, using ryujinx", v.c_str());
        return DspMode::Ryujinx;
    }();
    return mode;
}

GenMode gen_mode() {
    if (const int t = g_test_gen.load(std::memory_order_relaxed); t >= 0) return static_cast<GenMode>(t);
    static const GenMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "generator", "ryujinx");
        if (v == "native") return GenMode::Native;
        if (v == "shadow") return GenMode::Shadow;
        if (v != "ryujinx") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] generator = %s: unknown, using ryujinx", v.c_str());
        return GenMode::Ryujinx;
    }();
    return mode;
}

namespace {

// Never destroyed: the DSP thread may still be rendering while the process exits.
std::mutex& g_lock = *new std::mutex;
NativeDsp& g_dsp = *new NativeDsp;
uint64_t g_logged_frames = 0;
NativeDsp::Stats g_last{};

void log_shadow(const ar::CommandList& list) {
    const NativeDsp::Stats& s = g_dsp.stats();
    const uint64_t per10s = list.SampleCount ? 10ull * list.SampleRate / list.SampleCount : 2000;
    if (s.frames - g_logged_frames < per10s) return;
    g_logged_frames = s.frames;
    char types[512] = "";
    size_t used = 0;
    for (int t = 0; t < 64; t++) {
        const uint64_t d = s.by_type[t] - g_last.by_type[t];
        if (d && used < sizeof(types) - 32) used += static_cast<size_t>(std::snprintf(types + used, sizeof(types) - used, " type%d=%llu", t, static_cast<unsigned long long>(d)));
    }
    nxrt::logf(nxrt::LogLevel::Info, "audren", "shadow: %llu frames, %llu commands, %llu differed (%llu frames)%s%s, %llu effects first seen mid-stream, %llu copy merges; since start %llu of %llu commands differed",
               static_cast<unsigned long long>(s.frames - g_last.frames), static_cast<unsigned long long>(s.commands - g_last.commands),
               static_cast<unsigned long long>(s.mismatched_commands - g_last.mismatched_commands),
               static_cast<unsigned long long>(s.mismatched_frames - g_last.mismatched_frames), used ? ":" : "", types,
               static_cast<unsigned long long>(s.unsynced_effects), static_cast<unsigned long long>(s.merges), static_cast<unsigned long long>(s.mismatched_commands),
               static_cast<unsigned long long>(s.commands));
    g_last = s;
}

}  // namespace

namespace {

// [audio] profile = N (seconds of audio, 0 = off): where our DSP's time goes, per command type. Read once.
const char* const kProfileTypeNames[] = {
    "Invalid", "PcmInt16DataSourceV1", "PcmInt16DataSourceV2", "PcmFloatDataSourceV1", "PcmFloatDataSourceV2", "AdpcmDataSourceV1",
    "AdpcmDataSourceV2", "Volume", "VolumeRamp", "BiquadFilter", "BiquadFilterFloatCoeff", "Mix", "MixRamp", "MixRampGrouped",
    "DepopPrepare", "DepopForMixBuffers", "Delay", "Upsample", "DownMixSurroundToStereo", "AuxiliaryBuffer", "DeviceSink",
    "CircularBufferSink", "Reverb", "Reverb3d", "Performance", "ClearMixBuffer", "CopyMixBuffer", "LimiterV1", "LimiterV2",
    "MultiTapBiquadFilter", "MultiTapBiquadFilterFloatCoeff", "CaptureBuffer", "Compressor", "BiquadFilterAndMix",
    "BiquadFilterAndMixFloatCoeff", "MultiTapBiquadFilterAndMix", "MultiTapBiquadFilterAndMixFloatCoef", "AuxiliaryBufferGrouped",
    "FillMixBuffer", "BiquadFilterCrossFade", "MultiTapBiquadFilterCrossFade", "FillBuffer",
};
constexpr size_t kProfileTypeCount = sizeof(kProfileTypeNames) / sizeof(kProfileTypeNames[0]);

std::atomic<int64_t> g_test_profile{-1};  // set_profile_seconds_for_tests

int64_t profile_seconds() {
    if (const int64_t t = g_test_profile.load(std::memory_order_relaxed); t >= 0) return t;
    static const int64_t s = nxrt::config_get_int("audio", "profile", 0);
    return s;
}

NativeDsp::Profile g_prof;  // under g_lock

// One line per window: total DSP time per frame, then each command type that ran, most time first, with its share, time per frame
// and commands per frame.
void log_profile() {
    std::vector<size_t> order;
    uint64_t total = 0;
    for (size_t t = 0; t < 64; t++)
        if (g_prof.count[t]) order.push_back(t), total += g_prof.ns[t];
    std::sort(order.begin(), order.end(), [](size_t a, size_t b) { return g_prof.ns[a] > g_prof.ns[b]; });
    const double frames = static_cast<double>(g_prof.frames);
    std::string line;
    for (size_t t : order) {
        char part[160];
        std::snprintf(part, sizeof(part), " %s %.0f%% %.1f us %.1f/frame;", t < kProfileTypeCount ? kProfileTypeNames[t] : "?",
                      total ? 100.0 * static_cast<double>(g_prof.ns[t]) / static_cast<double>(total) : 0.0,
                      static_cast<double>(g_prof.ns[t]) / 1000.0 / frames, static_cast<double>(g_prof.count[t]) / frames);
        line += part;
    }
    NXLOG_I("AudioRenderer", "audio profile: %llu frames, native DSP %.1f us/frame:%s", static_cast<unsigned long long>(g_prof.frames),
            static_cast<double>(total) / 1000.0 / frames, line.c_str());
    // Silence: per type, the share of commands whose inputs were all zero before and whose outputs were all zero after.
    line.clear();
    for (size_t t : order) {
        if (!g_prof.has_in[t] && !g_prof.has_out[t]) continue;
        auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : -1.0; };
        char part[160];
        std::snprintf(part, sizeof(part), " %s in %.0f%% out %.0f%%;", t < kProfileTypeCount ? kProfileTypeNames[t] : "?",
                      pct(g_prof.silent_in[t], g_prof.has_in[t]), pct(g_prof.silent_out[t], g_prof.has_out[t]));
        line += part;
    }
    NXLOG_I("AudioRenderer", "audio profile: silent (-1: none):%s", line.c_str());
    // Reverb3d: samples in fast blocks vs through the plain path, and each effect's settings that decide the blocks.
    const uint64_t fast = g_reverb3d_fast_samples.exchange(0), plain = g_reverb3d_plain_samples.exchange(0);
    if (fast + plain || g_prof.r3_count) {
        line.clear();
        for (uint32_t k = 0; k < g_prof.r3_count; k++) {
            const auto& e = g_prof.r3[k];
            char part[200];
            std::snprintf(part, sizeof(part), " [%u ch %u Hz, early taps %u-%u, reflection tap %u, line %u, %.1f/frame]", e.channels, e.rate,
                          e.min_tap, e.max_tap, e.reflection_tap, e.line_max, static_cast<double>(e.runs) / frames);
            line += part;
        }
        char share[64] = "n/a (fast_dsp off)";
        if (fast + plain)
            std::snprintf(share, sizeof(share), "%.1f%% of %llu samples", 100.0 * static_cast<double>(fast) / static_cast<double>(fast + plain),
                          static_cast<unsigned long long>(fast + plain));
        NXLOG_I("AudioRenderer", "audio profile: reverb3d fast blocks %s;%s", share, line.c_str());
    }
    const uint64_t skipped = g_delay_skipped_calls.exchange(0), ran = g_delay_run_calls.exchange(0);
    if (skipped + ran)
        NXLOG_I("AudioRenderer", "audio profile: delay silent skip %.1f%% of %llu calls", 100.0 * static_cast<double>(skipped) / static_cast<double>(skipped + ran),
                static_cast<unsigned long long>(skipped + ran));
    g_prof = NativeDsp::Profile{};
}

}  // namespace

void set_profile_seconds_for_tests(int64_t s) { g_test_profile.store(s); }

void run_native_frame(audren::CommandList& list) {
    std::lock_guard<std::mutex> hold(g_lock);
    const int64_t secs = profile_seconds();
    g_dsp.run_records(list, static_cast<const Frame*>(list.NativeFrame.get())->records, secs > 0 ? &g_prof : nullptr);
    if (secs > 0 && g_prof.frames >= static_cast<uint64_t>(secs) * 200) log_profile();
}

namespace {
// Generator shadow results (server_hook.h). Generation runs on the renderer thread only, one session after another.
std::mutex& g_gen_lock = *new std::mutex;
GenStats g_gen{}, g_gen_last{};
uint64_t g_gen_logged = 0;
}  // namespace

GenStats generator_stats() {
    std::lock_guard<std::mutex> hold(g_gen_lock);
    return g_gen;
}

void note_generator_shadow(bool skipped, int64_t first_diff, uint8_t diff_type, const char* state_where, const ar::CommandList& list) {
    std::lock_guard<std::mutex> hold(g_gen_lock);
    g_gen.frames++;
    if (skipped) g_gen.skipped++;
    if (first_diff >= 0) {
        g_gen.list_differs++;
        g_gen.by_type[diff_type & 63]++;
    }
    if (first_diff >= 0 || state_where) g_gen.differ_frames++;
    if (state_where) {
        g_gen.state_differs++;
        g_gen.last_state_where = state_where;
    }
    const uint64_t per10s = list.SampleCount ? 10ull * list.SampleRate / list.SampleCount : 2000;
    if (g_gen.frames - g_gen_logged < per10s) return;
    g_gen_logged = g_gen.frames;
    char types[512] = "";
    size_t used = 0;
    for (int t = 0; t < 64; t++) {
        const uint64_t d = g_gen.by_type[t] - g_gen_last.by_type[t];
        if (d && used < sizeof(types) - 32) used += static_cast<size_t>(std::snprintf(types + used, sizeof(types) - used, " type%d=%llu", t, static_cast<unsigned long long>(d)));
    }
    const uint64_t state_d = g_gen.state_differs - g_gen_last.state_differs;
    nxrt::logf(nxrt::LogLevel::Info, "audren",
               "generator shadow: %llu frames, %llu lists differed%s%s, %llu states differed%s%s, %llu skipped; since start %llu of %llu frames differed",
               static_cast<unsigned long long>(g_gen.frames - g_gen_last.frames),
               static_cast<unsigned long long>(g_gen.list_differs - g_gen_last.list_differs), used ? " (first difference by type:" : "",
               used ? (std::string(types) + ")").c_str() : "", static_cast<unsigned long long>(state_d), state_d ? ", last in the " : "",
               state_d ? g_gen.last_state_where : "", static_cast<unsigned long long>(g_gen.skipped - g_gen_last.skipped),
               static_cast<unsigned long long>(g_gen.differ_frames),
               static_cast<unsigned long long>(g_gen.frames));
    g_gen_last = g_gen;
}

void run_frame(audren::CommandList& list, bool shadow) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_dsp.run(list, shadow);
    if (shadow) log_shadow(list);
}

}  // namespace nxrt::audio_native
