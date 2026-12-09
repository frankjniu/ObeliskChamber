// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] renderer: which audio renderer the game's audren sessions get. native (default): ours (session.h, manager.h): our own state,
// update reader, command generator and DSP. ryujinx: the Ryujinx.Audio port, as before this renderer (kept for one release as a
// fallback). shadow: both on the same updates, compared per update and per frame, with the port's output heard and an
// `audren: shadow:` summary logged every 10 s of audio (port_shadow.h).
//
// Also here: the DSP's clock (performance entries), [audio] fast_dsp and [audio] profile.
#pragma once
#include <cstdint>
#include <vector>

namespace nxrt::audio_native {

enum class RendererMode { Ryujinx, Native, Shadow };

// Read once from [audio] renderer.
RendererMode renderer_mode();

// Read once from [audio] fast_dsp (default true): use the faster DSP paths that give the same bits as the plain ones (voice data
// sources, Reverb3d, the delay effect's silent skip). false is the plain paths (an off switch).
bool fast_dsp();
// Tests only: use this instead of the setting from now on.
void set_fast_dsp_for_tests(bool);
// Tests only: use this instead of [audio] profile from now on (-1: the setting again).
void set_profile_seconds_for_tests(int64_t);

// The DSP's clock in nanoseconds (performance entries measure against it): the host's steady clock, or the tests' fake clock.
uint64_t dsp_now_ns();
// Tests only: a fake clock (nullptr: the real one again).
void set_dsp_clock_for_tests(uint64_t (*now)());

class NativeDsp;
struct FrameBuffers;
struct Record;
// Runs a frame our generator built on `dsp` ([audio] profile times it per command type). guest_copies: see NativeDsp::run_records.
void run_dsp_frame(NativeDsp& dsp, const FrameBuffers& list, const std::vector<Record>& records, bool guest_copies);

}  // namespace nxrt::audio_native
