// SPDX-License-Identifier: GPL-3.0-or-later
// A submission whose commands are thrown away (an exception while it is recorded, a buffer that the driver does not end, or a queue that refuses it): what those commands were to
// bring into the device-local copies of the game's memory is not taken for current there (nvn_gpu_pool.cpp, pool_settle).
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nvn_pipeline.h"
#include "out_of_memory.h"
#include "pool_copies.h"
#include "video_alloc_stats.h"
#include "vk_gauges.h"

NXTEST_GROUP(gfx_nvn_dropped)

using namespace nxrt;
using nvn::be::gpu::Frame;
namespace gpu = nvn::be::gpu;
using poolcopies::g_refuse, poolcopies::g_refuse_from, poolcopies::g_submit, poolcopies::How, poolcopies::kBytes, poolcopies::kPage, poolcopies::refusing_submit;

namespace nxrt::nvn::be::gpu {
uint64_t queue_submit(std::function<void(Frame&)> record, bool wait, bool gpu_done);   // run_frame_sync without the wait for the GPU
}

namespace {

struct Memory : poolcopies::Memory {
    bool make(bool frame = false, uint64_t size = 1ull << 20) {                      // frame: as under Wine, submissions wait for the present or for a thread that needs them
        config_set("nvn", "submit_batch", frame ? "frame" : "1");
        config_set("gfx", "astc_gpu", "off");           // its test at the start makes buffers on another thread, and they are counted here
        return poolcopies::Memory::make(size, "256");
    }
    void close(bool finalized = false) {
        poolcopies::Memory::close(finalized);
        config_set("nvn", "submit_batch", "auto");
        config_set("gfx", "astc_gpu", "auto");
    }
};

}  // namespace

namespace {

void what_was_to_be_copied(bool frame) {
    Memory m;
    REQUIRE(m.make(frame));
    bool copy = false;
    uint8_t* p = m.base;
    std::memset(p, 0x11, kBytes);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), 0x11);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t v = 0x20;
    for (const How how : {How::Thrown, How::NotEnded, How::Refused}) {
        // the pages that draws wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        for (int i = 0; i < 2; ++i) CHECK_EQ(m.drawn(p), int{v});
        std::memset(p, ++v, kBytes);
        CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(!copy);
        m.submit(how, [](Frame&) {});
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(copy);                                    // and it is copied again
        // the pages that a dispatch wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) { CHECK(gpu::mirror_fill(f.cb, reinterpret_cast<uint64_t>(p), kBytes, nullptr)); });
        CHECK_EQ(m.drawn(p), int{v});
        // what was to be written into both
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) {
            const uint64_t at = reinterpret_cast<uint64_t>(p);
            const gpu::MirrorSpan s = gpu::mirror_span(at, kBytes);
            const gpu::BufRef r = gpu::resolve_buffer(at, kBytes);
            REQUIRE(s.buf && r.ok);
            gpu::note_gpu_write(at, kBytes, gpu::kWriteStorage);
            vkCmdFillBuffer(f.cb, s.buf, s.offset, kBytes, 0xeeeeeeee);
            vkCmdFillBuffer(f.cb, r.buffer, r.offset, kBytes, 0xeeeeeeee);
            gpu::mirror_span_written(at, kBytes);
        });
        CHECK_EQ(m.drawn(p), int{v});
    }
    m.close();
}

void results(bool frame) {
    Memory m;
    REQUIRE(m.make(frame));
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    // compute_out_fault_eager sends small results back at once after two reads by the CPU: each case has ranges of its own, and they are read last
    struct Seen { uint8_t* p; int want; };
    std::vector<Seen> seen;
    uint8_t* p = m.base;
    const auto check = [&](int want) {
        CHECK_EQ(m.drawn(p), want);
        seen.push_back({p, want});
    };
    for (const How how : {How::Thrown, How::NotEnded, How::Refused}) {
        // one that they were to make
        std::memset(p += kBytes, 0x31, kBytes);
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x31);
        // an earlier one that they were to copy back
        std::memset(p += kBytes, 0x32, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x33); });
        m.submit(how, [&](Frame& f) { CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0); });
        check(0x33);
        // an earlier one that they were to make anew
        std::memset(p += kBytes, 0x34, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x35); });
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x35);
        // copied back, then made anew
        std::memset(p += kBytes, 0x36, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x37); });
        m.submit(how, [&](Frame& f) {
            gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther);
            Memory::result(f, p, 0xee);
        });
        check(0x37);
        // made by a part that the GPU has already, then anew by the one that is dropped
        std::memset(p += kBytes, 0x38, kBytes);
        bool parts = false;
        m.submit(how, [&](Frame& f) {
            Memory::result(f, p, 0x39);
            parts = gpu::split_submission(f);
            Memory::result(f, p, 0xee);
        });
        check(parts ? 0x39 : 0x38);
        CHECK_EQ(parts, !frame);                        // a batch is not split
        // made by such a part and copied back by the one that is dropped, which then makes it anew or not
        for (const bool anew : {false, true}) {
            std::memset(p += kBytes, 0x3a, kBytes);
            m.submit(how, [&](Frame& f) {
                Memory::result(f, p, 0x3b);
                parts = gpu::split_submission(f);
                CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0);
                if (anew) Memory::result(f, p, 0xee);
            });
            check(parts ? 0x3b : 0x3a);
        }
    }
    for (const Seen& s : seen) CHECK_EQ(Memory::same(s.p), s.want);          // what the CPU reads
    m.close();
}

}  // namespace

