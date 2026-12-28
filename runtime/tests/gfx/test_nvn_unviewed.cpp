// SPDX-License-Identifier: GPL-3.0-or-later
// Device-local copies of pools that are imported at their own address ([nvn] mirror_unviewed; nvn_gpu_pool.cpp): the heap is private memory, as on
// Linux and under Wine, so the pages the copies watch are the imported ones themselves.
// The cases with the setting on are for Linux builds, whose tests run on a software driver: they show that the picture and the bookkeeping are right,
// and prove nothing about what a real driver does with watched pages. That is what the self-test at the start is for.
#include <cstring>
#include <vector>

#include "nxrt/write_watch.h"
#include "pool_copies.h"

NXTEST_GROUP(gfx_nvn_unviewed)

using namespace poolcopies;
namespace ww = nxrt::mem::ww;

namespace {

struct Settings {
    Settings(const char* unviewed, const char* section = "0", const char* stretches = "0", const char* hold = "true") {
        config_set("memory", "heap_section", section);
        config_set("nvn", "mirror_unviewed", unviewed);
        config_set("nvn", "mirror_max_stretches", stretches);
        config_set("nvn", "compute_out_hold", hold);
    }
    ~Settings() {
        config_set("memory", "heap_section", "auto");
        config_set("nvn", "mirror_unviewed", "off");
        config_set("nvn", "mirror_max_stretches", "0");
        config_set("nvn", "compute_out_hold", "true");
    }
};

// False: the setting is not used with this driver (AMD and Intel, or a card that fails the test at the start). A software driver must pass it.
bool used(Memory& m) {
    if (gpu::mirror_unviewed()) return true;
    CHECK(os::host_kind() != os::Host::Windows);
    CHECK(m.app.dev->properties().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU);
    nxtest::skip("[nvn] mirror_unviewed is not used with this driver; the log says why");
    m.close();
    return false;
}

uint64_t at(const uint8_t* p) { return reinterpret_cast<uint64_t>(p); }

}  // namespace

NXTEST(the_setting_is_only_for_some_drivers) {
    using os::Host;
    constexpr auto card = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    const auto tried = [](Host h, VkDriverId id, VkPhysicalDeviceType type) { return gpu::mirror_unviewed_refused(h, id, type) == nullptr; };
    for (const Host h : {Host::Linux, Host::Wine}) {
        CHECK(tried(h, VK_DRIVER_ID_NVIDIA_PROPRIETARY, card));
        CHECK(tried(h, VK_DRIVER_ID_MESA_LLVMPIPE, VK_PHYSICAL_DEVICE_TYPE_CPU));
        for (const VkDriverId id : {VK_DRIVER_ID_MESA_RADV, VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_DRIVER_ID_MESA_NVK})
            CHECK(!tried(h, id, card));
    }
    CHECK(!tried(Host::Windows, VK_DRIVER_ID_NVIDIA_PROPRIETARY, card));
    CHECK(!tried(Host::Windows, VK_DRIVER_ID_MESA_LLVMPIPE, VK_PHYSICAL_DEVICE_TYPE_CPU));
}

#ifndef _WIN32
// The test at the start decides whether the setting is used. The game goes on either way.
NXTEST(the_test_of_watched_pages_decides) {
    using Fault = gpu::WatchTestFault;
    for (const Fault fault : {Fault::None, Fault::Wrong, Fault::Lost, Fault::Late, Fault::None}) {
        const Settings settings("on");
        gpu::watch_fault_for_test(fault);
        Memory m;
        const bool made = m.make();
        gpu::watch_fault_for_test(Fault::None);
        REQUIRE(made);
        if (fault == Fault::None && !used(m)) return;
        CHECK_EQ(gpu::mirror_unviewed(), fault == Fault::None);
        const char* const again = gpu::watched_pages_fail(*m.app.dev, fault);      // also beside a device at work
        CHECK_EQ(again == nullptr, fault == Fault::None);
        if (again) std::printf("      %s\n", again);
        bool copy = false;
        std::memset(m.base, 0x19, kBytes);
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(m.base, &copy), 0x19);
        CHECK_EQ(copy, fault == Fault::None);
        m.close();
    }
}
#endif

NXTEST(off_they_have_no_copies) {
    const Settings settings("off");
    Memory m;
    REQUIRE(m.make());
    CHECK(!mem::heap_has_section());
    CHECK(!gpu::mirror_unviewed());
    bool copy = false;
    for (const int v : {0x11, 0x12, 0x13}) {
        std::memset(m.base, v, kBytes);
        for (int i = 0; i < 3; ++i) {
            CHECK_EQ(m.drawn(m.base, &copy), v);
            CHECK(!copy);
        }
    }
    CHECK(!ww::any_held(at(m.base), at(m.base) + (1 << 20)));      // no page is watched for them
    m.close();
}

