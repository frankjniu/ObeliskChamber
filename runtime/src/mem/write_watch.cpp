// SPDX-License-Identifier: GPL-3.0-or-later
// Page write tracking by page protection (include/nxrt/write_watch.h). Four bitmaps per region, one bit per 4 KiB page:
//   prot    the page is read-only because of us (set by arm, cleared by whoever makes it writable again)
//   valid   armed and not written since (the owner's copy of the page is current)
//   written the CPU wrote it since the owner last asked (take_written)
//   ban     never arm (another view of the page exists)
// The fault handler and before_os_write may run on any thread at any time; they only use atomics, page protection changes and the
// region's reader/writer lock (os::SharedMutex: an SRWLOCK on Windows, a std::shared_mutex on Linux): whoever makes pages writable holds
// it shared, arm() and region_destroy() hold it exclusive, so a page's bit and its protection change together as seen by
// everybody else (no page ends up read-only without its bit, or armed and writable). Regions are published in stable, dynamically
// appended slot blocks. Readers count themselves in g_busy while looking at a region;
// region_destroy takes the region out of the table, then waits for that count to drop.
// Linux: the fault handler is an nxrt::os fault handler (priority 20: ahead of the heap's lazy-commit handler, as the vectored handler
// added later ran first) and runs inside a signal handler. Differences from Windows: it asks the mapping table for a page's protection
// with os::vm_prot_at (raw system calls, no allocation), cannot see the old protection a protect call replaced (Windows checks that a
// page it releases was ours), and does not log from the handler (the two diagnostic lines of unclaimed and late faults are Windows-only);
// the crash report's describe_page carries the same state.
#include "nxrt/diag.h"
#include "nxrt/write_watch.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#include <unordered_map>
#include <vector>

#include "nxrt/atomic_read.h"
#include "nxrt/config.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "../os/vm_inline.h"
#include "nxrt/os/lock.h"
#include "nxrt/os/os.h"

namespace nxrt::mem::ww {

struct Region {
    const char* owner = "unspecified"; // static lifetime name supplied by owner
    uint64_t base = 0;          // address of page 0
    uint64_t npages = 0;
    uint64_t nwords = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> prot, valid, written, ban;
    std::unique_ptr<std::atomic<uint64_t>[]> guard;     // PAGE_NOACCESS because of guard() (a subset of prot)
    std::atomic<Region*>* slot = nullptr;
    os::SharedMutex lock;
    std::unique_ptr<std::atomic<uint16_t>[]> releasing;   // per page: releasers that saw it armed and have not finished their protect call (release_page)
    std::atomic<bool> any_written{false};                 // a written bit was set since take_written_if_any last scanned
    std::atomic<bool> dead{false};                        // region_destroy has given its pages back: nothing is armed any more
};

// Protection belongs to the physical page, not a Region. Arming must exclude
// transitions in every overlapping region, including destruction and unguarding.
// Lock order: this lock, then Region::lock. Guard callbacks run outside both.
os::SharedMutex g_transitions;
struct SharedLock {
    explicit SharedLock(Region* r) : r_(r) { g_transitions.lock_shared(); r_->lock.lock_shared(); }
    ~SharedLock() { r_->lock.unlock_shared(); g_transitions.unlock_shared(); }
    Region* r_;
};
struct ExclusiveLock {
    explicit ExclusiveLock(Region* r, bool arming = false) : r_(r), arming_(arming) {
        if (arming_) g_transitions.lock();
        else g_transitions.lock_shared();
        r_->lock.lock();
    }
    ~ExclusiveLock() {
        r_->lock.unlock();
        if (arming_) g_transitions.unlock();
        else g_transitions.unlock_shared();
    }
    Region* r_;
    bool arming_;
};

namespace {

constexpr const char* kTag = "mem.ww";
// Blocks never move or disappear while fault handlers can run. Growth allocates only
// on region_create, under g_mu; readers need neither allocation nor a table lock.
// Empty slots are reused, bounding table storage by peak live regions (2 KiB/block).
constexpr int kSlotsPerBlock = 256;
struct SlotBlock {
    std::atomic<Region*> slots[kSlotsPerBlock]{};
    std::atomic<int> hi{0};
    std::atomic<SlotBlock*> next{nullptr};
};
SlotBlock g_slots;

// Caller participates in g_busy until done using the returned Region pointers.
struct RegionCursor {
    SlotBlock* block = &g_slots;
    int index = 0;
    int hi = block->hi.load(std::memory_order_seq_cst);
    Region* next() {
        while (block) {
            while (index < hi)
                if (Region* r = block->slots[index++].load(std::memory_order_seq_cst)) return r;
            block = block->next.load(std::memory_order_acquire);
            index = 0;
            if (block) hi = block->hi.load(std::memory_order_seq_cst);
        }
        return nullptr;
    }
};
std::atomic<int> g_busy{0};            // fault handlers and os-write calls looking at the table
std::atomic<int> g_live{0};
std::atomic<uint64_t> g_generation{0};
std::atomic<uint64_t> g_faults{0};
std::atomic<uint64_t> g_waits{0};      // rounds a fault waited for another releaser (statistics, tests)
std::atomic<uint64_t> g_guard_faults{0};   // accesses that hit a guarded page
std::atomic<uint64_t> g_guard_epoch{0};    // how often pages were guarded
std::atomic<GuardHandler> g_guard_fn{nullptr};
std::mutex g_mu;                       // create / destroy
void* g_veh = nullptr;   // the os fault handler token

// Operating-system writes in progress (OsWriteScope): arm() leaves these ranges alone, so a page cannot become read-only between the
// release in before_os_write and the end of the ReadFile that fills it. When every slot is taken, g_os_overflow stops all arming.
constexpr int kOsSlots = 32;
struct OsRange { std::atomic<uint64_t> lo{0}, hi{0}; };
OsRange g_os[kOsSlots];
std::atomic<int> g_os_overflow{0};

bool os_write_overlaps(uint64_t lo, uint64_t hi) {
    if (g_os_overflow.load(std::memory_order_seq_cst)) return true;
    for (OsRange& o : g_os) {
        const uint64_t h = o.hi.load(std::memory_order_seq_cst);
        if (h && o.lo.load(std::memory_order_seq_cst) < hi && lo < h) return true;
    }
    return false;
}

// Import freezes (ImportFreeze): ranges whose CPU writes wait for a Vulkan import of the same pages. g_scope_mu orders them against
// OsWriteScope: a file read never starts in a frozen range, and a freeze never starts over a file read in progress.
constexpr int kFreezeSlots = 16;
OsRange g_frz[kFreezeSlots];
// Protected by g_transitions exclusively. The slot, rather than the original
// importer, owns the duty to restore these runs when the last import ends.
std::vector<std::pair<uint64_t, uint64_t>> g_restore[kFreezeSlots];
bool g_protected[kFreezeSlots]{};   // published slots still reading the heap table have no protection yet
std::atomic<int> g_frz_n{0};
std::atomic<uint64_t> g_frz_ended{0};   // imports that have given their pages back
std::mutex g_scope_mu;

std::atomic<uint64_t> g_freeze_table_hits{0};   // ImportFreeze constructions that found their runs from the page table (no VirtualQuery)

bool freeze_overlaps(uint64_t lo, uint64_t hi) {
    if (!g_frz_n.load(std::memory_order_seq_cst)) return false;
    for (OsRange& f : g_frz) {
        const uint64_t h = f.hi.load(std::memory_order_seq_cst);
        if (h && f.lo.load(std::memory_order_seq_cst) < hi && lo < h) return true;
    }
    return false;
}

// Restore only the gaps between remaining imports. Hand each covered part to
// one of its holders, which repeats the check when it ends. No page owned by
// the guest or a live watch is put on a restore list. g_transitions exclusive.
#ifndef _WIN32
// Linux limits the number of mappings of a program (vm.max_map_count, 65530 unless the distribution raises it), and every stretch of armed
// pages takes two of them out of the heap's one. At the limit mprotect fails when it has to split a mapping, and a page the game writes to
// must become writable all the same. So a stock of mappings is made with the fault handler and given back at the first such failure. From then
// on nothing is armed or guarded any more, and a released page takes the armed pages after it along (on_fault), so the number only falls.
constexpr size_t kSpareMappings = 4096;
std::atomic<void*> g_spare{nullptr};
std::atomic<bool> g_no_mappings{false};
std::atomic<bool> g_room{false};          // the stock is given back
std::atomic<long> g_max_mappings{0};      // 0: not known, no failure is taken for the limit
bool out_of_mappings() { return g_no_mappings.load(std::memory_order_relaxed); }

void make_spare_mappings() {
    long most = 0;
    if (FILE* f = std::fopen("/proc/sys/vm/max_map_count", "r")) {
        if (std::fscanf(f, "%ld", &most) != 1) most = 0;
        std::fclose(f);
    }
    if (most <= 0) return;
    auto* p = static_cast<uint8_t*>(os::vm_reserve(0, kSpareMappings * kPage));
    if (!p) return;
    for (size_t i = 0; i < kSpareMappings; i += 2) os::vm_protect(p + i * kPage, kPage, os::Prot::R);
    g_spare.store(p, std::memory_order_release);
    g_max_mappings.store(most, std::memory_order_release);
}

// A protection change failed with `error`: true when it was for want of mappings, and it may work now. Runs in the fault handler too:
// system calls only. The number of mappings is counted because ENOMEM can also mean that a page of the range is not mapped.
bool made_room(int error) {
    const long most = g_max_mappings.load(std::memory_order_acquire);
    if (error != ENOMEM || !most) return false;
    if (void* p = g_spare.load(std::memory_order_acquire)) {
        long lines = 0;
        const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        char buf[1024];
        for (ssize_t n; (n = ::read(fd, buf, sizeof buf)) > 0;) lines += std::count(buf, buf + n, '\n');
        ::close(fd);
        if (lines + 64 < most) return true;      // others gave mappings back while this thread counted
        g_no_mappings.store(true, std::memory_order_seq_cst);
        if (g_spare.compare_exchange_strong(p, nullptr)) {
            os::vm_release(p, kSpareMappings * kPage);
            g_room.store(true, std::memory_order_release);
        }
    }
    while (!g_room.load(std::memory_order_acquire)) os::direct::sleep_for_ms(0);      // another thread is giving it back at this moment
    return true;
}
#endif

// A protection change that must not fail: the page belongs to the game again after it.
bool protect_surely(uint64_t addr, uint64_t size, os::Prot prot) {
    void* const p = reinterpret_cast<void*>(addr);
    if (os::direct::vm_protect(p, static_cast<size_t>(size), prot)) return true;
#ifndef _WIN32
    if (made_room(errno)) return os::direct::vm_protect(p, static_cast<size_t>(size), prot);
#endif
    return false;
}

void restore_writable(uint64_t lo, uint64_t hi, int ending) {
    while (lo < hi) {
        uint64_t end = hi;
        int owner = -1;
        if (g_frz_n.load(std::memory_order_seq_cst) > (ending >= 0 ? 1 : 0)) {
            for (int k = 0; k < kFreezeSlots; ++k) {
                if (k == ending || !g_protected[k]) continue;
                const uint64_t h = g_frz[k].hi.load(std::memory_order_seq_cst);
                if (h <= lo) continue;
                const uint64_t a = g_frz[k].lo.load(std::memory_order_seq_cst);
                if (a <= lo) {
                    end = std::min(hi, h);
                    owner = k;
                    break;
                }
                end = std::min(end, a);
            }
        }
        if (owner < 0) {
            protect_surely(lo, end - lo, os::Prot::RW);
        } else {
            // A retiring watch may have left a guard (no access). Reads may proceed during an import.
            if (ending < 0) os::direct::vm_protect(reinterpret_cast<void*>(lo), static_cast<size_t>(end - lo), os::Prot::R);
            g_restore[owner].emplace_back(lo, end);
        }
        lo = end;
    }
}

uint64_t bit(uint64_t page) { return uint64_t{1} << (page & 63); }

bool test(const std::atomic<uint64_t>* bm, uint64_t page) { return (bm[page >> 6].load(std::memory_order_acquire) & bit(page)) != 0; }

// Sets or clears the bits of pages [first, first + count) word by word.
void set_bits(std::atomic<uint64_t>* bm, uint64_t first, uint64_t count, bool on) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (on) bm[w].fetch_or(mask, std::memory_order_acq_rel);
        else bm[w].fetch_and(~mask, std::memory_order_acq_rel);
        p += hi - lo;
    }
}

