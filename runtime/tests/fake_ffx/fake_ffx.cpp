// SPDX-License-Identifier: GPL-3.0-or-later
// A stand-in for amd_fidelityfx_vk.dll in the tests: the functions of the FidelityFX API that the runtime calls, with nothing of AMD's behind them. Its
// swapchain is three images that are shown nowhere. It generates no picture, and counts at each present whether one was asked for (fake_ffx.h).
#include <windows.h>
#include <volk.h>

#include <cstring>

#include "../../third_party/amd_ffx_api_fg/ffx_api.h"
#include "../../third_party/amd_ffx_api_fg/ffx_api_types.h"
#include "../../third_party/amd_ffx_api_fg/ffx_framegeneration.h"
#include "../../third_party/amd_ffx_api_fg/vk/ffx_api_vk.h"
#include "fake_ffx.h"

namespace {

constexpr uint32_t kImages = 3;

struct Fake {
    FakeFfxState state;
    VolkDeviceTable vk = {};
    VkDevice device = VK_NULL_HANDLE;
    VkQueue acquire = VK_NULL_HANDLE;
    VkImage image[kImages] = {};
    VkDeviceMemory memory[kImages] = {};
    uint32_t next = 0;
    bool refuse = false;
    int swapchain_ctx = 0, generation_ctx = 0;
};
Fake g;

void drop_images() {
    for (uint32_t i = 0; i < kImages; ++i) {
        if (g.image[i]) g.vk.vkDestroyImage(g.device, g.image[i], nullptr);
        if (g.memory[i]) g.vk.vkFreeMemory(g.device, g.memory[i], nullptr);
        g.image[i] = VK_NULL_HANDLE;
        g.memory[i] = VK_NULL_HANDLE;
    }
}

VkResult create(VkDevice, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks*, VkSwapchainKHR* out, void*) {
    drop_images();
    for (uint32_t i = 0; i < kImages; ++i) {
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = ci->imageFormat;
        ii.extent = {ci->imageExtent.width, ci->imageExtent.height, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = ci->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT;
        VkResult r = g.vk.vkCreateImage(g.device, &ii, nullptr, &g.image[i]);
        if (r != VK_SUCCESS) return r;
        VkMemoryRequirements mr;
        g.vk.vkGetImageMemoryRequirements(g.device, g.image[i], &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        while (!(mr.memoryTypeBits >> ai.memoryTypeIndex & 1u)) ++ai.memoryTypeIndex;
        r = g.vk.vkAllocateMemory(g.device, &ai, nullptr, &g.memory[i]);
        if (r == VK_SUCCESS) r = g.vk.vkBindImageMemory(g.device, g.image[i], g.memory[i], 0);
        if (r != VK_SUCCESS) return r;
    }
    *out = reinterpret_cast<VkSwapchainKHR>(&g);
    return VK_SUCCESS;
}

void destroy(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*, void*) { drop_images(); }

VkResult VKAPI_CALL images(VkDevice, VkSwapchainKHR, uint32_t* n, VkImage* out) {
    if (out) std::memcpy(out, g.image, sizeof g.image);
    *n = kImages;
    return VK_SUCCESS;
}

VkResult VKAPI_CALL acquire(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore s, VkFence f, uint32_t* i) {
    *i = g.next++ % kImages;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.signalSemaphoreCount = s ? 1 : 0;
    si.pSignalSemaphores = &s;
    return g.vk.vkQueueSubmit(g.acquire, 1, &si, f);
}

VkResult VKAPI_CALL present(VkQueue q, const VkPresentInfoKHR* pi) {
    ++g.state.presents;
    if (g.state.on) {
        ++g.state.generated;
        if (g.state.prepared != g.state.frame) ++g.state.unprepared;
    }
    const VkPipelineStageFlags all[4] = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = pi->waitSemaphoreCount;
    si.pWaitSemaphores = pi->pWaitSemaphores;
    si.pWaitDstStageMask = all;
    return g.vk.vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
}

uint64_t presents(VkSwapchainKHR) { return g.state.presents + g.state.generated; }

}  // namespace

extern "C" {

__declspec(dllexport) const FakeFfxState* fake_ffx_state() { return &g.state; }
__declspec(dllexport) void fake_ffx_refuse(bool on) { g.refuse = on; }

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks*) {
    if (desc->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK) {
        const auto* d = reinterpret_cast<const ffxCreateContextDescFrameGenerationSwapChainVK*>(desc);
        const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        if (!loader) return FFX_API_RETURN_ERROR;
        vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(loader, "vkGetDeviceProcAddr")));
        g.device = d->device;
        g.acquire = d->imageAcquireQueue.queue;
        volkLoadDeviceTable(&g.vk, d->device);
        if (create(d->device, &d->createInfo, nullptr, d->swapchain, nullptr) != VK_SUCCESS) return FFX_API_RETURN_ERROR;
        *context = &g.swapchain_ctx;
        return FFX_API_RETURN_OK;
    }
    if (g.refuse) {
        ++g.state.refused;
        return FFX_API_RETURN_ERROR_MEMORY;
    }
    ++g.state.contexts;
    *context = &g.generation_ctx;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks*) {
    if (*context == &g.swapchain_ctx) drop_images();
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxConfigure(ffxContext*, const ffxConfigureDescHeader* desc) {
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION) {
        const auto* d = reinterpret_cast<const ffxConfigureDescFrameGeneration*>(desc);
        g.state.on = d->frameGenerationEnabled;
        g.state.hudless = d->HUDLessColor.resource != nullptr;
        g.state.frame = d->frameID;
    }
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxQuery(ffxContext*, ffxQueryDescHeader* desc) {
    if (desc->type != FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK) return FFX_API_RETURN_ERROR;
    auto* d = reinterpret_cast<ffxQueryDescSwapchainReplacementFunctionsVK*>(desc);
    d->pOutCreateSwapchainFFXAPI = &create;
    d->pOutDestroySwapchainFFXAPI = &destroy;
    d->pOutGetSwapchainImagesKHR = &images;
    d->pOutAcquireNextImageKHR = &acquire;
    d->pOutQueuePresentKHR = &present;
    d->pOutGetLastPresentCountFFXAPI = &presents;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxDispatch(ffxContext*, const ffxDispatchDescHeader* desc) {
    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE)
        g.state.prepared = reinterpret_cast<const ffxDispatchDescFrameGenerationPrepare*>(desc)->frameID;
    return FFX_API_RETURN_OK;
}

}  // extern "C"
