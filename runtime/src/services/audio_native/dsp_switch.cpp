// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer, fast_dsp and profile (see dsp_switch.h). The profile sums every session's frames and logs one window of lines every
// N seconds of audio.
#include "audio_log.h"
#include "dsp_switch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "audio_thread.h"
#include "bridge.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

namespace {
std::atomic<int> g_test_fast{-1};  // set_fast_dsp_for_tests
std::atomic<uint64_t (*)()> g_test_clock{nullptr};  // set_dsp_clock_for_tests
}  // namespace

void set_fast_dsp_for_tests(bool on) { g_test_fast.store(on ? 1 : 0); }

bool fast_dsp() {
    if (const int t = g_test_fast.load(std::memory_order_relaxed); t >= 0) return t != 0;
    static const bool on = [] {
        const bool v = nxrt::config_get_bool("audio", "fast_dsp", true);
        AN_LOG_I("AudioRenderer", "[audio] fast_dsp = %d", v ? 1 : 0);
        return v;
    }();
    return on;
}

void set_dsp_clock_for_tests(uint64_t (*now)()) { g_test_clock.store(now); }

uint64_t dsp_now_ns() {
    if (auto* f = g_test_clock.load(std::memory_order_relaxed)) return f();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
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

RendererMode renderer_mode() {
    static const RendererMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "renderer", "native");
        if (v == "ryujinx") return RendererMode::Ryujinx;
        if (v == "shadow") return RendererMode::Shadow;
        if (v != "native") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] renderer = %s: unknown, using native", v.c_str());
        return RendererMode::Native;
    }();
    return mode;
}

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

std::mutex& g_prof_lock = *new std::mutex;  // never destroyed: the audio thread may still render at exit
NativeDsp::Profile g_prof;  // under g_prof_lock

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
    AN_LOG_I("AudioRenderer", "audio profile: %llu frames, native DSP %.1f us/frame:%s", static_cast<unsigned long long>(g_prof.frames),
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
    AN_LOG_I("AudioRenderer", "audio profile: silent (-1: none):%s", line.c_str());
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
        AN_LOG_I("AudioRenderer", "audio profile: reverb3d fast blocks %s;%s", share, line.c_str());
    }
    const uint64_t skipped = g_delay_skipped_calls.exchange(0), ran = g_delay_run_calls.exchange(0);
    if (skipped + ran)
        AN_LOG_I("AudioRenderer", "audio profile: delay silent skip %.1f%% of %llu calls", 100.0 * static_cast<double>(skipped) / static_cast<double>(skipped + ran),
                static_cast<unsigned long long>(skipped + ran));
    g_prof = NativeDsp::Profile{};
}

}  // namespace

void set_profile_seconds_for_tests(int64_t s) { g_test_profile.store(s); }

void run_dsp_frame(NativeDsp& dsp, const FrameBuffers& list, const std::vector<Record>& records, bool guest_copies) {
    const int64_t secs = profile_seconds();
    if (secs <= 0) {
        dsp.run_records(list, records, nullptr, guest_copies);
        return;
    }
    std::lock_guard<std::mutex> hold(g_prof_lock);
    dsp.run_records(list, records, &g_prof, guest_copies);
    if (g_prof.frames >= static_cast<uint64_t>(secs) * 200) log_profile();
}

}  // namespace nxrt::audio_native
