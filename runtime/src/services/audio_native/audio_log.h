// SPDX-License-Identifier: GPL-3.0-or-later
// Log lines from the audio thread, written by a helper thread. The game log takes one process-wide lock for every line, and another thread
// can hold it for hundreds of milliseconds while the log file is written during a load (Dec 7 laptop runs on 4 cores: our audio thread sat
// 70-660 ms with no CPU time in a logging call at each load, together with every other thread that logged, and the sound card ran dry).
// The audio thread only formats its line and appends it to a small queue under the queue's own lock, held for a push or a swap; the helper
// thread hands the lines to the log. A line's timestamp is when the helper writes it, normally within a millisecond; a line written more
// than 5 ms late (the log was busy) ends with the time the audio thread posted it. Lines still queued when the process ends are lost
// (log_flush does not wait for this queue).
#pragma once
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/log.h"

namespace nxrt::audio_native {

class AudioLog {
  public:
    static AudioLog& get() {
        static AudioLog* log = new AudioLog();  // never destroyed: the helper thread may still run at exit
        return *log;
    }

    void post(LogLevel level, const char* tag, const char* site, std::string text) {
        const double at = log_uptime();  // lock-free: the line's own time, for the note below
        {
            std::lock_guard<std::mutex> hold(mu_);
            if (queue_.size() >= kMaxQueued) {  // the helper is stuck behind the log: drop rather than grow, and say so later
                dropped_++;
                return;
            }
            queue_.push_back(Item{level, tag, site, at, std::move(text)});
            if (!started_) {
                started_ = true;
                std::thread([this] { run(); }).detach();
            }
        }
        cv_.notify_one();
    }

  private:
    struct Item {
        LogLevel level;
        const char* tag;
        const char* site;
        double at;  // log_uptime() when the audio thread posted it
        std::string text;
    };
    static constexpr size_t kMaxQueued = 1024;

    void run() {
        log_set_thread_name("audio-log");
        std::vector<Item> batch;
        for (;;) {
            unsigned dropped = 0;
            {
                std::unique_lock<std::mutex> hold(mu_);
                cv_.wait(hold, [this] { return !queue_.empty() || dropped_ != 0; });
                batch.swap(queue_);
                dropped = dropped_;
                dropped_ = 0;
            }
            for (Item& it : batch) {
                // A line written more than 5 ms after it was posted (the log was busy, as at a load) says when it really happened.
                const double late = log_uptime() - it.at;
                if (late > 0.005) {
                    char note[96];
                    std::snprintf(note, sizeof note, " (posted at %.6f s, written %.0f ms late)", it.at, late * 1e3);
                    it.text += note;
                }
                log_text(it.level, it.tag, it.site, it.text.c_str());
            }
            if (dropped != 0) logf(LogLevel::Warn, "AudioRenderer", "audio log: %u lines from the audio thread were left out (the log was busy)", dropped);
            batch.clear();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Item> queue_;
    unsigned dropped_ = 0;
    bool started_ = false;
};

// NXLOG-style call for code that runs on the audio thread. `fmt` must be a string literal (it keys the log's repeat limit).
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
inline void audio_logf(LogLevel level, const char* tag, const char* fmt, ...) {
    if (!log_enabled(level)) return;
    char body[4096];  // as the game log's own buffer
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    AudioLog::get().post(level, tag, fmt, body);
}

// For audren::LogAudioThreadCpu's `emit`.
inline void audio_log_emit(LogLevel level, const char* tag, const char* site, const char* text) {
    if (log_enabled(level)) AudioLog::get().post(level, tag, site, text);
}

#define AN_LOG_W(tag, ...) ::nxrt::audio_native::audio_logf(::nxrt::LogLevel::Warn, tag, __VA_ARGS__)
#define AN_LOG_I(tag, ...) ::nxrt::audio_native::audio_logf(::nxrt::LogLevel::Info, tag, __VA_ARGS__)
#define AN_LOG_D(tag, ...) ::nxrt::audio_native::audio_logf(::nxrt::LogLevel::Debug, tag, __VA_ARGS__)

}  // namespace nxrt::audio_native
