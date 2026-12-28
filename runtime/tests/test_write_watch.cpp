// SPDX-License-Identifier: GPL-3.0-or-later
// S38: page write tracking (include/nxrt/write_watch.h).
#include "test_platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "test_framework.h"

NXTEST_GROUP(write_watch)

namespace {

namespace mem = nxrt::mem;
namespace ww = nxrt::mem::ww;
constexpr uint64_t kPg = 4096;
constexpr uint64_t kHeap = 64ull << 20;
constexpr uint64_t kPages = 64;

using nxrt::os::Prot;

// the host protection of the page at addr (Prot::None for a reserved, no-access or guard page: PAGE_NOACCESS)
Prot prot_of(uint64_t addr) {
    nxrt::os::VmInfo vi{};
    if (!nxrt::os::vm_query(reinterpret_cast<void*>(addr), &vi) || !vi.committed) return Prot::None;
    return vi.prot;
}

// A fresh heap with kPages committed pages at offset 0 and a region over them.
ww::Region* setup() {
    mem::shutdown();
    if (!mem::init() || !mem::heap_create(kHeap) || !mem::heap_commit(0, kPages * kPg)) return nullptr;
    return ww::region_create(mem::kHeapBase, kPages * kPg);
}

// The alias case needs the heap to be a section (Linux and Wine default to private memory, memory.h): set before setup(), auto afterwards.
struct SectionHeap {
    SectionHeap() { nxrt::config_set("memory", "heap_section", "1"); }
    ~SectionHeap() { nxrt::config_set("memory", "heap_section", "auto"); }
};

void teardown(ww::Region* r) {
    ww::region_destroy(r);
    mem::shutdown();
}

// Tried again for `ms` at most while the system writes there or an import runs.
bool arm_when_free(ww::Region* r, uint64_t first, uint64_t count, uint32_t ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (bool busy = false;;) {
        if (ww::arm(r, first, count, &busy)) return true;
        if (!busy || std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
}  // namespace

NXTEST(arm_then_write_releases_the_page) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK_EQ(ww::region_pages(r), kPages);
    CHECK(ww::arm(r, 2, 4));
    CHECK(ww::all_valid(r, 2, 4));
    CHECK(prot_of(mem::kHeapBase + 3 * kPg) == Prot::R);
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    CHECK(w.empty());
    const uint64_t before = ww::faults();
    *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 3 * kPg + 8) = 0x1234;   // faults once, then goes through
    CHECK_EQ(*reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 3 * kPg + 8), 0x1234u);
    CHECK_EQ(ww::faults(), before + 1);
    CHECK(!ww::page_valid(r, 3));
    CHECK(ww::page_valid(r, 2) && ww::page_valid(r, 4) && ww::page_valid(r, 5));
    CHECK(prot_of(mem::kHeapBase + 3 * kPg) == Prot::RW);
    ww::take_written(r, w);
    CHECK(w.size() == 1 && w[0] == 3);
    ww::invalidate(r, 4, 1);                                  // the owner wrote it (GPU): not valid, still read-only
    CHECK(!ww::page_valid(r, 4));
    CHECK(prot_of(mem::kHeapBase + 4 * kPg) == Prot::R);
    CHECK(ww::arm(r, 2, 4));                                  // re-arming a mix of armed and released pages
    CHECK(ww::all_valid(r, 2, 4));
    teardown(r);
}

// [memory] write_watch_coalesce: the third write in a row on neighbouring pages releases the next 8 pages with its own; they count as
// written, a page outside the region and a guarded page stop a run, and with the setting off every page faults.
NXTEST(sequential_writes_release_pages_ahead) {
    nxtest::set_env("NXRT_MEMORY_WRITE_WATCH_COALESCE", "1");
    ww::Region* r = setup();
    nxtest::set_env("NXRT_MEMORY_WRITE_WATCH_COALESCE", "0");
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 0, kPages));
    const uint64_t f0 = ww::faults(), c0 = ww::coalesced_pages();
    auto put = [](uint64_t page) { *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + page * kPg + 16) = static_cast<uint32_t>(page); };
    put(10);
    put(11);                                                  // two in a row: nothing ahead yet
    CHECK_EQ(ww::coalesced_pages(), c0);
    CHECK(prot_of(mem::kHeapBase + 12 * kPg) == Prot::R);
    put(12);                                                  // the third: pages 13..20 go with it
    CHECK_EQ(ww::coalesced_pages(), c0 + 8);
    CHECK(prot_of(mem::kHeapBase + 20 * kPg) == Prot::RW);
    CHECK(prot_of(mem::kHeapBase + 21 * kPg) == Prot::R);
    for (uint64_t p = 13; p <= 20; ++p) put(p);               // no fault for them
    CHECK_EQ(ww::faults(), f0 + 3);
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    CHECK_EQ(w.size(), static_cast<size_t>(11));               // 10..20: released ahead counts as written
    CHECK(!ww::page_valid(r, 20) && ww::page_valid(r, 21));
    // a guarded page ends the run before it
    CHECK(ww::arm(r, 0, kPages));
    CHECK(ww::guard(r, 34, 1));
    put(30); put(31); put(32);
    CHECK(prot_of(mem::kHeapBase + 33 * kPg) == Prot::RW);
    CHECK(prot_of(mem::kHeapBase + 34 * kPg) == Prot::None);
    ww::unguard(r, 34, 1);
    // the end of the region ends it too
    CHECK(ww::arm(r, 0, kPages));
    put(kPages - 4); put(kPages - 3); put(kPages - 2);
    CHECK(prot_of(mem::kHeapBase + (kPages - 1) * kPg) == Prot::RW);
    teardown(r);
    // off: every page faults
    r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 0, kPages));
    const uint64_t f1 = ww::faults();
    for (uint64_t p = 0; p < 12; ++p) put(p);
    CHECK_EQ(ww::faults(), f1 + 12);
    teardown(r);
}

