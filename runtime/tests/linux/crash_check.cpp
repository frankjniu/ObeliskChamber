// SPDX-License-Identifier: GPL-3.0-or-later
// Linux crash-path check (nxrt_crash_check): the crash handler installed by nxrt::crash_install must turn a deliberate failure in a forked
// child into a report file and the exit code the handler is told to use. Cases: a null-pointer write, abort(), a guest trap
// (crash_raise_guest) and a write to a read-only page from a second thread registered in the diag registry. Also: a fault inside
// os::fault_guarded leaves through the guard and is never reported (as on Windows, where the crash report is the last-chance filter). And what
// [memory] unmapped_access = zero must not answer in the first 64 KiB (code that is not the game's, a pointer that is no address), what
// becomes of a step that faults (os::fault_step), and SIGTRAPs that are not a step's. Standalone: it links only the
// nxrt library, not the test framework of the full suite (which needs the rest of the runtime to build).
#include <fcntl.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <ucontext.h>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "nxrt/os/fault.h"
#include "nxrt/os/thread.h"
#include "nxrt/symbols.h"

// The kernel code the report reaches (kernel/time.cpp) asks the test tooling for its virtual clock. src/testtools is in the nxrt library now,
// but it pulls in the graphics shell (screenshots, HDR notes), which a -DNXRT_BUILD_GFX=OFF build lacks: these weak definitions keep this
// standalone check linkable there, and the deterministic mode stays off in it.
namespace nxrt::tt {
__attribute__((weak)) bool virtual_tick(uint64_t*) { return false; }
__attribute__((weak)) bool virtual_sleep(int64_t) { return false; }
}  // namespace nxrt::tt

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    if (!ok) {
        std::printf("    FAILED: %s %s\n", what, detail.c_str());
        g_failures++;
    }
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int* volatile g_null = nullptr;

[[gnu::noinline]] void write_through_null() { *g_null = 42; }

void (*volatile g_no_function)() = nullptr;
[[gnu::noinline]] void call_through_null() {
    g_no_function();
    asm volatile("");      // not a tail call: this function stays on the stack
}
// uses up the stack of the thread it runs on
[[gnu::noinline]] int fill_stack(int n) {
    volatile char page[4096];
    page[n & 4095] = 1;
    return n < 0 ? 0 : fill_stack(n + 1) + page[(n + 1) & 4095];
}
volatile int g_filled = 0;

// A function of the "game": it is registered, so [memory] unmapped_access answers its accesses. It reads 0 at `at`, then does `then`.
volatile uint64_t g_at = 0x31;
volatile uint8_t g_got = 1;
void (*volatile g_then)() = nullptr;
[[gnu::noinline]] void game_function(::Ctx*) {
    g_got = *reinterpret_cast<volatile uint8_t*>(g_at);
    if (g_then) g_then();
    asm volatile("");
}
[[gnu::noinline]] void host_function_reads() { g_got = *reinterpret_cast<volatile uint8_t*>(g_at); }

void as_game_thread() {
    if (!nxrt::mem::init() || !nxrt::kernel::main_thread_adopt(1ull << 20, "main")) _exit(97);
    nxrt::fn_register(0x7100001000ull, game_function);
    nxrt::mem::unmapped_install();
    for (int n = 0; !nxrt::mem::unmapped_knows_lifted_for_test(reinterpret_cast<uint64_t>(&game_function)); ++n) {
        if (n == 200) _exit(98);
        usleep(50000);
    }
}

// A step whose instruction faults in its turn: the handler points it at another address nothing is mapped at.
constexpr uint64_t kSecondFault = 0x5550000000ull;
bool g_stepped = false;
nxrt::os::FaultAction step_into_a_fault(const nxrt::os::FaultInfo& fi, void*) {
    if (fi.address != 0x31 || g_stepped) return nxrt::os::FaultAction::Continue;
    g_stepped = true;
    if (!nxrt::os::fault_step(fi, [](void* context, bool finished) {
            if (!finished) static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RBX] = 0x1b2c3d4e;
        })) return nxrt::os::FaultAction::Continue;
    static_cast<ucontext_t*>(fi.context)->uc_mcontext.gregs[REG_RBX] = kSecondFault;
    return nxrt::os::FaultAction::Retry;
}

enum Mode { NullWrite, Abort, GuestTrap, ThreadNullWrite, NullCall, WorkerStackOverflow, HeapDamage,
            GameThenHost, GameNoAddress, GameTrap, GameBreakpoint, StepFaults };

