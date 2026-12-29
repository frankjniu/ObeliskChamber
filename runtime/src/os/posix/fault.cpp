// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os fault dispatch on Linux: one SIGSEGV + SIGBUS sigaction (SA_SIGINFO | SA_ONSTACK | SA_NODEFER) installed on first use.
// The registered handlers live in an append-only list sorted by priority; readers (the signal handler) walk it with acquire loads and
// skip nodes marked dead, so adding and removing needs no lock on the fault path. A handler that returns Retry makes the kernel re-run the
// faulting instruction when the signal handler returns. When none does, the previously installed action gets the signal (a chained handler
// is called, SIG_DFL is restored and the access retried so the process dies with the usual signal). Inside fault_guarded, a fault no
// repairing handler fixed leaves through the guard before any last-chance handler (kFaultLastChance: the crash report) runs. A fault inside a handler that itself
// faults, three deep, also falls to the default action instead of recursing forever.
//
// fault_step: a fault handler that changed a register sets the trap flag in the signal's saved context, so that exactly one instruction runs
// when the handler returns; the SIGTRAP after it hands the context back. What is pending is the thread's own. A signal that comes in between
// (the kernel clears the trap flag for its handler and restores it afterwards) leaves the step pending: only a fault at that very instruction,
// or its trap, ends it.
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <atomic>
#include <cstdint>
#include <cerrno>
#include <cstdlib>
#include <mutex>

#include "nxrt/os/fault.h"