NXTEST(destroy_makes_pages_writable) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 0, kPages));
    ww::region_destroy(r);
    CHECK(prot_of(mem::kHeapBase) == Prot::RW);
    *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 10 * kPg) = 7;      // no region: a plain write
    mem::shutdown();
}

NXTEST(file_read_into_armed_pages) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    const std::string path = nxtest::temp_dir() + "nww_" + std::to_string(nxtest::process_id()) + ".tmp";
    std::vector<uint8_t> data(3 * kPg);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7);
    FILE* f = std::fopen(path.c_str(), "wb");
    REQUIRE(f != nullptr);
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    nxrt::os::File* h = nxrt::os::file_open_read(path);
    REQUIRE(h != nullptr);
    uint8_t* dst = reinterpret_cast<uint8_t*>(mem::kHeapBase + 8 * kPg);
    CHECK(ww::arm(r, 8, 3));
    CHECK_EQ(nxrt::os::file_read_at(h, 0, dst, data.size()), size_t(0));   // what the scope is for: the kernel cannot write read-only pages
    {
        const ww::OsWriteScope ws(dst, data.size());
        CHECK(!ww::arm(r, 8, 3));                              // no arming while the read is in progress
        CHECK_EQ(nxrt::os::file_read_at(h, 0, dst, data.size()), data.size());
    }
    CHECK(std::memcmp(dst, data.data(), data.size()) == 0);
    CHECK(!ww::page_valid(r, 8));
    CHECK(ww::arm(r, 8, 3));                                   // the scope ended
    nxrt::os::file_close(h);
    std::remove(path.c_str());
    teardown(r);
}

NXTEST(memory_module_changes_are_respected) {
    SectionHeap section_heap;
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 20, 2));
    CHECK(mem::protect(mem::kHeapBase + 20 * kPg, kPg, mem::Prot::R));   // the guest's own protection wins over the tracker's
    CHECK(!ww::page_valid(r, 20));
    CHECK(ww::page_valid(r, 21));
    CHECK(prot_of(mem::kHeapBase + 20 * kPg) == Prot::R);
    CHECK(!ww::arm(r, 20, 1));                                 // a page the guest made read-only is not armed
    CHECK(mem::protect(mem::kHeapBase + 20 * kPg, kPg, mem::Prot::RW));
    CHECK(ww::arm(r, 20, 1));
    CHECK(mem::heap_alias(0x10000, 0x10000) != 0);             // pages 16..31 get a second view: banned
    CHECK(ww::page_banned(r, 20));
    CHECK(!ww::page_valid(r, 20) && !ww::page_valid(r, 21));
    CHECK(!ww::arm(r, 16, 1));
    CHECK(prot_of(mem::kHeapBase + 21 * kPg) == Prot::RW);
    CHECK(ww::arm(r, 2, 1));                                   // pages outside the alias still work
    teardown(r);
}

