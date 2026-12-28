// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Linux: pthreads with an explicit stack size, names through pthread_setname_np (15 characters), priorities as nice
// values on the thread's kernel tid (setpriority(PRIO_PROCESS, tid)), affinity through sched_setaffinity on the tid. A thread created
// suspended waits on a futex-style gate until thread_start. The handle is shared between the creator and the thread (last one frees it).
// Every thread of the program starts with the processors and the nice value of the process and with an alternate signal stack, whichever thread
// makes it and however it is made (process_start.h): pthread_create is defined here and passes the call on to the C library, as jemalloc does.
// Sampling another thread (thread_sample, thread_get_pc_sp) uses the real-time signal SIGRTMIN+1: the handler records RIP/RSP/RBP of the
// interrupted context into a global slot and wakes the requester. Suspend / resume are unsupported (return false).
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <ucontext.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <sys/mman.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "nxrt/os/fault.h"
#include "nxrt/os/futex.h"
#include "nxrt/os/thread.h"
#include "process_start.h"

namespace nxrt::os {
namespace posix {
namespace {
struct ProcessStart {
    std::mutex mu;                // held while a thread takes these values over and while all threads are moved, so none is missed or moved twice
    cpu_set_t cpus;
    int started_nice = 0;
    std::atomic<int> nice{0};
    ProcessStart() {
        CPU_ZERO(&cpus);
        if (sched_getaffinity(getpid(), sizeof cpus, &cpus) != 0) CPU_ZERO(&cpus);
        started_nice = getpriority(PRIO_PROCESS, static_cast<id_t>(getpid()));
        nice.store(started_nice, std::memory_order_relaxed);
    }
};
ProcessStart& process_start() {
    static ProcessStart* s = new ProcessStart;   // never destroyed: threads may start while the program ends
    return *s;
}
[[maybe_unused]] const bool g_read_at_start = (process_start(), true);   // before any thread is narrowed
}  // namespace

cpu_set_t process_cpus() {
    ProcessStart& s = process_start();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.cpus;
}
namespace {
template <class F>
void each_other_thread(F f) {
    const long self = syscall(SYS_gettid);
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    while (dirent* e = readdir(d)) {
        const long tid = std::strtol(e->d_name, nullptr, 10);
        if (tid > 0 && tid != self) f(static_cast<pid_t>(tid));
    }
    closedir(d);
}
}  // namespace
bool set_process_cpus(const cpu_set_t& set) {
    ProcessStart& s = process_start();
    std::lock_guard<std::mutex> lk(s.mu);
    if (sched_setaffinity(0, sizeof set, &set) != 0) return false;
    s.cpus = set;                                     // threads made from here on
    each_other_thread([&](pid_t tid) { sched_setaffinity(tid, sizeof set, &set); });
    return true;
}
int process_nice() { return process_start().nice.load(std::memory_order_relaxed); }
void start_as_the_process(const cpu_set_t& maker) {
    ProcessStart& s = process_start();
    std::lock_guard<std::mutex> lk(s.mu);
    cpu_set_t mine;
    if (CPU_COUNT(&s.cpus) > 0 && sched_getaffinity(0, sizeof mine, &mine) == 0 && CPU_EQUAL(&mine, &maker))
        sched_setaffinity(0, sizeof s.cpus, &s.cpus);
    setpriority(PRIO_PROCESS, 0, process_nice());
}
bool move_process_nice(int shift) {
    ProcessStart& s = process_start();
    std::lock_guard<std::mutex> lk(s.mu);
    const int want = std::clamp(s.started_nice + shift, -20, 19), delta = want - s.nice.load(std::memory_order_relaxed);
    if (!delta) return true;
    errno = 0;
    const int mine = getpriority(PRIO_PROCESS, 0);
    if (setpriority(PRIO_PROCESS, 0, std::clamp(mine + delta, -20, 19)) != 0) return false;
    s.nice.store(want, std::memory_order_relaxed);    // threads made from here on
    each_other_thread([&](pid_t tid) {
        errno = 0;
        const int n = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
        if (errno == 0) setpriority(PRIO_PROCESS, static_cast<id_t>(tid), std::clamp(n + delta, -20, 19));
    });
    return true;
}
}  // namespace posix

struct Thread {
    pthread_t th{};
    std::atomic<uint32_t> tid{0};     // kernel tid, published by the thread itself when it starts
    std::atomic<uint32_t> go{1};      // 0 while created suspended
    std::atomic<int> refs{2};
    ThreadFn fn = nullptr;
    void* arg = nullptr;
    std::string name;
    Priority prio = Priority::Normal;
    void* stack_map = nullptr;        // stack mapping of a thread made with ThreadDesc::stack_below
    size_t stack_len = 0;
    bool adopted = false;             // made by thread_adopt_current: the pthread belongs to whoever created it
};

namespace {
void release(Thread* t) {
    if (t->refs.fetch_sub(1) == 1) delete t;
}
int nice_of(Priority p) {
    switch (p) {
        case Priority::Idle: return 19;
        case Priority::Lowest: return 10;
        case Priority::BelowNormal: return 5;
        case Priority::Normal: return 0;
        case Priority::AboveNormal: return -2;
        case Priority::Highest: return -5;
        case Priority::TimeCritical: return -10;
    }
    return 0;
}
// Detached threads that own a stack mapping (ThreadDesc::stack_below): not pthread_detach'ed, so that the mapping can be unmapped once they
// have ended. They are joined without blocking (reap_stacks) at the next thread_create / thread_detach.
struct DetachedStack {
    pthread_t th;
    void* map;
    size_t len;
};
std::mutex g_detached_mu;
std::vector<DetachedStack> g_detached;
void reap_stacks() {
    std::lock_guard<std::mutex> lk(g_detached_mu);
    for (size_t i = 0; i < g_detached.size();) {
        if (pthread_tryjoin_np(g_detached[i].th, nullptr) == 0) {
            munmap(g_detached[i].map, g_detached[i].len);
            g_detached[i] = g_detached.back();
            g_detached.pop_back();
        } else {
            i++;
        }
    }
}
pid_t gettid_() { return static_cast<pid_t>(syscall(SYS_gettid)); }
// The priority classes move together with the process's own value, as Windows' levels do with the priority class. When the value asked for is
// above what this user may set (RLIMIT_NICE), the thread gets the highest it may have.
bool set_nice(pid_t tid, Priority p) {
    std::lock_guard<std::mutex> lk(posix::process_start().mu);
    const int want = std::clamp(posix::process_nice() + nice_of(p), -20, 19);
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), want) == 0) return true;
    rlimit lim{};
    if ((errno != EACCES && errno != EPERM) || getrlimit(RLIMIT_NICE, &lim) != 0) return false;
    const int highest = 20 - static_cast<int>(std::min<rlim_t>(lim.rlim_cur, 40));
    errno = 0;
    const int now = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    if (errno == 0 && highest > want && highest < now) setpriority(PRIO_PROCESS, static_cast<id_t>(tid), highest);
    return false;
}