#ifndef _WIN32
NXTEST(on_they_have_copies_that_follow_every_write) {
    const Settings settings("on");
    Memory m;
    REQUIRE(m.make());
    if (!used(m)) return;
    bool copy = false;
    uint8_t* p = m.base;
    std::memset(p, 0x21, kBytes);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), 0x21);
    CHECK(copy);
    CHECK(ww::any_held(at(p), at(p) + kBytes));
    // the CPU writes it
    std::memset(p, 0x22, kBytes);
    CHECK_EQ(m.drawn(p, &copy), 0x22);
    CHECK(!copy);
    // a dispatch writes it, several times: what it made is in the pool at the end of the submission, and never held in the copy alone
    const uint64_t guards = ww::guard_faults();
    for (const int v : {0x31, 0x32, 0x33, 0x34}) {
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p + kBytes, static_cast<uint32_t>(v)); });
        CHECK(!gpu::out_holds(at(p + kBytes), kBytes));
        CHECK(!ww::any_guarded(at(m.base), at(m.base) + (1 << 20)));
        CHECK_EQ(Memory::same(p + kBytes), v);
        CHECK_EQ(m.drawn(p + kBytes), v);
    }
    CHECK_EQ(ww::guard_faults(), guards);
    // and the CPU after it
    std::memset(p + kBytes, 0x41, kBytes);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p + kBytes), 0x41);
    m.close();
}
#endif

// [nvn] compute_out_hold = false does the same to a pool with private views, for a fair comparison.
NXTEST(results_need_not_be_held) {
    for (const bool hold : {true, false}) {
        const Settings settings("off", "auto", "0", hold ? "true" : "false");
        Memory m;
        REQUIRE(m.make());
        bool copy = false;
        for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
        if (!copy || !mem::heap_has_section()) {
            nxtest::skip("no pool copies through private views here");
            m.close();
            return;
        }
        uint8_t* const p = m.base + kBytes;
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x51); });
        CHECK_EQ(gpu::out_holds(at(p), kBytes), hold);
        CHECK_EQ(m.drawn(p), 0x51);
        CHECK_EQ(Memory::same(p), 0x51);
        m.close();
    }
}

// On real Windows an import leaves watched pages alone, elsewhere they are writable while the driver takes them. A driver that looks them up again
// must find them writable later too, so with it they are not watched any more. With another one they are watched again right after the import, which
// a real card under Windows may answer with a lost device: a Windows build tries that import with no driver.
struct Import {
    const char *unviewed, *looked_up;
    int wine = -1;
    bool on() const { return !std::strcmp(unviewed, "on"); }
};
#ifdef _WIN32
constexpr Import kImports[] = {{"off", "true", 1}};
#else
constexpr Import kImports[] = {{"on", ""}, {"off", ""}, {"off", "true"}};
#endif
struct LookedUp {
    explicit LookedUp(const Import& how) {
        config_set("diag", "import_pages_looked_up", how.looked_up);
        gpu::pool_wine_for_test(how.wine);
    }
    ~LookedUp() {
        config_set("diag", "import_pages_looked_up", "");
        gpu::pool_wine_for_test(-1);
    }
};

// A texture's pages are watched before the pool they lie in is imported: the driver must be able to pin them, and the watch must go on.
NXTEST(a_pool_is_imported_while_pages_of_it_are_watched) {
    for (const Import& how : kImports) {
        const Settings settings(how.unviewed);
        const LookedUp looked_up(how);
        Memory m;
        REQUIRE(m.make());
        if (how.on() && !used(m)) continue;
        std::memset(m.base, 0x61, kBytes);
        ww::Region* const textures = ww::region_create(mem::kHeapBase, 1 << 20, "test textures");
        REQUIRE(textures != nullptr);
        REQUIRE(ww::arm(textures, 1, 2));
        const uint64_t imports = gpu::pool_imports();
        CHECK_EQ(m.drawn(m.base), 0x61);
        CHECK_EQ(gpu::pool_imports(), imports + 1);
        CHECK(!gpu::pool_copy_pending());
        const bool watched = gpu::pool_watch(textures, 100, 1) == gpu::Watch::Armed;      // as this driver allows it
        CHECK(!watched || !*how.looked_up);
        CHECK(watched || !how.on());
        CHECK_EQ(ww::all_armed(textures, 1, 2), watched);
        CHECK_EQ(ww::any_held(at(m.base), at(m.base) + (1 << 20)), watched);
        std::vector<uint64_t> written;
        ww::take_written(textures, written);
        CHECK(written.empty());                  // nobody wrote them
        std::memset(m.base, 0x62, kBytes);
        ww::take_written(textures, written);
        CHECK_EQ(written.size(), size_t(watched ? 2 : 0));
        CHECK_EQ(m.drawn(m.base), 0x62);         // the GPU sees it in the same memory
        ww::region_destroy(textures);
        m.close();
    }
}