NXTEST(writer_thread_while_arming) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes{0};
    std::thread t([&] {
        uint32_t n = 0;
        while (!stop.load()) {
            for (uint64_t p = 0; p < 16; ++p) *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg + (n % 1024) * 4) = n;
            ++n;
            writes.fetch_add(16);
        }
    });
    int armed = 0;
    for (int i = 0; i < 3000; ++i)
        armed += ww::arm(r, static_cast<uint64_t>(i % 13), 4) ? 1 : 0;
    for (int i = 0; i < 5000 && writes.load() == 0; ++i) nxtest::sleep_ms(1);     // the writer may start late on a loaded machine
    stop.store(true);
    t.join();
    CHECK(armed > 0);
    CHECK(writes.load() > 0);
    // Invariant: a valid page is read-only; a page that is not armed is writable.
    for (uint64_t p = 0; p < 20; ++p) {
        const Prot pr = prot_of(mem::kHeapBase + p * kPg);
        if (ww::page_valid(r, p)) CHECK(pr == Prot::R);
        CHECK(pr == Prot::R || pr == Prot::RW);
    }
    for (uint64_t p = 0; p < 16; ++p) *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg) = 1;   // every page still writable through faults
    for (uint64_t p = 0; p < 16; ++p) CHECK(!ww::page_valid(r, p));
    teardown(r);
}

namespace {

// A write that may fault; true when the fault went past the tracker to the caller's own handler (the probe catches the access violation).
bool write_passes_or_faults(uint64_t addr) { return !nxtest::probe_access(addr, true, 0xaa); }

}  // namespace

NXTEST(foreign_fault_passes_on_at_once) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    REQUIRE(nxrt::os::vm_protect(reinterpret_cast<void*>(mem::kHeapBase + 30 * kPg), kPg, Prot::R));   // inside the region, not armed by us
    const uint64_t faults0 = ww::faults(), waits0 = ww::fault_waits();
    CHECK(write_passes_or_faults(mem::kHeapBase + 30 * kPg + 16));          // nobody is releasing: not ours, no waiting
    CHECK(write_passes_or_faults(mem::kHeapBase + 30 * kPg + 32));
    CHECK_EQ(ww::fault_waits(), waits0);
    CHECK_EQ(ww::faults(), faults0);
    CHECK(prot_of(mem::kHeapBase + 30 * kPg) == Prot::R);
    // an armed page next to it is still handled
    CHECK(ww::arm(r, 31, 1));
    CHECK(!write_passes_or_faults(mem::kHeapBase + 31 * kPg));
    CHECK_EQ(ww::faults(), faults0 + 1);
    // after a release has finished, a second fault on the same page (a late writer) finds it writable and goes on without waiting
    CHECK(!write_passes_or_faults(mem::kHeapBase + 31 * kPg + 4));
    teardown(r);
}

NXTEST(writers_race_for_the_same_armed_pages) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<int> failed{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&, t] {
            uint32_t n = static_cast<uint32_t>(t);
            while (!stop.load()) {
                for (uint64_t p = 0; p < 8; ++p)
                    if (write_passes_or_faults(mem::kHeapBase + p * kPg + (n % 1024) * 4)) failed.fetch_add(1);   // a fault the tracker did not handle
                ++n;
            }
        });
    // keep arming until the writers have really raced the arms (they start late on a loaded machine): at least 3000 arms and 20000 faults, or 5 s
    const uint64_t faults0 = ww::faults();
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 3000 || (ww::faults() - faults0 < 20000 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)); ++i) ww::arm(r, 0, 8);
    stop.store(true);
    for (auto& t : ts) t.join();
    CHECK_EQ(failed.load(), 0);
    CHECK(ww::faults() > faults0);
    teardown(r);
}

// More live pools than the old 512-entry cap, including faults and mapping changes
// in later blocks. Repeat with holes so destruction/recreation exercises slot reuse.
NXTEST(region_table_grows_and_reuses_slots) {
    mem::shutdown();
    REQUIRE(mem::init() && mem::heap_create(kHeap));
    constexpr size_t count = 1537;
    REQUIRE(mem::heap_commit(0, count * kPg));
    std::vector<ww::Region*> regions(count);
    for (size_t round = 0; round < 2; ++round) {
        for (size_t i = 0; i < count; ++i) {
            if (regions[i]) continue;
            regions[i] = ww::region_create(mem::kHeapBase + i * kPg, kPg);
            REQUIRE(regions[i] != nullptr);
        }
        for (size_t i = 0; i < count; ++i) {
            CHECK(ww::arm(regions[i], 0, 1));
            *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + i * kPg) = static_cast<uint32_t>(i);
            CHECK(!ww::page_valid(regions[i], 0));
            std::vector<uint64_t> written;
            ww::take_written(regions[i], written);
            CHECK(written.size() == 1 && written[0] == 0);
            CHECK(ww::arm(regions[i], 0, 1));
        }
        // Mapping changes must invalidate every block, not just the first 512.
        ww::forget(mem::kHeapBase, count * kPg, false);
        for (size_t i = 0; i < count; ++i) CHECK(!ww::page_valid(regions[i], 0));
        for (size_t i = 0; i < count; i += 2) {
            ww::region_destroy(regions[i]);
            regions[i] = nullptr;
        }
    }
    for (auto* r : regions) ww::region_destroy(r);
    mem::shutdown();
}