thread_local uint64_t t_own_id = 0;              // thread_current_id's answer; 0 again in a forked child
[[maybe_unused]] const int g_forked = pthread_atfork(nullptr, nullptr, [] { t_own_id = 0; });
thread_local unsigned long t_create_error = 0;   // the error of this thread's last failed pthread_create
thread_local jmp_buf* t_exit_jmp = nullptr;   // thread_exit_current's target: this thread's start routine

void* thread_main(void* p) {
    Thread* t = static_cast<Thread*>(p);
    fault_thread_init();
    t->tid.store(static_cast<uint32_t>(gettid_()));
    futex_wake_all(&t->tid);
    if (!t->name.empty()) thread_set_name(t->name.c_str());
    while (t->go.load(std::memory_order_acquire) == 0) futex_wait(&t->go, 0, UINT32_MAX);
    if (t->prio != Priority::Normal) set_nice(gettid_(), t->prio);
    jmp_buf jb;
    t_exit_jmp = &jb;
    if (setjmp(jb) == 0) t->fn(t->arg);   // thread_exit_current lands here too
    t_exit_jmp = nullptr;
    release(t);
    return nullptr;
}
bool set_affinity_tid(pid_t tid, uint64_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64 && i < CPU_SETSIZE; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    return sched_setaffinity(tid, sizeof set, &set) == 0;
}
}  // namespace

