# SPDX-License-Identifier: GPL-3.0-or-later
"""Mod code that crosses from one lifted function into the next: what the console would run must run here too. Made-up code only, laid out
like the game's main (its MOD0 record is in the read-only data, so discovery adds no function for code no symbol or unwind row covers).
Each case is lifted in full and as a mod swap (nxrecomp/delta.py), and both must agree; with a C++ compiler the lifted code also runs.
Run: python recomp/tests/mod_boundaries_test.py [clang++] (without the argument: the clang++ on the path; none: the text checks only)"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
os.environ['NXRECOMP_OPT'] = 'flags,vstore,tregs,loopbar,nvlocal'          # as fefw's config.py
from nxrecomp import delta, opt, program  # noqa: E402
from nxrecomp.image import Image  # noqa: E402

BASE = 0x7100000000
SIZE = 0x4000                          # the image; the read-only data starts there
RET, NOP = 0xd65f03c0, 0xd503201f
CXX = sys.argv[1] if len(sys.argv) > 1 else shutil.which('clang++')


def add(d, n, imm):
    return 0x91000000 | imm << 10 | n << 5 | d


def cmp(n, imm):
    return 0xf1000000 | imm << 10 | n << 5 | 31


def b(pc, to):
    return 0x14000000 | ((to - pc) >> 2) & 0x3ffffff


def bl(pc, to):
    return b(pc, to) | 0x80000000


def b_cond(pc, to, cc):
    return 0x54000000 | (((to - pc) >> 2) & 0x7ffff) << 5 | cc


def cbz(pc, to, r):
    return 0xb4000000 | (((to - pc) >> 2) & 0x7ffff) << 5 | r


def cbnz(pc, to, r):
    return cbz(pc, to, r) | 0x01000000


EQ, NE = 0, 1

# The runtime's side of the lifted code. Arguments: the function, x0, and what a midhook does: 0 returns 0, 1 "handled", 2 runs the rest of the
# function itself (call_guest at its own site) and returns 1. Prints x0, the callouts in order and a trap.
HARNESS = r'''
#undef NX_NOESCAPE_CTX            // as in the runtime (ctx.h)
#include <nxrecomp/ctx.h>
#include <cstdio>
#include <cstdlib>
#include <string>
extern "C" {
extern const NxModule nxmod_main;
static std::string log_;
static int mode, depth;
static void done(Ctx *c) { printf("%llu%s\n", (unsigned long long)c->x[0], log_.c_str()); fflush(stdout); exit(0); }
static void note(const char *what, uint64_t a) { char s[64]; snprintf(s, sizeof s, " %s:%llx", what, (unsigned long long)(a & 0xffffff)); log_ += s; }
void call_indirect(Ctx *c, uint64_t addr) {
    for (int i = 0; i < nxmod_main.nfns; i++) if (nxmod_main.fns[i].addr == addr) return nxmod_main.fns[i].fn(c);
    note("unknown", addr); done(c);
}
void host_import(Ctx *c, uint32_t) { note("import", 0); done(c); }
static Ctx ctx;
void guest_trap(const char *, uint64_t a) { note("trap", a); done(&ctx); }
void guest_unimpl(uint64_t a, uint32_t, const char *) { note("unimpl", a); done(&ctx); }
void guest_svc(Ctx *, uint32_t) {}
uint64_t guest_mrs(Ctx *, uint32_t) { return 0; }
void guest_msr(Ctx *, uint32_t, uint64_t) {}
void stx_diag(Ctx *, uint64_t, uint64_t, uint64_t, uint64_t, int) {}
void nx_catch_call(Ctx *c, void (*body)(Ctx *, uint64_t)) { body(c, 0); }
void nx_site_inline(Ctx *, uint64_t a) { note("inline", a); }
int nx_hook_entry(Ctx *, uint64_t a) { note("entry", a); return 0; }
int nx_site_midhook(Ctx *c, uint64_t a) {
    note("mid", a);
    if (++depth > 3) { note("nested", a); done(c); }
    if (mode == 2) call_indirect(c, a);
    depth--;
    return mode != 0;
}
}
int main(int, char **v) {
    mode = atoi(v[3]);
    ctx.x[0] = strtoull(v[2], nullptr, 0);
    ctx.x[30] = 0x1234;
    call_indirect(&ctx, strtoull(v[1], nullptr, 0));
    done(&ctx);
}
'''


FLAGS = [CXX, '-std=c++20', '-O1', '-mcx16', '-mfma', '-fno-strict-aliasing', '-ffp-contract=off', '-w', '-DNX_NOESCAPE_CTX',
         '-I', os.path.join(ROOT, 'recomp', 'include')]
_shared = []


def shared():
    """What every compiled case has in common, built once: the lifted code's header, precompiled, and the harness's object."""
    if not _shared:
        d = tempfile.TemporaryDirectory()
        pch, src, obj = (os.path.join(d.name, n) for n in ('cxx.pch', 'harness.cpp', 'harness.o'))
        with open(src, 'w', encoding='utf-8') as f:
            f.write(HARNESS)
        subprocess.run(FLAGS + ['-x', 'c++-header', os.path.join(ROOT, 'recomp', 'include', 'nxrecomp', 'cxx.h'), '-o', pch], check=True)
        subprocess.run(FLAGS + ['-c', src, '-o', obj], check=True)
        _shared.extend((d, pch, obj))
    return _shared[1:]


class Case:
    """Functions {address: words} (module offsets), as the game has them, and what a mod writes over them ({address: words}) with the
    sites of the port (own) and of mods (mods). A mod's words past the last function are a cave: the text grows over it."""

    def __init__(self, funcs, patch=None, own='', mods='', extra=(), entries=()):
        self.log = []
        self.entries = [(BASE + a, 0) for a in entries]      # what Set up found in the mod's code (--entries)
        text = max(a + 4 * len(w) for a, w in funcs.items())
        self.dir = tempfile.TemporaryDirectory()
        d = self.dir.name
        mem, self.plain = bytearray(SIZE + 0x1000), []
        struct.pack_into('<I', mem, 4, SIZE)                 # MOD0 in the read-only data
        for a, words in funcs.items():
            struct.pack_into('<%dI' % len(words), mem, a, *words)
        listed = [(a, a + 4 * len(w)) for a, w in funcs.items() if a not in extra]
        self.sites = {}
        for name, mod in (('own', ''), ('all', mods)):
            self.sites[name] = os.path.join(d, name + '.sites')
            with open(self.sites[name], 'w', encoding='utf-8') as f:
                f.write(own + ('\n%s\n%s\n' % (program.MOD_SITES_MARK, mod) if mod else ''))
        self.lift('old', mem, text, listed, 'own', facts=True)
        for a, words in (patch or {}).items():
            struct.pack_into('<%dI' % len(words), mem, a, *words)
            self.plain.append((a, a + 4 * len(words)))
            if a >= text:
                text = max(text, a + 4 * len(words))
        self.plain.sort()
        self.old = self.texts('old')
        self.new = self.lift('new', mem, text, listed, 'all')
        delta.lift_delta(self.spec('all'), os.path.join(d, 'facts'), os.path.join(d, 'swap'), log=lambda *a: None)
        for key, t in self.texts('swap').items():
            assert self.new[key] == t, 'the mod swap differs in %s_%x:\n%s\n%s' % (key + (self.new[key], t))
        for key, t in self.new.items():
            assert self.old.get(key) == t or key in self.texts('swap'), 'the mod swap leaves out %s_%x' % key

    def spec(self, sites):
        return {'kind': 'test', 'path': None, 'base': BASE, 'name': 'main', 'game': 'generic', 'patches': None, 'sites': self.sites[sites],
                'index': None, 'plain': self.plain, 'layout': [], 'entries': self.entries if sites == 'all' else []}

    def lift(self, out, mem, text, listed, sites, facts=False):
        def image(spec):
            img = Image('main', BASE, bytes(mem), (0, text))
            img.segments, img.mod0 = [(0, text, 5), (SIZE, 0x1000, 4)], SIZE
            img.symtab_is_dynamic, img.abs_is_addr = False, True
            img.symbols = lambda: [('fn_%x' % a, 2, 1, 1, BASE + a, e - a) for a, e in listed]
            return img
        program.open_image = image
        program.lift_module(self.spec(sites), os.path.join(self.dir.name, out), 1, 2, log=lambda *a: self.log.append(' '.join(map(str, a))),
                            facts=os.path.join(self.dir.name, 'facts') if facts else None)
        return self.texts(out)

    def texts(self, out):
        r = {}
        d = os.path.join(self.dir.name, out)
        for n in sorted(os.listdir(d)):
            if re.fullmatch(r'(c|swap)_\d+\.cpp', n):
                with open(os.path.join(d, n), encoding='utf-8') as f:
                    for m in re.finditer(r'^(?:__attribute__\(\(.*?\)\) )*void ([fu])_([0-9a-f]+)\(.*?^\}$', f.read(), re.M | re.S):
                        r[m.group(1), int(m.group(2), 16) - BASE] = m.group(0)
        return r

    def run(self, entry, x0, mode=0, lift='new'):
        """What the lifted code does, or None without a compiler: 'x0 callouts'."""
        if not CXX:
            return None
        d = self.dir.name
        exe = os.path.join(d, lift + '.exe')
        if not os.path.exists(exe):
            pch, harness = shared()
            files = [os.path.join(d, lift, n) for n in sorted(os.listdir(os.path.join(d, lift))) if n.endswith('.cpp')]
            subprocess.run(FLAGS + ['-o', exe, '-include-pch', pch] + files + [harness], check=True)
        r = subprocess.run([exe, hex(BASE + entry), str(x0), str(mode)], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        return r.stdout.strip()

    def skipped(self):
        """The (hook, function) the lifter says it can't call: a line of its log per hook, which Set up reads."""
        found = [re.match(r'hook not called on every path: midhook 0x([0-9a-f]+) in the function at 0x([0-9a-f]+)', x) for x in self.log]
        return sorted({(int(m.group(1), 16) - BASE, int(m.group(2), 16) - BASE) for m in found if m})

    def check(self, entry, x0, want, mode=0, lift='new'):
        got = self.run(entry, x0, mode, lift)
        assert got in (None, want), 'f(%d), hooks %d: %r, expected %r' % (x0, mode, got, want)


def grown():
    """A patched function that runs on into the padding behind it."""
    for pad in ((), (NOP,)):
        c = Case({0x100: [add(0, 0, 1), RET], 0x140: [add(0, 0, 100), RET]}, {0x104: [add(0, 0, 2), *pad, add(0, 0, 4), RET]})
        assert ('f', 0x108) in c.new and 'fell off' not in c.new['f', 0x100]
        c.check(0x100, 0, '1', lift='old')
        c.check(0x100, 0, '7')
        c.check(0x140, 0, '100')
    # through the padding into the next function
    c = Case({0x100: [add(0, 0, 1), RET], 0x110: [add(0, 0, 100), RET]}, {0x104: [NOP, NOP, NOP]})
    c.check(0x100, 0, '101')
    # a last call that does not return stays the end of its function, whatever a mod puts behind it
    c = Case({0x100: [add(0, 0, 1), bl(0x104, 0x140)], 0x140: [RET], 0x180: [add(0, 0, 1), RET]}, {0x108: [0x64636261], 0x180: [add(0, 0, 9)]})
    assert c.new['f', 0x100] == c.old['f', 0x100] and ('f', 0x108) not in c.new


def inline_at_the_end():
    """An inline site on the last instruction of a piece: the piece still runs on into the next."""
    cave = 0x200
    f = [add(0, 0, 1), add(0, 0, 2), add(0, 0, 4), add(0, 0, 8), RET]                       # 0x104 detoured, back to 0x108 or 0x10c
    for own, mods in (('inline 0x%x\n' % (BASE + 0x108), ''), ('', 'inline 0x%x' % (BASE + 0x108))):
        c = Case({0x100: f, 0x140: [RET]}, {0x104: [b(0x104, cave)], cave: [cbz(cave, 0x10c, 1), b(cave + 4, 0x108)]}, own, mods)
        assert 'f_%x(c);' % (BASE + 0x10c) in c.new['f', 0x108], c.new['f', 0x108]
        c.check(0x100, 0, '9')
        c.check(0x108, 0, '12 inline:108')
    # an inline site on an instruction that does end the function adds nothing after it
    for last in (RET, b(0x104, 0x140), 0xd61f0200):
        c = Case({0x100: [add(0, 0, 1), last], 0x140: [RET]}, own='inline 0x%x\n' % (BASE + 0x104), mods='inline 0x%x' % (BASE + 0x100))
        assert 'fell off' not in c.new['f', 0x100] and c.new['f', 0x100].count('f_') - 1 == (last == b(0x104, 0x140)), c.new['f', 0x100]


def hook_behind_a_patch():
    """A midhook behind the place where a mod's patch leaves its function: it runs once, however the run gets there."""
    hook, cave = 0x110, 0x200
    f = [add(0, 0, 1), add(0, 0, 2), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), add(0, 0, 32), RET]
    site = 'midhook 0x%x' % (BASE + hook)

    def case(patch, funcs=None, own='', mods=site, **kw):
        return Case({0x100: f, 0x140: [RET], **(funcs or {})}, patch, own, mods, **kw)

    def ran(c, *want):
        """0: the hook returns 0; 1: it handled the call; 2: it runs the rest itself."""
        assert not c.skipped(), c.skipped()
        for mode, w in enumerate(want):
            c.check(0x100, 0, w + ' mid:110', mode)
    # no patch, and a patch that stays in the function: as ever
    ran(case({}), '63', '15', '63')
    ran(case({0x104: [add(0, 0, 3)]}), '64', '16', '64')
    # the patch returns some way before the hook, right at it (by a branch and a conditional one), at the function's entry
    ran(case({0x104: [b(0x104, cave)], cave: [add(0, 0, 100), b(cave + 4, 0x108)]}), '161', '113', '161')
    ran(case({0x10c: [b(0x10c, cave)], cave: [add(0, 0, 100), b(cave + 4, hook)]}), '155', '107', '155')
    ran(case({0x10c: [b(0x10c, cave)], cave: [cmp(0, 7), b_cond(cave + 4, hook, EQ), RET]}), '55', '7', '55')
    ran(case({0x100: [b(0x100, cave)], cave: [add(0, 0, 100), b(cave + 4, 0x104)]}), '162', '114', '162')
    # two patches one after the other, and one in the padding the first runs on through
    ran(case({0x100: [b(0x100, cave)], 0x108: [b(0x108, cave + 8)], cave: [add(0, 0, 100), b(cave + 4, 0x104), add(0, 0, 200), b(cave + 12, 0x10c)]}),
        '358', '310', '358')
    # the same for a hook of the port's own
    ran(case({0x104: [b(0x104, cave)], cave: [b(cave, 0x108)]}, own=site + '\n', mods=''), '61', '13', '61')
    # the patch behind the hook leaves it alone; one that passes the hook by calls none
    ran(case({0x114: [b(0x114, cave)], cave: [add(0, 0, 100), b(cave + 4, 0x118)]}), '131', '15', '131')
    c = case({0x104: [b(0x104, cave)], cave: [add(0, 0, 100), b(cave + 4, 0x114)]})
    c.check(0x100, 0, '133')
    assert not c.skipped()
    # a cold part of the function (a function of its own to the lifter) comes back to the hook
    ran(case({0x104: [b(0x104, 0x180)]}, {0x180: [add(0, 0, 100), b(0x184, hook)]}), '149', '101', '149')
    # and one in another file of the lifted code: a mod swap has to replace it as well
    c = case({0x104: [b(0x104, 0x300)]}, {0x180: [NOP] * 60 + [RET], 0x300: [add(19, 19, 1), add(0, 0, 100), b(0x308, hook)]})
    assert 'nx_site_midhook' in c.texts('swap')['f', 0x300]
    ran(c, '149', '101', '149')
    # two hooks: each once
    c = case({0x100: [b(0x100, cave)], cave: [b(cave, 0x104)]}, mods='midhook 0x%x\n%s' % (BASE + 0x108, site))
    c.check(0x100, 0, '62 mid:108 mid:110')
    c.check(0x100, 0, '2 mid:108', 1)
    c.check(0x100, 0, '62 mid:108 mid:110', 2)
    # a function that has no patch keeps its hook as it was, also where a cold part of it comes back to the hook
    c = case({0x140: [NOP]}, {0x180: [b(0x180, hook)]})
    c.check(0x180, 0, '48')
    # A loop: the hook may be reached again from the hook, so a hook that runs the rest itself would be called inside itself. Nothing is
    # changed, and the log says so. The same where the lifter can't tell where the code goes.
    loop = [add(0, 0, 1), add(1, 1, 3), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), 0xd1000421, cbnz(0x118, 0x108, 1), RET]
    for patch, funcs in (({0x104: [b(0x104, cave)], cave: [add(1, 1, 2), b(cave + 4, 0x108)]}, {0x100: loop}),
                         ({0x104: [b(0x104, cave)], 0x114: [b(0x114, cave + 8)], cave: [NOP, b(cave + 4, 0x108), cbz(cave + 8, 0x108, 1), RET]}, None),
                         ({0x104: [b(0x104, cave)], 0x114: [b(0x114, cave + 8)], cave: [NOP, b(cave + 4, 0x108), 0xd61f0120]}, None),
                         ({0x104: [b(0x104, cave)], 0x114: [cbz(0x114, 0x100, 1)], cave: [add(1, 1, 1), b(cave + 4, 0x108)]}, None)):
        c = case(patch, funcs)
        assert c.skipped() == [(hook, 0x100)], c.log
        assert 'nx_site_midhook' not in c.new['f', 0x108]
    # a loop that ends before the hook is none for it
    early = [add(1, 1, 2), add(0, 0, 4), 0xd1000421, cbnz(0x10c, 0x104, 1), add(0, 0, 16), RET]
    c = case({0x100: [b(0x100, cave)], cave: [add(1, 1, 2), b(cave + 4, 0x104)]}, {0x100: early})
    ran(c, '24', '8', '24')
    # registers: the hook reads and the rest gets what the code before it left in x9..x17 and the flags
    regs = [NOP, add(9, 0, 5), cmp(0, 0), NOP, add(0, 9, 1), b_cond(0x114, 0x11c, EQ), add(0, 0, 100), RET]
    ran(case({0x100: [b(0x100, cave)], cave: [b(cave, 0x104)]}, {0x100: regs}), '6', '0', '6')


