// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer: who runs the audio renderer's DSP commands each frame. ryujinx (default): the Ryujinx.Audio port, as before.
// native: our own DSP (bridge.h). shadow: both, compared command by command, with the port's output heard and a summary logged every
// 10 s of audio. The command list is built by the port's server unless [audio] generator = native (server_hook.h).
#pragma once
#include <cstdint>

namespace nxrt::audren {
class CommandList;
}

namespace nxrt::audio_native {

enum class DspMode { Ryujinx, Native, Shadow };

// Read once from [audio] renderer.
DspMode dsp_mode();

enum class GenMode;  // server_hook.h
// Tests only: use these modes instead of the settings from now on.
void set_modes_for_tests(DspMode dsp, GenMode gen);
enum class UpdMode;  // update_hook.h
void set_updater_mode_for_tests(UpdMode upd);

// Read once from [audio] fast_dsp (default false): use the faster DSP paths that give the same bits as the plain ones (voice data
// sources, Reverb3d, the delay effect's silent skip). For A/B; off by default.
bool fast_dsp();
// Tests only: use this instead of the setting from now on.
void set_fast_dsp_for_tests(bool);
// Tests only: use this instead of [audio] profile from now on (-1: the setting again).
void set_profile_seconds_for_tests(int64_t);

// Runs the frame's enabled commands in native or shadow mode (the caller runs them itself in ryujinx mode).
void run_frame(audren::CommandList& list, bool shadow);

// Runs a frame built by our generator ([audio] generator = native, see server_hook.h): its records, on our DSP.
void run_native_frame(audren::CommandList& list);

}  // namespace nxrt::audio_native