#ifdef _WIN32
// Under Wine watched pages are writable for an import with every driver. Only the decision: no page is watched and no pool imported here.
NXTEST(under_wine_an_import_opens_watched_pages) {
    for (const char* looked_up : {"true", "false"}) {
        const Settings settings("off");
        const LookedUp answers({"off", looked_up, 1});
        Memory m;
        REQUIRE(m.make());
        CHECK(gpu::imports_open_pages());
        CHECK(!gpu::mirror_unviewed());
        m.close();
    }
}

// On Windows they are left alone whatever the driver is taken for. The last round is the program as it is, with nothing made up.
NXTEST(on_windows_an_import_leaves_watched_pages_alone) {
    for (const Import& how : {Import{"off", "true", 0}, Import{"off", "false", 0}, Import{"off", ""}}) {
        if (how.wine < 0 && os::host_kind() != os::Host::Windows) continue;
        const Settings settings(how.unviewed);
        const LookedUp looked_up(how);
        Memory m;
        REQUIRE(m.make());
        CHECK(!gpu::imports_open_pages());
        ww::Region* const textures = ww::region_create(mem::kHeapBase, 1 << 20, "test textures");
        REQUIRE(textures != nullptr);
        REQUIRE(ww::arm(textures, 1, 2));
        const uint64_t imports = gpu::pool_imports();
        CHECK_EQ(m.drawn(m.base), 0);
        std::printf("      %s\n", gpu::pool_imports() > imports ? "imported" : "refused: a copy buffer takes the pool's place");      // the driver's choice
        CHECK(ww::all_armed(textures, 1, 2));
        std::vector<uint64_t> written;
        ww::take_written(textures, written);
        CHECK(written.empty());
        ww::region_destroy(textures);
        m.close();
    }
}
#endif

// The GPU drew into a watched texture, and then its pool is imported: the texture keeps the picture, and a write of the game replaces it.
NXTEST(a_texture_keeps_its_picture_when_its_pool_is_imported) {
    for (const Import& how : kImports) {
        const Settings settings(how.unviewed);
        const LookedUp looked_up(how);
        Memory m;
        REQUIRE(m.make());
        if (how.on() && !used(m)) continue;
        gpu::run_on_render_thread([] { CHECK(gpu::tex_watch_heap_for_test(true)); });
        auto& api = m.app.api;
        constexpr uint64_t offset = 64 * kPage;
        NVNtextureBuilder b;
        api.nvnTextureBuilderSetDevice(&b, m.app.device.get());
        api.nvnTextureBuilderSetDefaults(&b);
        api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_2D);
        api.nvnTextureBuilderSetSize2D(&b, 64, 64);
        api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
        const size_t size = api.nvnTextureBuilderGetStorageSize(&b);
        api.nvnTextureBuilderSetStorage(&b, &m.pool, static_cast<ptrdiff_t>(offset));
        NVNtexture obj{};
        REQUIRE(api.nvnTextureInitialize(&obj, &b));
        auto* const t = nvn::be::host_of<nvn::be::Texture>(&obj);
        REQUIRE(t);
        uint8_t* const p = m.base + offset;
        const auto held = [&] { return ww::any_held(at(p), at(p) + size); };
        const auto use = [&] {                   // as a draw that samples it; how often it was written since
            uint64_t gen = 0;
            m.submit(How::Kept, [&](Frame& f) {
                gpu::tex_poll_cpu_writes();
                gpu::tex_ensure_exact(t, f);
                gen = gpu::tex_write_gen(t);
            });
            return gen;
        };
        const uint64_t imports = gpu::pool_imports();
        std::memset(p, 0x21, size);
        use();
        CHECK(held());
        m.submit(How::Kept, [&](Frame& f) {
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue green = {{0, 1, 0, 1}};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(f.cb, gpu::tex_image(t), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &range);
            gpu::tex_mark_gpu_written(t);
        });
        const uint64_t drawn = use();
        CHECK_EQ(gpu::pool_imports(), imports);
        CHECK(held());
        CHECK_EQ(m.drawn(m.base), 0);
        CHECK_EQ(gpu::pool_imports(), imports + 1);
        const bool watched = held();
        CHECK(!watched || !*how.looked_up);
        CHECK(watched || !how.on());
        for (int i = 0; i < 2; ++i) CHECK_EQ(use(), drawn);
        std::memset(p, 0x22, size);
        const uint64_t written = use();
        CHECK_EQ(written != drawn, watched);
        nvn::be::textures_cpu_wrote(p, size);    // as a flush
        CHECK(use() != written);
        CHECK_EQ(held(), watched);
        api.nvnTextureFinalize(&obj);
        m.app.finish();
        gpu::run_on_render_thread([] { gpu::tex_watch_heap_for_test(false); });
        m.close();
    }
}

