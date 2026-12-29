// SPDX-License-Identifier: GPL-3.0-or-later
// Lets the allocations of one thread fail, for tests of what is left when there is no memory at one place or another (out_of_memory.cpp).
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxrt::test {
// So many allocations of this thread from now on, one fails; the ones after it are fine again. Below 0: none fails.
extern constinit thread_local int t_until_no_memory;
// Every allocation of this thread of at least so many bytes fails, and how many did.
extern constinit thread_local size_t t_too_much;
extern constinit thread_local int t_refused;
}  // namespace nxrt::test
