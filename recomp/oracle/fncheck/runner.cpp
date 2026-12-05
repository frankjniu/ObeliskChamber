// SPDX-License-Identifier: GPL-3.0-or-later
// The lifted half of fncheck: run one recorded function call as LIFTED code and write the end state, for comparison with
// uc_replay.py (Unicorn) by fncheck.py.
//
//   fncheck_runner <in.bin> <out.bin>
//
// in.bin (written by fncheck.py from a base and a case, all little-endian u64):
//   fn | x0..x30 | sp | v0..v31 (low, high) | nzcv | fpcr | fpsr | tpidr | tpidrro | n | n x (addr, size, flags) | the regions' bytes
// out.bin: status (u64) | 256-byte detail text | the same registers | the bytes of every writable region (flags bit 0), in order.
// Status: 0 done, 1 incomplete (not used here: the lifted side maps whole 64 KiB blocks), 2 leaves, 3 trap. A crash or a
// hang ends the process without out.bin (fncheck.py reports crash / timeout).
//
// Guest pointers are host pointers (nxrecomp/ctx.h), so every region is mapped at its own address. The module is the
// lifted code linked in (nxmod_main). What the ABI leaves to the runtime is answered the way Unicorn sees it: anything
// that leaves the module's code (a host import, an SVC, a call to an address with no lifted function, a system register
// the lifter does not model) ends the run as `leaves`; site callouts and hooks do nothing (the original code runs).
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <chrono>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <nxrecomp/ctx.h>

extern "C" {
extern const NxModule nxmod_main;
}

enum { ST_DONE = 0, ST_INCOMPLETE = 1, ST_LEAVES = 2, ST_TRAP = 3 };
static jmp_buf g_out;
static uint64_t g_status = ST_DONE;
static char g_detail[256];

[[noreturn]] static void stop(uint64_t status, const char *fmt, uint64_t a, uint64_t b = 0) {
    g_status = status;
    snprintf(g_detail, sizeof g_detail, fmt, (unsigned long long)a, (unsigned long long)b);
    longjmp(g_out, 1);
}