namespace nxrt::os {
namespace {

struct Node {
    int priority;
    FaultHandler fn;
    void* user;
    std::atomic<bool> dead{false};
    std::atomic<Node*> next{nullptr};
};
std::mutex g_mu;
std::atomic<Node*> g_head{nullptr};   // descending priority, registration order within equal priorities; nodes are never freed
bool g_installed = false;
struct sigaction g_prev_segv, g_prev_bus;

// fault_step: the instruction that runs on its own. initial-exec: the first access from a signal handler must not allocate the block.
struct Step {
    FaultStepDone done;      // nullptr: none is pending
    uintptr_t pc;
    bool unblocked;          // SIGTRAP was blocked in the interrupted code and has to be again
};
[[gnu::tls_model("initial-exec")]] constinit thread_local Step t_step{};
constexpr greg_t kTrapFlag = 0x100;
bool g_trap_installed = false;
struct sigaction g_prev_trap;
std::atomic<TrapHandler> g_trap_handler{nullptr};

void end_step(ucontext_t* ctx, bool finished) {
    const Step s = t_step;
    t_step.done = nullptr;
    ctx->uc_mcontext.gregs[REG_EFL] &= ~kTrapFlag;
    if (s.unblocked) sigaddset(&ctx->uc_sigmask, SIGTRAP);
    s.done(ctx, finished);
}
constexpr size_t kAltStack = 256 * 1024;
thread_local int t_depth = 0;
// fault_guarded: the innermost active guard of this thread; a fault no handler fixed jumps back to it
struct Guard {
    sigjmp_buf jb;
    Guard* prev;
    int depth;     // t_depth when the guard was set: a jump out of a fault inside a handler skips that handler's own decrement
    bool (*mine)(const FaultInfo&);   // nullptr: every fault
    explicit Guard(bool (*which)(const FaultInfo&));
    ~Guard();      // also when the guarded function throws: a guard whose frame is gone must not be jumped to
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};
thread_local Guard* t_guard = nullptr;
Guard::Guard(bool (*which)(const FaultInfo&)) : prev(t_guard), depth(t_depth), mine(which) {}
Guard::~Guard() { t_guard = prev; }

// The guard that takes this fault, from the innermost outwards. `depth`: how many handlers this thread was in when it came.
Guard* taker(const FaultInfo& fi, int depth) {
    Guard* g = t_guard;
    while (g && g->mine && (depth != g->depth || !g->mine(fi))) g = g->prev;
    return g;
}

// This thread's alternate signal stack. It is freed through a pthread key and not by a thread_local destructor: registering one of those takes
// the dynamic loader's lock, and a library whose constructor starts a thread and waits for it holds that lock.
thread_local void* t_alt = nullptr;
void free_alt_stack(void* mem) {
    stack_t off{};
    off.ss_flags = SS_DISABLE;
    sigaltstack(&off, nullptr);
    munmap(mem, kAltStack);
    t_alt = nullptr;
}

void chain(int sig, siginfo_t* si, void* uc) {
    const struct sigaction& prev = sig == SIGBUS ? g_prev_bus : g_prev_segv;
    if (prev.sa_flags & SA_SIGINFO) {
        if (prev.sa_sigaction) {
            prev.sa_sigaction(sig, si, uc);
            return;
        }
    } else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
        prev.sa_handler(sig);
        return;
    }
    // default action: reinstall it and return, the access faults again and the kernel kills the process
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
}

void on_signal(int sig, siginfo_t* si, void* uc) {
    if (t_depth >= 3) {
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        return;
    }
    const int saved_errno = errno;
    auto* ctx = static_cast<ucontext_t*>(uc);
    fault_step_failed(ctx);
    // page-fault error code: bit 1 a write, bit 4 an instruction fetch
    FaultInfo fi{reinterpret_cast<uintptr_t>(si->si_addr), (ctx->uc_mcontext.gregs[REG_ERR] & 2) != 0,
                 static_cast<uintptr_t>(ctx->uc_mcontext.gregs[REG_RIP]), uc, (ctx->uc_mcontext.gregs[REG_ERR] & 0x10) != 0};
    t_depth++;
    for (Node* n = g_head.load(std::memory_order_acquire); n; n = n->next.load(std::memory_order_acquire)) {
        if (n->dead.load(std::memory_order_relaxed)) continue;
        if (n->priority <= kFaultLastChance && taker(fi, t_depth - 1)) break;   // a guarded call catches it before the crash report sees it (Windows' order)
        if (n->fn(fi, n->user) == FaultAction::Retry) {
            t_depth--;
            errno = saved_errno;
            return;
        }
    }
    t_depth--;
    if (Guard* g = taker(fi, t_depth)) {   // no handler fixed it: leave the guarded call (the mask is restored by siglongjmp)
        errno = saved_errno;
        siglongjmp(g->jb, 1);
    }
    chain(sig, si, uc);
    errno = saved_errno;
}

void on_trap(int sig, siginfo_t* si, void* uc) {
    const int saved_errno = errno;
    auto* ctx = static_cast<ucontext_t*>(uc);
    // ours: the trap flag's own trap (not int3, a hardware breakpoint or a SIGTRAP somebody sent), one instruction after the one that was let run
    const uintptr_t ran = static_cast<uintptr_t>(ctx->uc_mcontext.gregs[REG_RIP]) - t_step.pc;
    if (t_step.done && si->si_code == TRAP_TRACE && ran >= 1 && ran <= 15) {
        end_step(ctx, true);
        errno = saved_errno;
        return;
    }
    if (const TrapHandler fn = g_trap_handler.load(std::memory_order_acquire)) {
        fn(sig, si, uc);
    } else if ((g_prev_trap.sa_flags & SA_SIGINFO) && g_prev_trap.sa_sigaction) {
        g_prev_trap.sa_sigaction(sig, si, uc);
    } else if (!(g_prev_trap.sa_flags & SA_SIGINFO) && g_prev_trap.sa_handler != SIG_DFL && g_prev_trap.sa_handler != SIG_IGN) {
        g_prev_trap.sa_handler(sig);
    } else if (g_prev_trap.sa_handler != SIG_IGN || si->si_code > 0) {   // ignored: only one that was sent (the kernel's own end the process)
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        raise(sig);
    }
    errno = saved_errno;
}

bool install_trap_locked() {
    if (g_trap_installed) return true;
    struct sigaction sa{};
    sa.sa_sigaction = on_trap;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTRAP, nullptr, &g_prev_trap) != 0) return false;      // before the handler can run
    if (sigaction(SIGTRAP, &sa, nullptr) != 0) return false;
    g_trap_installed = true;
    return true;
}

bool install_locked() {
    if (g_installed) return true;
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &g_prev_segv) != 0) return false;
    if (sigaction(SIGBUS, &sa, &g_prev_bus) != 0) {
        sigaction(SIGSEGV, &g_prev_segv, nullptr);
        return false;
    }
    g_installed = true;
    return true;
}

}  // namespace

