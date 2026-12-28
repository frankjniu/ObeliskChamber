// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] mirror_unviewed: does this driver work with pages that the program watches? Those pages are read-only for the program while the GPU uses
// them, and they become so right after their import. A driver that takes the pages of an import only later, or looks them up again, refuses the
// work or loses the device. So before the first memory pool is imported the same is done here with a few pages outside the game's heap, on a
// Vulkan instance and device of its own: the game's have no part in it, and after one refused import NVIDIA's Linux driver may refuse every later
// allocation of the same instance. Its functions come from the system's Vulkan loader itself: volk's go through Streamline when DLSS is on, which
// would take this device for the game's, and volk's loaders for tables change a global of the game's. The work runs on a thread of its own with a
// time limit, after which it only ends the driver call it is in, and after a failure everything is left as it is, as cleaning up could hang too.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "nvn_gpu_internal.h"
#include "nxrt/os/dynlib.h"
#include "nxrt/os/os.h"

namespace nxrt::nvn::be::gpu {
namespace {
constexpr uint64_t kPage = 4096, kPages = 64, kBytes = kPages * kPage;
constexpr uint64_t kWaitNs = 5'000'000'000;      // for one submission; a driver that loses the device needs up to 10 s to say so
constexpr auto kLimit = std::chrono::seconds(20);

struct Work {
    // in
    uint8_t gpu[VK_UUID_SIZE] = {};
    uint32_t family = 0;
    uint64_t align = kPage;
    bool software = false;
    WatchTestFault fault = WatchTestFault::None;
    std::atomic<bool> late{false};      // the time is over and the game runs: nothing new begins. Looked at before every call that makes or submits something
    // out, under mu
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    const char* failed = nullptr;
};

#define NXRT_WT_INSTANCE(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) X(vkDestroyInstance)
#define NXRT_WT_DEVICE(X) X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) \
    X(vkWaitForFences) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkGetMemoryHostPointerPropertiesEXT) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdFillBuffer) X(vkCmdCopyBuffer) X(vkQueueSubmit) X(vkDestroyDevice)
#define NXRT_WT_FIELD(name) PFN_##name name = nullptr;
struct InstanceCalls { NXRT_WT_INSTANCE(NXRT_WT_FIELD) };
struct DeviceCalls { NXRT_WT_DEVICE(NXRT_WT_FIELD) };

constexpr const char* kLate = "the driver did not answer";

struct Test {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    InstanceCalls vi;
    DeviceCalls vk;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer imported = VK_NULL_HANDLE, back = VK_NULL_HANDLE;
    VkDeviceMemory imported_mem = VK_NULL_HANDLE, back_mem = VK_NULL_HANDLE;
    const uint32_t* seen = nullptr;      // what the GPU read
    void* reserved = nullptr;
    size_t reserved_bytes = 0;
    uint8_t* pages = nullptr;

    const char* begin(const Work& w) {
        reserved_bytes = static_cast<size_t>(kBytes + w.align);
        reserved = os::vm_reserve(0, reserved_bytes);
        if (!reserved || !os::vm_commit(reserved, reserved_bytes, os::Prot::RW)) return "no memory";
        pages = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(reserved) + w.align - 1) / w.align * w.align);

        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
#ifdef _WIN32
        os::DynLib* const loader = os::dynlib_open("vulkan-1.dll");
#else
        os::DynLib* loader = os::dynlib_open("libvulkan.so.1");
        if (!loader) loader = os::dynlib_open("libvulkan.so");
#endif
        const auto get = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(os::dynlib_symbol(loader, "vkGetInstanceProcAddr")) : nullptr;
        const auto create = get ? reinterpret_cast<PFN_vkCreateInstance>(get(VK_NULL_HANDLE, "vkCreateInstance")) : nullptr;
        if (!create || create(&ici, nullptr, &instance) != VK_SUCCESS) { instance = VK_NULL_HANDLE; return "no second Vulkan instance"; }
        bool all = true;
#define NXRT_WT_LOAD_I(name) all &= (vi.name = reinterpret_cast<PFN_##name>(get(instance, #name))) != nullptr;
        NXRT_WT_INSTANCE(NXRT_WT_LOAD_I)
        if (!all) return "a Vulkan function is missing";
        uint32_t n = 0;
        vi.vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> gpus(n);
        vi.vkEnumeratePhysicalDevices(instance, &n, gpus.data());
        gpus.resize(n);
        for (VkPhysicalDevice g : gpus) {
            VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
            vi.vkGetPhysicalDeviceProperties2(g, &p2);
            if (!physical && !std::memcmp(id.deviceUUID, w.gpu, VK_UUID_SIZE)) physical = g;
        }
        if (!physical) return "the GPU was not found again";

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueFamilyIndex = w.family;
        q.queueCount = 1;
        q.pQueuePriorities = &priority;
        const char* const ext = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
        VkDeviceCreateInfo d = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        d.queueCreateInfoCount = 1;
        d.pQueueCreateInfos = &q;
        d.enabledExtensionCount = 1;
        d.ppEnabledExtensionNames = &ext;
        if (w.late) return kLate;
        if (vi.vkCreateDevice(physical, &d, nullptr, &device) != VK_SUCCESS) { device = VK_NULL_HANDLE; return "no second device"; }