Thread* thread_create(const ThreadDesc& desc, ThreadFn fn, void* arg) {
    if (desc.stack_below) reap_stacks();
    Thread* t = new Thread;
    t->fn = fn;
    t->arg = arg;
    t->prio = desc.priority;
    if (desc.name) t->name = desc.name;
    t->go.store(desc.suspended ? 0 : 1);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (desc.stack_size) pthread_attr_setstacksize(&attr, desc.stack_size);
    if (desc.stack_below && desc.stack_size) {
        // First free spot below the limit, scanning down in steps of the stack size (MAP_FIXED_NOREPLACE never replaces a mapping).
        const size_t len = (desc.stack_size + 0xffff) & ~size_t(0xffff);
        for (uint64_t at = (desc.stack_below - len) & ~uint64_t(0xffff); at > len * 2 && !t->stack_map; at -= len) {
            void* m = mmap(reinterpret_cast<void*>(at), len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_STACK, -1, 0);
            if (m != MAP_FAILED && m == reinterpret_cast<void*>(at)) { t->stack_map = m; t->stack_len = len; }
            else if (m != MAP_FAILED) munmap(m, len);   // an old kernel ignored the flag and put it elsewhere
        }
        if (t->stack_map) {
            mprotect(t->stack_map, 4096, PROT_NONE);   // guard page at the low end
            pthread_attr_setstack(&attr, t->stack_map, t->stack_len);
        }
    }
    int rc = pthread_create(&t->th, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        t_create_error = static_cast<unsigned long>(rc);
        if (t->stack_map) munmap(t->stack_map, t->stack_len);
        delete t;
        return nullptr;
    }
    // wait for the kernel tid so thread_id() / priorities work on the returned handle
    while (t->tid.load(std::memory_order_acquire) == 0) futex_wait(&t->tid, 0, 10);
    return t;
}
unsigned long thread_create_error() { return t_create_error; }
void thread_start(Thread* t) {
    t->go.store(1, std::memory_order_release);
    futex_wake_all(&t->go);
}
void thread_join(Thread* t) {
    thread_start(t);   // a thread never started would otherwise never end
    pthread_join(t->th, nullptr);
    if (t->stack_map) munmap(t->stack_map, t->stack_len);
    t->stack_map = nullptr;
    release(t);
}
void thread_detach(Thread* t) {
    if (t->adopted) {   // never pthread_detach it: its owner still joins it
        release(t);
        return;
    }
    if (t->stack_map) {
        // not pthread_detach: the thread is joined (and its stack unmapped) by reap_stacks once it has ended
        {
            std::lock_guard<std::mutex> lk(g_detached_mu);
            g_detached.push_back({t->th, t->stack_map, t->stack_len});
        }
        t->stack_map = nullptr;
        release(t);
        reap_stacks();
        return;
    }
    pthread_detach(t->th);
    release(t);
}
uint64_t thread_id(const Thread* t) { return t->tid.load(); }
uint64_t thread_current_id() {   // asked before every guest system call: a system call here, so each thread keeps its own
    if (!t_own_id) t_own_id = static_cast<uint64_t>(gettid_());
    return t_own_id;
}
void thread_set_name(const char* name) {
    char buf[16];
    std::strncpy(buf, name, sizeof buf - 1);
    buf[sizeof buf - 1] = '\0';
    pthread_setname_np(pthread_self(), buf);
}
bool thread_set_priority(Priority p) { return set_nice(gettid_(), p); }
bool thread_set_priority(Thread* t, Priority p) { return set_nice(static_cast<pid_t>(t->tid.load()), p); }
bool thread_set_affinity(uint64_t mask) { return set_affinity_tid(gettid_(), mask); }
bool thread_set_affinity(Thread* t, uint64_t mask) { return set_affinity_tid(static_cast<pid_t>(t->tid.load()), mask); }
void thread_yield() { sched_yield(); }
[[noreturn]] void thread_exit_current() {
    if (t_exit_jmp) longjmp(*t_exit_jmp, 1);
    pthread_exit(nullptr);
}