// The child: install the handler (terminate with exit code 4), register as a thread, fail.
[[noreturn]] void child(Mode mode, const std::string& report) {
    nxrt::os::fault_thread_init();
    nxrt::symbols_load_map();
    nxrt::CrashOptions opt;
    opt.report_path = report.c_str();
    opt.terminate = true;
    opt.exit_code = 4;
    nxrt::crash_install(opt);
    nxrt::diag_register_thread("crash-check-main", nullptr);
    nxrt::diag_note_file("open", "/some/file/the/game/was/loading");
    switch (mode) {
        case NullWrite: write_through_null(); break;
        case Abort: std::abort();
        case GuestTrap: nxrt::crash_raise_guest(0xE0000001, 2);
        case ThreadNullWrite: {
            nxrt::os::Thread* t = nxrt::os::thread_create({}, [](void*) {
                nxrt::os::fault_thread_init();
                nxrt::diag_register_thread("crash-check-worker", nullptr);
                write_through_null();
            }, nullptr);
            nxrt::os::thread_join(t);
            break;
        }
        case NullCall: call_through_null(); break;
        case HeapDamage: {             // the allocator finds its own memory damaged and aborts with its lock held: the full report cannot be made
            auto* p = static_cast<uint8_t*>(std::malloc(0x5000));
            *reinterpret_cast<size_t*>(p + malloc_usable_size(p)) = ~size_t(15);      // the size of the free block behind it
            g_null = static_cast<int*>(std::malloc(0x9000));
            break;
        }
        case GameThenHost:             // the game's read is answered, the same one in other code on the same thread is not
            as_game_thread();
            g_then = [] {
                if (g_got != 0) _exit(96);
                host_function_reads();
            };
            game_function(nullptr);
            break;
        case GameNoAddress:            // a general protection fault: it reports address 0, which is not where the read went
            as_game_thread();
            g_at = 0xdead000012345678ull;
            game_function(nullptr);
            break;
        case GameTrap:                 // answered steps before it; then the game's own trap
            as_game_thread();
            g_then = [] { nxrt::crash_raise_guest(0xE0000001, 2); };
            game_function(nullptr);
            break;
        case GameBreakpoint:
            as_game_thread();
            g_then = [] { asm volatile("int3"); };
            game_function(nullptr);
            break;
        case StepFaults:
            if (!nxrt::os::fault_step_install() || !nxrt::os::fault_add_handler(0, step_into_a_fault)) _exit(97);
            asm volatile("movl $0x31, %%ebx\n movb (%%rbx), %%al" : : : "rax", "rbx", "memory");
            break;
        case WorkerStackOverflow:      // a plain std::thread: it has the alternate signal stack too (os/posix/thread.cpp)
            std::thread([] {
                nxrt::diag_register_thread("crash-check-worker", nullptr);
                g_filled = fill_stack(0);
            }).join();
            break;
    }
    _exit(99);   // the failure did not happen
}

void run(const char* name, Mode mode, int want_exit, const char* header_has, const char* detail_has, bool full = true) {
    std::printf("[ RUN  ] crash.%s\n", name);
    const std::string report = (std::filesystem::temp_directory_path() / (std::string("nxrt_crash_check_") + name + "_" + std::to_string(getpid()) + ".txt")).string();
    std::filesystem::remove(report);
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) child(mode, report);
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == want_exit, "child exit code", WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    const std::string text = slurp(report);
    check(!text.empty(), "report file written");
    check(text.rfind("HOST EXCEPTION 0x", 0) == 0, "report starts with HOST EXCEPTION", text.substr(0, 60));
    check(text.find(header_has) != std::string::npos, header_has);
    if (detail_has) check(text.find(detail_has) != std::string::npos, detail_has);
    check(text.find("host call stack (innermost first):") != std::string::npos, "host call stack");
    check((text.find("(short report") == std::string::npos) == full, full ? "the full report" : "the short report");
    if (full) for (const char* section : {"guest call stack", "threads:", "last files opened (oldest first):",
                                "/some/file/the/game/was/loading", "crash-check-main"})
        check(text.find(section) != std::string::npos, section);
    if (g_failures != before) std::printf("---- report ----\n%s\n----\n", text.c_str());
    std::filesystem::remove(report);
    std::printf("[ %s ] crash.%s\n", g_failures == before ? " OK " : "FAIL", name);
}

