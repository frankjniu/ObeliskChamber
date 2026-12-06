// SPDX-License-Identifier: GPL-3.0-or-later
// Pattern from smo-recomp runtime/core/hostrt.c crash_filter (RtlVirtualUnwind loop).
#include "stackwalk.h"

namespace nxrt::detail {

// noinline: capture_stack_guarded's __try covers faults inside calls; inlined, the leaf read of [rsp] below would be a plain load in
// the __try body, which clang only catches with asynchronous exceptions
__declspec(noinline) size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max) {
    CONTEXT c = *ctx;
    size_t n = 0;
    while (n < max && c.Rip) {
        frames[n++] = c.Rip;
        DWORD64 image_base = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
        if (!rf) {  // leaf function without unwind info: the return address is at [rsp]
            if (c.Rsp < 0x10000) break;
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
            if (n > 1) break;   // only the first frame may be a leaf; anything else means we lost the chain
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
    }
    return n;
}

size_t capture_stack_guarded(const CONTEXT* ctx, uint64_t* frames, size_t max, bool* faulted) {
    *faulted = false;
    size_t n = 0;
    // A frame-based handler: the runtime's vectored handlers pass an access violation outside their own memory (and on a thread with
    // no guest context) on, so this one gets it before the crash filter. No C++ objects here (SEH and C++ unwinding don't mix).
    __try {
        n = capture_stack(ctx, frames, max);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *faulted = true;
        n = 0;
    }
    return n;
}

}  // namespace nxrt::detail
