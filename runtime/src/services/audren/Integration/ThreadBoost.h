// SPDX-License-Identifier: GPL-3.0-or-later
// Scheduling for the audio renderer's two threads (the DSP thread and the thread that paces it). Not in the Ryujinx port. The renderer has
// to deliver a 5 ms frame every 5 ms while the game's render and loading threads keep every core busy; a frame that comes late is a click
// on the sound card. The threads join the Multimedia Class Scheduler Service task "Pro Audio" (the Windows way for an audio thread to get
// the CPU on time) and the system timer runs at 1 ms while the renderer is up, so the pacing sleeps are not rounded up to 15 ms.
#pragma once
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

#include "nxrt/log.h"

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")

namespace nxrt::audren {

// Call at the top of an audio thread. The handle is released when the thread ends (the OS drops the registration then).
// `name` goes in the one log line that says which way it went (our addition: the 4-core laptop runs of Dec 7 left open whether the
// audio threads got the MMCSS boost).
inline void BoostAudioThread(const char* name = "audio") {
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mm != nullptr) {
        const BOOL high = AvSetMmThreadPriority(mm, AVRT_PRIORITY_HIGH);
        NXLOG_I("AudioRenderer", "%s thread: MMCSS Pro Audio (task %lu)%s, thread priority now %d", name, static_cast<unsigned long>(task),
                high ? "" : ", AvSetMmThreadPriority failed", GetThreadPriority(GetCurrentThread()));
    } else {
        const DWORD err = GetLastError();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        NXLOG_W("AudioRenderer", "%s thread: MMCSS refused (error %lu), THREAD_PRIORITY_HIGHEST instead, thread priority now %d", name,
                static_cast<unsigned long>(err), GetThreadPriority(GetCurrentThread()));
    }
}

// CPU time (user + kernel) the calling thread has used, in ns; 0 if the system won't say. A slow frame with little CPU time in it was
// spent waiting or descheduled, not computing.
inline int64_t ThreadCpuNs() {
    FILETIME created{}, exited{}, kernelTime{}, userTime{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernelTime, &userTime)) return 0;
    auto ns = [](const FILETIME& f) { return static_cast<int64_t>(((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 100); };
    return ns(kernelTime) + ns(userTime);
}

// Raises the calling thread's priority for the lifetime of the object and restores it afterwards. Used by the thread that updates the
// renderer while it holds the renderer's lock (a stand-in for priority inheritance).
class ScopedAudioLockBoost {
  public:
    ScopedAudioLockBoost() : _thread(GetCurrentThread()), _old(GetThreadPriority(_thread)) {
        if (_old != THREAD_PRIORITY_ERROR_RETURN && _old < THREAD_PRIORITY_HIGHEST) {
            _changed = SetThreadPriority(_thread, THREAD_PRIORITY_HIGHEST) != 0;
        }
    }
    ~ScopedAudioLockBoost() {
        if (_changed) {
            SetThreadPriority(_thread, _old);
        }
    }
    ScopedAudioLockBoost(const ScopedAudioLockBoost&) = delete;
    ScopedAudioLockBoost& operator=(const ScopedAudioLockBoost&) = delete;

  private:
    HANDLE _thread;
    int _old;
    bool _changed = false;
};

// Holds the 1 ms timer resolution for as long as any renderer runs (reference counted).
// Our addition (not in Ryujinx): a log line with the CPU time an audio thread has used so far (user + kernel), so the [audio] thread
// modes can be compared. Written every 12,000 frames (about a minute) and when the thread ends: a game closed by killing the process
// never ends its audio threads. `start` is the thread's start on the steady clock, in ns.
// `emit`: who writes the line (our audio thread hands it to its log helper, audio_native/audio_log.h); null: the game log, here.
using AudioLogEmit = void (*)(::nxrt::LogLevel level, const char* tag, const char* site, const char* text);
inline void LogAudioThreadCpu(const char* name, int64_t startNs, int64_t endNs, uint64_t frames, AudioLogEmit emit = nullptr) {
    FILETIME created{}, exited{}, kernelTime{}, userTime{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernelTime, &userTime)) return;
    auto ms = [](const FILETIME& f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e4; };
    const double cpuMs = ms(kernelTime) + ms(userTime), wallMs = static_cast<double>(endNs - startNs) / 1e6;
    static constexpr const char* kFmt = "audio thread cpu: %s used %.0f ms (user %.0f, kernel %.0f) in %.1f s, %.2f%% of a core, %llu frames, %.1f us a frame";
    char text[512];
    std::snprintf(text, sizeof text, kFmt, name, cpuMs, ms(userTime), ms(kernelTime), wallMs / 1e3, wallMs > 0 ? 100.0 * cpuMs / wallMs : 0.0,
                  static_cast<unsigned long long>(frames), frames ? 1e3 * cpuMs / static_cast<double>(frames) : 0.0);
    if (emit != nullptr) {
        emit(::nxrt::LogLevel::Info, "AudioRenderer", kFmt, text);
    } else {
        ::nxrt::log_text(::nxrt::LogLevel::Info, "AudioRenderer", kFmt, text);
    }
}

class TimerResolutionScope {
  public:
    static void Acquire() {
        if (_count.fetch_add(1) == 0) {
            timeBeginPeriod(1);
        }
    }
    static void Release() {
        if (_count.fetch_sub(1) == 1) {
            timeEndPeriod(1);
        }
    }

  private:
    static inline std::atomic<int> _count{0};
};

}  // namespace nxrt::audren
