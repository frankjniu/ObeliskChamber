// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: host stack capture without allocation (safe to call while another thread is suspended).
#pragma once
#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace nxrt::detail {

// Walks the host stack described by *ctx with RtlLookupFunctionEntry/RtlVirtualUnwind. Writes up to `max` return
// addresses (the first is ctx->Rip). Does not modify *ctx. Never allocates.
size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max);

// capture_stack for a context taken from another, suspended thread: such a thread can be stopped anywhere (mid prolog, on a stack
// it is switching), and RtlVirtualUnwind then reads through whatever its registers hold, which can fault (laptop, Dec 6: the
// sampling profiler's walk read address 0x7 in ntdll and ended the run). A fault ends the walk: returns 0 and sets *faulted.
size_t capture_stack_guarded(const CONTEXT* ctx, uint64_t* frames, size_t max, bool* faulted);

}  // namespace nxrt::detail
