// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] renderdoc: one-frame GPU captures through RenderDoc's in-application API (src/gfx/gpu_capture.cpp). Off by default; a developer
// aid, not for play. With it on, renderdoc.dll (from the developer's own RenderDoc install) is loaded before the Vulkan loader, so its
// layer sees every Vulkan call, and a capture is taken on request: the [gfx] renderdoc_key hotkey, or `@capture <name>` in a test script.
// Captures (.rdc) hold the game's textures, buffers and shaders: they are written to [gfx] renderdoc_dir on the PC and never belong in
// the repository. tools/gpu/rdc_report.py turns a capture into a pass-by-pass report.
#pragma once

#include <cstdint>
#include <string>

namespace nxrt::gpu_capture {

// Before the Vulkan loader is initialised (Device::init): loads renderdoc.dll when [gfx] renderdoc is on. Safe to call more than once.
void preinit();

// RenderDoc is loaded and its API answered (preinit found it).
bool active();

// Captures the next [gfx] renderdoc_frames presented frames to <renderdoc_dir>/<name>_frame<N>.rdc (RenderDoc adds the frame number).
// An empty name means "capture". False, with the reason, when RenderDoc is not active or the last capture is not written yet. Any thread.
bool trigger(const std::string& name, std::string* why_not);

// After vkEnumerateInstanceLayerProperties: whether RenderDoc's Vulkan layer (VK_LAYER_RENDERDOC_Capture) is there. Without it nothing
// would be captured (a portable RenderDoc with no registered layer): warns and turns captures off.
void layer_check(bool present);

// Frames in each capture ([gfx] renderdoc_frames).
uint32_t frames();

// Captures written so far (RenderDoc's count; 0 when not active), and the path of the newest one (empty when none).
uint32_t captures_written();
std::string last_capture_path();

}  // namespace nxrt::gpu_capture
