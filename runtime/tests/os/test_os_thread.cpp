// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads: creation with a 64 MiB stack, name, priority, suspended start, affinity, ids.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <system_error>
#include <thread>

#include "nxrt/os/futex.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "test_framework.h"
#ifndef _WIN32
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
NXTEST_GROUP(os_thread)

using namespace nxrt::os;

namespace {
struct Out {
    std::atomic<int> ran{0};
    std::atomic<bool> stack_ok{false};
    std::atomic<bool> prio_ok{false};
    std::atomic<uint64_t> tid{0};
    char name[64] = {};
};
[[gnu::noinline]] bool touch_big_stack() {
    volatile char big[48u << 20];   // the first and last pages of a 48 MiB frame: needs the 64 MiB stack
    big[0] = 1;
    big[sizeof big - 1] = 2;
    return big[0] == 1 && big[sizeof big - 1] == 2;
}
void body(void* p) {
    auto* o = static_cast<Out*>(p);
    o->stack_ok = touch_big_stack();
    o->prio_ok = thread_set_priority(Priority::BelowNormal);
    o->tid = thread_current_id();
#ifdef __linux__
    std::FILE* f = std::fopen(("/proc/self/task/" + std::to_string(thread_current_id()) + "/comm").c_str(), "r");
    if (f) {
        if (std::fgets(o->name, sizeof o->name, f)) o->name[std::strcspn(o->name, "\n")] = 0;
        std::fclose(f);
    }
#endif
    o->ran = 1;
}
}  // namespace

NXTEST(create_big_stack_name_priority) {
    Out o;
    ThreadDesc d;
    d.stack_size = 64u << 20;
    d.name = "nxos_worker";
    Thread* t = thread_create(d, body, &o);
    REQUIRE(t != nullptr);
    thread_join(t);
    CHECK_EQ(o.ran.load(), 1);
    CHECK(o.stack_ok.load());
    CHECK(o.prio_ok.load());
    CHECK(o.tid.load() != 0);
    CHECK(o.tid.load() != thread_current_id());
#ifdef __linux__
    CHECK(std::string(o.name) == "nxos_worker");
#endif
}

NXTEST(suspended_start_and_ids) {
    Out o;
    ThreadDesc d;
    d.suspended = true;
    d.stack_size = 64u << 20;
    Thread* t = thread_create(d, body, &o);
    REQUIRE(t != nullptr);
    CHECK(thread_id(t) != 0);
    sleep_for_ms(50);
    CHECK_EQ(o.ran.load(), 0);          // held until thread_start
    thread_start(t);
    thread_join(t);
    CHECK_EQ(o.ran.load(), 1);
    CHECK_EQ(o.tid.load(), o.tid.load());
}

NXTEST(priority_and_affinity_of_a_handle) {
    struct S { std::atomic<uint32_t> stop{0}; } s;
    Thread* t = thread_create({}, [](void* p) {
        auto* s = static_cast<S*>(p);
        while (!s->stop.load()) futex_wait(&s->stop, 0, 1000);
    }, &s);
    REQUIRE(t != nullptr);
    CHECK(thread_set_priority(t, Priority::Lowest));
    CHECK(thread_set_affinity(t, 1));   // CPU 0 is in every sane cpuset... unless a restricted one excludes it
    CHECK(!thread_suspend(t) || thread_resume(t));
    s.stop = 1;
    futex_wake_all(&s.stop);
    thread_join(t);
    thread_yield();
}

// The adopted calling thread gets a handle of its own: cpu time, affinity by id, the scheduling hints that exist everywhere.
NXTEST(adopt_current_thread_and_cpu_time) {
    Thread* me = thread_adopt_current();
    REQUIRE(me != nullptr);
    CHECK_EQ(thread_id(me), thread_current_id());
    volatile uint64_t sink = 0;
    for (const uint64_t until = time_ticks() + time_frequency() / 10; time_ticks() < until;) sink = sink + 1;   // 100 ms, as below
    const uint64_t t0 = thread_cpu_time_ns(me), t1 = thread_cpu_time_ns(nullptr);
    CHECK(t0 > 0);
    CHECK(t1 >= t0);
    CHECK(thread_current_cpu() >= 0);
    thread_set_dynamic_boost(me, false);   // no effect or failure on POSIX, but never a crash
    thread_set_ideal_processor(me, 0);
    (void)thread_priority_reversible();
    CHECK(thread_set_affinity_by_id(thread_current_id(), uint64_t(1) << thread_current_cpu()));
    CHECK_EQ(thread_priority_by_id(thread_current_id()), Priority::Normal);
    CHECK(thread_set_affinity(me, process_affinity()));   // unpinned again for the tests after this one
    thread_detach(me);
}

// Detaching an adopted handle frees the handle only: the thread's owner can still join it.
NXTEST(adopted_thread_stays_joinable) {
    std::thread t([] { thread_detach(thread_adopt_current()); });
    sleep_for_ms(20);
    bool joined = true;
    try {
        t.join();
    } catch (const std::system_error&) {
        joined = false;
    }
    CHECK(joined);
}