// A guarded read of a no-access page above 4 GiB (a texture read from a heap page the game unmapped) with the crash handler installed and
// not terminating: fault_guarded returns false and no report is made. In a child, so a regression (the report path _exits or the default
// action kills it) cannot take the checker down. Child exit: 0 ok, 1 fault_guarded returned true, 2 a report was made, 3 no page.
std::atomic<int> g_reports{0};
volatile uint8_t g_sink = 0;
void guarded_check() {
    std::printf("[ RUN  ] crash.guarded_read_not_reported\n");
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) {
        nxrt::os::fault_thread_init();
        nxrt::CrashOptions opt;
        opt.report_path = "";
        opt.terminate = false;
        opt.on_report = [](const char*, void*) { g_reports.fetch_add(1); };
        nxrt::crash_install(opt);
        void* page = mmap(reinterpret_cast<void*>(0x7000000000ull), 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED || reinterpret_cast<uint64_t>(page) < (4ull << 30)) _exit(3);
        const bool finished = nxrt::os::fault_guarded([](void* p) { g_sink = *static_cast<volatile uint8_t*>(p); }, page);
        _exit(finished ? 1 : g_reports.load() ? 2 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "guarded read: returns false, no report (child exit 0)",
          WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    std::printf("[ %s ] crash.guarded_read_not_reported\n", g_failures == before ? " OK " : "FAIL");
}

// Somebody's own SIGTRAP handler from before: it still gets the traps that are not a step's, and none of those that are. Child exit: 0 ok.
std::atomic<int> g_traps{0};
void earlier_trap_handler_check() {
    std::printf("[ RUN  ] crash.earlier_trap_handler\n");
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) {
        nxrt::os::fault_thread_init();
        struct sigaction sa{};
        sa.sa_handler = [](int) { g_traps.fetch_add(1); };
        sigaction(SIGTRAP, &sa, nullptr);
        as_game_thread();
        for (int i = 0; i < 1000; ++i) game_function(nullptr);
        if (g_got != 0 || g_traps.load() != 0) _exit(1);
        raise(SIGTRAP);
        asm volatile("int3");
        for (int i = 0; i < 1000; ++i) game_function(nullptr);
        _exit(g_traps.load() == 2 ? 0 : 2);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the earlier handler gets the two traps that are not a step's (child exit 0)",
          WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    std::printf("[ %s ] crash.earlier_trap_handler\n", g_failures == before ? " OK " : "FAIL");
}

// SIGTRAP taken over by code that hands nothing on: then nothing is answered (the trap would go there), the read crashes as before.
void replaced_trap_handler_check() {
    std::printf("[ RUN  ] crash.replaced_trap_handler\n");
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) {
        nxrt::os::fault_thread_init();
        as_game_thread();
        game_function(nullptr);
        signal(SIGTRAP, [](int) { _exit(1); });
        game_function(nullptr);
        _exit(2);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "the read ends the process with SIGSEGV",
          WIFEXITED(status) ? "exit " + std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    std::printf("[ %s ] crash.replaced_trap_handler\n", g_failures == before ? " OK " : "FAIL");
}

// The freeze watchdog's thread dump (no thread is suspended on Linux): a registered, spinning thread must show up with a symbolised stack.
std::atomic<bool> g_spin_stop{false};
std::atomic<bool> g_spin_ready{false};
[[gnu::noinline]] void spin_in_known_function() {
    while (!g_spin_stop.load(std::memory_order_relaxed)) {}
}
void dump_check() {
    std::printf("[ RUN  ] watchdog.thread_dump\n");
    const int before = g_failures;
    nxrt::symbols_load_map();
    nxrt::os::Thread* t = nxrt::os::thread_create({}, [](void*) {
        nxrt::diag_register_thread("spinner", nullptr);
        g_spin_ready = true;
        spin_in_known_function();
        nxrt::diag_unregister_thread();
    }, nullptr);
    while (!g_spin_ready.load()) usleep(1000);
    usleep(20000);
    const std::string dump = nxrt::diag_thread_dump();
    g_spin_stop = true;
    nxrt::os::thread_join(t);
    check(dump.find("thread spinner tid=") != std::string::npos, "dump names the spinner thread");
    check(dump.find("spin_in_known_function") != std::string::npos, "dump has the spinner's stack, symbolised", dump);
    check(dump.find("cpu: user") != std::string::npos, "dump has CPU times");
    std::printf("[ %s ] watchdog.thread_dump\n", g_failures == before ? " OK " : "FAIL");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    run("null_write", NullWrite, 4, "HOST EXCEPTION 0xC0000005 (SIGSEGV)", "writing address 0x0");
    run("abort", Abort, 4, "0xC0000409 (ABORT", nullptr);
    run("guest_trap", GuestTrap, 4, "0xE0000001 (GUEST TRAP)", nullptr);
    run("thread_null_write", ThreadNullWrite, 4, "writing address 0x0", "crash-check-worker");
    run("null_call", NullCall, 4, "executing address 0x0", "call_through_null");
    run("worker_stack_overflow", WorkerStackOverflow, 4, "HOST EXCEPTION 0xC0000005 (SIGSEGV)", "crash-check-worker");
    run("heap_damage", HeapDamage, 4, "0xC0000409 (ABORT", "program+0x", false);
    run("game_read_then_host_read", GameThenHost, 4, "HOST EXCEPTION 0xC0000005 (SIGSEGV)", "reading address 0x31");
    run("game_read_of_no_address", GameNoAddress, 4, "HOST EXCEPTION 0xC0000005 (SIGSEGV)", "game_function");
    run("game_trap_after_answered_read", GameTrap, 4, "0xE0000001 (GUEST TRAP)", nullptr);
    run("game_breakpoint_after_answered_read", GameBreakpoint, 4, "(SIGTRAP)", "game_function");
    run("step_that_faults", StepFaults, 4, "reading address 0x5550000000", "rbx 000000001b2c3d4e");
    guarded_check();
    earlier_trap_handler_check();
    replaced_trap_handler_check();
    dump_check();
    std::printf("SUMMARY crash: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