bool all_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if ((bm[w].load(std::memory_order_acquire) & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

bool any_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (bm[w].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}

// The protection of the page at addr: None for a page that is not accessible or not mapped (Windows: also a guard page).
// Signal-safe (os::vm_prot_at), and slow on Linux (it reads the mapping table): only on the paths that are not the common case.
os::Prot page_prot(uint64_t addr) {
    os::Prot p = os::Prot::None;
    if (!os::direct::vm_prot_at(reinterpret_cast<void*>(addr), &p)) return os::Prot::None;
    return p;
}
bool writable(os::Prot p) { return p == os::Prot::RW || p == os::Prot::RWX; }
bool readable(os::Prot p) { return p == os::Prot::R || p == os::Prot::RX || writable(p); }

// Where a wait loop gives the processor away: a pause for a while, then a yield, then a 1 ms sleep.
void backoff(int i, int spins) {
    if (i < spins) os::cpu_relax();
    else if (i < 1000) os::direct::sleep_for_ms(0);
    else os::direct::sleep_for_ms(1);
}
// Windows logs from the fault handler (its vectored handlers may); a Linux signal handler must not (the logger allocates and locks).
bool handler_may_log() {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}

// A fault can be delivered after its last owner has gone out of the table.
// Retain only a bit per retired heap page (384 KiB for the maximum heap), never
// Region pointers. Retry only if the *current* protection permits the access;
// foreign read-only/no-access/decommitted pages still pass to the crash handler.
std::atomic<uint64_t> g_retired[kHeapMax / kPage / 64]{};

// Native command recording checks many small spans before reading them.
// Keep a conservative index of the 64 KiB blocks ever passed to guard().
// A clear bit rules out every region, including overlaps, without entering
// the reader count or walking the region table. Never clear the bits, even
// on failure or teardown. A stale positive just takes the ordinary walk.
static_assert(kHeapMax % (64 * kAllocGranularity) == 0);
std::atomic<uint64_t> g_guard_candidates[kHeapMax / kAllocGranularity / 64]{};

bool retired_retry(uint64_t addr, bool is_write) {
    if (addr < kHeapBase || addr - kHeapBase >= kHeapMax || !test(g_retired, (addr - kHeapBase) / kPage)) return false;
    const os::Prot p = page_prot(addr);
    if (writable(p)) return true;
    return !is_write && readable(p);
}

// A final rejection must not sample a replacement arm halfway through its
// protection change (its generation is published before releasing this lock).
int final_retry(uint64_t addr, bool is_write, uint64_t generation) {
    g_transitions.lock_shared();
    const bool accessible = retired_retry(addr, is_write);
    const bool changed = g_generation.load(std::memory_order_seq_cst) != generation;
    g_transitions.unlock_shared();
    return accessible ? 1 : changed ? -1 : 0;
}

// One page of a region becomes writable and counts as written. True when the page is ours to handle (the faulting write may retry).
// The caller holds the region's lock shared.
bool release_page(Region* r, uint64_t page) {
    const uint64_t b = bit(page);
    const uint64_t w = page >> 6;
    // Announce the release before the bit goes: whoever finds the bit already clear can then tell "somebody is making this page writable"
    // (the count is up from before the bit went until after the VirtualProtect) from "nobody is": a foreign read-only page.
    std::atomic<uint16_t>& rel = r->releasing[page];
    const bool armed = (r->prot[w].load(std::memory_order_acquire) & b) != 0;
    if (armed) rel.fetch_add(1, std::memory_order_seq_cst);
    const uint64_t old = r->prot[w].fetch_and(~b, std::memory_order_acq_rel);
    r->valid[w].fetch_and(~b, std::memory_order_acq_rel);
    r->written[w].fetch_or(b, std::memory_order_acq_rel);
    r->any_written.store(true, std::memory_order_release);
    const uint64_t addr = r->base + page * kPage;
    if (old & b) {
        bool ok = true;
#ifdef _WIN32
        DWORD was = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(addr), kPage, PAGE_READWRITE, &was)) {
            ok = false;
        } else if ((was & 0xff) != PAGE_READONLY) {    // somebody else set this protection: give it back (whole, PAGE_GUARD too) and let the fault through
            DWORD tmp = 0;
            VirtualProtect(reinterpret_cast<void*>(addr), kPage, was, &tmp);
            ok = false;
        }
#else
        // Linux: reading the old protection costs a read of the whole mapping table, so the check is left out
        if (!protect_surely(addr, kPage, os::Prot::RW)) {
            r->prot[w].fetch_or(b, std::memory_order_acq_rel);      // still read-only, and still because of us
            ok = false;
        }
#endif
        rel.fetch_sub(1, std::memory_order_seq_cst);
        return ok;
    }
    if (armed) rel.fetch_sub(1, std::memory_order_seq_cst);   // lost the race for the bit: not a releaser (and must not make others wait for it)
    // Not armed (any more): another releaser (also holding the lock shared) may be making it writable right now. Wait for it only while
    // such a release is in progress; with none, a read-only page is somebody else's and the fault goes on at once. The count is read before
    // the protection: a releaser that cleared the bit before our fetch_and has counted itself in before that, so a zero count means every
    // such release has finished and its effect is visible in the protection we read next.
    // The wait has no round limit: a releaser that is counted in will finish (it only has its protect call left), but it may be descheduled
    // for a long time on a busy machine, and giving up early would pass a fault on that is ours (seen as an unhandled access violation).
    for (int i = 0;; ++i) {
        const uint16_t busy = rel.load(std::memory_order_seq_cst);
#ifdef _WIN32
        // as upstream: the protection without its modifier bits, so a read-only page with PAGE_GUARD still counts as read-only
        MEMORY_BASIC_INFORMATION mbi{};
        const DWORD pr = VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT ? mbi.Protect & 0xff : 0;
        if (pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE) return true;
        if (pr != PAGE_READONLY || busy == 0) return false;
#else
        const os::Prot pr = page_prot(addr);
        if (writable(pr)) return true;
        if (pr != os::Prot::R || busy == 0) return false;
#endif
        g_waits.fetch_add(1, std::memory_order_relaxed);
        backoff(i, 50);
    }
}

