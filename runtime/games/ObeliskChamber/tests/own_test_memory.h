// SPDX-License-Identifier: GPL-3.0-or-later
// Made-up guest pages for the reader tests. A fixed address must be free, including on Linux.
#pragma once
#include "nxrt/memory.h"
#include "nxrt/os/vm.h"

namespace nxtest {

inline uint8_t* guest_pages(uintptr_t at, size_t bytes = 65536) {
    using namespace nxrt::os;
    void* p = vm_reserve(at, bytes);
    if (p && !vm_commit(p, bytes, Prot::RW)) {
        vm_release(p, bytes);
        return nullptr;
    }
    return static_cast<uint8_t*>(p);
}

// An unmapped address inside the guest range for tests that deliberately fault during a read.
inline uintptr_t unmapped_guest_address() {
    using namespace nxrt;
    uintptr_t at = mem::kAliasBase;
    os::VmInfo info;
    while (at < mem::kKernelBase && os::vm_query(reinterpret_cast<const void*>(at), &info)) {
        if (!info.reserved) return at;
        at = reinterpret_cast<uintptr_t>(info.base) + info.size;
    }
    return 0;
}

}  // namespace nxtest