NXTEST(region_table_growth_while_faulting) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes{0};
    std::thread writer([&] {
        while (!stop.load()) {
            *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase) = 42;
            writes.fetch_add(1);
        }
    });
    // Region creation and destruction race with faults on a separate, stable page.
    std::vector<ww::Region*> regions;
    for (size_t i = 0; i < 2305; ++i) {
        regions.push_back(ww::region_create(mem::kHeapBase + kPg, kPg));
        CHECK(regions.back() != nullptr);
        ww::arm(r, 0, 1);
    }
    for (auto* region : regions) {
        ww::region_destroy(region);
        ww::arm(r, 0, 1);
    }
    stop.store(true);
    writer.join();
    CHECK(writes.load() != 0);
    teardown(r);
}

// Distinct owners (texture tracker and pool mirror) may cover the same pages.
NXTEST(overlapping_owners_arm_concurrently) {
    auto* a = setup();
    REQUIRE(a != nullptr);
    auto* b = ww::region_create(mem::kHeapBase, kPages * kPg);
    REQUIRE(b != nullptr);
    std::atomic<int> phase{0}, ready{0}, both{0};
    bool ok[2]{};
    auto run = [&](int id, ww::Region* r) {
        for (int i = 1; i <= 10000; ++i) {
            while (phase.load() != i) nxtest::cpu_relax();
            ok[id] = ww::arm(r, 0, 1);
            ready.fetch_add(1);
            while (phase.load() == i) nxtest::cpu_relax();
        }
    };
    std::thread ta(run, 0, a), tb(run, 1, b);
    for (int i = 1; i <= 10000; ++i) {
        ready.store(0);
        phase.store(i);
        while (ready.load() != 2) nxtest::cpu_relax();
        if (ok[0] && ok[1]) both.fetch_add(1);
        ww::forget(mem::kHeapBase, kPg, false);
        phase.store(-i);
        // Workers must observe the end of this phase before the next begins.
        // The next phase's different positive value also releases their wait.
    }
    ta.join(); tb.join();
    CHECK_EQ(both.load(), 0);
    ww::region_destroy(b);
    teardown(a);
}

NXTEST(destroy_and_recreate_while_writers_fault) {
    auto* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<unsigned> failed{0}, writes{0};
    std::vector<std::thread> writers;
    for (int i = 0; i < 4; ++i) writers.emplace_back([&] {
        while (!stop.load()) {
            if (write_passes_or_faults(mem::kHeapBase)) failed.fetch_add(1);
            writes.fetch_add(1);
        }
    });
    for (int i = 0; i < 3000; ++i) {
        ww::arm(r, 0, 1);
        ww::region_destroy(r);
        r = ww::region_create(mem::kHeapBase, kPages * kPg);
    }
    stop.store(true);
    for (auto& t : writers) t.join();
    CHECK_EQ(failed.load(), 0u);
    CHECK(writes.load() > 0);
    teardown(r);
}

namespace {
std::atomic<bool> delayed_entered{false}, delayed_resume{false};
// Runs ahead of the tracker's handler (a higher priority than any runtime handler), holds the faulting thread until the test lets it go, then
// passes the fault on (Continue).
nxrt::os::FaultAction delay_write_fault(const nxrt::os::FaultInfo& f, void*) {
    if (f.address == mem::kHeapBase) {
        delayed_entered.store(true);
        while (!delayed_resume.load()) nxtest::cpu_relax();
    }
    return nxrt::os::FaultAction::Continue;
}
}
NXTEST(fault_delivered_after_last_region_destroyed) {
    auto* r = setup();
    REQUIRE(r != nullptr);
    REQUIRE(ww::arm(r, 0, 1));
    delayed_entered.store(false); delayed_resume.store(false);
    auto veh = nxrt::os::fault_add_handler(100, delay_write_fault);
    REQUIRE(veh != nullptr);
    bool failed = false;
    std::thread writer([&] { failed = write_passes_or_faults(mem::kHeapBase); });
    while (!delayed_entered.load()) nxtest::cpu_relax();
    ww::region_destroy(r);
    delayed_resume.store(true);
    writer.join();
    nxrt::os::fault_remove_handler(veh);
    CHECK(!failed);
    CHECK(prot_of(mem::kHeapBase) == Prot::RW);
    mem::shutdown();
}