NXTEST(what_a_dropped_submission_was_to_copy) { what_was_to_be_copied(false); }
NXTEST(results_of_a_dropped_submission) { results(false); }
NXTEST(what_a_dropped_submission_was_to_copy_in_a_batch) { what_was_to_be_copied(true); }
NXTEST(results_of_a_dropped_submission_in_a_batch) { results(true); }

// Several submissions that go to the GPU as one, by themselves or with the present, and the queue refuses them all.
NXTEST(a_batch_that_the_queue_refuses) {
    Memory m;
    REQUIRE(m.make(true));
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t* p = m.base;
    const auto next = [&](uint8_t v) {
        p += kBytes;
        std::memset(p, v, kBytes);
        return p;
    };
    struct Seen { uint8_t* p; int want; };
    std::vector<Seen> seen;
    for (const bool present : {false, true}) {
        const int shown = present ? m.app.acquire() : 0;
        CHECK(shown >= 0);
        m.app.finish();
        uint8_t *a = next(0x40), *b = next(0x42), *c = next(0x43), *d = next(0x44), *e = next(0x47);
        for (int i = 0; i < 2; ++i) CHECK_EQ(m.drawn(d), 0x44);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, a, 0x41); });
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, b, 0x46); });
        std::memset(d, 0x45, kBytes);                    // d waits to be copied again, by the first of those below that is refused
        CHECK_EQ(m.drawn(d), 0x45);
        const auto later = [&](const std::function<void(Frame&)>& record) {
            gpu::queue_submit([record](Frame& f) {
                gpu::mirror_begin_submit(f, true);
                record(f);
                gpu::out_end_submit(f.cb, f.serial);
            }, true, false);
        };
        later([&](Frame& f) { Memory::result(f, e, 0x48); });                                     // taken by the queue while the next one is recorded
        later([&](Frame& f) {
            Memory::result(f, e, 0xe4);
            gpu::submit_recorded();
            Memory::result(f, e, 0xe5);
        });
        later([&](Frame& f) { Memory::result(f, a, 0xe1); });                                     // made anew over one that the copy alone has
        later([&](Frame& f) { gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(a), kBytes, gpu::kOutOther); });    // and sent back
        later([&](Frame& f) { gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(b), kBytes, gpu::kOutOther); });    // that one itself sent back
        later([&](Frame& f) { Memory::result(f, b, 0xe2); });                                     // then made anew
        later([&](Frame& f) { Memory::result(f, c, 0xe3); });                                     // a first one
        g_submit = vkQueueSubmit2;
        g_refuse_from = 6;
        vkQueueSubmit2 = refusing_submit;
        if (present) m.app.api.nvnQueuePresentTexture(m.app.queue.get(), m.app.window.get(), shown);
        m.app.finish();
        CHECK_EQ(g_refuse_from.load(), 0u);
        vkQueueSubmit2 = g_submit;
        for (const Seen s : {Seen{a, 0x41}, Seen{b, 0x46}, Seen{c, 0x43}, Seen{d, 0x45}, Seen{e, 0x48}}) {
            CHECK_EQ(m.drawn(s.p), s.want);
            seen.push_back(s);
        }
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(d, &copy), 0x45);
        CHECK(copy);
        // refused while the next one is recorded, which is dropped then: results of before that were on their way back, one of them made anew in between
        uint8_t *q = next(0x49), *r = next(0x4b);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, q, 0x4a); });
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, r, 0x4c); });
        later([&](Frame& f) { gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(q), kBytes, gpu::kOutOther); });
        later([&](Frame& f) { Memory::result(f, r, 0xe6); });
        later([&](Frame& f) { gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(r), kBytes, gpu::kOutOther); });
        g_refuse_from = 3;
        vkQueueSubmit2 = refusing_submit;
        later([&](Frame& f) {
            Memory::result(f, q, 0xe7);
            Memory::result(f, r, 0xe8);
            gpu::submit_recorded();
        });
        m.app.finish();
        CHECK_EQ(g_refuse_from.load(), 0u);
        vkQueueSubmit2 = g_submit;
        for (const Seen s : {Seen{q, 0x4a}, Seen{r, 0x4c}}) {
            CHECK_EQ(m.drawn(s.p), s.want);
            seen.push_back(s);
        }
    }
    for (const Seen& s : seen) CHECK_EQ(Memory::same(s.p), s.want);
    m.close();
}