// ---- sampling another thread -------------------------------------------------------------------------------------------------------
namespace {
// One request at a time (g_sample_mu), each with a number that travels with the signal. The handler of the targeted thread takes the request
// (`want` back to 0), fills the slot, publishes `done` last and wakes the requester. A late answer to a request that was given up finds
// another number, or none, and writes nothing.
struct SampleSlot {
    std::atomic<uint32_t> want{0};
    std::atomic<uint32_t> done{0};
    std::atomic<uint64_t> pc{0}, sp{0}, bp{0};
};
SampleSlot g_slot;
std::mutex g_sample_mu;
bool g_sample_installed = false;
uint32_t g_sample_number = 0;

int sample_signal() { return SIGRTMIN + 1; }

void on_sample(int, siginfo_t* si, void* uc) {
    const int saved_errno = errno;
    uint32_t number = static_cast<uint32_t>(si->si_value.sival_int);
    if (si->si_code != SI_QUEUE || !number || !g_slot.want.compare_exchange_strong(number, 0, std::memory_order_acq_rel)) return;
    const auto* ctx = static_cast<const ucontext_t*>(uc);
    g_slot.pc.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RIP]), std::memory_order_relaxed);
    g_slot.sp.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RSP]), std::memory_order_relaxed);
    g_slot.bp.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RBP]), std::memory_order_relaxed);
    g_slot.done.store(1, std::memory_order_release);
    futex_wake_all(&g_slot.done);
    errno = saved_errno;
}

bool install_sample_handler() {
    if (g_sample_installed) return true;
    struct sigaction sa{};
    sa.sa_sigaction = on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sample_signal(), &sa, nullptr) != 0) return false;
    g_sample_installed = true;
    return true;
}
}  // namespace

bool thread_sample(uint64_t tid, ThreadPos* out, uint32_t timeout_ms) {
    if (!tid || !out) return false;
    std::lock_guard lk(g_sample_mu);
    if (!install_sample_handler()) return false;
    g_slot.done.store(0, std::memory_order_relaxed);
    if (++g_sample_number == 0) ++g_sample_number;
    const uint32_t number = g_sample_number;
    g_slot.want.store(number, std::memory_order_release);
    siginfo_t info{};
    info.si_signo = sample_signal();
    info.si_code = SI_QUEUE;
    info.si_pid = getpid();
    info.si_uid = getuid();
    info.si_value.sival_int = static_cast<int>(number);
    if (syscall(SYS_rt_tgsigqueueinfo, getpid(), static_cast<pid_t>(tid), sample_signal(), &info) != 0) {   // no such thread
        g_slot.want.store(0, std::memory_order_relaxed);
        return false;
    }
    const uint64_t deadline_ms = timeout_ms;
    uint64_t waited_ms = 0;
    while (g_slot.done.load(std::memory_order_acquire) == 0) {
        // given up, unless the thread is answering at this moment: then it has a few stores left
        uint32_t mine = number;
        if (waited_ms >= deadline_ms && g_slot.want.compare_exchange_strong(mine, 0, std::memory_order_acq_rel)) return false;
        const uint32_t step = waited_ms >= deadline_ms ? 1 : static_cast<uint32_t>(deadline_ms - waited_ms < 5 ? deadline_ms - waited_ms : 5);
        futex_wait(&g_slot.done, 0, step ? step : 1);
        waited_ms += step ? step : 1;
    }
    out->pc = static_cast<uintptr_t>(g_slot.pc.load(std::memory_order_relaxed));
    out->sp = static_cast<uintptr_t>(g_slot.sp.load(std::memory_order_relaxed));
    out->bp = static_cast<uintptr_t>(g_slot.bp.load(std::memory_order_relaxed));
    return true;
}