// [memory] write_watch_coalesce (default on): a thread writing through a region page after page (a copy into a pool, a buffer filled in
// order) faults once per 4 KiB page. From the third fault in a row on neighbouring pages of one region, the armed pages after the faulting one
// are released with it, 8 (from the fifth, 16) at a time, in one protect call. Those pages count as written: their owner copies them again even if the
// write stops short, which costs a copy of at most 16 pages per run. A run stops at the first page that is not armed here, is guarded, lies
// in another region too (its protection is shared) or in an import freeze. fefw-recomp #119 (metrist38): 23 % fewer write faults in Dagsion.
std::atomic<uint64_t> g_coalesced{0};   // pages released ahead of their write (statistics)
std::atomic<bool> g_coalesce{false};     // read at each region_create (the tests switch it)
bool coalesce_on() { return g_coalesce.load(std::memory_order_relaxed); }
// The pages after `page` in r, released with it: at most `want`. The caller holds the region's lock shared (arm, freezes and region
// destruction take g_transitions exclusive, so none of them runs meanwhile).
// `at_limit` (out_of_mappings): an overlapping region does not matter, because arm() takes no page that another region has armed.
void release_ahead(Region* r, uint64_t page, uint64_t want, bool at_limit = false) {
    const uint64_t first = page + 1;
    uint64_t end = std::min<uint64_t>(first + want, r->npages);
    if (first >= end) return;
    const uint64_t lo = r->base + first * kPage;
    for (RegionCursor cursor; Region* o = cursor.next();) {      // a page in two regions: its protection is not this region's alone
        if (o == r || at_limit) continue;
        const uint64_t olo = o->base, ohi = o->base + o->npages * kPage;
        if (ohi <= lo || olo >= r->base + end * kPage) continue;
        if (olo <= lo) return;
        end = std::min<uint64_t>(end, (olo - r->base) / kPage);
    }
    if (!at_limit && freeze_overlaps(lo, r->base + end * kPage)) return;
    uint64_t q = first;
    for (; q < end; ++q) {
        if (at_limit && freeze_overlaps(r->base + q * kPage, r->base + (q + 1) * kPage)) break;
        const uint64_t b = bit(q), w = q >> 6;
        if (test(r->guard.get(), q) || !(r->prot[w].load(std::memory_order_acquire) & b)) break;
        r->releasing[q].fetch_add(1, std::memory_order_seq_cst);
        if (!(r->prot[w].fetch_and(~b, std::memory_order_acq_rel) & b)) {      // another thread's fault took it: it releases it
            r->releasing[q].fetch_sub(1, std::memory_order_seq_cst);
            break;
        }
        r->valid[w].fetch_and(~b, std::memory_order_acq_rel);
        r->written[w].fetch_or(b, std::memory_order_acq_rel);
    }
    if (q == first) return;
    if (!os::direct::vm_protect(reinterpret_cast<void*>(lo), static_cast<size_t>((q - first) * kPage), os::Prot::RW)) {
        for (uint64_t k = first; k < q; ++k) {      // still read-only: armed again (their written bits only cost a copy)
            r->prot[k >> 6].fetch_or(bit(k), std::memory_order_acq_rel);
            r->releasing[k].fetch_sub(1, std::memory_order_seq_cst);
        }
        return;
    }
    for (uint64_t k = first; k < q; ++k) r->releasing[k].fetch_sub(1, std::memory_order_seq_cst);
    r->any_written.store(true, std::memory_order_release);
    g_coalesced.fetch_add(q - first, std::memory_order_relaxed);
}

// [diag] ww_stats (env NXRT_DIAG_WW_STATS=1): faults per region and per 64 KiB block, the 10 busiest blocks logged every 10 s.
// The key is read when the fault handler is installed (install_handler_locked), not in it: on Linux the handler runs in a signal handler.
// The counting and logging below take a lock and allocate in the handler, as before: fine in a Windows vectored handler, not in a POSIX
// signal handler, so install_handler_locked keeps the switch off outside Windows.
std::atomic<bool> g_ww_stats{false};
std::mutex g_fs_lock;
std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_fs_blocks;   // (region base, 64 KiB block address) -> faults
std::unordered_map<uint64_t, uint64_t> g_fs_regions;     // region base -> faults
uint64_t g_fs_since = 0;   // ms
void fault_stat(const Region* r, uint64_t addr) {
    if (!g_ww_stats.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_fs_lock);
    g_fs_blocks[{r->base, addr & ~0xffffull}]++;
    g_fs_regions[r->base]++;
#ifdef _WIN32
    const uint64_t now = GetTickCount64();
#else
    const uint64_t now = os::time_ticks() / (os::time_frequency() / 1000);
#endif
    if (!g_fs_since) g_fs_since = now;
    if (now - g_fs_since < 10000) return;
    const double secs = static_cast<double>(now - g_fs_since) / 1000.0;
    std::vector<std::pair<std::pair<uint64_t, uint64_t>, uint64_t>> v(g_fs_blocks.begin(), g_fs_blocks.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [base, n] : g_fs_regions) NXLOG_I("ww", "faults over %.1f s: region %llx: %.0f/s", secs, static_cast<unsigned long long>(base), n / secs);
    for (size_t i = 0; i < v.size() && i < 10; ++i)
        NXLOG_I("ww", "  region %llx block %llx: %.0f faults/s", static_cast<unsigned long long>(v[i].first.first), static_cast<unsigned long long>(v[i].first.second),
                v[i].second / secs);
    g_fs_blocks.clear();
    g_fs_regions.clear();
    g_fs_since = now;
}

// The guarded pages among [first, first + count) become read-only (armed) again. The caller holds the region's lock exclusive.
void unguard_locked(Region* r, uint64_t first, uint64_t count) {
    for (uint64_t p = first; p < first + count;) {
        if (!test(r->guard.get(), p)) { ++p; continue; }
        uint64_t q = p;
        while (q < first + count && test(r->guard.get(), q)) ++q;
        // protection first, then the bit: a fault that finds the bit clear must find the page accessible (the read path takes no lock)
        protect_surely(r->base + p * kPage, (q - p) * kPage, os::Prot::R);
        set_bits(r->guard.get(), p, q - p, false);
        p = q;
    }
}

