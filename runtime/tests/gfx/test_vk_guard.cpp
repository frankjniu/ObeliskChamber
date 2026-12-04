// SPDX-License-Identifier: GPL-3.0-or-later
// Memory guard discount of the Vulkan layer: which heap's usage is subtracted from the process commit (vk_gauges.h). No GPU needed.
#include <cstring>

#include "test_framework.h"
#include "vk_gauges.h"
NXTEST_GROUP(gfx_guard)

namespace {

constexpr VkDeviceSize kGiB = 1ull << 30;

void heap(VkPhysicalDeviceMemoryProperties& mp, uint32_t i, VkDeviceSize size, bool device_local) {
    mp.memoryHeaps[i].size = size;
    mp.memoryHeaps[i].flags = device_local ? VK_MEMORY_HEAP_DEVICE_LOCAL_BIT : 0;
    if (i + 1 > mp.memoryHeapCount) mp.memoryHeapCount = i + 1;
}
void mtype(VkPhysicalDeviceMemoryProperties& mp, uint32_t i, uint32_t heap_index, VkMemoryPropertyFlags f) {
    mp.memoryTypes[i].heapIndex = heap_index;
    mp.memoryTypes[i].propertyFlags = f;
    if (i + 1 > mp.memoryTypeCount) mp.memoryTypeCount = i + 1;
}

}  // namespace

NXTEST(guard_discrete_gpu_discounts_the_largest_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, false);   // system RAM
    heap(mp, 1, 8 * kGiB, true);     // VRAM
    heap(mp, 2, 256ull << 20, true); // the host-visible VRAM window (small)
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    mtype(mp, 1, 1, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    mtype(mp, 2, 2, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), 1);
}

NXTEST(guard_integrated_gpu_discounts_nothing) {
    // the one device-local heap is system RAM: every type on it is host-visible
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, true);
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), -1);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_CPU), -1);
}

NXTEST(guard_non_discrete_gpu_with_a_private_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, true);
    heap(mp, 1, 2 * kGiB, true);
    mtype(mp, 0, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    mtype(mp, 1, 1, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), 1);
}

// fefw-recomp #304 (metrist38): an integrated GPU's small carveout is counted with its shared heap; nothing else changes.
NXTEST(budget_heaps_small_carveout_on_integrated_gpu) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 512ull << 20, true);   // BIOS carveout
    heap(mp, 1, 14 * kGiB, false);     // shared system RAM
    CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0), 0x3u);
    CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0), 0x1u);
}

NXTEST(budget_heaps_one_heap_otherwise) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, false);
    heap(mp, 1, 8 * kGiB, true);
    CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 1), 0x2u);
    VkPhysicalDeviceMemoryProperties ig{};   // an integrated GPU with a large device-local heap (as the Steam Deck reports)
    heap(ig, 0, 8 * kGiB, true);
    heap(ig, 1, 8 * kGiB, false);
    CHECK_EQ(nxrt::gfx::vk_video_budget_heap_mask(ig, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0), 0x1u);
}

NXTEST(guard_no_device_local_heap) {
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 16 * kGiB, false);
    CHECK_EQ(nxrt::gfx::vk_guard_discount_heap(mp, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), -1);
}

NXTEST(guard_device_coherent_memory_only_where_a_protected_type_is_last) {
    constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags kProtected = kLocal | VK_MEMORY_PROPERTY_PROTECTED_BIT;
    constexpr VkMemoryPropertyFlags kCoherent = kLocal | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // RADV PHOENIX (Ryzen Z1 Extreme): plain, protected, then coherent, with a host-visible coherent type after those
    VkPhysicalDeviceMemoryProperties mp{};
    heap(mp, 0, 10 * kGiB, true);
    mtype(mp, 0, 0, kLocal);
    mtype(mp, 1, 0, kProtected);
    mtype(mp, 2, 0, kCoherent);
    mtype(mp, 3, 0, kCoherent | kVisible);
    CHECK(nxrt::gfx::vk_needs_device_coherent_memory(mp));
    // no protected type: the last one is plain memory already, and the feature would move FSR to uncached memory
    mtype(mp, 1, 0, kLocal);
    CHECK(!nxrt::gfx::vk_needs_device_coherent_memory(mp));
    // a protected type and no coherent one to follow it: the feature would change nothing
    mtype(mp, 1, 0, kProtected);
    mp.memoryTypeCount = 2;
    CHECK(!nxrt::gfx::vk_needs_device_coherent_memory(mp));
}

NXTEST(guard_gpu_bytes_is_zero_without_an_allocator) {
    CHECK_EQ(nxrt::gfx::vk_guard_gpu_bytes(), 0ull);   // no device in this group: the null allocator reads as 0
}