// A texture moves to new memory in a submission that the queue refuses: it is not taken as moved with its content.
NXTEST_CHILD(gfx_a_move_that_is_refused) {
    config_set("gfx", "defrag_test_moves", "1");
    config_set("nvn", "submit_batch", "1");
    nvnapp::App app;
    nvnapp::App::Opts o;
    o.width = o.height = 64;
    CHECK(app.init(o));
    constexpr int kSide = 128;                    // kBytes; no kind that can be drawn into, as those are never moved
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA_DXT5, kSide, kSide);
    auto cb = app.make_cmdbuf();
    nvnapp::App::Buf out = app.make_buffer(kBytes);
    CHECK(tex && cb && out.ptr);
    if (!tex || !cb || !out.ptr) return nxtest::child_result();
    std::memset(tex->memory(), 0x22, tex->size);
    const auto read = [&] {
        std::memset(out.ptr, 0xee, kBytes);
        const NVNcopyRegion all = {0, 0, 0, kSide, kSide, 1};
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        app.api.nvnCommandBufferCopyTextureToBuffer(cb->obj.get(), tex->obj.get(), nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
        app.end_and_submit(*cb);
        app.finish();
        return Memory::same(static_cast<const uint8_t*>(out.ptr));
    };
    CHECK_EQ(read(), 0x22);
    static PFN_vkCmdCopyImage copy;
    static int moves;
    g_submit = vkQueueSubmit2;
    gpu::run_on_render_thread([] {
        copy = std::exchange(vkCmdCopyImage, [](VkCommandBuffer c, VkImage a, VkImageLayout la, VkImage b, VkImageLayout lb, uint32_t n, const VkImageCopy* r) {
            ++moves;
            copy(c, a, la, b, lb, n, r);
        });
        vkQueueSubmit2 = refusing_submit;
    });
    auto* t = nvn::be::host_of<nvn::be::Texture>(tex->obj.get());
    for (const bool refused : {false, true}) {
        gpu::run_frame_sync([&](Frame& f) {
            gpu::pool_set(nvn::be::host_of<nvn::be::TexturePool>(app.tex_pool.get()), nvn::be::host_of<nvn::be::SamplerPool>(app.smp_pool.get()), f);
            gpu::tex_transition(t, f, gpu::tex_sampled_layout(t));
        });
        moves = 0;
        gpu::run_on_render_thread([] { gpu::counters().presents.fetch_add(1); });
        gpu::run_frame_sync([&](Frame& f) {
            if (refused) g_refuse = f.cb;
        });
        CHECK_EQ(moves, 1);
        CHECK(!g_refuse.load());
        CHECK_EQ(read(), 0x22);
    }
    gpu::run_on_render_thread([] {
        vkCmdCopyImage = copy;
        vkQueueSubmit2 = g_submit;
    });
    app.finish();
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
    return nxtest::child_result();
}
NXTEST(a_move_that_is_refused) { nxtest::in_child("gfx_a_move_that_is_refused"); }

// The CPU wants a result that only the copy has, and the queue refuses the submission that fetches it: once, or each time.
NXTEST(a_result_that_cannot_be_fetched) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    static PFN_vkQueueSubmit submit;
    static std::atomic<int> refuse;
    refuse = 0;
    gpu::run_on_render_thread([] {
        submit = std::exchange(vkQueueSubmit, [](VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) -> VkResult {
            return refuse > 0 && refuse-- > 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : submit(q, n, s, f);
        });
    });
    uint8_t* p = m.base;
    for (const int times : {1, 1000}) {
        p += 4 * kBytes;
        std::memset(p, 0x50, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x51); });
        const uint64_t at = reinterpret_cast<uint64_t>(p);
        refuse = times;
        gpu::cpu_will_read(at, kBytes);
        CHECK(refuse.exchange(0) < times);
        if (times > 1) {
            CHECK_EQ(m.drawn(p, &copy), 0x51);
            CHECK(copy);
            gpu::cpu_will_read(at, kBytes);
        }
        CHECK_EQ(Memory::same(p), 0x51);
        CHECK_EQ(m.drawn(p), 0x51);
    }
    // The CPU writes into the first page of one without asking: what it wrote is not replaced, whatever comes later.
    p += 4 * kBytes;
    m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x53); });
    refuse = 1000;
    std::memset(p, 0x54, kPage);
    CHECK(refuse.exchange(0) < 1000);
    gpu::cpu_will_read(reinterpret_cast<uint64_t>(p), kBytes);
    m.drawn(p);
    const uint8_t rest = *const_cast<volatile uint8_t*>(p + kPage);
    std::printf("    the rest of the result that was written to: 0x%02x\n", rest);
    CHECK(std::all_of(p, p + kPage, [](uint8_t v) { return v == 0x54; }));
    gpu::run_on_render_thread([] { vkQueueSubmit = submit; });
    m.close();
}