def ways_back_to_a_hook():
    """What counts as a way back from a patch to a hook, and which of them the lifter's log blames on the patch."""
    hook, cave = 0x110, 0x200
    f = [add(0, 0, 1), add(0, 0, 2), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), add(0, 0, 32), RET]
    loop = [add(1, 1, 3), add(0, 0, 2), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), 0xd1000421, cbnz(0x118, 0x10c, 1), RET]
    site = 'midhook 0x%x' % (BASE + hook)
    # A call made by hand: adr x15, back; b routine; the routine ends with br x15. Set up lists `back` as an entry.
    call = {0x104: [b(0x104, cave)], cave: [0x1000004f, b(cave + 4, cave + 0x20), b(cave + 8, 0x108)], cave + 0x20: [add(0, 0, 100), 0xd61f01e0]}
    c = Case({0x100: f, 0x140: [RET]}, call, mods=site, entries=[cave + 8])
    assert not c.skipped()
    for mode, x0 in enumerate((161, 113, 161)):
        c.check(0x100, 0, '%d mid:110' % x0, mode)
    # ... and in a loop the log says so
    assert Case({0x100: loop, 0x140: [RET]}, call, mods=site, entries=[cave + 8]).skipped() == [(hook, 0x100)]
    # a patch that ends in a call through a register alone says nothing about the hook
    assert not Case({0x100: f, 0x140: [RET]}, {0x104: [cbz(0x104, cave, 1)], cave: [0xd61f0200]}, mods=site).skipped()


