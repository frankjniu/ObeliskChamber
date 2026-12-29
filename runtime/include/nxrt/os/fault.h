// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os memory-fault dispatch: one place that owns the process's access-violation hook (Windows vectored exception handler,
// POSIX SIGSEGV/SIGBUS sigaction) and calls the registered handlers in priority order. A handler that fixed the page (lazy commit,
// write-watch unprotect, zero-fill of an unmapped page) returns Retry and the faulting instruction runs again; otherwise it returns
// Continue and the next handler is tried. When none retries, the previous hook runs (POSIX: the previously installed sigaction, then the
// default action; Windows: the next vectored handler). Handlers run in the faulting thread, possibly inside a signal handler on POSIX:
// they must not take locks the faulting code can hold, malloc or log through stdio. Only memory access faults are delivered.
#pragma once
#include <cstdint>

namespace nxrt::os {

struct FaultInfo {
    uintptr_t address;  // the address that was accessed
    bool is_write;      // the access was a write
    uintptr_t pc;       // instruction pointer of the faulting instruction
    void* context;      // opaque platform context (Windows EXCEPTION_POINTERS*, POSIX ucontext_t*), for the crash report
    bool is_exec = false;   // an instruction fetch (Windows: access kind 8, a DEP fault; Linux x86-64: bit 4 of the page-fault error code)
};
enum class FaultAction { Continue, Retry };
using FaultHandler = FaultAction (*)(const FaultInfo&, void* user);

// Registers a handler; higher priority runs first (equal: registration order; Windows: priority > 0 is a "first" vectored handler,
// ahead of handlers added by other code). Returns a token for fault_remove_handler, nullptr on failure. Installs the hook on first use.
void* fault_add_handler(int priority, FaultHandler fn, void* user = nullptr);
// Priority of a last-chance handler (the crash report): at this priority or below, a handler does not see a fault that a fault_guarded
// call catches. That is Windows' order: vectored handlers repair, then the guard's __except, and only a fault nothing caught reaches the
// unhandled-exception filter. POSIX: the dispatcher leaves through the guard before the first such handler.
constexpr int kFaultLastChance = -1000000;
void fault_remove_handler(void* token);
// Per-thread setup. POSIX: an alternate signal stack, so a fault on a small or exhausted guest stack can still be handled
// (thread_create calls it for its threads; call it on threads created otherwise, including main). Windows: no-op.
void fault_thread_init();

// Added for code that reads memory the game may have unmapped (texture storage hashing and preparation). Runs fn(arg) and returns true
// when it finished; returns false when a memory fault inside it was left unhandled by every registered handler (the lowest-priority
// outcome: lazy commit, write watches and the like still get the fault first; a last-chance handler, kFaultLastChance, never sees it). Windows: __try / __except (EXCEPTION_EXECUTE_HANDLER: any
// structured exception, as the call sites did). POSIX: sigsetjmp, and the signal handler siglongjmps back, so fn must hold no object whose
// destructor matters (nothing is unwound). Calls nest, per thread.
bool fault_guarded(void (*fn)(void*), void* arg);
#ifndef _WIN32
// The same for a fault that `mine` says yes to; any other goes to the guard around this one, or on to the crash report, as with a filter of
// __except. A fault inside a fault handler is never this guard's: leaving the handler would keep the locks it holds. `mine` runs in the
// signal handler. Cheap (no system call), for readers that are asked many times a frame.
bool fault_guarded_if(void (*fn)(void*), void* arg, bool (*mine)(const FaultInfo&));

// Lets the faulting instruction run once with registers a fault handler has changed, and puts them back after it (src/mem/unmapped.cpp;
// Windows does the same with a vectored handler of its own). x86-64.
// fault_step_install: the SIGTRAP handler the single step ends in; call it once, before the first step. SIGTRAPs that are not such a step go
// on to the handler set with fault_trap_handler (the crash report's), else to the action that was installed before.
bool fault_step_install();
// Called by a fault handler before it changes anything. True: it may now change registers in fi.context and must return Retry; the instruction
// at fi.pc runs, then `done` is called in the SIGTRAP handler with the context behind it (finished = true), or, if the instruction faults, with
// that fault's context before any fault handler or crash report sees it (finished = false). False: change nothing (a step is under way in this
// thread, somebody else is stepping it, or SIGTRAP no longer comes here).
using FaultStepDone = void (*)(void* context, bool finished);
bool fault_step(const FaultInfo& fi, FaultStepDone done);
// For the handlers of other signals (the crash report), before they look at `context`: ends a step whose instruction raised that signal.
void fault_step_failed(void* context);
// The handler for every SIGTRAP that is not a step; nullptr: none. It is called with the arguments of an SA_SIGINFO handler.
using TrapHandler = void (*)(int sig, void* siginfo, void* context);
bool fault_trap_handler(TrapHandler fn);
#endif

}  // namespace nxrt::os
