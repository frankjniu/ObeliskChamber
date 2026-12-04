// SPDX-License-Identifier: GPL-3.0-or-later
// Live-object gauges of the Vulkan layer (leak monitor, see nxrt/gauge.h). Each counter is defined once, in vk_device.cpp, as a
// function-local static. Convention: ++ right after a successful create, -- at the matching destroy (only when the handle is non-null).
#pragma once
#include <volk.h>

#include <cstdint>

#include "nxrt/gauge.h"

namespace nxrt {

nxrt::GaugeCounter& vk_gauge_images();                  // vk.images            VkImage (Device::create_image / destroy_image)
nxrt::GaugeCounter& vk_gauge_image_bytes();            // vk.images.bytes      memory of those images (their VMA allocations)
nxrt::GaugeCounter& vk_gauge_image_views();             // vk.image_views       VkImageView (every owner)
nxrt::GaugeCounter& vk_gauge_buffers();                 // vk.buffers           VkBuffer (Device::create_buffer / destroy_buffer, pools)
nxrt::GaugeCounter& vk_gauge_buffer_bytes();           // vk.buffers.bytes     memory of the Device::create_buffer buffers in video memory (device-local)
nxrt::GaugeCounter& vk_gauge_samplers();                // vk.samplers          VkSampler
nxrt::GaugeCounter& vk_gauge_shader_modules();          // vk.shader_modules    VkShaderModule
nxrt::GaugeCounter& vk_gauge_pipelines();               // vk.pipelines         VkPipeline (graphics)
nxrt::GaugeCounter& vk_gauge_pipeline_layouts();        // vk.pipeline_layouts  VkPipelineLayout
nxrt::GaugeCounter& vk_gauge_descriptor_set_layouts();  // vk.descriptor_set_layouts
nxrt::GaugeCounter& vk_gauge_descriptor_pools();        // vk.descriptor_pools  VkDescriptorPool
nxrt::GaugeCounter& vk_gauge_descriptor_sets();         // vk.descriptor_sets   live sets (freed with their pool or a pool reset)
nxrt::GaugeCounter& vk_gauge_command_pools();           // vk.command_pools     VkCommandPool
nxrt::GaugeCounter& vk_gauge_command_buffers();         // vk.command_buffers   VkCommandBuffer (allocate / free / pool destroy)
nxrt::GaugeCounter& vk_gauge_fences();                  // vk.fences            VkFence
nxrt::GaugeCounter& vk_gauge_semaphores();              // vk.semaphores        VkSemaphore
nxrt::GaugeCounter& vk_gauge_query_pools();             // vk.query_pools       VkQueryPool
nxrt::GaugeCounter& vk_gauge_swapchains();              // vk.swapchains        VkSwapchainKHR
nxrt::GaugeCounter& vk_gauge_memory_allocs();           // vk.memory_allocs     all VkDeviceMemory, including VMA blocks and overlay
nxrt::GaugeCounter& vk_gauge_memory_bytes();            // vk.memory_bytes      bytes of those allocations

namespace gfx {
// Memory guard discount (vk_device.cpp). The heap whose usage the guard subtracts from the process commit: the largest device-local heap of a
// discrete GPU; on other GPUs only a device-local heap that no host-visible memory type uses. -1: subtract nothing.
int vk_guard_discount_heap(const VkPhysicalDeviceMemoryProperties& mp, VkPhysicalDeviceType type);
uint64_t vk_guard_gpu_bytes();   // what the guard subtracts now: 0 without a device, with an integrated GPU, or once the device is gone
// The heaps the video memory budget and use are summed over (bit i: heap i): the device-local heap `heap`, plus the largest shared heap on an
// integrated GPU whose device-local heap is a carveout under 1 GiB and smaller than that shared heap (fefw-recomp #304, metrist38).
uint32_t vk_video_budget_heap_mask(const VkPhysicalDeviceMemoryProperties& mp, VkPhysicalDeviceType type, uint32_t heap);
// True when the last device-local type the CPU cannot map is a protected one unless the device coherent types are counted: the case in
// which FSR 3 allocates in protected memory on a device without deviceCoherentMemory (vk_device.cpp).
bool vk_needs_device_coherent_memory(const VkPhysicalDeviceMemoryProperties& mp);
}  // namespace gfx

}  // namespace nxrt