// The GPU, which does submissions only when a test lets it.
struct Gate {
    VkDevice dev;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t at = 0;                             // the submissions from now on wait for this
    static inline Gate* me = nullptr;
    PFN_vkQueueSubmit2 submit = nullptr;
    PFN_vkCmdCopyBuffer copy = nullptr;
    std::atomic<int> copies{0};
    explicit Gate(VkDevice d) : dev(d) {
        VkSemaphoreTypeCreateInfo t = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        t.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        const VkSemaphoreCreateInfo c = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &t};
        CHECK_EQ(vkCreateSemaphore(dev, &c, nullptr, &sem), VK_SUCCESS);
        me = this;
        submit = std::exchange(vkQueueSubmit2, [](VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) -> VkResult {
            if (!me->at || n != 1 || s->waitSemaphoreInfoCount) return me->submit(q, n, s, f);
            VkSemaphoreSubmitInfo w = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            w.semaphore = me->sem;
            w.value = me->at;
            w.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkSubmitInfo2 held = *s;
            held.waitSemaphoreInfoCount = 1;
            held.pWaitSemaphoreInfos = &w;
            return me->submit(q, n, &held, f);
        });
        copy = std::exchange(vkCmdCopyBuffer, [](VkCommandBuffer cb, VkBuffer a, VkBuffer b, uint32_t n, const VkBufferCopy* r) {
            ++me->copies;
            me->copy(cb, a, b, n, r);
        });
    }
    void open(uint64_t v) {
        VkSemaphoreSignalInfo s = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        s.semaphore = sem;
        s.value = v;
        CHECK_EQ(vkSignalSemaphore(dev, &s), VK_SUCCESS);
    }
    ~Gate() {
        vkQueueSubmit2 = submit;
        vkCmdCopyBuffer = copy;
        vkDestroySemaphore(dev, sem, nullptr);
    }
};

