// SPDX-License-Identifier: GPL-3.0-or-later
// SDL counts its own audio references, but its subsystem calls must not overlap.
#pragma once
#include <mutex>
#include <SDL3/SDL.h>

namespace nxrt::audio {

class SdlAudio {
    inline static std::mutex mutex_;
    bool active_ = false;

public:
    SdlAudio() = default;
    SdlAudio(const SdlAudio&) = delete;
    SdlAudio& operator=(const SdlAudio&) = delete;
    ~SdlAudio() { release(); }

    bool active() const { return active_; }

    bool acquire() {
        if (!active_) {
            std::lock_guard lock(mutex_);
            active_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
        }
        return active_;
    }

    void release() {
        if (active_) {
            std::lock_guard lock(mutex_);
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            active_ = false;
        }
    }
};

}  // namespace nxrt::audio