#ifndef _WIN32
NXTEST(a_pool_whose_pages_the_game_took_away) {
    const Settings settings("on");
    const mem::Prot changes[] = {mem::Prot::None, mem::Prot::R};
    for (const mem::Prot to : changes) {
        Memory m;
        REQUIRE(m.make());
        if (!used(m)) return;
        std::memset(m.base, 0x71, kBytes);
        const uint64_t page = at(m.base) + 32 * kPage, imports = gpu::pool_imports();
        REQUIRE(mem::protect(page, kPage, to));
        const auto usable = [&] {
            bool ok = false;
            m.submit(How::Kept, [&](Frame&) { ok = gpu::resolve_buffer(at(m.base), kBytes).ok; });
            return ok;
        };
        if (to == mem::Prot::None) {
            // before its import: it is not usable, and nobody reads the page
            for (int i = 0; i < 2; ++i) CHECK(!usable());
        } else {
            // a page that can only be read: a copy buffer stands in, until a page of it is gone
            bool copy = false;
            for (const int v : {0x71, 0x72}) {
                std::memset(m.base, v, kBytes);
                CHECK_EQ(m.drawn(m.base, &copy), v);
                CHECK(!copy);
            }
            REQUIRE(mem::protect(page, kPage, mem::Prot::None));
            for (int i = 0; i < 2; ++i) CHECK_EQ(m.drawn(m.base), 0x72);
        }
        CHECK_EQ(gpu::pool_imports(), imports);
        m.close();
    }
}
#endif

// AMD's and Intel's Linux drivers refuse a submission over a page the program cannot write: no texture page is watched in a pool they import.
NXTEST(no_page_is_watched_in_an_import_the_driver_looks_up) {
    for (const bool looked_up : {true, false}) {
        config_set("diag", "import_pages_looked_up", looked_up ? "true" : "false");
        {
            const Settings settings("off");
            Memory m;
            REQUIRE(m.make());
            constexpr uint64_t pages = (1 << 20) / kPage;
            REQUIRE(mem::heap_commit(1 << 20, 1 << 20));
            ww::Region* const r = ww::region_create(mem::kHeapBase, 2 << 20, "test textures");
            REQUIRE(r != nullptr);
            CHECK(gpu::pool_watch(r, 0, pages) == gpu::Watch::Armed);       // nothing is imported yet
            ww::before_os_write(m.base, pages * kPage);
            CHECK_EQ(m.drawn(m.base), 0);
            const gpu::Watch there = looked_up ? gpu::Watch::Refused : gpu::Watch::Armed;
            CHECK(gpu::pool_watch(r, 0, 1) == there);
            CHECK(gpu::pool_watch(r, pages - 1, 2, 5) == there);
            CHECK_EQ(ww::any_held(at(m.base), at(m.base) + pages * kPage), !looked_up);
            CHECK(gpu::pool_watch(r, pages + 1, 1) == gpu::Watch::Armed);   // behind the pool
            {
                const ww::OsWriteScope read(m.base + (pages + 2) * kPage, kPage);
                CHECK(gpu::pool_watch(r, pages + 2, 1, 5) == gpu::Watch::Busy);
            }
            ww::region_destroy(r);
            m.close();
        }
        config_set("diag", "import_pages_looked_up", "");
    }
}

#ifndef _WIN32
NXTEST(watched_stretches_have_a_limit) {
    const Settings settings("on", "0", "2");
    Memory m;
    REQUIRE(m.make());
    if (!used(m)) return;
    bool copy = false;
    const auto drawn_twice = [&](int k, int v) {
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(m.base + 2 * k * kBytes, &copy), v);
        return copy;
    };
    for (int k = 0; k < 3; ++k) std::memset(m.base + 2 * k * kBytes, 0x81 + k, kBytes);
    CHECK(drawn_twice(0, 0x81));
    CHECK(drawn_twice(1, 0x82));
    CHECK(!drawn_twice(2, 0x83));             // it is read from the pool
    CHECK(drawn_twice(0, 0x81));              // the others stay
    std::memset(m.base, 0x91, kBytes);        // these pages are no longer watched
    CHECK(drawn_twice(2, 0x83));
    CHECK(!drawn_twice(0, 0x91));
    m.close();
}
#endif
