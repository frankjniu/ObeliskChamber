// SPDX-License-Identifier: GPL-3.0-or-later
// Step 4 of replacing the Ryujinx.Audio port: our own audio thread. [audio] thread = native runs each 5 ms audio frame on one thread:
// build every session's command list, render it to the session's device, then wait until the device needs the next frame. The port
// ([audio] thread = ryujinx, the default) does the same work on two threads that hand each frame back and forth (the manager thread
// signals the DSP thread and waits for it), so ours saves two thread wake-ups per frame and keeps the frame's steps in one place.
//
// Pacing is the same as the port's (AudioProcessor::Wait in our tree): with a device that reports its queue, wait while it holds more
// than 40 ms of audio (giving up after 8 frames); without one, keep a host-clock schedule of one frame per 5 ms that may run at most 5
// frames ahead (then falls back to 3). The rendered samples are the same in both modes; only the threads differ.
//
// Ryujinx.Audio's AudioRendererManager and AudioProcessor (Ryujinx, MIT) are the model; our code.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

#include "../audren/Constants.h"
#include "../audren/Dsp/AudioProcessor.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

enum class ThreadMode { Ryujinx, Native };
ThreadMode thread_mode();                        // [audio] thread, read once (dsp_switch.cpp)
void set_thread_mode_for_tests(ThreadMode mode);  // tests only
std::mutex& shadow_dsp_gate();                    // dsp_switch.cpp

// The port's processor state our thread reads: the session slots and the devices.
struct ThreadAccess {
    // Renders the frame's command list of each session to its device and clears the slot. Returns the time it took.
    static bool has_dsp_thread(const audren::AudioProcessor& p) { return p._workerThread.joinable(); }  // tests

    static int64_t render_sessions(audren::AudioProcessor& p) {
        const auto start = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> hold(p._slotMutex);
        for (size_t i = 0; i < p._sessionCommandList.size(); i++) {
            if (p._sessionCommandList[i] == nullptr) continue;
            p._sessionCommandList[i]->CommandList->Process(p.OutputDevices[i].get());
            p._sessionCommandList[i].reset();
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    }
};

inline int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// When to start the next frame (see the header comment).
class Pacer {
  public:
    static constexpr int64_t kFrame = audren::Constants::AudioProcessorMaxUpdateTimeTarget;  // 5 ms
    static constexpr int64_t kTargetQueued = 40000000;  // ns of audio the device should hold
    static constexpr int64_t kMaxAhead = 5, kBackTo = 3;  // frames, host-clock pacing only

    explicit Pacer(int64_t now) : last_(now), ends_(now) {}

    // queued(): the devices' largest queue in ns, or -1 when no device has a clock. sleep(): waits about a millisecond.
    template <class Queued, class Now, class Sleep>
    void wait(Queued&& queued, Now&& now, Sleep&& sleep) {
        int64_t level = queued();
        if (level >= 0) {
            const int64_t give_up = now() + 8 * kFrame;
            while (level > kTargetQueued && now() < give_up) {
                sleep();
                level = queued();
            }
            last_ = ends_ = now();
            return;
        }
        int64_t t = now();
        if (t > ends_) ends_ = t;
        ends_ += kFrame;
        const int64_t behind = (t - last_) / kFrame;
        const int64_t buffered = (ends_ - t) / kFrame + behind;
        if (buffered > kMaxAhead) last_ += kFrame * (buffered - kBackTo);
        while (t < last_ + kFrame) {
            sleep();
            t = now();
        }
        last_ += kFrame;
    }

  private:
    int64_t last_, ends_;
};

// The audio thread's loop. send_commands() builds and queues each active session's command list (under the manager's session lock).
// In [audio] updater = shadow, rendering holds the shadow gate (the DSP writes the work buffer without the session lock). The port's
// threads hold it across their whole hand-off, pacing included; ours holds it only while rendering, which is all the gate protects.
template <class Send, class ShadowUpdate>
void run_audio_thread(audren::AudioProcessor& p, const std::atomic<bool>& running, Send&& send_commands, ShadowUpdate&& shadow_update) {
    if (nxrt::config_get_int("prof", "sample_hz", 0) > 0) nxrt::diag_register_thread("audio-dsp", nullptr);  // as the port's DSP thread
    NXLOG_I("AudioRenderer", "Starting audio renderer (one audio thread, [audio] thread = native)");
    auto queued = [&p] { return p.DeviceQueuedNanoseconds(); };
    auto sleep = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
    Pacer pacer(now_ns());
    pacer.wait(queued, now_ns, sleep);  // the port's thread also waits once before the first frame
    int slow_dsp_logs = 0, slow_frame_logs = 0;
    const int64_t thread_start = now_ns();
    uint64_t frames = 0;
    while (running.load()) {
        if (++frames % 12000 == 0) audren::LogAudioThreadCpu("native audio thread", thread_start, now_ns(), frames);
        const int64_t start = now_ns();
        send_commands();
        const int64_t generated = now_ns();
        int64_t dsp;
        {
            std::unique_lock<std::mutex> gate;
            if (shadow_update()) gate = std::unique_lock<std::mutex>(shadow_dsp_gate());
            dsp = ThreadAccess::render_sessions(p);
        }
        if (dsp > audren::Constants::AudioProcessorMaxUpdateTime)
            NXLOG_D("AudioRenderer", "DSP too slow (exceeded by %lldns)", static_cast<long long>(dsp - audren::Constants::AudioProcessorMaxUpdateTime));
        if (dsp > 15000000 && slow_dsp_logs < 40) {
            slow_dsp_logs++;
            NXLOG_W("AudioRenderer", "slow DSP frame: %.1f ms", static_cast<double>(dsp) / 1e6);
        }
        pacer.wait(queued, now_ns, sleep);
        const double generate_ms = static_cast<double>(generated - start) / 1e6;
        const double rest_ms = static_cast<double>(now_ns() - generated) / 1e6;  // waiting for the gate, rendering and pacing
        if ((generate_ms > 15.0 || rest_ms > 60.0) && slow_frame_logs < 40) {
            slow_frame_logs++;
            NXLOG_W("AudioRenderer", "slow frame: generating the commands took %.1f ms, rendering and waiting %.1f ms", generate_ms, rest_ms);
        }
    }
    audren::LogAudioThreadCpu("native audio thread", thread_start, now_ns(), frames);
}

}  // namespace nxrt::audio_native
