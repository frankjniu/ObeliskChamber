// SPDX-License-Identifier: GPL-3.0-or-later
// Our audio thread: runs each 5 ms audio frame on one thread: build every session's frame, render it to the session's device, then wait
// until the device needs the next frame. Our renderer (manager.h) always runs this way; the Ryujinx.Audio port ([audio] renderer =
// ryujinx) uses it with [audio] thread = native (port_thread.h), and otherwise does the same work on two threads that hand each frame
// back and forth (the manager thread signals the DSP thread and waits for it), so ours saves two thread wake-ups per frame.
//
// Pacing is the same as the port's (AudioProcessor::Wait in our tree): with a device that reports its queue, wait while it holds more
// than 40 ms of audio (giving up after 8 frames); without one, keep a host-clock schedule of one frame per 5 ms that may run at most 5
// frames ahead (then falls back to 3).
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
#include "../audren/Integration/ThreadBoost.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/log.h"
#include "audio_log.h"

namespace nxrt::audio_native {

enum class ThreadMode { Ryujinx, Native };
ThreadMode thread_mode();                        // [audio] thread, read once (dsp_switch.cpp); the port's renderer only
void set_thread_mode_for_tests(ThreadMode mode);  // tests only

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

// The audio thread's loop. send() builds and queues each active session's frame; render() renders them and returns the nanoseconds it
// took; queued() returns the devices' largest queue in ns (-1: no device has a clock). `name` goes in the log lines.
template <class Send, class Render, class Queued>
void run_audio_thread(const char* name, const std::atomic<bool>& running, Send&& send, Render&& render, Queued&& queued) {
    if (nxrt::config_get_int("prof", "sample_hz", 0) > 0) nxrt::diag_register_thread("audio-dsp", nullptr);  // as the port's DSP thread
    AN_LOG_I("AudioRenderer", "Starting audio renderer (one audio thread: %s)", name);
    auto sleep = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
    Pacer pacer(now_ns());
    pacer.wait(queued, now_ns, sleep);  // the port's thread also waits once before the first frame
    int slow_dsp_logs = 0, slow_frame_logs = 0;
    const int64_t thread_start = now_ns();
    uint64_t frames = 0;
    while (running.load()) {
        if (++frames % 12000 == 0) audren::LogAudioThreadCpu(name, thread_start, now_ns(), frames, &audio_log_emit);
        const int64_t start = now_ns(), cpu_start = audren::ThreadCpuNs();
        send();
        const int64_t generated = now_ns();
        const int64_t dsp = render();
        if (dsp > audren::Constants::AudioProcessorMaxUpdateTime)
            AN_LOG_D("AudioRenderer", "DSP too slow (exceeded by %lldns)", static_cast<long long>(dsp - audren::Constants::AudioProcessorMaxUpdateTime));
        if (dsp > 15000000 && slow_dsp_logs < 40) {
            slow_dsp_logs++;
            AN_LOG_W("AudioRenderer", "slow DSP frame: %.1f ms (thread on CPU %.1f ms of the frame so far)", static_cast<double>(dsp) / 1e6,
                    static_cast<double>(audren::ThreadCpuNs() - cpu_start) / 1e6);
        }
        pacer.wait(queued, now_ns, sleep);
        const double generate_ms = static_cast<double>(generated - start) / 1e6;
        const double rest_ms = static_cast<double>(now_ns() - generated) / 1e6;  // rendering and pacing
        if ((generate_ms > 15.0 || rest_ms > 60.0) && slow_frame_logs < 40) {
            slow_frame_logs++;
            AN_LOG_W("AudioRenderer", "slow frame: generating the commands took %.1f ms, rendering and waiting %.1f ms, thread on CPU %.1f ms", generate_ms,
                    rest_ms, static_cast<double>(audren::ThreadCpuNs() - cpu_start) / 1e6);
        }
    }
    audren::LogAudioThreadCpu(name, thread_start, now_ns(), frames, &audio_log_emit);
}

}  // namespace nxrt::audio_native