// Memory that the game gives up while the GPU is behind: the next submission still copies a page of it that a draw wanted, and what it copies from and to
// must stay until that one is done as well.
NXTEST(memory_given_up_while_a_page_is_wanted) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    {
        Gate gate(m.app.dev->device());
        nvnapp::App::Buf other = m.app.make_buffer(kPage);
        auto cb = m.app.make_cmdbuf();
        REQUIRE(cb);
        const auto submit = [&] {
            m.app.api.nvnCommandBufferBeginRecording(cb->obj.get());
            m.app.api.nvnCommandBufferClearBuffer(cb->obj.get(), other.address, kPage, 1);
            m.app.end_and_submit(*cb);
            gpu::run_on_render_thread([] {});    // it is recorded
            return gpu::last_serial();
        };
        gate.at = 1;
        const uint64_t before = submit();
        gpu::run_on_render_thread([&] { CHECK(gpu::resolve_read(reinterpret_cast<uint64_t>(m.base + 8 * kBytes), kBytes, gpu::kReadVertex).ok); });
        m.app.api.nvnMemoryPoolFinalize(&m.pool);
        gate.copies = 0;
        gate.at = 2;
        submit();
        CHECK(gate.copies > 0);                  // else there is nothing to see here
        gate.open(1);
        CHECK(gpu::wait_serial(before, 5'000'000'000ull));
        submit();                                // what `before` was the last to use goes now
        gate.at = 0;
        gate.open(2);
        m.app.finish();
    }
    m.close(true);
}

// The same without any memory to remember it for later: it goes at once. frame: with a submission recorded that waits for the present.
namespace {
void given_up_without_memory(bool frame) {
    Memory m;
    REQUIRE(m.make(frame));
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    {
        Gate gate(m.app.dev->device());
        const auto submit = [] {
            gpu::queue_submit([](Frame&) {}, true, false);
            return gpu::last_serial();
        };
        const int64_t before = vk_gauge_buffers().get();
        int refused = -1;
        gate.at = 1;
        const uint64_t last = submit();
        gpu::run_on_render_thread([] { gpu::submit_recorded(); });
        gpu::defer_destroy([] {                          // right before it, on the same thread
            nxrt::test::t_refused = 0;
            nxrt::test::t_too_much = 0;
        });
        m.app.api.nvnMemoryPoolFinalize(&m.pool);
        gpu::defer_destroy([&] {
            nxrt::test::t_too_much = SIZE_MAX;
            refused = nxrt::test::t_refused;
        });
        gate.at = 2;
        submit();                                        // from now on they wait for `last`
        CHECK_EQ(refused, -1);
        gate.open(1);
        CHECK(gpu::wait_serial(last, 5'000'000'000ull));
        gate.open(2);
        submit();
        gpu::run_on_render_thread([] { nxrt::test::t_too_much = SIZE_MAX; });
        CHECK_EQ(refused, 1);
        CHECK(vk_gauge_buffers().get() <= before - 2);   // the shared memory and its copy
        gate.at = 0;
        m.app.finish();
    }
    m.close(true);
}
}  // namespace
NXTEST(no_memory_to_give_up_memory_later) { given_up_without_memory(false); }
NXTEST(no_memory_to_give_up_memory_later_in_a_batch) { given_up_without_memory(true); }

// The GPU clears memory whose last compute result was only in the copy and goes back just before that: what is read afterwards is the cleared memory, while
// the submission that sends the result back is still under way and after it.
NXTEST(a_result_that_the_gpu_overwrites) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t* p = m.base + 4 * kBytes;
    const uint64_t at = reinterpret_cast<uint64_t>(p);
    const auto clear = [&](Frame& f, uint64_t bytes, uint32_t v) {      // as the replay does it
        CHECK(gpu::out_flush(f.cb, at, bytes, gpu::kOutBufferWrite) != 0);
        const gpu::BufRef r = gpu::resolve_buffer(at, bytes);
        REQUIRE(r.ok);
        vkCmdFillBuffer(f.cb, r.buffer, r.offset, bytes, v * 0x01010101u);
        CHECK(gpu::note_gpu_write(at, bytes, gpu::kWriteFill));         // what is bound has to be bound anew
        Memory::barrier(f);
    };
    m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x61); });
    CHECK_EQ(m.drawn(p, &copy), 0x61);
    CHECK(copy);
    m.submit(How::Kept, [&](Frame& f) {
        clear(f, kBytes, 0x62);
        VkBuffer b = VK_NULL_HANDLE;
        VkDeviceSize o = 0;
        CHECK(!gpu::out_exact(at, kBytes, &b, &o));                      // nor does a dispatch take the old result
        CHECK(!gpu::out_servable(at, kBytes));
        const gpu::BufRef r = gpu::resolve_read(at, kBytes, gpu::kReadVertex);
        const VkBufferCopy c = {r.offset, 0, kBytes};
        vkCmdCopyBuffer(f.cb, r.buffer, m.out.buffer, 1, &c);
    });
    m.app.dev->invalidate_buffer(m.out);
    CHECK_EQ(Memory::same(static_cast<const uint8_t*>(m.out.mapped)), 0x62);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), 0x62);
    CHECK(copy);                                                         // filled again
    // Only its first page: the other ones still hold the result in both places.
    m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x63); });
    m.submit(How::Kept, [&](Frame& f) {
        clear(f, kPage, 0x64);
        CHECK(!gpu::out_servable(at, kPage));
        CHECK(gpu::out_servable(at + kPage, kBytes - kPage));
    });
    m.submit(How::Kept, [&](Frame& f) {
        const gpu::BufRef r = gpu::resolve_read(at, kBytes, gpu::kReadVertex);
        const VkBufferCopy c = {r.offset, 0, kBytes};
        vkCmdCopyBuffer(f.cb, r.buffer, m.out.buffer, 1, &c);
    });
    m.app.dev->invalidate_buffer(m.out);
    const auto* seen = static_cast<const uint8_t*>(m.out.mapped);
    CHECK(std::all_of(seen, seen + kPage, [](uint8_t v) { return v == 0x64; }));
    CHECK(std::all_of(seen + kPage, seen + kBytes, [](uint8_t v) { return v == 0x63; }));
    // Thrown away with the clear: the result is held again.
    m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x65); });
    m.submit(How::Thrown, [&](Frame& f) { clear(f, kBytes, 0xee); });
    CHECK_EQ(m.drawn(p), 0x65);
    CHECK_EQ(Memory::same(p), 0x65);
    m.close();
}