def not_the_patch():
    """A cold part of the function comes back into a loop: the hook is not called on that path without the patch either, so no line."""
    hook, cave = 0x110, 0x200
    loop = [add(1, 1, 2), cbz(0x104, 0x180, 0), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), 0xd1000421, cbnz(0x118, 0x10c, 1), RET]
    funcs = {0x100: loop, 0x140: [RET], 0x180: [add(0, 0, 100), b(0x184, 0x10c)]}
    site = 'midhook 0x%x' % (BASE + hook)
    bare = Case(funcs, mods=site)
    for patch in ({0x100: [add(1, 1, 3)]}, {0x114: [0xd1000821]}, {0x11c: [RET]}):
        c = Case(funcs, patch, mods=site)
        assert not c.skipped(), patch
        assert 'nx_site_midhook' not in c.new['f', 0x10c] and 'nx_site_midhook' not in bare.new['f', 0x10c]
    # with a patch that leaves the function and comes back there is one
    assert Case(funcs, {0x108: [b(0x108, cave)], cave: [b(cave, 0x10c)]}, mods=site).skipped() == [(hook, 0x100)]


def two_hooks():
    """Behind a hook the way back runs that hook's own function, which goes on to the end of the function and calls the later hooks itself."""
    cave = 0x200
    loop = [add(1, 1, 2), add(0, 0, 2), add(0, 0, 4), add(0, 0, 8), add(0, 0, 16), 0xd1000421, cbnz(0x118, 0x10c, 1), RET]
    funcs, mods = {0x100: loop, 0x140: [RET]}, 'midhook 0x%x\nmidhook 0x%x' % (BASE + 0x108, BASE + 0x110)
    c = Case(funcs, {0x100: [b(0x100, cave)], cave: [add(1, 1, 2), b(cave + 4, 0x104)]}, mods=mods)
    assert not c.skipped()
    c.check(0x100, 0, '54 mid:108 mid:110 mid:110')
    # a way back behind the first hook passes the second one by; so does one that leaves the first hook's function to before it
    assert Case(funcs, {0x108: [b(0x108, cave)], cave: [b(cave, 0x10c)]}, mods=mods).skipped() == [(0x110, 0x100)]
    c = Case({**funcs, 0x100: loop[:6] + [cbnz(0x118, 0x104, 1), RET]}, {0x100: [b(0x100, cave)], cave: [add(1, 1, 2), b(cave + 4, 0x104)]}, mods=mods)
    assert (0x108, 0x100) in c.skipped()


