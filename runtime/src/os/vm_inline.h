// SPDX-License-Identifier: GPL-3.0-or-later
// Inline the Windows page operations used by the heap and the write tracker. Keep windows.h out of the public vm.h.
#pragma once
#include "nxrt/os/vm.h"
#include "nxrt/os/fault.h"
#include "nxrt/os/time.h"

#ifdef _WIN32
#include "win/win_util.h"

namespace nxrt::os {
struct Section {
    HANDLE h;
};

namespace direct {
// The two permanent heap handlers have no user data or removal token. Bind each
// callback at compile time so a page fault needs no list traversal or indirect call.
template <FaultHandler Handler>
LONG CALLBACK handle_fault(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto kind = er->ExceptionInformation[0];
    if (kind != 0 && kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    const FaultInfo fi{er->ExceptionInformation[1], kind == 1, static_cast<uintptr_t>(ep->ContextRecord->Rip), ep};
    return Handler(fi, nullptr) == FaultAction::Retry ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
template <FaultHandler Handler>
void* install_heap_handler(int) {
    return AddVectoredExceptionHandler(1, handle_fault<Handler>);
}
inline void sleep_for_ms(uint32_t ms) { Sleep(ms); }

__forceinline void* vm_reserve(uintptr_t addr, size_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE, PAGE_NOACCESS);   // fails when the range is taken
    if (p && addr && reinterpret_cast<uintptr_t>(p) != addr) {
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    return p;
}
__forceinline bool vm_commit(void* addr, size_t size, Prot prot) { return VirtualAlloc(addr, size, MEM_COMMIT, win::page_protect(prot)) != nullptr; }
__forceinline bool vm_decommit(void* addr, size_t size) { return VirtualFree(addr, size, MEM_DECOMMIT) != 0; }
__forceinline bool vm_protect(void* addr, size_t size, Prot prot, Prot* old = nullptr) {
    DWORD o = 0;
    if (!VirtualProtect(addr, size, win::page_protect(prot), &o)) return false;
    if (old) *old = win::prot_of(o);
    return true;
}
__forceinline bool vm_release(void* base, size_t) { return VirtualFree(base, 0, MEM_RELEASE) != 0; }

__forceinline bool vm_query(const void* addr, VmInfo* out) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    out->base = mbi.BaseAddress;
    out->size = mbi.RegionSize;
    out->reserved = mbi.State != MEM_FREE;
    out->state_committed = mbi.State == MEM_COMMIT;
    out->reservation = mbi.State != MEM_FREE ? mbi.AllocationBase : nullptr;
    out->committed = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    out->prot = out->committed ? win::prot_of(mbi.Protect) : Prot::None;
    return true;
}

__forceinline void* section_map(Section* s, uint64_t offset, size_t size, uintptr_t addr, Prot prot) {
    DWORD access = prot == Prot::R ? FILE_MAP_READ : FILE_MAP_ALL_ACCESS;
    if (prot == Prot::RX || prot == Prot::RWX) access |= FILE_MAP_EXECUTE;
    if (!addr) return MapViewOfFile(s->h, access, static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset), size);
    return MapViewOfFileEx(s->h, access, static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset & 0xFFFFFFFFu), size,
                           reinterpret_cast<void*>(addr));
}
__forceinline bool section_unmap(void* view, size_t) { return UnmapViewOfFile(view) != 0; }

__forceinline bool vm_prot_at(const void* addr, Prot* out) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    const bool committed = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    *out = committed ? win::prot_of(mbi.Protect) : Prot::None;
    return true;
}
__forceinline uint32_t vm_last_error() { return GetLastError(); }
}  // namespace direct
}  // namespace nxrt::os
#else
namespace nxrt::os::direct {
template <FaultHandler Handler>
void* install_heap_handler(int priority) {
    return fault_add_handler(priority, Handler);
}
using os::sleep_for_ms;
using os::vm_reserve;
using os::vm_commit;
using os::vm_decommit;
using os::vm_protect;
using os::vm_release;
using os::vm_query;
using os::section_map;
using os::section_unmap;
using os::vm_prot_at;
using os::vm_last_error;
}  // namespace nxrt::os::direct
#endif