// A block of memory in several parts, one of which the driver does not take over: that part works with a buffer of its own, and the pool's copy is given up.
// A result that only this copy has must reach everyone who reads it: in the submission in which that happens, and in the later ones.
NXTEST(a_result_when_another_part_of_the_memory_is_refused) {
    Memory m;
    constexpr uint64_t kPart = 64ull << 20;
    REQUIRE(m.make(false, 3 * kPart));
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t* p = m.base + 4 * kBytes;
    const uint64_t at = reinterpret_cast<uint64_t>(p), other = reinterpret_cast<uint64_t>(m.base) + 2 * kPart + kPart / 2;
    std::memset(p, 0x70, kBytes);
    m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x71); });
    static PFN_vkAllocateMemory real;
    static int refused;
    refused = 0;
    m.submit(How::Kept, [&](Frame& f) {
        CHECK(gpu::out_servable(at, kBytes));                            // so it is not sent back before the draw
        real = std::exchange(vkAllocateMemory, [](VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* o) -> VkResult {
            for (auto* s = static_cast<const VkBaseInStructure*>(i->pNext); s; s = s->pNext)
                if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) { ++refused; return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
            return real(d, i, a, o);
        });
        CHECK(gpu::resolve_read(other, kBytes, gpu::kReadVertex).ok);
        vkAllocateMemory = real;
        const gpu::BufRef r = gpu::resolve_read(at, kBytes, gpu::kReadVertex);
        Memory::barrier(f);
        const VkBufferCopy c = {r.offset, 0, kBytes};
        vkCmdCopyBuffer(f.cb, r.buffer, m.out.buffer, 1, &c);
    });
    CHECK_EQ(refused, 1);
    m.app.dev->invalidate_buffer(m.out);
    CHECK_EQ(Memory::same(static_cast<const uint8_t*>(m.out.mapped)), 0x71);
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(m.drawn(p, &copy), 0x71);
        CHECK(!copy);
    }
    m.submit(How::Kept, [&](Frame&) { CHECK(!gpu::out_servable(at, kBytes)); });
    CHECK_EQ(Memory::same(p), 0x71);
    m.close();
}

// The same, and the result is made in the refused part itself, by the submission that finds it refused.
NXTEST(a_result_in_a_part_of_the_memory_that_is_refused) {
    for (const bool cpu : {false, true}) {
        Memory m;
        constexpr uint64_t kPart = 64ull << 20;
        REQUIRE(m.make(false, 3 * kPart));
        bool copy = false;
        for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
        if (!copy) {
            nxtest::skip("this GPU has no copies of the game's memory");
            m.close();
            return;
        }
        uint8_t* p = m.base + 2 * kPart + kPart / 2;
        std::memset(p, 0x72, kBytes);
        static PFN_vkAllocateMemory real;
        static int refused;
        refused = 0;
        m.submit(How::Kept, [&](Frame& f) {
            real = std::exchange(vkAllocateMemory, [](VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* o) -> VkResult {
                for (auto* s = static_cast<const VkBaseInStructure*>(i->pNext); s; s = s->pNext)
                    if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) { ++refused; return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
                return real(d, i, a, o);
            });
            Memory::result(f, p, 0x73);
            vkAllocateMemory = real;
        });
        CHECK_EQ(refused, 1);
        if (!cpu) {
            m.submit(How::Kept, [](Frame&) {});                          // one that has nothing to do with it
            CHECK_EQ(m.drawn(p), 0x73);
        }
        CHECK_EQ(Memory::same(p), 0x73);
        m.close();
    }
}