NXTEST(guarded_pages_boundaries_and_mapping_changes) {
    auto* a = setup();
    REQUIRE(a != nullptr);
    auto* b = ww::region_create(mem::kHeapBase + kPg, kPg, "boundary owner");
    REQUIRE(b != nullptr);
    REQUIRE(ww::arm(a, 0, 1));
    REQUIRE(ww::arm(b, 0, 1));
    const uint64_t epoch = ww::guard_epoch();
    REQUIRE(ww::guard(b, 0, 1));
    CHECK(ww::guard_epoch() > epoch);
    CHECK(!ww::arm(a, 1, 1)); // cannot take another owner's guard
    CHECK(ww::describe_page(mem::kHeapBase + kPg).find("guard=1") != std::string::npos);
    // One native store crosses both region and page boundaries. Each fault must
    // release the correct owner, including the guard on the second page.
    *reinterpret_cast<volatile uint64_t*>(mem::kHeapBase + kPg - 4) = 0x123456789abcdef0ull;
    CHECK(!ww::page_valid(a, 0));
    CHECK(!ww::page_valid(b, 0));
    ww::region_destroy(b);
    CHECK(mem::heap_decommit(kPg, kPg));
    CHECK(write_passes_or_faults(mem::kHeapBase + kPg)); // retired does not authorize NOACCESS
    CHECK(!ww::arm(a, 1, 1));
    CHECK(mem::heap_commit(kPg, kPg));
    CHECK(!write_passes_or_faults(mem::kHeapBase + kPg));
    REQUIRE(ww::arm(a, 1, 1));
    REQUIRE(ww::guard(a, 1, 1));
    {
        ww::OsWriteScope scope(reinterpret_cast<void*>(mem::kHeapBase + kPg), kPg);
        CHECK(prot_of(mem::kHeapBase + kPg) == Prot::RW);
        CHECK(!ww::guard(a, 1, 1));
    }
    teardown(a);
}

// A long write by the system looks for guarded pages only where one can be: the only one, in the last page, is still made current first, and
// the armed pages of all the range are released whether there was a guard or not.
NXTEST(a_long_system_write_finds_the_one_guarded_page) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    static std::vector<uint64_t> asked;
    asked.clear();
    ww::set_guard_handler([](uint64_t addr) { asked.push_back(addr); });
    void* const all = reinterpret_cast<void*>(mem::kHeapBase);
    for (const bool guarded : {false, true}) {
        CHECK(ww::arm(r, 0, kPages));
        if (guarded) CHECK(ww::guard(r, kPages - 1, 1));
        {
            const ww::OsWriteScope scope(all, kPages * kPg);
            for (uint64_t p = 0; p < kPages; ++p) CHECK(prot_of(mem::kHeapBase + p * kPg) == Prot::RW);
        }
        CHECK_EQ(asked.size(), guarded ? size_t(1) : size_t(0));
    }
    CHECK(!asked.empty() && asked[0] == mem::kHeapBase + (kPages - 1) * kPg);
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    CHECK_EQ(w.size(), static_cast<size_t>(kPages));
    ww::set_guard_handler(nullptr);
    teardown(r);
}

// ImportScope: the pages of an import at its own address are writable while it runs and none is armed meanwhile. The ones that were armed are
// armed again afterwards; only what was really written is reported, also when nobody could see the write itself.
NXTEST(an_import_scope_gives_watched_pages_back) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    static uint64_t asked;
    asked = 0;
    ww::set_guard_handler([](uint64_t addr) { asked = addr; });
    const auto word = [](uint64_t page) { return reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + page * kPg + 32); };
    CHECK(ww::arm(r, 4, 4));
    CHECK(ww::guard(r, 7, 1));
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    w.clear();
    {
        const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), 16 * kPg);
        CHECK_EQ(asked, mem::kHeapBase + 7 * kPg);
        CHECK(!ww::any_held(mem::kHeapBase, mem::kHeapBase + 16 * kPg));
        for (uint64_t p = 4; p < 8; ++p) CHECK(prot_of(mem::kHeapBase + p * kPg) == Prot::RW && !ww::page_valid(r, p));
        bool busy = false;
        CHECK(!ww::arm(r, 5, 1, &busy) && busy);
        CHECK(ww::arm(r, 20, 1, &busy) && !busy);
        CHECK(!arm_when_free(r, 5, 1, 5) && !ww::page_valid(r, 5));
        *word(6) = 0x1234;                                    // no fault: nothing watches it now
        *word(9) = 0x1234;                                    // it was not watched before
        ww::take_written(r, w);
        CHECK(w.empty());
    }
    for (uint64_t p = 4; p < 8; ++p) CHECK(prot_of(mem::kHeapBase + p * kPg) == Prot::R && !ww::page_valid(r, p));
    ww::take_written_if_any(r, w);
    CHECK(w.size() == 1 && w[0] == 6);
    w.clear();
    *word(4) = 1;                                             // watched again
    ww::take_written_if_any(r, w);
    CHECK(w.size() == 1 && w[0] == 4);
    ww::set_guard_handler(nullptr);
    teardown(r);
}