bool guarded_at(uint64_t addr) {
    bool any = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    for (RegionCursor cursor; Region* r = cursor.next();) {
        if (any) break;
        if (addr < r->base || addr >= r->base + r->npages * kPage) continue;
        any = test(r->guard.get(), (addr - r->base) / kPage);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return any;
}

void drop_guard(uint64_t addr, uint64_t size);   // below

// A write fault on a heap page that is read-write by the time this handler looks, with no region claiming it: the page was read-only
// only for a moment, nearly always an import freeze (ImportFreeze) that ended between the fault and freeze_overlaps above (the destructor
// gives the pages back and only then clears its slot, so the freeze is gone before the handler sees it). The write can simply run again.
// Seen on an Arc B390 with [nvn] pool_slabs = false (issue 81, 2026-11-17): a guest write to the first page of a 4 KiB pool being imported
// crashed with the page read-write in the report and no owner. Bounded per thread, so a fault that keeps coming back with no import ending
// in between still reports.
std::atomic<uint64_t> g_late_retries{0};
bool heap_write_landed_late(uint64_t addr) {
    if (addr < kHeapBase || addr - kHeapBase >= kHeapMax) return false;
    // Another import may have frozen the page since the last look. It protects its pages and ends under this lock, so here either its slot
    // shows (the write runs again and waits for it) or the protection read below is the one that stays.
    struct Hold {
        Hold() { g_transitions.lock_shared(); }
        ~Hold() { g_transitions.unlock_shared(); }
    } hold;
    if (freeze_overlaps(addr, addr + 1)) return true;
    thread_local uint64_t t_addr = 0, t_ended = 0;
    thread_local int t_count = 0;
    const uint64_t pg = addr & ~(kPage - 1), ended = g_frz_ended.load(std::memory_order_relaxed);
    if (pg != t_addr || ended != t_ended) {
        t_addr = pg;
        t_ended = ended;
        t_count = 0;
    }
    if (++t_count > 8) return false;
    if (!writable(page_prot(addr))) return false;
    if (g_late_retries.fetch_add(1, std::memory_order_relaxed) == 0 && handler_may_log())
        NXLOG_W(kTag, "write fault at %llx on a page that is read-write again (an import freeze ended meanwhile): the write runs again",
                static_cast<unsigned long long>(addr));
    return true;
}

os::FaultAction on_fault(const os::FaultInfo& fi, void*) {
    using os::FaultAction;
    if (nxrt::stack_walk_faulting()) return FaultAction::Continue;   // the guarded stack walk's own fault
    const bool is_write = fi.is_write;
    const uint64_t addr = static_cast<uint64_t>(fi.address);
    if (fi.is_exec) return FaultAction::Continue;     // an instruction fetch: not ours (below, !is_write is a plain read)
#ifndef _WIN32
    // Every region lies in the heap. The locks below are not asked for any other address: the allocator can fail on damaged memory while this
    // thread holds one of them, and the crash report has to get its turn.
    if (addr < kHeapBase || addr - kHeapBase >= kHeapMax) return FaultAction::Continue;
#endif
    if (heap_lazy_fault(addr)) return FaultAction::Retry;   // [memory] heap_lazy_commit: the first use of a heap page
    // A write into a range an import has frozen (ImportFreeze): wait for the import, then let the write run again (the page is
    // read-write again, or armed and handled below on the next fault).
    if (is_write && freeze_overlaps(addr, addr + 1)) {
        for (int i = 0; freeze_overlaps(addr, addr + 1); ++i) backoff(i, 64);
        return FaultAction::Retry;
    }
retry:
    const uint64_t generation = g_generation.load(std::memory_order_seq_cst);
    nxrt::HitchTimer ht(nxrt::kHpFaults);      // the hitch line: time in this handler (a wait for arm's exclusive lock included)
    // A guarded page (read or write): the owner makes it current first (outside every lock: it may wait for the GPU). A write then faults
    // again on the read-only page and is tracked as usual.
    if (guarded_at(addr)) {
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);   // still guarded (no handler, or it found nothing): read-only again, as it is
        return FaultAction::Retry;
    }
    if (!is_write) {
        // a guard dropped by another thread since the access: the page is readable again, let the read retry
        const os::Prot pr = page_prot(addr);
        if (readable(pr)) {
            bool in_region = false;
            g_busy.fetch_add(1, std::memory_order_seq_cst);
            for (RegionCursor cursor; Region* r = cursor.next();) {
                if (addr >= r->base && addr < r->base + r->npages * kPage) { in_region = true; break; }
            }
            g_busy.fetch_sub(1, std::memory_order_seq_cst);
            if (in_region) return FaultAction::Retry;
        }
        if (pr == os::Prot::None && guarded_at(addr)) {    // dropped and guarded again since the check above
            g_guard_faults.fetch_add(1, std::memory_order_relaxed);
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
            drop_guard(addr & ~(kPage - 1), kPage);
            return FaultAction::Retry;
        }
        const int decision = final_retry(addr, is_write, generation);
        if (decision == 1) return FaultAction::Retry;
        if (decision == -1) goto retry;
        return FaultAction::Continue;
    }
    bool ours = false, guarded_now = false, frozen = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    // Pass 0 releases the page in the regions that armed it (usually one). Only when none did (another thread released it meanwhile) does
    // pass 1 ask release_page's slow path in every region: a VirtualQuery over the heap view (milliseconds), which the whole-heap texture
    // region paid for every fault on a pool copy's page, under its shared lock (notes/pacing.md).
    for (int pass = 0; pass < 2 && !ours && !guarded_now && !frozen; ++pass) {
        for (RegionCursor cursor; Region* r = cursor.next();) {
            if (addr < r->base || addr >= r->base + r->npages * kPage) continue;
            SharedLock lk(r);
            // A freeze may have started since the first check. Retry outside
            // the locks so the importer can finish before this page is opened.
            if (freeze_overlaps(addr, addr + 1)) { frozen = true; break; }
            const uint64_t pg = (addr - r->base) / kPage;
            // guard() (exclusive lock) may have guarded the page since guarded_at above: under the shared lock the bit is final. Releasing a
            // guarded page cleared its armed bit and left it no-access with nobody to claim the fault (a crash in Dagsion, notes/pacing.md).
            if (test(r->guard.get(), pg)) { guarded_now = true; continue; }
            if (pass == 0 && !test(r->prot.get(), pg)) continue;
            const bool mine = release_page(r, pg);
            if (mine) {
                fault_stat(r, addr);
#ifndef _WIN32
                if (out_of_mappings()) release_ahead(r, pg, r->npages, true);
#endif
                if (pass == 0 && coalesce_on()) {      // neighbouring pages written in order: release the next ones with this one
                    thread_local const Region* t_r = nullptr;
                    thread_local uint64_t t_pg = 0, t_run = 0;
                    t_run = t_r == r && pg == t_pg + 1 ? t_run + 1 : 1;
                    t_r = r;
                    t_pg = pg;
                    if (t_run >= 3) {
                        const uint64_t n = t_run >= 5 ? 16 : 8;
                        release_ahead(r, pg, n);
                        t_pg = pg + n;      // a write that goes on past the released pages faults on the next one: still in order
                    }
                }
            }
            ours |= mine;
        }
    }
    if (frozen || (!ours && freeze_overlaps(addr, addr + 1))) {
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        return FaultAction::Retry;
    }
    if (guarded_now) {     // the guard fault as above; the write then faults again on the armed page and is released as usual
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);
        return FaultAction::Retry;
    }
    if (!ours) {
        const int decision = final_retry(addr, is_write, generation);
        ours = decision == 1;
        if (decision == -1) {
            g_busy.fetch_sub(1, std::memory_order_seq_cst);
            goto retry; // a replacement region may now own the protection
        }
    }
    if (!ours && handler_may_log()) {   // a write fault in a tracked region that no region claims: what each one holds for the page (the crash report follows)
        const os::Prot pr = page_prot(addr);
        for (RegionCursor cursor; Region* r = cursor.next();) {
            if (addr < r->base || addr >= r->base + r->npages * kPage) continue;
            const uint64_t pg = (addr - r->base) / kPage;
            NXLOG_E(kTag, "unclaimed write fault at %llx (protection %d): region %llx (+%llu pages) prot %d valid %d guard %d ban %d releasing %d",
                    static_cast<unsigned long long>(addr), static_cast<int>(pr), static_cast<unsigned long long>(r->base),
                    static_cast<unsigned long long>(r->npages), test(r->prot.get(), pg), test(r->valid.get(), pg), test(r->guard.get(), pg),
                    test(r->ban.get(), pg), static_cast<int>(r->releasing[pg].load()));
        }
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    if (!ours && heap_write_landed_late(addr)) return FaultAction::Retry;
    if (!ours) return FaultAction::Continue;
    g_faults.fetch_add(1, std::memory_order_relaxed);
    return FaultAction::Retry;
}

