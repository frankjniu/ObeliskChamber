// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer: who runs the audio renderer's DSP commands each frame. ryujinx (default): the Ryujinx.Audio port, as before.
// native: our own DSP (bridge.h). shadow: both, compared command by command, with the port's output heard and a summary logged every
// 10 s of audio. The command list itself is still built by the port's server in all three.
#pragma once

namespace nxrt::audren {
class CommandList;
}

namespace nxrt::audio_native {

enum class DspMode { Ryujinx, Native, Shadow };

// Read once from [audio] renderer.
DspMode dsp_mode();

// Runs the frame's enabled commands in native or shadow mode (the caller runs them itself in ryujinx mode).
void run_frame(audren::CommandList& list, bool shadow);

}  // namespace nxrt::audio_native
