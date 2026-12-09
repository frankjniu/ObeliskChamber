// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] thread = native for the Ryujinx.Audio port ([audio] renderer = ryujinx): the port's sessions rendered on our audio thread
// (audio_thread.h) instead of the port's manager and DSP threads. Reads the port's processor slots and devices.
#pragma once
#include <chrono>
#include <cstdint>
#include <mutex>

#include "../audren/Dsp/AudioProcessor.h"
#include "audio_thread.h"

namespace nxrt::audio_native {

struct ThreadAccess {
    static bool has_dsp_thread(const audren::AudioProcessor& p) { return p._workerThread.joinable(); }  // tests

    // Renders the frame's command list of each session to its device and clears the slot. Returns the time it took.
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

}  // namespace nxrt::audio_native