// Calls fn(region, first page, count) for the part of [addr, addr + size) inside every published region.
template <class Fn>
void for_regions(uint64_t addr, uint64_t size, Fn&& fn) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    for (RegionCursor cursor; Region* r = cursor.next();) {
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        SharedLock lk(r);
        fn(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

void drop_guard(uint64_t addr, uint64_t size) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    for (RegionCursor cursor; Region* r = cursor.next();) {
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        if (!any_set(r->guard.get(), first, last - first + 1)) continue;
        ExclusiveLock lk(r);
        unguard_locked(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

struct Gauges {
    Gauges() {
        nxrt::gauge_register("mem.ww.faults", [] { return static_cast<int64_t>(g_faults.load(std::memory_order_relaxed)); });
        nxrt::gauge_register("mem.ww.regions", [] { return static_cast<int64_t>(g_live.load(std::memory_order_relaxed)); });
    }
    ~Gauges() {
        nxrt::gauge_unregister("mem.ww.faults");
        nxrt::gauge_unregister("mem.ww.regions");
    }
};
Gauges g_gauges;

// Installs the fault handler once (g_mu held); false when it could not be. Reads the handler's settings first, outside it.
bool install_handler_locked() {
    if (g_veh) return true;
    bool stats = config_get_bool("diag", "ww_stats", false);
#ifndef _WIN32
    // fault_stat locks, allocates and logs: not safe in a POSIX signal handler (a thread interrupted while holding the allocator's or the
    // log's lock would deadlock). Windows only until it counts into preallocated lock-free slots.
    if (stats) NXLOG_W("ww", "[diag] ww_stats is not available on this platform (the fault handler is a signal handler): off");
    stats = false;
#endif
    g_ww_stats.store(stats, std::memory_order_relaxed);
#ifndef _WIN32
    make_spare_mappings();
#endif
    g_veh = os::direct::install_heap_handler<on_fault>(20);
    return g_veh != nullptr;
}

}  // namespace

Region* region_create(uint64_t addr, uint64_t size, const char* owner) {
    if (!size || addr < kHeapBase || addr - kHeapBase >= kHeapMax ||
        size > kHeapMax - (addr - kHeapBase) || !heap_exists()) return nullptr;
    const uint64_t start = addr & ~(kPage - 1), end = (addr + size + kPage - 1) & ~(kPage - 1);
    if (start < kHeapBase || end > kHeapBase + heap_reserved()) return nullptr;
    g_coalesce.store(config_get_bool("memory", "write_watch_coalesce", true), std::memory_order_relaxed);
    auto r = std::make_unique<Region>();
    r->owner = owner ? owner : "unspecified";
    r->base = start;
    r->npages = (end - start) / kPage;
    r->nwords = (r->npages + 63) / 64;
    for (auto* bm : {&r->prot, &r->valid, &r->written, &r->ban, &r->guard}) {
        bm->reset(new std::atomic<uint64_t>[r->nwords]);
        for (uint64_t i = 0; i < r->nwords; ++i) (*bm)[i].store(0, std::memory_order_relaxed);
    }
    r->releasing.reset(new std::atomic<uint16_t>[r->npages]);
    for (uint64_t i = 0; i < r->npages; ++i) r->releasing[i].store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!install_handler_locked()) {
            NXLOG_W(kTag, "no fault handler could be installed: no write tracking");
            return nullptr;
        }
        SlotBlock* block = &g_slots;
        for (;;) {
            int slot = 0;
            while (slot < kSlotsPerBlock && block->slots[slot].load(std::memory_order_seq_cst)) ++slot;
            if (slot < kSlotsPerBlock) {
                r->slot = &block->slots[slot];
                r->slot->store(r.get(), std::memory_order_seq_cst);
                if (slot >= block->hi.load()) block->hi.store(slot + 1, std::memory_order_seq_cst);
                break;
            }
            SlotBlock* next = block->next.load(std::memory_order_acquire);
            if (!next) {
                next = new SlotBlock;
                block->next.store(next, std::memory_order_release);
            }
            block = next;
        }
        g_live.fetch_add(1, std::memory_order_seq_cst);
        g_generation.fetch_add(1, std::memory_order_seq_cst);
    }
    // Pages that another view shows can never be tracked. Published first, so an alias made from now on bans them through ban_section.
    std::vector<std::pair<uint64_t, uint64_t>> views;
    heap_alias_ranges(views);
    for (const auto& v : views) {
        const uint64_t lo = std::max(start, kHeapBase + v.first), hi = std::min(end, kHeapBase + v.first + v.second);
        if (lo < hi) set_bits(r->ban.get(), (lo - start) / kPage, (hi - lo) / kPage, true);
    }
    return r.release();
}

void region_destroy(Region* r) {
    if (!r) return;
    // Give protection back to the guest or transfer it to a covering import before unpublishing.
    {
    ExclusiveLock lk(r, true);
    r->dead = true;      // an import's scope may still be at work on it, on another thread
    // Every page this region protects: armed (read-only) or guarded (no access). A guarded page can have lost its armed bit (release_page
    // on a page that guard() took again after the caller dropped its guard, as before_os_write does outside the lock): skipped here, it
    // stayed no-access after the region was gone, with nobody to claim the fault when the memory was used again.
    const auto held = [r](uint64_t i) { return test(r->prot.get(), i) || test(r->guard.get(), i); };
    for (uint64_t p = 0; p < r->npages;) {
        if (!held(p)) { ++p; continue; }
        uint64_t q = p;
        while (q < r->npages && held(q)) ++q;
        set_bits(g_retired, (r->base - kHeapBase) / kPage + p, q - p, true);
        // Match unguard_locked: readers may check guard bits without
        // taking this lock. Restore access before publishing a clear bit.
        restore_writable(r->base + p * kPage, r->base + q * kPage, -1);
        set_bits(r->prot.get(), p, q - p, false);
        set_bits(r->guard.get(), p, q - p, false);
        p = q;
    }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        r->slot->store(nullptr, std::memory_order_seq_cst);
        g_live.fetch_sub(1, std::memory_order_seq_cst);
        g_generation.fetch_add(1, std::memory_order_seq_cst);
    }
    while (g_busy.load(std::memory_order_seq_cst) != 0) std::this_thread::yield();
    delete r;
}

std::string describe_page(uint64_t addr) {
    std::string out;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    unsigned matches = 0;
    for (RegionCursor cursor; Region* r = cursor.next();) {
        if (addr < r->base || addr - r->base >= r->npages * kPage) continue;
        const uint64_t pg = (addr - r->base) / kPage;
        char line[256];
        std::snprintf(line, sizeof line, "  write-watch owner=%s base=0x%llx pages=%llu page=%llu prot=%d valid=%d guard=%d ban=%d releasing=%u\n",
            r->owner, (unsigned long long)r->base, (unsigned long long)r->npages, (unsigned long long)pg,
            test(r->prot.get(), pg), test(r->valid.get(), pg), test(r->guard.get(), pg), test(r->ban.get(), pg),
            (unsigned)r->releasing[pg].load());
        out += line;
        ++matches;
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    if (!matches) out += "  write-watch owner=none\n";
    if (addr >= kHeapBase && addr - kHeapBase < kHeapMax && test(g_retired, (addr - kHeapBase) / kPage))
        out += "  write-watch retired-page history=1\n";
    return out;
}

uint64_t region_base(const Region* r) { return r ? r->base : 0; }
uint64_t region_pages(const Region* r) { return r ? r->npages : 0; }

// valid: the pages become valid as well (arm). Not so for pages that were armed before an import (ImportScope).
static bool arm_pages(Region* r, uint64_t first, uint64_t count, bool valid, bool* busy) {
    if (busy) *busy = false;
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
#ifndef _WIN32
    if (out_of_mappings()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            NXLOG_W(kTag, "the system's limit of %ld memory mappings per program is reached (vm.max_map_count): pages are no longer watched for "
                    "writes, so some textures may stay out of date until the game is started again. Raise it, for example with: "
                    "sudo sysctl vm.max_map_count=1048576", g_max_mappings.load());
        return false;
    }
#endif
    nxrt::HitchTimer ht(nxrt::kHpWwArm);
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    // The heap's page table says whether every page is committed read-write (memory.h heap_rw_pages). A VirtualQuery walk over the heap
    // view costs a walk of every page of the run of identical pages after the address (5 to 85 ms on a 10 GiB heap), under the exclusive
    // lock that the game's write faults wait for: the 70 ms frames of the hitch line's "write-watch arming" (notes/pacing.md). The table
    // is read before the lock (memory.cpp takes its lock first and region locks inside it); a change since shows in the epoch.
    const uint64_t epoch = heap_epoch();
    const int table = heap_rw_pages(a, n);
    ExclusiveLock lk(r, true);
    if (r->dead || any_set(r->ban.get(), first, count)) return false;
    // A file read (or a mapping change in memory.cpp) into these pages is in progress: leave them alone. Its scope is published before it
    // releases pages under the shared lock, so either this sees it, or its release waits for this arm and undoes it.
    if (os_write_overlaps(a, a + n) || freeze_overlaps(a, a + n)) {
        if (busy) *busy = true;
        return false;
    }
    if (table == 1 && heap_epoch() == epoch) {
        // what the walk below checks besides the table: no page read-guarded here, or read-only because another region armed it
        if (any_set(r->guard.get(), first, count)) return false;
        bool other = false;
        g_busy.fetch_add(1, std::memory_order_seq_cst);
        for (RegionCursor cursor; Region* o = cursor.next();) {
            if (other) break;
            if (o == r) continue;
            const uint64_t lo = std::max(a, o->base), end = std::min(a + n, o->base + o->npages * kPage);
            if (lo < end) other = any_set(o->prot.get(), (lo - o->base) / kPage, (end - lo) / kPage);
        }
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        if (other) return false;
    } else if (table == 0) {
        return false;
    } else {
        // every page committed read-write (the guest may have changed a protection; a page it made read-only is not ours to take)
        for (uint64_t cur = a; cur < a + n;) {
            os::VmInfo vi{};
            if (!os::direct::vm_query(reinterpret_cast<void*>(cur), &vi) || !vi.committed) return false;
            const uint64_t run_end = std::min<uint64_t>(a + n, reinterpret_cast<uint64_t>(vi.base) + vi.size);
            const bool already = vi.prot == os::Prot::R && all_set(r->prot.get(), (cur - r->base) / kPage, (run_end - cur) / kPage);
            if (vi.prot != os::Prot::RW && !already) return false;
            cur = run_end;
        }
    }
    // Under the exclusive lock no fault is handled until both bits and protection are in place; a write that faults meanwhile waits and
    // then releases the page. A write that lands before the protection does not fault, and the owner's copy (made later) still sees it.
#ifndef _WIN32
    std::vector<uint64_t> already;        // the pages of the range that are armed now
    if (any_set(r->prot.get(), first, count))
        for (uint64_t p = first; p < first + count; ++p)
            if (test(r->prot.get(), p)) already.push_back(p);
#endif
    set_bits(r->prot.get(), first, count, true);
    if (valid) set_bits(r->valid.get(), first, count, true);
    if (!os::direct::vm_protect(reinterpret_cast<void*>(a), static_cast<size_t>(n), os::Prot::R)) {
        set_bits(r->valid.get(), first, count, false);
#ifndef _WIN32
        // mprotect may have changed a part of the range, and the pages armed before stay read-only: only the others go back
        made_room(errno);
        size_t k = 0;
        for (uint64_t p = first; p < first + count;) {
            if (k < already.size() && already[k] == p) { ++k; ++p; continue; }
            const uint64_t e = k < already.size() ? already[k] : first + count;
            if (protect_surely(r->base + p * kPage, (e - p) * kPage, os::Prot::RW)) set_bits(r->prot.get(), p, e - p, false);
            p = e;
        }
        return false;
#endif
        set_bits(r->prot.get(), first, count, false);
        return false;
    }
    g_generation.fetch_add(1, std::memory_order_seq_cst);
    return true;
}

bool arm(Region* r, uint64_t first, uint64_t count, bool* busy) { return arm_pages(r, first, count, true, busy); }

bool all_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->valid.get(), first, count);
}

