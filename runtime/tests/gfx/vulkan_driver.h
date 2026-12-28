// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nxrt/gfx.h"

namespace gfxtest {

inline bool is_lavapipe(const nxrt::gfx::Device& dev) {
    VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(dev.physical(), &props);
    return driver.driverID == VK_DRIVER_ID_MESA_LLVMPIPE;
}

// Lavapipe's pipeline cache is a header without any pipelines. Mesa 25.2.8 gives back the whole room it is offered as the size, which is enough for the
// tests of our files. 26.2.4 gives 20 bytes, less than the 32 of the header that Vulkan asks for, and what is written then cannot be read again.
inline bool cache_keeps_nothing(const nxrt::gfx::Device& dev) {
    if (!is_lavapipe(dev)) return false;
    const VkPipelineCacheCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (vkCreatePipelineCache(dev.device(), &info, nullptr, &cache) != VK_SUCCESS) return false;
    unsigned char room[4096];
    size_t size = sizeof room;
    const VkResult r = vkGetPipelineCacheData(dev.device(), cache, &size, room);
    vkDestroyPipelineCache(dev.device(), cache, nullptr);
    return r == VK_SUCCESS && size < sizeof room;
}

}  // namespace gfxtest