#define NXRT_WT_LOAD_D(name) all &= (vk.name = reinterpret_cast<PFN_##name>(vi.vkGetDeviceProcAddr(device, #name))) != nullptr;
        NXRT_WT_DEVICE(NXRT_WT_LOAD_D)
        if (!all) return "a Vulkan function is missing";
        if (w.late) return kLate;
        vk.vkGetDeviceQueue(device, w.family, 0, &queue);
        VkCommandPoolCreateInfo p = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        p.queueFamilyIndex = w.family;
        const VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vk.vkCreateCommandPool(device, &p, nullptr, &pool) != VK_SUCCESS || vk.vkCreateFence(device, &f, nullptr, &fence) != VK_SUCCESS) return "no memory";
        return make_back();
    }
    const char* make_back() {
        VkBufferCreateInfo b = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        b.size = kBytes;
        b.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vk.vkCreateBuffer(device, &b, nullptr, &back) != VK_SUCCESS) return "no memory";
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(device, back, &req);
        VkPhysicalDeviceMemoryProperties types{};
        vi.vkGetPhysicalDeviceMemoryProperties(physical, &types);
        constexpr VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkMemoryAllocateInfo a = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        a.allocationSize = req.size;
        a.memoryTypeIndex = UINT32_MAX;
        for (uint32_t i = 0; i < types.memoryTypeCount && a.memoryTypeIndex == UINT32_MAX; ++i)
            if (req.memoryTypeBits & (1u << i) && (types.memoryTypes[i].propertyFlags & want) == want) a.memoryTypeIndex = i;
        void* mapped = nullptr;
        if (a.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(device, &a, nullptr, &back_mem) != VK_SUCCESS ||
            vk.vkBindBufferMemory(device, back, back_mem, 0) != VK_SUCCESS || vk.vkMapMemory(device, back_mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
            return "no memory";
        seen = static_cast<const uint32_t*>(mapped);
        return nullptr;
    }
    bool watch(uint64_t p, bool on) { return os::vm_protect(pages + p * kPage, kPage, on ? os::Prot::R : os::Prot::RW); }
    // every other page
    bool watch_odd(bool on) {
        for (uint64_t p = 1; p < kPages; p += 2)
            if (!watch(p, on)) return false;
        return true;
    }
    // As import_range and ImportScope (nvn_gpu_pool.cpp, write_watch.cpp) do it: pages that were watched are writable while the driver takes the
    // memory, and watched again before the buffer is bound to it.
    const char* import_pages(const Work& w) {
        if (w.late) return kLate;
        if (!watch_odd(true) || !watch_odd(false)) return "the pages cannot be watched";
        VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        constexpr VkExternalMemoryHandleTypeFlagBits kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        if (vk.vkGetMemoryHostPointerPropertiesEXT(device, kind, pages, &hp) != VK_SUCCESS) return "the driver does not import the pages";
        VkExternalMemoryBufferCreateInfo e = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        e.handleTypes = kind;
        VkBufferCreateInfo b = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &e};
        b.size = kBytes;
        b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vk.vkCreateBuffer(device, &b, nullptr, &imported) != VK_SUCCESS) return "no memory";
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(device, imported, &req);
        const uint32_t types = hp.memoryTypeBits & req.memoryTypeBits;
        if (!types || req.size > kBytes) return "the driver does not import the pages";
        VkImportMemoryHostPointerInfoEXT i = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        i.handleType = kind;
        i.pHostPointer = pages;
        VkMemoryAllocateInfo a = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &i};
        a.allocationSize = kBytes;
        a.memoryTypeIndex = static_cast<uint32_t>(__builtin_ctz(types));
        if (vk.vkAllocateMemory(device, &a, nullptr, &imported_mem) != VK_SUCCESS) return "the driver does not import the pages";
        if (w.late) return kLate;
        if (!watch_odd(true)) return "the pages cannot be watched";
        if (vk.vkBindBufferMemory(device, imported, imported_mem, 0) != VK_SUCCESS) return "the driver does not take watched pages";
        return nullptr;
    }
    static void barrier(const DeviceCalls& vk, VkCommandBuffer cb, VkPipelineStageFlags from, VkAccessFlags wrote, VkPipelineStageFlags to, VkAccessFlags reads) {
        VkMemoryBarrier m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = wrote;
        m.dstAccessMask = reads;
        vk.vkCmdPipelineBarrier(cb, from, to, 0, 1, &m, 0, nullptr, 0, nullptr);
    }
    // One submission: the GPU writes `value` into the pages [first, first + count) (count 0: none) and then reads all of them.
    const char* submit(const Work& w, uint64_t first, uint64_t count, uint32_t value, WatchTestFault fault) {
        VkCommandBufferAllocateInfo c = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        c.commandPool = pool;
        c.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        c.commandBufferCount = 1;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkCommandBufferBeginInfo b = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk.vkAllocateCommandBuffers(device, &c, &cb) != VK_SUCCESS || vk.vkBeginCommandBuffer(cb, &b) != VK_SUCCESS) return "no memory";
        constexpr VkAccessFlags rw = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier(vk, cb, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, rw);
        if (count) {
            vk.vkCmdFillBuffer(cb, imported, first * kPage, count * kPage, value);
            barrier(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, rw);
        }
        const VkBufferCopy all = {0, 0, kBytes};
        vk.vkCmdCopyBuffer(cb, imported, back, 1, &all);
        barrier(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        if (vk.vkEndCommandBuffer(cb) != VK_SUCCESS) return "no memory";
        VkSubmitInfo s = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        s.commandBufferCount = 1;
        s.pCommandBuffers = &cb;
        if (w.late) return kLate;
        VkResult r = vk.vkQueueSubmit(queue, 1, &s, fence);
        if (r == VK_SUCCESS) r = vk.vkWaitForFences(device, 1, &fence, VK_TRUE, kWaitNs);
        if (r == VK_SUCCESS) r = vk.vkResetFences(device, 1, &fence);
        if (r == VK_SUCCESS && fault == WatchTestFault::Lost) return "the device was lost";      // made up
        if (r == VK_SUCCESS) return nullptr;
        return r == VK_TIMEOUT ? "the GPU did not finish" : "the device was lost";
    }
    static void fill(uint8_t* p, uint32_t v) {
        for (uint64_t i = 0; i < kPage / 4; ++i) std::memcpy(p + i * 4, &v, 4);
    }
    bool shows(const uint32_t* what, const std::vector<uint32_t>& want) const {
        for (uint64_t i = 0; i < kBytes / 4; ++i)
            if (what[i] != want[i / (kPage / 4)]) return false;
        return true;
    }
    const char* run(const Work& w) {
        if (const char* e = begin(w)) return e;
        std::vector<uint32_t> want(kPages);
        for (uint64_t p = 0; p < kPages; ++p) fill(pages + p * kPage, want[p] = 0x5a000000u + static_cast<uint32_t>(p));
        if (const char* e = import_pages(w)) return e;
        if (const char* e = submit(w, 0, 0, 0, w.fault)) return e;
        if (w.fault == WatchTestFault::Wrong) ++want[3];
        if (!shows(seen, want)) return "the GPU read something else";
        // the game writes a page and it is watched again; another stays as it is; the GPU writes one that is watched and one that is not
        if (!watch(1, false)) return "the pages cannot be watched";
        fill(pages + 1 * kPage, want[1] = 0x11111111u);
        if (!watch(1, true)) return "the pages cannot be watched";
        fill(pages + 2 * kPage, want[2] = 0x22222222u);
        want[5] = want[6] = 0x33333333u;
        // A software driver writes as the program does: into a watched page that is a fault, which in the game the write tracker answers.
        if (w.software && !watch(5, false)) return "the pages cannot be watched";
        for (int i = 0; i < 2; ++i) {
            if (const char* e = submit(w, 5, 2, 0x33333333u, WatchTestFault::None)) return e;
            if (!shows(seen, want)) return "the GPU did not see what the program wrote";
            if (!shows(reinterpret_cast<const uint32_t*>(pages), want)) return "the program did not see what the GPU wrote";
        }
        return nullptr;
    }
    void end() {
        if (device) {
            if (back_mem) vk.vkFreeMemory(device, back_mem, nullptr);
            if (imported) vk.vkDestroyBuffer(device, imported, nullptr);
            if (back) vk.vkDestroyBuffer(device, back, nullptr);
            if (imported_mem) vk.vkFreeMemory(device, imported_mem, nullptr);
            if (fence) vk.vkDestroyFence(device, fence, nullptr);
            if (pool) vk.vkDestroyCommandPool(device, pool, nullptr);
            vk.vkDestroyDevice(device, nullptr);
        }
        if (instance) vi.vkDestroyInstance(instance, nullptr);
        if (reserved) os::vm_release(reserved, reserved_bytes);
    }
};
}  // namespace

const char* watched_pages_fail(gfx::Device& dev, WatchTestFault fault) {
    if (!dev.features().external_memory_host) return "the driver does not import the pages";
    auto w = std::make_shared<Work>();
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(dev.physical(), &p2);
    std::memcpy(w->gpu, id.deviceUUID, VK_UUID_SIZE);
    w->family = dev.queue_family();
    w->align = std::max<uint64_t>(dev.limits_ext().min_imported_host_alignment, kPage);
    w->software = dev.properties().deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    w->fault = fault;
    std::thread([w] {
        Test* const t = new Test;
        const char* const failed = t->run(*w);
        if (!failed && !w->late) {
            t->end();
            delete t;
        }
        std::lock_guard<std::mutex> lk(w->mu);
        w->failed = failed;
        w->done = true;
        w->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lk(w->mu);
    if (w->cv.wait_for(lk, fault == WatchTestFault::Late ? std::chrono::seconds(0) : kLimit, [&] { return w->done; })) return w->failed;
    w->late = true;
    return kLate;
}
}  // namespace nxrt::nvn::be::gpu