static const FnEntry *find_fn(uint64_t addr) {
    const NxModule *m = &nxmod_main;
    int lo = 0, hi = m->nfns - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (m->fns[mid].addr == addr) return &m->fns[mid];
        if (m->fns[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    return nullptr;
}

extern "C" {
void call_indirect(Ctx *c, uint64_t addr) {
    const FnEntry *f = find_fn(addr);
    if (!f) stop(ST_LEAVES, "code at %#llx (no lifted function)", addr);
    f->fn(c);
}
void host_import(Ctx *c, uint32_t id) { (void)c; stop(ST_LEAVES, "host import %#llx", id); }
void guest_trap(const char *what, uint64_t addr) { stop(ST_TRAP, "trap near %#llx", addr); (void)what; }
void guest_unimpl(uint64_t pc, uint32_t insn, const char *what) { (void)what; stop(ST_TRAP, "untranslated %#llx: %08llx", pc, insn); }
void guest_svc(Ctx *c, uint32_t n) { (void)c; stop(ST_LEAVES, "svc %#llx", n); }
uint64_t guest_mrs(Ctx *c, uint32_t r) { (void)c; stop(ST_LEAVES, "mrs %#llx", r); }
void guest_msr(Ctx *c, uint32_t r, uint64_t v) { (void)c; (void)v; stop(ST_LEAVES, "msr %#llx", r); }
void nx_site_inline(Ctx *c, uint64_t addr) { (void)c; (void)addr; }
int nx_site_midhook(Ctx *c, uint64_t addr) { (void)c; (void)addr; return 0; }
int nx_hook_entry(Ctx *c, uint64_t addr) { (void)c; (void)addr; return 0; }
void stx_diag(Ctx *c, uint64_t a, uint64_t e, uint64_t s, uint64_t v, int b) { (void)c; (void)a; (void)e; (void)s; (void)v; (void)b; }
uint64_t nx_small_chunk(uint64_t bytes) { stop(ST_LEAVES, "runtime allocation of %#llx bytes", bytes); }
void nx_catch_call(Ctx *c, void (*body)(Ctx *, uint64_t)) { body(c, 0); }
}

static bool map_block(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((void *)(uintptr_t)addr, &mbi, sizeof mbi) && mbi.State != MEM_FREE) return mbi.Protect == PAGE_READWRITE;
    return VirtualAlloc((void *)(uintptr_t)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == (void *)(uintptr_t)addr;
#else
    void *p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == (void *)(uintptr_t)addr) return true;
    if (p != MAP_FAILED) munmap(p, size);
    return false;
#endif
}

struct Region { uint64_t addr, size, flags; };

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: fncheck_runner in.bin out.bin [seconds]\n"); return 1; }
    const int seconds = argc > 3 ? atoi(argv[3]) : 20;
    std::thread([seconds] { std::this_thread::sleep_for(std::chrono::seconds(seconds)); fprintf(stderr, "timeout\n"); _Exit(21); }).detach();
    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", argv[1]); return 1; }
    auto rd = [&]() { uint64_t v = 0; if (fread(&v, 8, 1, f) != 1) { fprintf(stderr, "short input\n"); exit(1); } return v; };
    static Ctx c;
    memset(&c, 0, sizeof c);
    c.ex_addr = ~0ull;
    const uint64_t fn = rd();
    for (int i = 0; i < 31; i++) c.x[i] = rd();
    c.x[31] = rd();
    for (int i = 0; i < 32; i++) { c.v[i].d[0] = rd(); c.v[i].d[1] = rd(); }
    const uint64_t nzcv = rd();
    c.N = (nzcv >> 3) & 1; c.Z = (nzcv >> 2) & 1; c.C = (nzcv >> 1) & 1; c.V = nzcv & 1;
    c.fpcr = rd(); c.fpsr = rd(); c.tpidr = rd(); c.tpidrro = rd();
    std::vector<Region> regions(rd());
    for (auto &r : regions) { r.addr = rd(); r.size = rd(); r.flags = rd(); }
    // map every 64 KiB block a region touches (Windows reserves address space in 64 KiB units), then fill the regions
    const uint64_t blk = 0x10000;
    std::vector<uint64_t> blocks;
    for (auto &r : regions)
        for (uint64_t b = r.addr & ~(blk - 1); b < r.addr + r.size; b += blk)
            if (blocks.empty() || blocks.back() != b) blocks.push_back(b);
    for (uint64_t b : blocks)
        if (!map_block(b, blk)) { fprintf(stderr, "cannot map %llx (in use in this process)\n", (unsigned long long)b); return 5; }
    for (auto &r : regions)
        if (fread((void *)(uintptr_t)r.addr, 1, r.size, f) != r.size) { fprintf(stderr, "short region\n"); return 1; }
    fclose(f);

    const FnEntry *e = find_fn(fn);
    if (!e) { fprintf(stderr, "%llx is not a lifted function\n", (unsigned long long)fn); return 4; }
    if (!setjmp(g_out)) e->fn(&c);

    FILE *o = fopen(argv[2], "wb");
    if (!o) return 1;
    auto wr = [&](uint64_t v) { fwrite(&v, 8, 1, o); };
    wr(g_status);
    fwrite(g_detail, 1, sizeof g_detail, o);
    wr(fn);
    for (int i = 0; i < 31; i++) wr(c.x[i]);
    wr(c.x[31]);
    for (int i = 0; i < 32; i++) { wr(c.v[i].d[0]); wr(c.v[i].d[1]); }
    wr(((uint64_t)c.N << 3) | (c.Z << 2) | (c.C << 1) | c.V);
    wr(c.fpcr); wr(c.fpsr); wr(c.tpidr); wr(c.tpidrro);
    for (auto &r : regions)
        if (r.flags & 1) fwrite((void *)(uintptr_t)r.addr, 1, r.size, o);
    fclose(o);
    fflush(stderr);
    _Exit(0);   // the timeout thread is still asleep
}
