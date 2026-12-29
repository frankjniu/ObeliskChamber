// SPDX-License-Identifier: GPL-3.0-or-later
// Linux environment check (nxrt_env_check): nxrt::init sets the variables a graphics driver reads ([gfx] nv_shader_cache_gb) while the process
// has one thread, and never adds or removes one later. setenv moves the list of variables and frees the old one, so beside a thread that is
// in getenv (every config read calls it) that can crash the start. This program's own setenv, unsetenv and putenv stand in front of the
// C library's and note how many threads there were. Each case is a child process, because the variables are set once.
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/driver_env.h"
#include "nxrt/log.h"
#include "nxrt/runtime.h"

extern char** environ;

// see crash_check.cpp: weak, for a build without the graphics shell
namespace nxrt::tt {
__attribute__((weak)) bool virtual_tick(uint64_t*) { return false; }
__attribute__((weak)) bool virtual_sleep(int64_t) { return false; }
}  // namespace nxrt::tt

namespace {
struct Write {
    std::string name;
    size_t threads;
};
std::mutex g_mu;
std::vector<Write> g_writes;

size_t threads_now() {
    size_t n = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc/self/task", ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}
void note(const char* name) {
    const size_t n = threads_now();
    std::lock_guard<std::mutex> g(g_mu);
    g_writes.push_back({name, n});
}
template <class F>
F next(const char* name) { return reinterpret_cast<F>(dlsym(RTLD_NEXT, name)); }
}  // namespace

extern "C" int setenv(const char* name, const char* value, int replace) noexcept {
    note(name);
    return next<int (*)(const char*, const char*, int)>("setenv")(name, value, replace);
}
extern "C" int unsetenv(const char* name) noexcept {
    note(name);
    return next<int (*)(const char*)>("unsetenv")(name);
}
extern "C" int putenv(char* entry) noexcept {
    note(entry);
    return next<int (*)(char*)>("putenv")(entry);
}

namespace {
constexpr const char* kSize = "__GL_SHADER_DISK_CACHE_SIZE";
constexpr const char* kKeep = "__GL_SHADER_DISK_CACHE_SKIP_CLEANUP";

struct Case {
    const char* name;
    const char* ini;                  // the [gfx] section
    const char* player_size;          // the variable as the player set it, or null
    const char* want_size;            // null: must not be set
    const char* want_keep;
    size_t want_writes;
};
const Case kCases[] = {
    {"default", "", nullptr, "10737418240", "1", 2},
    {"from_the_ini", "nv_shader_cache_gb = 3\n", nullptr, "3221225472", "1", 2},
    {"players_own_value", "", "12345", "12345", "1", 1},
    {"off", "nv_shader_cache_gb = 0\n", nullptr, nullptr, nullptr, 0},
};

bool is(const char* name, const char* want) {
    const char* v = std::getenv(name);
    return want ? v && !std::strcmp(v, want) : !v;
}

int child(const Case& c, const std::string& dir) {
    int bad = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) { std::printf("    FAILED: %s\n", what); ++bad; }
    };
    ::unsetenv(kKeep);
    ::unsetenv(kSize);
    if (c.player_size) ::setenv(kSize, c.player_size, 1);
    std::ofstream(dir + "/t.ini") << "[gfx]\n" << c.ini;
    g_writes.clear();
    const std::string ini = dir + "/t.ini", log = dir + "/t.log";
    nxrt::InitOptions opt;
    opt.ini_path = ini.c_str();
    opt.log_path = log.c_str();
    check(nxrt::init(opt), "nxrt::init");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));      // what its threads do first
    check(threads_now() > 1, "init has started threads (else this check proves nothing)");
    check(is(kSize, c.want_size), kSize);
    check(is(kKeep, c.want_keep), kKeep);
    const nxrt::DriverEnvironment& e = nxrt::set_driver_environment();      // as the graphics device does
    check(e.nv_cache_size == (c.want_size && !c.player_size) && e.nv_cache_keep == (c.want_keep != nullptr), "what was set is told");
    {
        std::lock_guard<std::mutex> g(g_mu);
        check(g_writes.size() == c.want_writes, "number of changes to the environment");
        for (const Write& w : g_writes) {
            std::printf("    %s with %zu thread(s)\n", w.name.c_str(), w.threads);
            check(w.threads == 1, "changed while the process has one thread");
        }
    }
    // What the game's main program does later, with threads (fefw_main.cpp): a new value for a variable that exists leaves the list where it
    // is, and an empty one counts as not set.
    ::setenv("NXRT_FS_ROMFS_PATCH", "before", 1);
    char** const list = environ;
    ::setenv("NXRT_FS_ROMFS_PATCH", "a longer value than the one it had before", 1);
    ::setenv("NXRT_FS_ROMFS_PATCH", "", 1);
    check(environ == list, "a new value leaves the list where it is");
    check(!nxrt::config_has("fs", "romfs_patch"), "an empty variable counts as not set");
    nxrt::log_flush();
    std::fflush(stdout);
    _exit(bad ? 1 : 0);
}
}  // namespace

int main() {
    int failures = 0;
    for (const Case& c : kCases) {
        std::printf("[ RUN  ] env.%s\n", c.name);
        std::fflush(stdout);
        const std::string dir = (std::filesystem::temp_directory_path() / ("nxrt_env_check_" + std::to_string(getpid()))).string();
        std::filesystem::create_directories(dir);
        const pid_t pid = fork();
        if (pid == 0) _exit(child(c, dir));
        int status = 0;
        waitpid(pid, &status, 0);
        const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (!ok) ++failures;
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::printf("[ %s ] env.%s\n", ok ? " OK " : "FAIL", c.name);
    }
    std::printf("%s\n", failures ? "environment check FAILED" : "environment check: all passed");
    return failures ? 1 : 0;
}