bool page_valid(const Region* r, uint64_t page) { return r && page < r->npages && test(r->valid.get(), page); }
bool any_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages) return false;
    const uint64_t end = first + std::min(count, r->npages - first);
    for (uint64_t p = first; p < end;) {
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (r->valid[p >> 6].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}
bool page_banned(const Region* r, uint64_t page) { return !r || page >= r->npages || test(r->ban.get(), page); }

void invalidate(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    if (count) set_bits(r->valid.get(), first, count, false);
}

void set_guard_handler(GuardHandler fn) { g_guard_fn.store(fn, std::memory_order_release); }

bool guard(Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
#ifndef _WIN32
    if (out_of_mappings()) return false;
#endif
    ExclusiveLock lk(r);
    if (!all_set(r->prot.get(), first, count) || any_set(r->ban.get(), first, count)) return false;
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    if (os_write_overlaps(a, a + n) || freeze_overlaps(a, a + n)) return false;
    // region_create confines every region to the primary heap. Publish
    // all candidates before setting any live bit or changing protection.
    const uint64_t block = (a - kHeapBase) / kAllocGranularity;
    const uint64_t last = (a - kHeapBase + n - 1) / kAllocGranularity;
    set_bits(g_guard_candidates, block, last - block + 1, true);
    set_bits(r->guard.get(), first, count, true);
    g_guard_epoch.fetch_add(1, std::memory_order_seq_cst);
    if (!os::direct::vm_protect(reinterpret_cast<void*>(a), static_cast<size_t>(n), os::Prot::None)) {
        protect_surely(a, n, os::Prot::R);
        set_bits(r->guard.get(), first, count, false);
        return false;
    }
    return true;
}

void unguard(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    if (!count || !any_set(r->guard.get(), first, count)) return;
    ExclusiveLock lk(r);
    unguard_locked(r, first, count);
}

bool all_armed(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->prot.get(), first, count);
}

bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt) {
    if (!r || !alt || !count || first >= r->npages || count > r->npages - first) return false;
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        const uint64_t ok = r->valid[w].load(std::memory_order_acquire) |
                            (r->prot[w].load(std::memory_order_acquire) & alt[w].load(std::memory_order_acquire));
        if ((ok & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

uint64_t guard_epoch() { return g_guard_epoch.load(std::memory_order_seq_cst); }
uint64_t guard_faults() { return g_guard_faults.load(std::memory_order_relaxed); }

void take_written_if_any(Region* r, std::vector<uint64_t>& out) {
    if (!r || !r->any_written.exchange(false, std::memory_order_acq_rel)) return;
    take_written(r, out);
}

uint64_t count_valid(const Region* r) {
    if (!r) return 0;
    uint64_t n = 0;
    for (uint64_t w = 0; w < r->nwords; ++w) n += static_cast<uint64_t>(__builtin_popcountll(r->valid[w].load(std::memory_order_relaxed)));
    return n;
}

uint64_t armed_stretches(const Region* r) {
    if (!r) return 0;
    uint64_t n = 0, before = 0;      // before: the page in front of the word is armed
    for (uint64_t w = 0; w < r->nwords; ++w) {
        const uint64_t v = r->prot[w].load(std::memory_order_relaxed);
        n += static_cast<uint64_t>(__builtin_popcountll(v & ~(v << 1 | before)));
        before = v >> 63;
    }
    return n;
}

int64_t mapping_limit() {
#ifdef _WIN32
    return 0;
#else
    return g_max_mappings.load(std::memory_order_acquire);
#endif
}

void take_written(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    for (uint64_t w = 0; w < r->nwords; ++w) {
        if (!r->written[w].load(std::memory_order_relaxed)) continue;
        uint64_t v = r->written[w].exchange(0, std::memory_order_acq_rel);
        while (v) {
            const unsigned long b = static_cast<unsigned long>(__builtin_ctzll(v));
            v &= v - 1;
            const uint64_t page = w * 64 + b;
            if (page < r->npages) out.push_back(page);
        }
    }
}

namespace {
// An OS-call slot over [p, p + n) (OsWriteScope, OsReadScope): arm() and guard() leave the range alone while it is held.
int os_slot_acquire(const void* p, uint64_t n) {
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = (reinterpret_cast<uint64_t>(p) + n + kPage - 1) & ~(kPage - 1);
    for (int i = 0; i < kOsSlots; ++i) {
        uint64_t expect = 0;
        if (g_os[i].hi.load(std::memory_order_relaxed) == 0 && g_os[i].lo.compare_exchange_strong(expect, lo | 1, std::memory_order_seq_cst)) {
            g_os[i].lo.store(lo, std::memory_order_seq_cst);
            g_os[i].hi.store(hi, std::memory_order_seq_cst);
            return i;
        }
    }
    g_os_overflow.fetch_add(1, std::memory_order_seq_cst);
    return kOsSlots;
}

void os_slot_release(int slot) {
    if (slot < 0) return;
    if (slot == kOsSlots) {
        g_os_overflow.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    g_os[slot].hi.store(0, std::memory_order_seq_cst);
    g_os[slot].lo.store(0, std::memory_order_seq_cst);
}

// The same once no import has frozen a page of the range.
int os_slot_after_freezes(const void* p, uint64_t n) {
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = (reinterpret_cast<uint64_t>(p) + n + kPage - 1) & ~(kPage - 1);
    for (int i = 0;; ++i) {      // the operating system's write would fail on a page an import froze: wait for the import
        {
            std::lock_guard<std::mutex> lk(g_scope_mu);
            if (!freeze_overlaps(lo, hi)) return os_slot_acquire(p, n);
        }
        os::direct::sleep_for_ms(i < 1000 ? 0 : 1);
    }
}
}  // namespace

OsWriteScope::OsWriteScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_after_freezes(p, n);
    before_os_write(p, n);
}

namespace {
// An armed page becomes writable without counting as written; false when it was not armed or stays read-only. The caller holds the region's
// lock shared. A writer that faults on it meanwhile sees the count (release_page) and waits for the protection.
bool release_unwritten(Region* r, uint64_t page) {
    const uint64_t b = bit(page), w = page >> 6;
    std::atomic<uint16_t>& rel = r->releasing[page];
    rel.fetch_add(1, std::memory_order_seq_cst);
    bool ok = (r->prot[w].fetch_and(~b, std::memory_order_acq_rel) & b) != 0;
    if (ok) {
        r->valid[w].fetch_and(~b, std::memory_order_acq_rel);
        if (!protect_surely(r->base + page * kPage, kPage, os::Prot::RW)) {
            r->prot[w].fetch_or(b, std::memory_order_acq_rel);
            ok = false;
        }
    }
    rel.fetch_sub(1, std::memory_order_seq_cst);
    return ok;
}

// Every page whose bit another thread has cleared is writable when this returns: releasers hold the lock shared until then.
void wait_for_releases() {
    g_transitions.lock();
    g_transitions.unlock();
}

// False also when the page can no longer be read: the game may take it away at any time.
bool same_page(uint64_t addr, const uint8_t* bytes) {
    uint8_t now[kPage];
    return os::vm_read_guarded(reinterpret_cast<const void*>(addr), now, kPage) && std::memcmp(now, bytes, kPage) == 0;
}

// n neighbouring pages after an import: armed again and compared with what they held. A page that cannot be armed now counts as written, as
// nobody watches it; the others of its run do not. arm = false: only compared. The caller is counted in g_busy.
void watch_again(Region* r, uint64_t first, size_t n, const uint8_t* bytes, bool arm) {
    const bool armed = !arm || arm_pages(r, first, n, false, nullptr);
    if (!armed && n > 1 && !r->dead && !g_os_overflow.load(std::memory_order_seq_cst)
#ifndef _WIN32
        && !out_of_mappings()
#endif
    ) {
        watch_again(r, first, n / 2, bytes, arm);
        watch_again(r, first + n / 2, n - n / 2, bytes + n / 2 * kPage, arm);
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        if (armed && same_page(r->base + (first + i) * kPage, bytes + i * kPage)) continue;
        r->written[(first + i) >> 6].fetch_or(bit(first + i), std::memory_order_acq_rel);
        r->any_written.store(true, std::memory_order_release);
    }
}
}  // namespace

ImportScope::ImportScope(const void* p, uint64_t n, bool again) : again_(again) {
    if (!n) return;
    slot_ = os_slot_after_freezes(p, n);      // from here on no page of the range is armed or guarded
    const uint64_t lo = reinterpret_cast<uint64_t>(p);
    size_t armed = 0;
    bool guarded = any_guarded(lo, lo + n);
    do {
        if (guarded) before_os_read(p, n);      // guarded pages: current, and armed again
        guarded = false;
        armed = 0;
        for_regions(lo, n, [&](Region* r, uint64_t first, uint64_t count) {
            guarded |= any_set(r->guard.get(), first, count);      // guard() may have looked before the slot was published: once more
            for (uint64_t q = first; q < first + count; ++q) armed += test(r->prot.get(), q);
        });
    } while (guarded);
    if (!armed) {
        wait_for_releases();
        return;
    }
    try {
        kept_.reserve(armed);
        bytes_.resize(armed * kPage);
    } catch (const std::bad_alloc&) {
        kept_ = {};
        before_os_write(p, n);                // they count as written instead
        wait_for_releases();
        return;
    }
    for_regions(lo, n, [&](Region* r, uint64_t first, uint64_t count) {
        for (uint64_t q = first; q < first + count && kept_.size() < armed; ++q) {
            if (!test(r->prot.get(), q)) continue;
            // An armed page keeps its bytes until its bit goes: a write that comes first takes the bit, and the page is not kept.
            // Read by a call that cannot fault: the fault handler takes the locks held here.
            if (!os::vm_read_guarded(reinterpret_cast<const void*>(r->base + q * kPage), bytes_.data() + kept_.size() * kPage, kPage)) release_page(r, q);
            else if (release_unwritten(r, q)) kept_.push_back({r, r->base, q});
        }
    });
    wait_for_releases();
}

ImportScope::~ImportScope() {
    os_slot_release(slot_);
    for (size_t i = 0; i < kept_.size();) {
        const Kept& k = kept_[i];
        size_t j = i + 1;
        while (j < kept_.size() && kept_[j].r == k.r && kept_[j].page == k.page + (j - i)) ++j;
        g_busy.fetch_add(1, std::memory_order_seq_cst);      // region_destroy waits until this is done with the region
        for (RegionCursor cursor; Region* r = cursor.next();) {
            if (r != k.r) continue;
            if (r->base != k.base || k.page + (j - i) > r->npages) break;      // another region at the same address by now
            watch_again(r, k.page, j - i, bytes_.data() + i * kPage, again_);
            break;
        }
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        i = j;
    }
}

ImportFreeze::ImportFreeze(const void* p, uint64_t n) {
    if (!n || !heap_exists()) return;
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = (reinterpret_cast<uint64_t>(p) + n + kPage - 1) & ~(kPage - 1);
    if (lo < kHeapBase || hi > kHeapBase + heap_reserved()) return;      // only the heap's primary view (the import goes through another)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!install_handler_locked()) return;
    }
    for (int i = 0; slot_ < 0; ++i) {   // after the file reads in progress there; then no new one starts until the end
        {
            std::lock_guard<std::mutex> lk(g_scope_mu);
            if (!os_write_overlaps(lo, hi)) {
                for (int k = 0; k < kFreezeSlots; ++k) {
                    uint64_t expect = 0;
                    if (g_frz[k].hi.load(std::memory_order_relaxed) == 0 && g_frz[k].lo.compare_exchange_strong(expect, lo | 1, std::memory_order_seq_cst)) {
                        g_frz[k].lo.store(lo, std::memory_order_seq_cst);
                        g_frz[k].hi.store(hi, std::memory_order_seq_cst);
                        g_frz_n.fetch_add(1, std::memory_order_seq_cst);
                        slot_ = k;
                        break;
                    }
                }
            }
        }
        if (slot_ < 0) os::direct::sleep_for_ms(i < 1000 ? 0 : 1);
    }
    // [memory] freeze_table (default on): when the heap's page table says every page of the range is committed read-write (the guest's own
    // protection), the read-write runs are the pages no region has armed or guarded (our read-only pages, by their bits), and no VirtualQuery
    // is needed. Each VirtualQuery on the heap's section view walks the whole run of identical pages after the address (5 to 85 ms on a 10 GiB
    // heap), and this loop ran under the exclusive lock that arm() and every write fault wait for: render-thread frames of 200-500 ms with
    // "write-watch arming" 180 ms next to each pool import. The table is read before the lock (memory.cpp takes its lock first and the
    // tracker's inside it); a change since shows in the epoch, and then, or with another freeze over the range, the walk is done as before.
    const bool use_table = config_get_bool("memory", "freeze_table", true);   // read per freeze (imports are rare): the tests switch it
    const uint64_t epoch = use_table ? heap_epoch() : 0;
    const int table = use_table ? heap_rw_pages(lo, hi - lo) : -1;
    // Exclusive against arm() and region destruction: the read-write runs found here are ours until the destructor gives them back.
    g_transitions.lock();
    bool done = false;
    if (table == 1 && heap_epoch() == epoch) {
        bool other = false;
        for (int k = 0; k < kFreezeSlots && !other; ++k) {
            if (k == slot_) continue;
            const uint64_t h = g_frz[k].hi.load(std::memory_order_seq_cst);
            other = h && g_frz[k].lo.load(std::memory_order_seq_cst) < hi && lo < h;
        }
        if (!other) {
            const uint64_t np = (hi - lo) / kPage;
            std::vector<uint64_t> ours((np + 63) / 64, 0);   // pages read-only (or no-access) because a region armed or guarded them
            g_busy.fetch_add(1, std::memory_order_seq_cst);
            for (RegionCursor cursor; Region* r = cursor.next();) {
                const uint64_t rlo = std::max(lo, r->base), rhi = std::min(hi, r->base + r->npages * kPage);
                for (uint64_t a = rlo; a < rhi; a += kPage)
                    if (test(r->prot.get(), (a - r->base) / kPage)) {
                        const uint64_t q = (a - lo) / kPage;
                        ours[q >> 6] |= uint64_t{1} << (q & 63);
                    }
            }
            g_busy.fetch_sub(1, std::memory_order_seq_cst);
            for (uint64_t q = 0; q < np;) {
                while (q < np && (ours[q >> 6] >> (q & 63) & 1)) ++q;
                const uint64_t s = q;
                while (q < np && !(ours[q >> 6] >> (q & 63) & 1)) ++q;
                if (q > s) {
                    const uint64_t a = lo + s * kPage, e = lo + q * kPage;
                    if (protect_surely(a, e - a, os::Prot::R)) g_restore[slot_].emplace_back(a, e);
#ifndef _WIN32
                    else protect_surely(a, e - a, os::Prot::RW);      // a part of the run may have changed
#endif
                }
            }
            done = true;
            g_freeze_table_hits.fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (uint64_t a = lo; !done && a < hi;) {
        os::VmInfo vi{};
        if (!os::direct::vm_query(reinterpret_cast<void*>(a), &vi)) break;
        const uint64_t end = std::min<uint64_t>(hi, reinterpret_cast<uint64_t>(vi.base) + vi.size);
        if (vi.committed && vi.prot == os::Prot::RW && protect_surely(a, end - a, os::Prot::R))
            g_restore[slot_].emplace_back(a, end);
#ifndef _WIN32
        else if (vi.committed && vi.prot == os::Prot::RW) protect_surely(a, end - a, os::Prot::RW);
#endif
        a = end;
    }
    g_protected[slot_] = true;
    g_transitions.unlock();
}

uint64_t freeze_table_hits() { return g_freeze_table_hits.load(std::memory_order_relaxed); }

NXRT_ATOMIC_TARGET bool any_guarded(uint64_t lo, uint64_t hi) {
    if (hi <= lo || hi <= kHeapBase || lo >= kHeapBase + kHeapMax) return false;
    const uint64_t first = (std::max(lo, kHeapBase) - kHeapBase) / kAllocGranularity;
    const uint64_t last = (std::min(hi, kHeapBase + kHeapMax) - 1 - kHeapBase) / kAllocGranularity;
    if (first == last ? !test(g_guard_candidates, first)
                      : !any_set(g_guard_candidates, first, last - first + 1)) return false;
    bool any = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    for (RegionCursor cursor; Region* r = cursor.next();) {
        if (any) break;
        const uint64_t a = std::max(lo, r->base), e = std::min(hi, r->base + r->npages * kPage);
        if (a < e) {
            const uint64_t p = (a - r->base) / kPage, q = (e - 1 - r->base) / kPage;
            any = any_set(r->guard.get(), p, q - p + 1);
        }
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return any;
}

bool any_held(uint64_t lo, uint64_t hi) {
    bool any = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    for (RegionCursor cursor; Region* r = cursor.next();) {
        if (any) break;
        const uint64_t a = std::max(lo, r->base), e = std::min(hi, r->base + r->npages * kPage);
        if (a >= e) continue;
        const uint64_t p = (a - r->base) / kPage, q = (e - 1 - r->base) / kPage;
        any = any_set(r->prot.get(), p, q - p + 1) || any_set(r->guard.get(), p, q - p + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return any;
}

ImportFreeze::~ImportFreeze() {
    if (slot_ < 0) return;
    g_transitions.lock();
    for (const auto& run : g_restore[slot_]) restore_writable(run.first, run.second, slot_);
    g_restore[slot_].clear();
    g_protected[slot_] = false;
    // No other ending import can hand this slot a run after the list was drained.
    g_frz[slot_].hi.store(0, std::memory_order_seq_cst);
    g_frz[slot_].lo.store(0, std::memory_order_seq_cst);
    g_frz_n.fetch_sub(1, std::memory_order_seq_cst);
    g_frz_ended.fetch_add(1, std::memory_order_relaxed);
    g_transitions.unlock();
}

OsWriteScope::~OsWriteScope() { os_slot_release(slot_); }

OsReadScope::OsReadScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_acquire(p, n);   // first: guard() cannot take a page of the range back between the fetch and the OS call
    before_os_read(p, n);
}

OsReadScope::~OsReadScope() { os_slot_release(slot_); }

void before_os_read(const void* p, uint64_t n) {
    // guarded pages only: their owner makes them current and they become read-only (armed) again, which the OS can read. Armed pages
    // stay armed: a read does not change them.
    if (!n || g_live.load(std::memory_order_acquire) == 0) return;
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
    for (uint64_t a = lo; a < hi; a += kPage)
        if (guarded_at(a)) {
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
            drop_guard(a, kPage);
        }
}

void before_os_write(const void* p, uint64_t n) {
    // guarded pages first: their owner makes them current (the write may cover only part of a page), outside the region locks. A page that
    // guard() took between that and the lock (it had looked before the caller's scope was published) goes the same way once more: released
    // with its guard it would lose its armed bit and keep a newer copy that its owner still writes over the new bytes.
    for (bool again = true; again;) {
        again = false;
        if (n && g_live.load(std::memory_order_acquire) != 0) {
            const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
            // Each page is looked up in every region: over a pool of hundreds of MiB that is a noticeable stop. Most ranges never held a guard.
            if (any_guarded(lo, hi))
                for (uint64_t a = lo; a < hi; a += kPage)
                    if (guarded_at(a)) {
                        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
                        drop_guard(a, kPage);
                    }
        }
        for_regions(reinterpret_cast<uint64_t>(p), n, [&again](Region* r, uint64_t first, uint64_t count) {
            for (uint64_t q = first; q < first + count; ++q) {
                if (!test(r->prot.get(), q)) {
                    // another thread may have taken the bit and not made the page writable yet: the system's write would fail there
                    if (!r->releasing[q].load(std::memory_order_seq_cst)) continue;
                    for (int i = 0; r->releasing[q].load(std::memory_order_seq_cst); ++i) backoff(i, 50);
                    if (!test(r->prot.get(), q)) continue;
                }
                if (test(r->guard.get(), q)) again = true;      // under the shared lock the bit is final
                else release_page(r, q);
            }
        });
    }
}

void forget(uint64_t addr, uint64_t size, bool ban) {
    for_regions(addr, size, [ban](Region* r, uint64_t first, uint64_t count) {
        if (ban) set_bits(r->ban.get(), first, count, true);
        if (!any_set(r->prot.get(), first, count) && !any_set(r->valid.get(), first, count)) return;
        for (uint64_t q = first; q < first + count; ++q)           // guarded pages: read-only first (the owner's newer copy is dropped)
            if (test(r->guard.get(), q)) {              // protection first, then the bit (see unguard_locked)
                protect_surely(r->base + q * kPage, kPage, os::Prot::R);
                r->guard[q >> 6].fetch_and(~bit(q), std::memory_order_acq_rel);
            }
        for (uint64_t q = first; q < first + count; ++q)           // armed pages go back to read-write (the caller may then set its own)
            if (test(r->prot.get(), q)) release_page(r, q);
        set_bits(r->valid.get(), first, count, false);
        set_bits(r->written.get(), first, count, true);
        r->any_written.store(true, std::memory_order_release);   // after the bits, as release_page: take_written_if_any must see them
    });
}

void ban_section(uint64_t offset, uint64_t size) { forget(kHeapBase + offset, size, true); }

uint64_t faults() { return g_faults.load(std::memory_order_relaxed); }
uint64_t coalesced_pages() { return g_coalesced.load(std::memory_order_relaxed); }
uint64_t fault_waits() { return g_waits.load(std::memory_order_relaxed); }

}  // namespace nxrt::mem::ww

const std::atomic<uint64_t>* nxrt::mem::RecordingPages::guard_candidates() {
    return ww::g_guard_candidates;
}