// The game takes a page away while the import runs, or the region goes: nothing is armed there, and nothing reads the page.
NXTEST(an_import_scope_outlives_pages_and_regions) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 4, 4));
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    w.clear();
    {
        const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), 16 * kPg);
        CHECK(mem::heap_decommit(5 * kPg, kPg));
    }
    CHECK(prot_of(mem::kHeapBase + 5 * kPg) == Prot::None);
    CHECK(ww::all_armed(r, 4, 1) && ww::all_armed(r, 6, 2));   // the others of the run are watched again
    ww::take_written(r, w);
    CHECK(w.size() == 1 && w[0] == 5);                        // no longer watched: its owner is told
    w.clear();
    {   // a write by the system that goes on after the import: only its page
        auto import = std::make_unique<ww::ImportScope>(reinterpret_cast<void*>(mem::kHeapBase), 16 * kPg);
        const ww::OsWriteScope read(reinterpret_cast<void*>(mem::kHeapBase + 7 * kPg), kPg);
        import.reset();
        CHECK(ww::all_armed(r, 4, 1) && ww::all_armed(r, 6, 1) && !ww::all_armed(r, 7, 1));
        ww::take_written(r, w);
        CHECK(w.size() == 1 && w[0] == 7);
    }
    CHECK(mem::heap_commit(5 * kPg, kPg));
    CHECK(ww::arm(r, 4, 4));
    {
        const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), 16 * kPg);
        ww::region_destroy(r);
    }
    for (uint64_t p = 4; p < 8; ++p) CHECK(prot_of(mem::kHeapBase + p * kPg) == Prot::RW);
    teardown(nullptr);
}

// Regions go while imports end on another thread: no page may stay read-only without an owner.
NXTEST(regions_go_while_import_scopes_end) {
    mem::shutdown();
    REQUIRE(mem::init() && mem::heap_create(kHeap) && mem::heap_commit(0, kPages * kPg));
    std::atomic<bool> stop{false};
    std::thread imports([&stop] {
        while (!stop.load()) const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), kPages * kPg);
    });
    int kept = 0, armed = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        ww::Region* r = ww::region_create(mem::kHeapBase, kPages * kPg);
        if (!r) break;
        for (uint64_t p = 0; p < kPages; p += 2) armed += arm_when_free(r, p, 1, 20);
        ww::region_destroy(r);
        for (uint64_t p = 0; p < kPages; ++p) kept += prot_of(mem::kHeapBase + p * kPg) != Prot::RW;
    }
    stop = true;
    imports.join();
    CHECK(armed > 0);
    CHECK_EQ(kept, 0);
    teardown(nullptr);
}

// Writers on every page while imports come and go: each last write is either reported or in the memory a later arm covers.
NXTEST(writers_during_import_scopes_are_all_reported) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    constexpr uint64_t kUsed = 8;
    std::atomic<bool> stop{false};
    std::vector<std::thread> writers;
    for (uint64_t p = 0; p < kUsed; ++p)
        writers.emplace_back([p, &stop] {
            auto* const at = reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg);
            for (uint32_t v = 1; !stop.load(std::memory_order_relaxed); ++v) {
                *at = v;
                if (v % 64 == 0) std::this_thread::yield();
            }
        });
    // The owner's copy: taken once at the start and whenever a page is reported, after it was armed.
    uint32_t copy[kUsed] = {};
    int stale = 0;
    std::vector<uint64_t> w;
    const auto refresh = [&] {
        w.clear();
        ww::take_written(r, w);
        for (const uint64_t p : w)
            if (p < kUsed && arm_when_free(r, p, 1, 1000)) copy[p] = *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg);
    };
    CHECK(ww::arm(r, 0, kUsed));
    for (uint64_t p = 0; p < kUsed; ++p) copy[p] = *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg);
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        { const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), kUsed * kPg); }
        refresh();
    }
    stop = true;
    for (std::thread& t : writers) t.join();
    { const ww::ImportScope scope(reinterpret_cast<void*>(mem::kHeapBase), kUsed * kPg); }
    refresh();
    for (uint64_t p = 0; p < kUsed; ++p) stale += copy[p] != *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg);
    CHECK_EQ(stale, 0);
    teardown(r);
}

// A thread that may wait gets its pages once the system's write into them is over, and does not wait for what no time changes.
NXTEST(a_refused_arm_waits_for_the_write_in_progress) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    auto scope = std::make_unique<ww::OsWriteScope>(reinterpret_cast<void*>(mem::kHeapBase), 4 * kPg);
    CHECK(!ww::arm(r, 2, 1));
    auto armed = std::async(std::launch::async, [r] { return arm_when_free(r, 2, 1, 20000); });
    CHECK(armed.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    scope.reset();
    CHECK(armed.get());
    CHECK(ww::page_valid(r, 2));
    CHECK(mem::heap_decommit(3 * kPg, kPg));
    bool busy = true;
    CHECK(!ww::arm(r, 3, 1, &busy) && !busy);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!arm_when_free(r, 3, 1, 20000));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    teardown(r);
}