void fault_thread_init() {
    if (t_alt) return;
    static const pthread_key_t key = [] {
        pthread_key_t k{};
        if (pthread_key_create(&k, free_alt_stack) != 0) std::abort();
        return k;
    }();
    void* mem = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (mem == MAP_FAILED) return;
    stack_t ss{};
    ss.ss_sp = mem;
    ss.ss_size = kAltStack;
    if (sigaltstack(&ss, nullptr) != 0) {
        munmap(mem, kAltStack);
        return;
    }
    t_alt = mem;
    pthread_setspecific(key, mem);
}

namespace {
// the handler must be installed before the first fault, and this thread needs its alternate stack
bool guard_ready() {
    static const bool installed = [] {
        std::lock_guard lk(g_mu);
        return install_locked();
    }();
    if (installed) fault_thread_init();
    return installed;
}
}  // namespace

bool fault_guarded(void (*fn)(void*), void* arg) {
    if (!guard_ready()) {
        fn(arg);
        return true;
    }
    Guard g(nullptr);
    if (sigsetjmp(g.jb, 1) == 0) {
        t_guard = &g;
        fn(arg);
        return true;
    }
    t_depth = g.depth;
    return false;
}

bool fault_guarded_if(void (*fn)(void*), void* arg, bool (*mine)(const FaultInfo&)) {
    if (!guard_ready()) {
        fn(arg);
        return true;
    }
    Guard g(mine);
    // The signal mask is not saved, which would be a system call each time: on_signal runs with the mask of the code it interrupted
    // (SA_NODEFER, an empty sa_mask), and only a fault of the guarded code itself is taken, so there is nothing to put back.
    if (sigsetjmp(g.jb, 0) == 0) {
        t_guard = &g;
        fn(arg);
        return true;
    }
    t_depth = g.depth;
    return false;
}

void* fault_add_handler(int priority, FaultHandler fn, void* user) {
    std::lock_guard lk(g_mu);
    if (!install_locked()) return nullptr;
    fault_thread_init();   // the registering thread (usually main) can take faults on a small stack too
    Node* n = new Node{priority, fn, user};
    std::atomic<Node*>* link = &g_head;
    for (Node* cur = link->load(); cur && cur->priority >= priority; cur = link->load()) link = &cur->next;
    n->next.store(link->load(), std::memory_order_relaxed);
    link->store(n, std::memory_order_release);
    return n;
}

bool fault_step_install() {
    std::lock_guard lk(g_mu);
    return install_trap_locked();
}

bool fault_trap_handler(TrapHandler fn) {
    std::lock_guard lk(g_mu);
    if (fn && !install_trap_locked()) return false;
    g_trap_handler.store(fn, std::memory_order_release);
    return true;
}

bool fault_step(const FaultInfo& fi, FaultStepDone done) {
    auto* ctx = static_cast<ucontext_t*>(fi.context);
    greg_t& flags = ctx->uc_mcontext.gregs[REG_EFL];
    if (t_step.done || (flags & kTrapFlag)) return false;
    // a library that put its own handler in the place of ours would get the trap: then nothing may be changed
    struct sigaction now{};
    if (sigaction(SIGTRAP, nullptr, &now) != 0 || !(now.sa_flags & SA_SIGINFO) || now.sa_sigaction != on_trap) return false;
    const bool blocked = sigismember(&ctx->uc_sigmask, SIGTRAP) == 1;      // a blocked trap would end the process
    if (blocked) sigdelset(&ctx->uc_sigmask, SIGTRAP);
    t_step.pc = fi.pc;
    t_step.unblocked = blocked;
    t_step.done = done;
    flags |= kTrapFlag;
    return true;
}

void fault_step_failed(void* context) {
    auto* ctx = static_cast<ucontext_t*>(context);
    if (t_step.done && static_cast<uintptr_t>(ctx->uc_mcontext.gregs[REG_RIP]) == t_step.pc) end_step(ctx, false);
}

void fault_remove_handler(void* token) {
    if (token) static_cast<Node*>(token)->dead.store(true);
}

}  // namespace nxrt::os
