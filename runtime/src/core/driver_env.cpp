// SPDX-License-Identifier: GPL-3.0-or-later
// Linux: the variables a graphics driver reads from the environment, set by nxrt::init before the process has threads (nxrt/driver_env.h).
#ifndef _WIN32
#include "nxrt/driver_env.h"

#include <cstdlib>
#include <mutex>
#include <string>

#include "nxrt/config.h"

namespace nxrt {

const DriverEnvironment& set_driver_environment() {
    static std::once_flag once;
    static DriverEnvironment set;
    std::call_once(once, [] {
        const int64_t gb = config_get_int("gfx", "nv_shader_cache_gb", 10);
        if (gb <= 0) return;
        const auto set_if_absent = [](const char* name, const std::string& value) {
            return !std::getenv(name) && setenv(name, value.c_str(), 0) == 0;   // a player's own value stays
        };
        set.nv_cache_size = set_if_absent("__GL_SHADER_DISK_CACHE_SIZE", std::to_string(static_cast<unsigned long long>(gb) << 30));
        set.nv_cache_keep = set_if_absent("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1");
    });
    return set;
}

}  // namespace nxrt
#endif