NXTEST(armed_stretches_are_counted_across_words) {
    mem::shutdown();
    REQUIRE(mem::init() && mem::heap_create(kHeap) && mem::heap_commit(0, 200 * kPg));
    ww::Region* r = ww::region_create(mem::kHeapBase, 200 * kPg);
    REQUIRE(r != nullptr);
    CHECK_EQ(ww::armed_stretches(r), uint64_t(0));
    CHECK(ww::arm(r, 0, 4));
    CHECK(ww::arm(r, 8, 1));
    CHECK(ww::arm(r, 60, 10));                                // over the end of a word
    CHECK(ww::arm(r, 127, 2));
    CHECK(ww::arm(r, 199, 1));
    CHECK_EQ(ww::armed_stretches(r), uint64_t(5));
    *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 63 * kPg) = 1;
    CHECK_EQ(ww::armed_stretches(r), uint64_t(6));
    CHECK(ww::arm(r, 0, 200));
    CHECK_EQ(ww::armed_stretches(r), uint64_t(1));
    teardown(r);
}

// ImportFreeze (issue 97): while a range is frozen for a Vulkan import, a CPU write to it waits and lands after the freeze (the driver
// rewrites each imported page and would have lost it); pages the tracker armed stay armed, and arm() leaves the range alone meanwhile.
// Both ways of finding the read-write runs: the heap's page table with the tracker's bits ([memory] freeze_table, default) and the
// VirtualQuery walk.
NXTEST(import_freeze_holds_writes_until_it_ends) {
  for (const char* table : {"1", "0"}) {
    nxrt::config_set("memory", "freeze_table", table);
    std::printf("    [memory] freeze_table = %s\n", table);
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 6, 1));                                   // an armed page inside the frozen range
    const uint64_t hits0 = ww::freeze_table_hits();
    std::atomic<bool> wrote{false};
    std::thread writer;
    {
        const ww::ImportFreeze fz(reinterpret_cast<void*>(mem::kHeapBase + 4 * kPg), 4 * kPg);
        CHECK(prot_of(mem::kHeapBase + 4 * kPg) == Prot::R);
        CHECK(prot_of(mem::kHeapBase + 6 * kPg) == Prot::R);    // armed, left to the tracker
        CHECK(prot_of(mem::kHeapBase + 8 * kPg) == Prot::RW);   // outside the range
        CHECK(!ww::arm(r, 5, 1));                              // no arming while frozen
        writer = std::thread([&] {
            *reinterpret_cast<volatile uint8_t*>(mem::kHeapBase + 5 * kPg) = 0x5a;
            *reinterpret_cast<volatile uint8_t*>(mem::kHeapBase + 6 * kPg) = 0x6b;
            wrote.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!wrote.load());                                  // still waiting for the freeze
        CHECK_EQ(*reinterpret_cast<volatile uint8_t*>(mem::kHeapBase + 5 * kPg), 0u);   // reads go on
    }
    writer.join();
    CHECK_EQ(ww::freeze_table_hits() - hits0, std::string(table) == "1" ? 1ull : 0ull);   // the way under test was taken
    CHECK(wrote.load());
    CHECK_EQ(*reinterpret_cast<volatile uint8_t*>(mem::kHeapBase + 5 * kPg), 0x5au);
    CHECK_EQ(*reinterpret_cast<volatile uint8_t*>(mem::kHeapBase + 6 * kPg), 0x6bu);
    CHECK(prot_of(mem::kHeapBase + 4 * kPg) == Prot::RW);
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    CHECK(std::find(w.begin(), w.end(), 6u) != w.end());      // the armed page's write was tracked as usual
    CHECK(ww::arm(r, 5, 1));                                   // the freeze ended
    teardown(r);
  }
  nxrt::config_set("memory", "freeze_table", "1");
}

