// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] census: a log of which renderer features the title uses, counted from the DSP command lists the renderer runs. Off by default.
// Written for the plan to replace this renderer with our own: it shows which commands, sample formats and resampler qualities the
// title's updates produce, so the replacement covers exactly those. Our own code (not part of the Ryujinx port).
#pragma once

namespace nxrt::audren {

class CommandList;

namespace census {

// True when [audio] census > 0 (read once).
bool Enabled();

// Counts the enabled commands of one processed command list; logs one summary line every [audio] census seconds of audio.
// Called on the DSP thread only, after the list ran.
void OnFrame(const CommandList& list);

}  // namespace census
}  // namespace nxrt::audren
