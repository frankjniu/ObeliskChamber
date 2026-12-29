// SPDX-License-Identifier: GPL-3.0-or-later
// A memory pool in the game's heap and submissions made as the replay makes them, for the tests of the pools' device-local copies.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>

#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"
#include "nxrt/memory.h"

namespace poolcopies {

using namespace nxrt;
using nvn::be::gpu::Frame;
namespace gpu = nvn::be::gpu;

constexpr uint64_t kPage = 4096, kBytes = 4 * kPage;

inline PFN_vkEndCommandBuffer g_end;
inline std::atomic<VkCommandBuffer> g_refuse{VK_NULL_HANDLE};   // no other one: the GPU transcoder's self-test at the start ends buffers on its own thread
inline VKAPI_ATTR VkResult VKAPI_CALL refusing_end(VkCommandBuffer cb) {
    const VkResult r = g_end(cb);      // so that validation knows it as ended
    VkCommandBuffer refuse = cb;
    return g_refuse.compare_exchange_strong(refuse, VK_NULL_HANDLE) ? VK_ERROR_OUT_OF_HOST_MEMORY : r;
}

// The queue refuses a submission with the last command buffer that a test names here, or with at least so many of them. Not for want of memory, which would get
// it a second try.
inline PFN_vkQueueSubmit2 g_submit;
inline std::atomic<uint32_t> g_refuse_from{0};
inline VKAPI_ATTR VkResult VKAPI_CALL refusing_submit(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    const uint32_t count = n ? s->commandBufferInfoCount : 0;
    VkCommandBuffer refuse = count ? s->pCommandBufferInfos[count - 1].commandBuffer : VK_NULL_HANDLE;
    if (refuse && g_refuse.compare_exchange_strong(refuse, VK_NULL_HANDLE)) return VK_ERROR_UNKNOWN;
    uint32_t from = g_refuse_from;
    if (from && count >= from && g_refuse_from.compare_exchange_strong(from, 0)) return VK_ERROR_UNKNOWN;
    return g_submit(q, n, s, f);
}

enum class How { Kept, Thrown, NotEnded, Refused };

struct Memory {
    nvnapp::App app;
    NVNmemoryPool pool{};
    gfx::Buffer out;
    uint8_t* base = nullptr;
    bool make(uint64_t size = 1ull << 20, const char* mirror_mb = "64") {
        config_set("nvn", "pool_mirror_mb", mirror_mb);      // on a card with little memory as well
        config_set("nvn", "mirror_new_per_present", "0");       // and on a PC with little: nothing is shown here, so there is no next picture
        config_set("nvn", "mirror_chunks_per_present", "0");
        // The writes to it are only seen in the game's own heap. That has a fixed address: before the device, whose driver could put something there.
        mem::shutdown();
        if (!mem::init() || !mem::heap_create(std::max<uint64_t>(64ull << 20, size)) || !mem::heap_commit(0, size)) return false;
        nvnapp::App::Opts o;
        o.width = o.height = 64;
        if (!app.init(o)) return false;
        base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
        std::memset(base, 0, size);
        return make_pool(size) && app.dev->create_buffer(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &out, "test") == VK_SUCCESS;
    }
    bool make_pool(uint64_t size) {
        NVNmemoryPoolBuilder b;
        app.api.nvnMemoryPoolBuilderSetDevice(&b, app.device.get());
        app.api.nvnMemoryPoolBuilderSetDefaults(&b);
        app.api.nvnMemoryPoolBuilderSetStorage(&b, base, size);
        app.api.nvnMemoryPoolBuilderSetFlags(&b, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
        return app.api.nvnMemoryPoolInitialize(&pool, &b);
    }
    void close(bool finalized = false) {
        app.finish();
        if (out) app.dev->destroy_buffer(out);
        if (!finalized) app.api.nvnMemoryPoolFinalize(&pool);
        const auto v = app.validation();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        app.shutdown();
        mem::shutdown();
    }
    // One submission as the replay makes it. Thrown: before the end of its recording, NotEnded: after it, Refused: by the queue.
    void submit(How how, const std::function<void(Frame&)>& record) {
        gpu::run_frame_sync([&](Frame& f) {
            gpu::mirror_begin_submit(f, true);
            record(f);
            if (how == How::Thrown) throw std::runtime_error("test");
            gpu::out_end_submit(f.cb, f.serial);
            if (how == How::NotEnded) {
                g_refuse = f.cb;                        // of its last part
                g_end = vkEndCommandBuffer;             // before the exchange: another thread may call it at once
                vkEndCommandBuffer = refusing_end;
            }
            if (how == How::Refused) {
                g_refuse = f.cb;
                g_submit = vkQueueSubmit2;
                vkQueueSubmit2 = refusing_submit;
            }
        });
        if (how == How::Refused) {
            CHECK(!g_refuse.load());
            vkQueueSubmit2 = g_submit;
        }
        if (how == How::NotEnded) {
            CHECK(!g_refuse.load());
            vkEndCommandBuffer = g_end;
        }
    }
    static void barrier(Frame& f) {
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(f.cb, &d);
    }
    // What a draw reads there; -1: not the same everywhere. from_copy: it reads it from the copy.
    int drawn(uint8_t* p, bool* from_copy = nullptr) {
        submit(How::Kept, [&](Frame& f) {
            const uint64_t at = reinterpret_cast<uint64_t>(p);
            const gpu::BufRef r = gpu::resolve_read(at, kBytes, gpu::kReadVertex);
            CHECK(r.ok);
            if (from_copy) *from_copy = r.buffer == gpu::mirror_span(at, kBytes).buf;
            barrier(f);
            const VkBufferCopy c = {r.offset, 0, kBytes};
            vkCmdCopyBuffer(f.cb, r.buffer, out.buffer, 1, &c);
        });
        app.dev->invalidate_buffer(out);
        return same(static_cast<const uint8_t*>(out.mapped));
    }
    static int same(const uint8_t* p) {
        return std::all_of(p, p + kBytes, [&](uint8_t v) { return v == p[0]; }) ? int{p[0]} : -1;
    }
    // A dispatch that writes the range in the copy, as the replay binds it.
    static void result(Frame& f, uint8_t* p, uint32_t v) {
        const uint64_t at = reinterpret_cast<uint64_t>(p);
        barrier(f);
        CHECK(gpu::out_servable(at, kBytes) || gpu::mirror_fill(f.cb, at, kBytes, nullptr));
        const gpu::MirrorSpan s = gpu::mirror_span(at, kBytes);
        REQUIRE(s.buf);
        gpu::note_gpu_write(at, kBytes, gpu::kWriteStorage);
        barrier(f);
        vkCmdFillBuffer(f.cb, s.buf, s.offset, kBytes, v * 0x01010101u);
        gpu::out_add(at, kBytes, s.buf, s.offset, gpu::resolve_buffer(at, kBytes));
    }
};

}  // namespace poolcopies
