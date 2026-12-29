// SPDX-License-Identifier: GPL-3.0-or-later
// Frame generation when the queue refuses a submission for good: depth and motion, the picture before the UI or the present's own commands never ran, so no
// picture is generated from that frame, nor at the next one, whose motion starts at a picture that was never made. A submission that is taken at the second
// try changes nothing. With a stand-in for AMD's library (fake_ffx.h), which counts what it is asked for at each present.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../fake_ffx/fake_ffx.h"
#include "extras/framegen.h"
#include "extras/framegen_ffx.h"
#include "nvn_app.h"
#include "nvn_framegen.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"

NXTEST_GROUP(gfx_framegen_refused)

using namespace nxrt;
using nvn::be::gpu::Frame;
namespace gpu = nvn::be::gpu;

namespace nxrt::nvn::be::gpu {
uint64_t queue_submit(std::function<void(Frame&)> record, bool wait, bool gpu_done);
}

namespace {

constexpr uint32_t kSize = 64;

// The queue refuses the next submissions that have commands, so many of them.
PFN_vkQueueSubmit2 g_submit;
std::atomic<int> g_refuse{0};
VKAPI_ATTR VkResult VKAPI_CALL refusing_submit(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    if (n && s->commandBufferInfoCount && g_refuse.load() > 0) {
        --g_refuse;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return g_submit(q, n, s, f);
}

// What is refused in a frame: the submission with depth and motion, its first part, the one with the copy of the picture, or the present's.
enum class What { Nothing, Inputs, Part, Picture, Present };
const char* name(What w) {
    constexpr const char* names[] = {"nothing", "depth and motion", "a part with depth and motion", "the picture before the UI", "the present"};
    return names[static_cast<int>(w)];
}

void image_to_general(VkCommandBuffer cb, VkImage image) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    const VkClearColorValue zero = {};
    vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &b.subresourceRange);
}