def flags_past_a_branch_out():
    """A patched function compares, may branch to another function, and its patch goes on with the flags in the mod's own code."""
    cave, other = 0x200, 0x140
    tail = [add(0, 0, 100), RET, add(0, 0, 200), RET]
    use = [b_cond(cave, 0x114, EQ), b(cave + 4, 0x10c)]
    for out in (0x37000000 | (other - 0x104) >> 2 << 5, cbz(0x104, other, 1), b_cond(0x104, other, 11)):       # tbnz x0, #0; cbz x1; b.lt
        f = [cmp(0, 6), out, b_cond(0x108, 0x114, EQ), *tail]
        start = [add(1, 1, 1), b(0x184, 0x100)]                                       # (x1 = 1; the flags are not those of the compare)
        old, new = (Case({0x100: f, other: [add(0, 0, 1), RET], 0x180: start}, p) for p in ({}, {0x108: [b(0x108, cave)], cave: use}))
        for x0 in (4, 5, 6, 8):
            want = old.run(0x180, x0, lift='new')
            new.check(0x180, x0, want)
        assert CXX is None or old.run(0x180, 6) == '206'
    # a hook on that branch, or on one that stays in the function: the code behind it is reached as well
    use = [b_cond(cave, 0x118, EQ), b(cave + 4, 0x110)]
    f = [NOP, 0, cmp(0, 6), b_cond(0x10c, 0x118, EQ), *tail]
    start = [cmp(0, 0), add(1, 1, 1), b(0x188, 0x100)]
    for to in (other, 0x110):
        for site, said in (('inline', ' inline:104'), ('midhook', ' mid:104')):
            f[1] = cbz(0x104, to, 1)
            for patch in {}, {0x10c: [b(0x10c, cave)], cave: use}:
                c = Case({0x100: f, other: [add(0, 0, 1), RET], 0x180: start}, patch, mods='%s 0x%x' % (site, BASE + 0x104))
                c.check(0x180, 5, '105' + said)
                c.check(0x180, 6, '206' + said)
    # the ways out of a jump table: each case that leaves saves the flags itself; and a branch out does not undo what a hook saved
    text = 'void f_1(Ctx *__restrict NX_NOESC c) {\n  (void)(adds64(c, c->x[0], ~(uint64_t)6ULL, 1));\n  %s\n}'
    save = 'c->N = gf.N;'
    t, _ = opt.optimize(text % 'switch (c->x[1]) { case 0x2ULL: { f_2(c); return; } case 0x3ULL: { f_3(c); return; } default: '
                        'call_indirect(c, c->x[1]); return; }', flags_abi=False, xregs=False, vregs=False)
    assert t.count(save) == 3, t
    out = 'if (c->x[1] == 0) { f_2(c); return; }'
    reads, sets = text.replace('  (void)', '  if (cond(c, 0)) goto L_1;\nL_1: (void)'), text.split('\n')[1]
    behind = out + '\n  { f_3(c); return; }'
    for t, abi, n in ((text % behind, False, 2),
                      (text % ('{ nx_site_inline(c, 0x4ULL); %s }\n  { f_3(c); return; }' % out), False, 1),      # stored for the hook already
                      # a function no mod patched keeps its text, also one that reads flags at its start, and with a hook on the branch
                      (reads % behind, True, 1), (reads % ('{ nx_site_inline(c, 0x4ULL); %s }\n%s\n  { f_3(c); return; }' % (out, sets)), True, 1)):
        t, _ = opt.optimize(t, flags_abi=abi, xregs=False, vregs=False)
        assert t.count(save) == n, (n, t)


def hook_in_a_loop():
    """docs/MODDING.md 6.1: a midhook in a loop runs on every pass; one that runs the rest itself on the first only, unless the loop
    goes back to the function's first instruction."""
    for start, x0, itself in ((0x104, 16, 1), (0x100, 18, 3)):
        f = [add(0, 0, 1), NOP, add(0, 0, 5), 0xd1000421, cbnz(0x110, start, 1), RET]            # x1 passes
        c = Case({0x100: f, 0x140: [add(1, 1, 3), b(0x144, 0x100)]}, mods='midhook 0x%x' % (BASE + 0x108))
        c.check(0x140, 0, '%d' % x0 + ' mid:108' * 3)
        c.check(0x140, 0, '%d' % x0 + ' mid:108' * itself, 2)


def main():
    grown()
    inline_at_the_end()
    hook_behind_a_patch()
    ways_back_to_a_hook()
    not_the_patch()
    two_hooks()
    flags_past_a_branch_out()
    hook_in_a_loop()
    print('mod_boundaries_test: ok%s' % ('' if CXX else ' (no C++ compiler: the lifted code was not run)'))


if __name__ == '__main__':
    main()