bool thread_suspend(Thread*) { return false; }
bool thread_resume(Thread*) { return false; }
bool thread_get_pc_sp(Thread* t, uintptr_t* pc, uintptr_t* sp) {
    ThreadPos p;
    if (!t || !thread_sample(t->tid.load(), &p)) return false;
    if (pc) *pc = p.pc;
    if (sp) *sp = p.sp;
    return true;
}

// ---- scheduling support (kernel/sched.cpp) ----
Thread* thread_adopt_current() {
    Thread* t = new Thread;
    t->th = pthread_self();
    t->tid.store(static_cast<uint32_t>(gettid_()));
    t->adopted = true;
    t->refs.store(1);   // only the caller owns it: thread_detach frees it
    return t;
}
// nice values only go up without privilege: a priority lowered below Normal cannot be raised again
bool thread_priority_reversible() { return false; }
bool thread_set_ideal_processor(Thread*, int) { return false; }
bool thread_set_dynamic_boost(Thread*, bool) { return false; }
int thread_current_cpu() { return sched_getcpu(); }
uint64_t thread_cpu_time_ns(Thread* t) {
    clockid_t cid = CLOCK_THREAD_CPUTIME_ID;
    if (t && pthread_getcpuclockid(t->th, &cid) != 0) return 0;
    timespec ts;
    if (clock_gettime(cid, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
bool thread_set_affinity_by_id(uint64_t tid, uint64_t mask) { return set_affinity_tid(static_cast<pid_t>(tid), mask); }
bool thread_set_ideal_processor_by_id(uint64_t, int) { return false; }
int thread_ideal_processor_by_id(uint64_t) { return -1; }
Priority thread_priority_by_id(uint64_t tid) {
    errno = 0;
    const int got = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    if (errno != 0) return Priority::Normal;
    const int n = got - posix::process_nice();
    if (n >= 15) return Priority::Idle;
    if (n >= 8) return Priority::Lowest;
    if (n >= 3) return Priority::BelowNormal;
    if (n > -1) return Priority::Normal;
    if (n > -4) return Priority::AboveNormal;
    if (n > -8) return Priority::Highest;
    return Priority::TimeCritical;
}

}  // namespace nxrt::os

// ---- the start of every thread ----
namespace {
struct ThreadStart {
    void* (*fn)(void*);
    void* arg;
    cpu_set_t maker;      // the processors of the thread that made it
};
void* thread_start_routine(void* p) {
    const ThreadStart s = *static_cast<ThreadStart*>(p);
    std::free(p);
    nxrt::os::posix::start_as_the_process(s.maker);
    nxrt::os::fault_thread_init();   // a stack overflow is reported on any thread
    return s.fn(s.arg);
}
}  // namespace

extern "C" int pthread_create(pthread_t* th, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) __THROWNL {
    using Create = int (*)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    static const Create create = reinterpret_cast<Create>(dlsym(RTLD_NEXT, "pthread_create"));
    if (!create) return ENOSYS;
    auto* s = static_cast<ThreadStart*>(std::malloc(sizeof(ThreadStart)));
    if (!s) return EAGAIN;
    s->fn = fn;
    s->arg = arg;
    CPU_ZERO(&s->maker);
    sched_getaffinity(0, sizeof s->maker, &s->maker);
    const int rc = create(th, attr, thread_start_routine, s);
    if (rc != 0) std::free(s);
    return rc;
}