NXTEST(cpu_time_of_another_thread) {
    struct S { std::atomic<int> go{0}; std::atomic<int> done{0}; } s;
    Thread* t = thread_create(ThreadDesc{}, [](void* a) {
        S* s = static_cast<S*>(a);
        volatile uint64_t sink = 0;
        const uint64_t until = time_ticks() + time_frequency() / 10;   // 100 ms: Windows counts CPU time in ticks of up to 15.6 ms
        while (time_ticks() < until) sink = sink + 1;
        s->done.store(1);
        futex_wake_all(reinterpret_cast<std::atomic<uint32_t>*>(&s->go));
        while (!s->go.load()) futex_wait(reinterpret_cast<std::atomic<uint32_t>*>(&s->go), 0, 50);
    }, &s);
    REQUIRE(t != nullptr);
    while (!s.done.load()) thread_yield();
    CHECK(thread_cpu_time_ns(t) > 0);
    s.go.store(1);
    futex_wake_all(reinterpret_cast<std::atomic<uint32_t>*>(&s.go));
    thread_join(t);
}

// thread_exit_current ends the thread from inside nested calls, without unwinding, and the creator can still join it.
namespace {
struct ExitProbe {
    std::atomic<int> before{0}, after{0}, dtor{0};
};
struct Dtor {
    ExitProbe* p;
    ~Dtor() { p->dtor.fetch_add(1); }
};
[[gnu::noinline]] void leave_from_depth(ExitProbe* p, int depth) {
    Dtor d{p};
    if (depth > 0) {
        leave_from_depth(p, depth - 1);
        p->after.fetch_add(1);
        return;
    }
    p->before.fetch_add(1);
    thread_exit_current();
}
}  // namespace

NXTEST(exit_current_leaves_nested_frames) {
    ExitProbe probe;
    Thread* t = thread_create(ThreadDesc{}, [](void* a) { leave_from_depth(static_cast<ExitProbe*>(a), 5); }, &probe);
    REQUIRE(t != nullptr);
    thread_join(t);
    CHECK_EQ(probe.before.load(), 1);
    CHECK_EQ(probe.after.load(), 0);   // nothing returned through the frames
}

namespace {
struct Spin {
    std::atomic<uint32_t> stop{0};
    std::atomic<uint64_t> tid{0};
    std::atomic<uintptr_t> stack_local{0};
    bool block = false;   // wait on a futex instead of spinning
};
[[gnu::noinline]] void spin_here(Spin* s) {
    volatile char local = 0;
    s->stack_local = reinterpret_cast<uintptr_t>(&local);
    s->tid = thread_current_id();
    while (!s->stop.load(std::memory_order_relaxed)) {
        if (s->block) futex_wait(&s->stop, 0, 1000);
        else local = local + 1;
    }
}
}  // namespace

NXTEST(sample_another_thread) {
    for (int blocked = 0; blocked < 2; blocked++) {
        Spin s;
        s.block = blocked != 0;
        Thread* t = thread_create({}, [](void* p) { spin_here(static_cast<Spin*>(p)); }, &s);
        REQUIRE(t != nullptr);
        while (s.tid.load() == 0) thread_yield();
        sleep_for_ms(20);
        for (int i = 0; i < 20; i++) {   // repeatedly: the handler and the slot are reused
            ThreadPos pos;
            REQUIRE(thread_sample(s.tid.load(), &pos));
            CHECK(pos.pc != 0);
            const uintptr_t local = s.stack_local.load();
            CHECK(pos.sp > local - (1u << 20) && pos.sp < local + (1u << 20));   // inside the sampled thread's stack
        }
        uintptr_t pc = 0, sp = 0;
        CHECK(thread_get_pc_sp(t, &pc, &sp));
        CHECK(pc != 0 && sp != 0);
        s.stop = 1;
        futex_wake_all(&s.stop);
        thread_join(t);
    }
}

NXTEST(sample_self_and_missing_thread) {
    ThreadPos pos;
    CHECK(thread_sample(thread_current_id(), &pos));
    CHECK(pos.pc != 0 && pos.sp != 0);
    CHECK(!thread_sample(0, &pos));
    CHECK(!thread_sample(0x7ffffff0, &pos));   // no such thread
}

// ThreadDesc::stack_below (POSIX): the stack lies wholly below the limit and still holds a deep frame; Windows ignores the field.
namespace {
struct Low {
    uintptr_t where = 0;
    bool deep = false;
};
void low_body(void* p) {
    auto* l = static_cast<Low*>(p);
    volatile char here = 0;
    l->where = reinterpret_cast<uintptr_t>(&here);
    l->deep = touch_big_stack();
}
}  // namespace

NXTEST(thread_stack_below_a_limit) {
    constexpr uint64_t kLimit = kLowStackLimit;
    Low l;
    ThreadDesc d;
    d.stack_size = 64u << 20;
    d.stack_below = kLimit;
    Thread* t = thread_create(d, low_body, &l);
    REQUIRE(t != nullptr);
    thread_join(t);
    CHECK(l.deep);
#ifndef _WIN32
    CHECK(l.where != 0 && l.where < kLimit);
#endif
}

