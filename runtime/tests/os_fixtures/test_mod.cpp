// SPDX-License-Identifier: GPL-3.0-or-later
// A minimal code mod (nxrt/mod_api.h) for the nxrt::os tests: a shared object that exports nxmod_init and nxmod_early with NXMOD_EXPORT and
// nothing else (the test builds it with -fvisibility=hidden, so a missing export macro shows as a missing symbol). nxmod_init logs through
// the api table it is given and returns the number the api's version is, minus the version the test passes in mod_dir.
// On Linux its constructor also starts a thread and waits for it, which happens inside dlopen, with the loader's lock held.
#include <cstdlib>
#ifndef _WIN32
#include <pthread.h>
#include <time.h>
#endif

#include "nxrt/mod_api.h"

#ifndef _WIN32
extern "C" NXMOD_EXPORT int nxtest_thread_ended;
int nxtest_thread_ended = 0;
__attribute__((constructor)) static void start_a_thread() {
    pthread_t th;
    if (pthread_create(&th, nullptr, [](void*) -> void* { return nullptr; }, nullptr) != 0) return;
    timespec until{};
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    nxtest_thread_ended = pthread_timedjoin_np(th, nullptr, &until) == 0;
}
#endif

namespace {
int helper_not_exported(int x) { return x + 1; }   // hidden: dynlib_symbol must not find it
}  // namespace

extern "C" NXMOD_EXPORT int nxmod_init(const NxModApi* api, const char* mod_dir) {
    if (!api || api->size < sizeof(NxModApi)) return 100;
    api->log(api, 2, "test mod started");
    const int expect = mod_dir ? std::atoi(mod_dir) : 0;
    return helper_not_exported(static_cast<int>(api->version)) - 1 - expect;
}

extern "C" NXMOD_EXPORT int nxmod_early(const NxModApi* api, const char*) {
    return api ? 0 : 1;
}