NXTEST(overlapping_imports_release_only_uncovered_pages) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    const uint64_t a = mem::kHeapBase + 4 * kPg;
    auto first = std::make_unique<ww::ImportFreeze>(reinterpret_cast<void*>(a), 3 * kPg);
    std::atomic<bool> started{false}, wrote{false};
    std::thread writer;
    {
        const ww::ImportFreeze second(reinterpret_cast<void*>(a + kPg), kPg);
        first.reset();
        CHECK(prot_of(a) == Prot::RW);
        CHECK(prot_of(a + kPg) == Prot::R);
        CHECK(prot_of(a + 2 * kPg) == Prot::RW);
        writer = std::thread([&] {
            started.store(true);
            *reinterpret_cast<volatile uint8_t*>(a + kPg) = 42;
            wrote.store(true);
        });
        while (!started.load()) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!wrote.load());
    }
    writer.join();
    CHECK(wrote.load());
    CHECK(prot_of(a + kPg) == Prot::RW);
    CHECK_EQ(*reinterpret_cast<volatile uint8_t*>(a + kPg), 42u);
    teardown(r);
}

// Imports of the same pages one after another, with no watch over them: a write that faulted under one import may find the next one there.
NXTEST(writes_survive_imports_in_quick_succession) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    ww::region_destroy(r);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes[3]{};
    std::vector<std::thread> writers;
    for (int t = 0; t < 3; ++t)
        writers.emplace_back([&, t] {
            auto* p = reinterpret_cast<volatile uint64_t*>(mem::kHeapBase + (t + 1) * kPg);
            uint64_t n = 0;
            while (!stop.load(std::memory_order_relaxed)) *p = ++n;
            writes[t].store(n);
        });
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    int imports = 0;
    for (; std::chrono::steady_clock::now() < end; ++imports) { const ww::ImportFreeze freeze(reinterpret_cast<void*>(mem::kHeapBase), 5 * kPg); }
    stop.store(true);
    for (auto& w : writers) w.join();
    std::printf("    %d imports, %llu writes by the first writer\n", imports, static_cast<unsigned long long>(writes[0].load()));
    for (int t = 0; t < 3; ++t) CHECK_EQ(*reinterpret_cast<volatile uint64_t*>(mem::kHeapBase + (t + 1) * kPg), writes[t].load());
    CHECK(prot_of(mem::kHeapBase + kPg) == Prot::RW);
    mem::shutdown();
}

NXTEST(retiring_a_watch_preserves_covering_imports) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    const uint64_t a = mem::kHeapBase;
    REQUIRE(ww::arm(r, 0, 3));
    REQUIRE(ww::guard(r, 1, 1));
    {
        const ww::ImportFreeze freeze(reinterpret_cast<void*>(a), 2 * kPg);
        ww::region_destroy(r);
        CHECK(prot_of(a) == Prot::R);
        CHECK(prot_of(a + kPg) == Prot::R);
        CHECK(prot_of(a + 2 * kPg) == Prot::RW);
    }
    CHECK(prot_of(a) == Prot::RW);
    CHECK(prot_of(a + kPg) == Prot::RW);
    mem::shutdown();
}

NXTEST(heap_alias_waits_for_frozen_watch) {
    SectionHeap section;
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    REQUIRE(ww::arm(r, 0, 1));
    std::future<uint64_t> alias;
    {
        const ww::ImportFreeze freeze(reinterpret_cast<void*>(mem::kHeapBase), kPg);
        alias = std::async(std::launch::async, [] { return mem::heap_alias(0, mem::kAllocGranularity); });
        CHECK(alias.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
        CHECK(prot_of(mem::kHeapBase) == Prot::R);
    }
    const auto at = alias.get();
    CHECK(at != 0);
    if (at) CHECK(mem::heap_alias_unmap(at));
    teardown(r);
}

// Lock order (review item 12): a heap commit over a range an import has frozen waits for the freeze without holding the heap's lock, so the
// freeze's own reads of the heap's page table (heap_rw_pages) and every other thread's go on meanwhile. Before, heap_commit held the lock
// while its OsWriteScope waited for the freeze, and a freeze that then read the page table never ended.
NXTEST(heap_commit_waits_for_an_import_freeze_without_the_heap_lock) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> committed{false};
    std::thread committer;
    bool table_answered = false;
    std::future<int> f;   // outside the freeze's scope: with the old lock order it can only finish once the freeze ends
    {
        const ww::ImportFreeze fz(reinterpret_cast<void*>(mem::kHeapBase + 4 * kPg), 4 * kPg);
        committer = std::thread([&] {
            committed.store(mem::heap_commit(0, 16 * kPg));   // committed pages: the MEM_COMMIT path, with its OsWriteScope
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!committed.load());                              // waits for the freeze
        f = std::async(std::launch::async, [] { return mem::heap_rw_pages(mem::kHeapBase + 4 * kPg, 4 * kPg); });
        table_answered = f.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        CHECK_MSG(table_answered, "the page table was locked while the commit waited for the freeze");
    }   // the freeze ends
    committer.join();
    f.wait();
    CHECK(committed.load());
    CHECK(mem::is_mapped(mem::kHeapBase, 16 * kPg));
    teardown(r);
}
