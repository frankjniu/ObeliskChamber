// SPDX-License-Identifier: GPL-3.0-or-later
// Pattern from smo-recomp runtime/core/hostrt.c crash_filter (RtlVirtualUnwind loop).
#include "stackwalk.h"

#include "nxrt/diag.h"

namespace nxrt::detail {

namespace {

thread_local bool t_guarded_walk = false;   // capture_stack_guarded is walking another thread's stack on this thread

// The walk, kept inside [lo, hi): every stack pointer must lie there and (bounded walks) rise from frame to frame, so a garbage
// frame ends the walk instead of sending the next read anywhere. capture_stack passes the whole address space and walks as before
// (its callers walk the faulting thread's own stack).
// noinline: capture_stack_guarded's __try covers faults inside calls; inlined, the leaf read of [rsp] below would be a plain load in
// the __try body, which clang only catches with asynchronous exceptions.
__declspec(noinline) size_t walk(const CONTEXT* ctx, uint64_t* frames, size_t max, uint64_t lo, uint64_t hi) {
    CONTEXT c = *ctx;
    size_t n = 0;
    while (n < max && c.Rip) {
        if (c.Rsp < lo || c.Rsp >= hi) break;
        frames[n++] = c.Rip;
        const uint64_t rsp = c.Rsp;
        DWORD64 image_base = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
        if (!rf) {  // leaf function without unwind info: the return address is at [rsp]
            if (c.Rsp < 0x10000 || c.Rsp + 8 > hi) break;
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
            if (n > 1) break;   // only the first frame may be a leaf; anything else means we lost the chain
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
        if (hi != ~0ull && c.Rsp <= rsp) break;   // bounded walks: a caller's frame is always above its callee's
    }
    return n;
}

struct ThreadBasicInfo {   // THREAD_BASIC_INFORMATION (winternl.h has no definition of it)
    LONG exit_status;
    void* teb;
    void* client_id[2];
    ULONG_PTR affinity;
    LONG priority;
    LONG base_priority;
};
using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);

// The thread's own stack, from its TEB (NT_TIB StackLimit/StackBase); false when unknown.
bool stack_bounds(HANDLE thread, uint64_t* limit, uint64_t* base) {
    static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    ThreadBasicInfo tbi{};
    if (!query || query(thread, 0 /* ThreadBasicInformation */, &tbi, sizeof tbi, nullptr) < 0 || !tbi.teb) return false;
    const NT_TIB* tib = static_cast<const NT_TIB*>(tbi.teb);   // a live thread's TEB: we hold a handle and it is suspended
    *limit = reinterpret_cast<uint64_t>(tib->StackLimit);
    *base = reinterpret_cast<uint64_t>(tib->StackBase);
    return *base > *limit;
}

}  // namespace

size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max) { return walk(ctx, frames, max, 0, ~0ull); }

size_t capture_stack_guarded(HANDLE thread, const CONTEXT* ctx, uint64_t* frames, size_t max, bool* faulted) {
    *faulted = false;
    uint64_t limit = 0, base = 0;
    if (!stack_bounds(thread, &limit, &base)) return 0;
    // StackLimit is the lowest committed page: the stack pointer of a thread stopped mid-growth can sit just under it
    const uint64_t lo = ctx->Rsp >= limit - 0x10000 && ctx->Rsp < base ? ctx->Rsp : base;   // not on its own stack: no frames
    if (lo >= base) {
        frames[0] = ctx->Rip;   // the instruction only: the stack it is on (a fiber's, a switched one) is unknown
        return max > 0 ? 1 : 0;
    }
    size_t n = 0;
    t_guarded_walk = true;
    // A frame-based handler for what the bounds can't rule out (a frame register holding garbage). The runtime's fault handlers pass
    // a fault on this thread on (stack_walk_faulting), so this one gets it before the crash filter. No C++ objects here: SEH and C++
    // unwinding don't mix.
    __try {
        n = walk(ctx, frames, max, lo, base);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *faulted = true;
        n = 0;
    }
    t_guarded_walk = false;
    return n;
}

}  // namespace nxrt::detail

namespace nxrt {
bool stack_walk_faulting() { return detail::t_guarded_walk; }
}  // namespace nxrt
