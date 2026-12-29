// SPDX-License-Identifier: GPL-3.0-or-later
// Linux: the variables a graphics driver reads from the environment. setenv must not run beside getenv: when it adds a variable, glibc moves
// the list of variables and frees the old one, and a thread that is in getenv at that moment (every config read calls it) goes on in freed
// memory. So nxrt::init sets them before it starts a thread (the game's original thread only waits by then, fefw_linux_run), and nothing of
// ours adds or removes a variable after that.
#pragma once

#ifndef _WIN32
namespace nxrt {

struct DriverEnvironment {
    bool nv_cache_size = false;   // __GL_SHADER_DISK_CACHE_SIZE was set here (not by the player)
    bool nv_cache_keep = false;   // __GL_SHADER_DISK_CACHE_SKIP_CLEANUP was set here
};

// [gfx] nv_shader_cache_gb (src/gfx/vk_layer_filter.cpp). Sets the variables at the first call, needs the ini loaded; later calls only tell
// what was set. The graphics device calls it too, for a program that makes one without nxrt::init.
const DriverEnvironment& set_driver_environment();

}  // namespace nxrt
#endif