void run(const char* batch) {
    config_set("nvn", "submit_batch", batch);
    nvnapp::App app;
    nvnapp::App::Opts o;
    o.width = o.height = kSize;
    o.shown = true;
    const bool made = app.init(o);
    config_set("nvn", "submit_batch", "auto");
    if (!made) std::printf("    %s\n", app.error.c_str());
    REQUIRE(made);
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(app.dev->physical(), &families, nullptr);
    std::vector<VkQueueFamilyProperties> family(families);
    vkGetPhysicalDeviceQueueFamilyProperties(app.dev->physical(), &families, family.data());
    if (family[app.dev->queue_family()].queueCount < 4) {
        nxtest::skip("FSR 3 frame generation needs four queues of one family");
        return;
    }
    const HMODULE dll = GetModuleHandleW(L"amd_fidelityfx_vk.dll");
    REQUIRE(dll);
    const auto state = reinterpret_cast<PfnFakeFfxState>(reinterpret_cast<void*>(GetProcAddress(dll, "fake_ffx_state")));
    const auto refuse_contexts = reinterpret_cast<PfnFakeFfxRefuse>(reinterpret_cast<void*>(GetProcAddress(dll, "fake_ffx_refuse")));
    REQUIRE(state && refuse_contexts);
    REQUIRE(extras::ffx_fg_owns_swapchain());
    const FakeFfxState& ffx = *state();

    gfx::Image guide[2];
    for (int i = 0; i < 2; ++i) {
        gfx::ImageDesc d;
        d.format = i ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_R32_SFLOAT;
        d.width = d.height = kSize;
        d.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        d.name = "test guide";
        REQUIRE(app.dev->create_image(d, &guide[i]) == VK_SUCCESS);
    }
    gpu::queue_submit([&](Frame& f) { for (auto& g : guide) image_to_general(f.cb, g.image); }, true, true);

    g_submit = std::exchange(vkQueueSubmit2, refusing_submit);
    const bool merged = std::string(batch) == "frame";
    bool generated = false, copied = false;
    int left = 0;
    const auto frame = [&](What what, int refusals) {
        const int idx = app.acquire();
        auto cb = app.make_cmdbuf();
        if (idx < 0 || !cb) return false;
        NVNtexture* obj = app.window_textures[static_cast<size_t>(idx)]->obj.get();
        const NVNtexture* to = obj;
        const float colour[4] = {0, 1, 0, 1};
        NVNcommandBuffer* c = cb->obj.get();
        app.api.nvnCommandBufferBeginRecording(c);
        app.api.nvnCommandBufferSetRenderTargets(c, 1, &to, nullptr, nullptr, nullptr);
        app.api.nvnCommandBufferSetScissor(c, 0, 0, kSize, kSize);
        app.api.nvnCommandBufferClearColor(c, 0, colour, NVN_CLEAR_COLOR_MASK_RGBA);
        app.end_and_submit(*cb);
        app.finish();
        const auto commands = [&](What mine, const std::function<void(Frame&)>& record) {
            if (what == mine) g_refuse = refusals;
            gpu::queue_submit(record, true, true);          // waited for: it goes on its own also where the rest goes with the present
            if (what == mine) left += g_refuse.exchange(0);
        };
        commands(what == What::Part ? What::Part : What::Inputs, [&](Frame& f) {
            gpu::fg_note_eval({kSize, kSize});
            extras::FramegenInputs in;
            in.depth = guide[0].image;
            in.motion = guide[1].image;
            in.size = {kSize, kSize};
            extras::framegen_inputs(app.dev.get(), f.cb, in);
            if (what == What::Part) gpu::split_submission(f);
        });
        commands(What::Picture, [&](Frame& f) {
            auto* t = nvn::be::host_of<nvn::be::Texture>(obj);
            copied = gpu::fg_hudless_candidate(t, true);
            if (copied) gpu::fg_hudless_capture(f, t);
        });
        const uint64_t before = ffx.generated, presents = ffx.presents;
        if (what == What::Present) {
            if (merged) gpu::queue_submit([](Frame&) {}, true, false);   // goes with it
            g_refuse = refusals;
        }
        app.api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), idx);
        app.finish();
        gpu::run_on_render_thread([] {});
        if (what == What::Present) left += g_refuse.exchange(0);
        generated = ffx.generated != before;
        return ffx.presents == presents + 1;
    };
    for (int i = 0; i < 4; ++i) {
        CHECK(frame(What::Nothing, 0));
        CHECK_EQ(generated, i > 0);
    }
    CHECK(copied);
    CHECK(ffx.hudless);
    for (const What what : {What::Inputs, What::Part, What::Picture, What::Present}) for (const int refusals : {1, 2}) {
        if (what == What::Part && merged) continue;       // never split there
        std::printf("    %s, %s refused %d times\n", merged ? "with the present" : "on their own", name(what), refusals);
        const bool taken = refusals == 1;
        const uint64_t contexts = ffx.contexts;
        left = 0;
        CHECK(frame(what, refusals));
        CHECK_EQ(left, 0);                                  // it did refuse
        CHECK_EQ(generated, taken);
        CHECK_EQ(ffx.on, taken);
        CHECK_EQ(ffx.hudless, taken);
        CHECK(frame(What::Nothing, 0));
        CHECK_EQ(generated, taken);                         // its motion starts at the refused one
        for (int i = 0; i < 3; ++i) {
            CHECK(frame(What::Nothing, 0));
            CHECK(generated);
            CHECK(ffx.hudless);
        }
        CHECK_EQ(ffx.contexts, contexts + (what == What::Present && !taken));   // what the library keeps was to be written by the present's commands
    }
    // The new context after a refused present cannot be made: not asked for again in each frame, but once the window's pictures are made anew, or later.
    for (const bool remade : {true, false}) {
        refuse_contexts(true);
        const uint64_t asked = ffx.refused;
        CHECK(frame(What::Present, 2));
        for (int i = 0; i < 20; ++i) {
            CHECK(frame(What::Nothing, 0));
            CHECK(!generated);
        }
        CHECK_EQ(ffx.refused, asked + 1);
        refuse_contexts(false);
        if (remade) gpu::run_on_render_thread([] { CHECK(gpu::renderer()->set_present_mode(gpu::renderer()->requested_present_mode())); });
        int frames = 20;
        while (!generated && frames < 400 && frame(What::Nothing, 0)) ++frames;
        CHECK(generated);
        CHECK(remade ? frames < 30 : frames > 250);
    }
    CHECK_EQ(ffx.unprepared, 0ull);
    gpu::run_on_render_thread([] { vkQueueSubmit2 = g_submit; });
    app.finish();
    app.dev->wait_idle();
    for (auto& g : guide) app.dev->destroy_image(g);
    const auto v = app.validation();
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    if (!merged) CHECK_EQ(v.errors, 0ull);   // of a frame that goes with the present the images keep layouts that they never got (batch_never_ran)
    // Frame generation's own pictures stay until the process ends, which the layers report as one error when the device goes.
    app.shutdown();
    CHECK(nxrt::gfx::errors_at_the_end.exchange(0) <= 1);
}

// Both settings are read once in a process, and stay for whatever runs in it later: each case has one of its own.
int with_the_stand_in(const char* batch) {
    config_set("dlss", "frame_gen", "fsr3");
    config_set("dlss", "frame_gen_dll", NXRT_FAKE_FFX_DIR);
    if (extras::framegen_mode() != 3) nxtest::skip("this PC is set to another frame generation");
    else if (!extras::ffx_fg_wanted()) CHECK_MSG(false, "the stand-in for AMD's library is not in " NXRT_FAKE_FFX_DIR);
    else run(batch);
    return nxtest::child_result();
}

}  // namespace

NXTEST_CHILD(gfx_framegen_refused_own) { return with_the_stand_in("1"); }
NXTEST_CHILD(gfx_framegen_refused_present) { return with_the_stand_in("frame"); }

NXTEST(submissions_of_their_own) { nxtest::in_child("gfx_framegen_refused_own"); }
NXTEST(with_the_present) { nxtest::in_child("gfx_framegen_refused_present"); }