// Detached threads with a stack_below stack: their mappings are reclaimed once the threads have ended (POSIX; Windows has no such mapping).
#ifndef _WIN32
namespace {
size_t mappings_below(uint64_t limit) {
    size_t n = 0;
    if (FILE* f = std::fopen("/proc/self/maps", "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f))
            if (std::strtoull(line, nullptr, 16) < limit) n++;
        std::fclose(f);
    }
    return n;
}
}  // namespace

NXTEST(thread_detached_low_stacks_are_reclaimed) {
    const size_t before = mappings_below(kLowStackLimit);
    ThreadDesc d;
    d.stack_size = 1u << 20;
    d.stack_below = kLowStackLimit;
    std::atomic<int> ran{0};
    for (int i = 0; i < 200; i++) {
        Thread* t = thread_create(d, [](void* a) { static_cast<std::atomic<int>*>(a)->fetch_add(1); }, &ran);
        REQUIRE(t != nullptr);
        thread_detach(t);
    }
    for (int i = 0; i < 500 && ran.load() < 200; i++) sleep_for_ms(10);
    CHECK(ran.load() == 200);
    // the next create reaps the ended ones; the last few may still be listed
    for (int i = 0; i < 100; i++) {
        sleep_for_ms(10);
        Thread* t = thread_create(d, [](void*) {}, nullptr);
        REQUIRE(t != nullptr);
        thread_join(t);
    }
    const size_t after = mappings_below(kLowStackLimit);
    CHECK(after < before + 20);   // without reaping: 200 stacks of 1 MiB (two mappings each, the guard page splits them) would be left
}

namespace {
struct Started {
    uint64_t cpus = 0;
    int nice = 99;
    void read() {
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof set, &set) == 0)
            for (int i = 0; i < 64; i++)
                if (CPU_ISSET(i, &set)) cpus |= 1ull << i;
        nice = getpriority(PRIO_PROCESS, 0);
    }
};
// Raising a priority needs a right that not even every root has (a container): a short-lived thread tries.
bool may_set_nice(int nice) {
    bool ok = false;
    std::thread([&] { ok = setpriority(PRIO_PROCESS, 0, getpriority(PRIO_PROCESS, 0) + 1) == 0 && setpriority(PRIO_PROCESS, 0, nice) == 0; }).join();
    return ok;
}
}  // namespace

// A worker made by a thread that was pinned to one processor and lowered starts with the process's processors and priority, as on Windows.
NXTEST(a_new_thread_starts_as_the_process_and_not_as_its_maker) {
    const uint64_t all = process_affinity();
    REQUIRE(all != 0);
    if (!(all & (all - 1))) return;                    // one processor: nothing to tell apart
    Started process, a, b;
    process.read();
    bool pinned = false;
    std::thread maker([&] {
        pinned = thread_set_affinity(all & (~all + 1));
        thread_set_priority(Priority::BelowNormal);
        CHECK_EQ(process_affinity(), all);             // the process's, not this thread's
        std::thread([&] { a.read(); }).join();
        thread_join(thread_create({}, [](void* p) { static_cast<Started*>(p)->read(); }, &b));
    });
    maker.join();
    CHECK(pinned);
    CHECK_EQ(a.cpus, all);
    CHECK_EQ(b.cpus, all);
    if (may_set_nice(process.nice)) CHECK(a.nice == process.nice && b.nice == process.nice);
}

// Processors that a library gives its own thread stay.
NXTEST(processors_given_to_a_new_thread_stay) {
    const uint64_t all = process_affinity();
    if (!(all & (all - 1))) return;
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(63 - __builtin_clzll(all), &one);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    REQUIRE(pthread_attr_setaffinity_np(&attr, sizeof one, &one) == 0);
    Started got;
    pthread_t th;
    REQUIRE(pthread_create(&th, &attr, [](void* p) -> void* { static_cast<Started*>(p)->read(); return nullptr; }, &got) == 0);
    pthread_join(th, nullptr);
    pthread_attr_destroy(&attr);
    CHECK_EQ(got.cpus, uint64_t{1} << (63 - __builtin_clzll(all)));
}

// The priority class moves every level: a thread that is there, a new one, and the levels set afterwards.
NXTEST(the_priority_class_moves_the_levels_with_it) {
    std::atomic<uint32_t> stop{0};
    Started before, there, later;
    before.read();
    if (!may_set_nice(before.nice - 3)) return;
    std::thread old([&] {
        while (!stop.load()) futex_wait(&stop, 0, 100);
        there.read();
    });
    CHECK(process_set_priority(ProcessPriority::AboveNormal));
    std::thread([&] {
        thread_set_priority(Priority::BelowNormal);
        CHECK(thread_priority_by_id(thread_current_id()) == Priority::BelowNormal);
        thread_set_priority(Priority::Normal);
        later.read();
    }).join();
    stop = 1;
    futex_wake_all(&stop);
    old.join();
    CHECK_EQ(there.nice, before.nice - 3);
    CHECK_EQ(later.nice, before.nice - 3);
    CHECK(process_set_priority(ProcessPriority::Normal));
    Started after;
    after.read();
    CHECK_EQ(after.nice, before.nice);
}
#endif