// No memory for the housekeeping at a submission's start (textures that are made again, given up or moved): the submission is thrown away like one whose
// recording failed, and whoever waits for it goes on.
NXTEST(no_memory_before_the_commands_of_a_submission) {
    nvnapp::App app;
    nvnapp::App::Opts o;
    o.width = o.height = 64;
    REQUIRE(app.init(o));
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    auto cb = app.make_cmdbuf();
    REQUIRE(tex && cb);
    nvnapp::App::Buf out = app.make_buffer(kPage);
    const auto submit = [&](uint32_t v) {
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        app.api.nvnCommandBufferClearBuffer(cb->obj.get(), out.address, kPage, v);
        app.end_and_submit(*cb);
        gpu::run_on_render_thread([] {});
        return gpu::last_serial();
    };
    CHECK(gpu::wait_serial(submit(0x01010101), 5'000'000'000ull));
    CHECK_EQ(int{out.ptr[0]}, 1);
    static PFN_vkBeginCommandBuffer begin;
    static std::thread::id render;
    static bool planted;
    planted = false;
    gpu::run_on_render_thread([&] {
        render = std::this_thread::get_id();
        gpu::counters().textures_failed.fetch_add(1);          // so that it looks through the textures
        gpu::counters().presents.fetch_add(100000);            // and now
        begin = std::exchange(vkBeginCommandBuffer, [](VkCommandBuffer c, const VkCommandBufferBeginInfo* i) -> VkResult {
            const VkResult r = begin(c, i);
            if (!planted && std::this_thread::get_id() == render) planted = true, nxrt::test::t_until_no_memory = 0;
            return r;
        });
    });
    const uint64_t failed = submit(0x02020202);
    gpu::run_on_render_thread([&] {
        vkBeginCommandBuffer = begin;
        CHECK(planted && nxrt::test::t_until_no_memory < 0);
        nxrt::test::t_until_no_memory = -1;
        gpu::counters().textures_failed.fetch_sub(1);
    });
    CHECK(gpu::wait_serial(failed, 5'000'000'000ull));
    CHECK_EQ(int{out.ptr[0]}, 1);                              // nothing of it ran
    CHECK(gpu::wait_serial(submit(0x03030303), 5'000'000'000ull));
    CHECK_EQ(int{out.ptr[0]}, 3);
    app.finish();
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

// Textures are to be moved together and there is no memory for the list of them: nothing stays reserved for a move that nobody makes.
NXTEST(no_memory_for_the_list_of_moves) {
    config_set("gfx", "video_block_mb", "16");
    config_set("gfx", "kind_pools", "true");
    config_set("gfx", "defrag", "true");
    gfx::DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    auto dev = gfx::Device::create(dd, &err);
    for (const char* k : {"video_block_mb", "kind_pools", "defrag"}) config_set("gfx", k, "auto");
    REQUIRE(dev);
    REQUIRE(dev->defrag_enabled());
    std::vector<gfx::Image> images(48);
    for (gfx::Image& i : images) {
        gfx::ImageDesc d;
        d.width = 1024;
        d.height = 512;
        d.movable = true;
        d.name = "test";
        REQUIRE(dev->create_image(d, &i) == VK_SUCCESS);
    }
    std::vector<gfx::Image> kept;
    for (size_t i = 0; i < images.size(); ++i)
        if (i % 3) dev->destroy_image(images[i]);
        else kept.push_back(images[i]);
    int thrown = 0;
    std::vector<gfx::Device::DefragMove> moves;
    for (int at = 0; at < 100; ++at) {
        moves = {};
        nxrt::test::t_until_no_memory = at;
        bool none = false, more = false;
        try {
            more = dev->defrag_next_pass(64ull << 20, 0, &moves);
        } catch (const std::bad_alloc&) {
            none = true;
        }
        nxrt::test::t_until_no_memory = -1;
        if (!none) {
            CHECK(more && moves.size() > 1);
            break;
        }
        ++thrown;
        CHECK(moves.empty());
        dev->defrag_stop();                                    // from the first pool again
    }
    CHECK(thrown > 2);                                         // at the first of them and at later ones
    for (auto& mv : moves) mv.ignore = true;
    dev->defrag_end_pass(moves);
    dev->defrag_stop();
    // the one after a failed list, while no pass is open
    nxrt::test::t_until_no_memory = 2;
    bool none = false;
    try { dev->defrag_next_pass(64ull << 20, 0, &moves); } catch (const std::bad_alloc&) { none = true; }
    nxrt::test::t_until_no_memory = -1;
    CHECK(none);
    const int64_t before = vk_gauge_images().get();
    for (gfx::Image& i : kept) dev->destroy_image(i);
    CHECK_EQ(before - vk_gauge_images().get(), static_cast<int64_t>(kept.size()));      // none is kept back for a move
    dev->defrag_stop();
    CHECK_EQ(dev->memory_stats().allocations, 0u);
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

// No memory to share a part of the game's memory with the GPU, nor for a buffer in its place: what is drawn from it is missing. When there is memory again it
// comes back, after a pause that grows with every failure.
// no_type: it is refused because no kind of memory fits it. No buffer in its place, or one, but no memory for what goes with it.
namespace {
void shared_again(bool no_type) {
    Memory m;
    constexpr uint64_t kPart = 64ull << 20;
    REQUIRE(m.make(false, 3 * kPart));
    static PFN_vkAllocateMemory real;
    static PFN_vkGetMemoryHostPointerPropertiesEXT properties;
    static bool refuse, buffer, type;
    type = no_type;
    static std::atomic<int> asked;
    // Without other views of the heap (Linux) a pool is shared whole, when it is made and on another thread. It is made again then, while that is refused.
    const bool whole_pool = !mem::heap_has_section();
    const auto pass = [&](uint32_t presents) { gpu::run_on_render_thread([&] { gpu::counters().presents.fetch_add(presents); }); };
    const uint64_t base = reinterpret_cast<uint64_t>(m.base);
    // one part, and a range over two of them that no part holds
    int round = 0;
    const std::pair<uint64_t, uint64_t> ranges[] = {{base + 2 * kPart + kPart / 2, kBytes}, {base + kPart / 2, kPart}};
    gpu::run_on_render_thread([] {
        refuse = false;
        gfx::allocation_result_for_test = [](const char* name) {
            if (!std::strcmp(name, "nvn pool mirror (made ahead)")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;   // as large, and made on another thread at any time
            return refuse && !buffer && !std::strcmp(name, "pool import fallback") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;   // the buffer in its place
        };
    });
    CHECK_EQ(m.drawn(m.base), 0);                              // the first part is there
    for (const auto& [at, size] : ranges) {
        bool whole = false;
        const auto works = [&, at = at, size = size](bool from_here = true) {
            if (from_here) asked = 0;
            m.submit(How::Kept, [&](Frame&) {
                gpu::BufRef r;
                for (int i = 0; i < 2; ++i) r = gpu::resolve_buffer(at, size);
                whole = r.ok;
            });
            return whole;
        };
        if (whole_pool) {
            m.app.api.nvnMemoryPoolFinalize(&m.pool);
            m.app.finish();
        }
        refuse = true;
        buffer = round++ == 0;
        asked = 0;
        gpu::run_on_render_thread([&] {
            real = vkAllocateMemory;                           // before the exchange: another thread may call it at once
            properties = vkGetMemoryHostPointerPropertiesEXT;
            vkAllocateMemory = [](VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* o) -> VkResult {
                if (i->allocationSize < kPart) return real(d, i, a, o);
                ++asked;
                bool shared = false;                           // else for the buffer in its place
                for (auto* s = static_cast<const VkBaseInStructure*>(i->pNext); s; s = s->pNext) shared |= s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
                return refuse && shared ? VK_ERROR_OUT_OF_DEVICE_MEMORY : real(d, i, a, o);
            };
            vkGetMemoryHostPointerPropertiesEXT = [](VkDevice d, VkExternalMemoryHandleTypeFlagBits h, const void* p,
                                                     VkMemoryHostPointerPropertiesEXT* o) -> VkResult {
                const VkResult r = properties(d, h, p, o);
                if (type) ++asked;
                if (refuse && type) o->memoryTypeBits = 1u << 31;
                return r;
            };
            nxrt::test::t_too_much = kPart;
            nxrt::test::t_refused = 0;
        });
        const auto held = [&] {                                // not the number of buffers: small ones come and go on other threads
            gfx::VideoAllocStats s;
            m.app.dev->alloc_stats(&s);
            return s.video.alloc_bytes + s.other.alloc_bytes;
        };
        const uint64_t before = held();
        if (whole_pool) REQUIRE(m.make_pool(3 * kPart));
        CHECK(!works(!whole_pool));
        CHECK(asked > 0);
        CHECK(held() < before + kPart);
        CHECK(!works());
        CHECK_EQ(asked.load(), 0);                                    // not at once
        pass(60);
        CHECK(!works());
        CHECK(asked > 0);
        gpu::run_on_render_thread([] {
            CHECK_EQ(nxrt::test::t_refused, buffer ? 2 : 0);       // nothing is made ready for a buffer that is not there
            nxrt::test::t_too_much = SIZE_MAX;
        });
        refuse = false;
        pass(60);
        CHECK(!works());                                       // twice as long now
        CHECK_EQ(asked.load(), 0);
        pass(60);
        CHECK(works());
        CHECK(asked > 0);
        gpu::run_on_render_thread([] {
            vkAllocateMemory = real;
            vkGetMemoryHostPointerPropertiesEXT = properties;
        });
    }
    gpu::run_on_render_thread([] { gfx::allocation_result_for_test = nullptr; });
    auto* p = reinterpret_cast<uint8_t*>(ranges[0].first);
    std::memset(p, 0x77, kBytes);
    CHECK_EQ(m.drawn(p), 0x77);
    m.close();
}
}  // namespace
NXTEST(memory_that_could_not_be_shared_is_tried_again) { shared_again(false); }
NXTEST(memory_of_no_kind_that_could_be_shared_is_tried_again) { shared_again(true); }
