// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nxrt/os/fault.h"

namespace nxrt::nvn::be {

// A failed edit or decode must not end the worker. The Windows exception guard
// already handles C++ exceptions. On Linux the signal guard handles memory faults only.
inline bool texture_guarded(void (*fn)(void*), void* arg) {
#ifdef _WIN32
    return os::fault_guarded(fn, arg);
#else
    try {
        return os::fault_guarded(fn, arg);
    } catch (...) {
        return false;
    }
#endif
}

}  // namespace nxrt::nvn::be
