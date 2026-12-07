// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer (see dsp_switch.h): one NativeDsp for all renderer sessions (its effect state is keyed by the port's state addresses,
// which differ between sessions), behind a lock in case two sessions render on different threads. Shadow mode logs one
// `audren: shadow:` line every 10 s of audio with the frames and commands compared, the commands that differed by type, and the effects
// first seen mid-stream (their state can't match the port's until the game restarts them).
#include "dsp_switch.h"

#include <cstdio>
#include <mutex>
#include <string>

#include "bridge.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

DspMode dsp_mode() {
    static const DspMode mode = [] {
        const std::string v = nxrt::config_get_str("audio", "renderer", "ryujinx");
        if (v == "native") return DspMode::Native;
        if (v == "shadow") return DspMode::Shadow;
        if (v != "ryujinx") nxrt::logf(nxrt::LogLevel::Warn, "audren", "[audio] renderer = %s: unknown, using ryujinx", v.c_str());
        return DspMode::Ryujinx;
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

void run_frame(audren::CommandList& list, bool shadow) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_dsp.run(list, shadow);
    if (shadow) log_shadow(list);
}

}  // namespace nxrt::audio_native
