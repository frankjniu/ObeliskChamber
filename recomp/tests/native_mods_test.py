# SPDX-License-Identifier: GPL-3.0-or-later
"""Mods and natively replaced functions (GameConfig.inline_replace): a mod's patch or hook site in such a function, or in one its native
routine does the work of (GameConfig.native_absorbs), keeps the lifted original, so Set up finishes and the mod runs. Made-up code only.
Also: fefw's tables name addresses for every supported build. Run: python recomp/tests/native_mods_test.py [clang++]"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
from nxrecomp import program  # noqa: E402
from nxrecomp.config import GameConfig, load_game  # noqa: E402
from nxrecomp.image import Image  # noqa: E402

BASE = 0x7100000000
NOP, RET = 0xd503201f, 0xd65f03c0
ALLOCATOR = (0x750015d330, 0x750015d480, 0x750015d520, 0x750015d810)       # Allocate, Free, Reallocate, GetSizeOf (config.py; every build)
CXX = sys.argv[1] if len(sys.argv) > 1 else shutil.which('clang++')
A, B, C = (BASE + 0x40 * i for i in range(3))      # A: native, does B's work itself; B, C: lifted


def lift(sites='', mods='', plain=()):
    """{function: 'native' or 'lifted'} and the lifted texts, with sites of our own (`sites`) and of mods (`mods`)."""
    cfg = GameConfig()
    cfg.inline_replace = {A: ('native(c, NX_ORIG);', (NOP, NOP))}
    cfg.native_absorbs = {A: (B,)}
    mem = struct.pack('<48I', *([NOP] * 15 + [RET]) * 3)
    env = program.Env(Image('main', BASE, mem, (0, len(mem))), cfg)
    env.ends = {A: B, B: C, C: C + 0x40}
    env.starts = sorted(env.ends)
    env.plain = list(plain)
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, 'main.sites')
        with open(path, 'w', encoding='utf-8') as f:
            f.write('%s\n%s (exefs/*.sites)\n%s\n' % (sites, program.MOD_SITES_MARK, mods))
        program.load_sites(path, env)
    texts = {a: program.lift_function(env, a)[0] for a in (A, B, C)}
    return 'native' if 'native(c' in texts[A] else 'lifted', texts, env.replace_mismatch


def allocator(cfg):
    """The game's heap: its native Allocate hands out slots that only the native Free, Reallocate and GetSizeOf know. With a mod in any of
    the four, Allocate has to be the game's own, so that no such slot meets the game's code. Made-up code at the four addresses: a slot is
    1000, which a native function answers with 1 and the game's own code, that does not know it, with 1001 or more."""
    base = 0x7500000000
    size = max(ALLOCATOR) + 0x40 - base
    mem = bytearray(size)
    for a in ALLOCATOR:                                                    # mov x0, #1 (a pointer of the game's heap); add x0, x0, #1
        struct.pack_into('<2I', mem, a - base, 0xd2800020 if a == ALLOCATOR[0] else 0x91000400, RET)
    for at, want in zip((None, *ALLOCATOR), ('1 1 1', '6 6 6', '3 2 2', '2 3 2', '2 2 3')):
        code = bytearray(mem)
        if at is not None:                                                 # the mod: mov x0, #5; add x0, x0, #2
            struct.pack_into('<I', code, at - base, 0xd28000a0 if at == ALLOCATOR[0] else 0x91000800)
        test = GameConfig()
        test.native_absorbs = cfg.native_absorbs
        test.inline_replace = {a: ('/* native */ c->x[0] = 1000;' if a == ALLOCATOR[0] else
                                   '/* native */ if (c->x[0] < 1000) NX_ORIG(c); else c->x[0] = 1;',
                                   struct.unpack_from('<2I', mem, a - base)) for a in ALLOCATOR}
        env = program.Env(Image('sdk', base, bytes(code), (0, size)), test)
        env.ends = {a: a + 8 for a in ALLOCATOR}
        env.starts = sorted(env.ends)
        env.plain = [] if at is None else [(at, at + 4)]
        texts = [program.lift_function(env, a)[0] for a in ALLOCATOR]
        native = [a for a, t in zip(ALLOCATOR, texts) if '/* native */' in t]
        assert native == [a for a in ALLOCATOR if at is None or a not in (at, ALLOCATOR[0])], (at, native)
        assert run(texts) in (None, want), (at, run(texts), want)


def run(texts):
    """What Free, Reallocate and GetSizeOf each make of what Allocate returns, in the compiled C++; None without a compiler."""
    if not CXX:
        return None
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 'a.cpp'), os.path.join(d, 'a.exe')
        with open(src, 'w', encoding='utf-8') as f:
            f.write('#include <nxrecomp/cxx.h>\n#include <cstdio>\nextern "C" {\n%s\n}\nint main() {\n' % '\n'.join(texts))
            for i, a in enumerate(ALLOCATOR[1:]):
                f.write('{ static Ctx c; f_%x(&c); f_%x(&c); printf("%s%%llu", (unsigned long long)c.x[0]); }\n' % (ALLOCATOR[0], a, ' ' * (i > 0)))
            f.write('}\n')
        subprocess.run([CXX, '-std=c++20', '-O1', '-mcx16', '-mfma', '-fno-strict-aliasing', '-ffp-contract=off', '-w',
                        '-I', os.path.join(ROOT, 'recomp', 'include'), '-o', exe, src], check=True)
        return subprocess.run([exe], capture_output=True, text=True, timeout=60, check=True).stdout


def main():
    how, texts, kept = lift()
    assert how == 'native' and not kept
    for kind, at in (('entryhook', A), ('midhook', A), ('inline', A), ('inline', A + 8), ('midhook', A + 8), ('inline', A + 0x3c),
                     ('entryhook', B), ('inline', B + 0x10)):
        how, texts, kept = lift(mods='%s 0x%x' % (kind, at))
        assert how == 'lifted' and kept == [A], (kind, hex(at))
        call = {'entryhook': 'nx_hook_entry', 'midhook': 'nx_site_midhook', 'inline': 'nx_site_inline'}[kind]
        assert (kind, at) == ('midhook', A) or '%s(c, 0x%xULL)' % (call, at) in texts[A if at < B else B], (kind, hex(at))
    assert lift(mods='entryhook 0x%x' % C)[0] == 'native'                 # another function
    assert lift(sites='inline 0x%x' % (A + 8))[0] == 'native'             # our own sites know about the native routine
    for at, how in ((A, 'lifted'), (B + 4, 'lifted'), (C, 'native')):     # patches
        assert lift(plain=[(at, at + 4)])[0] == how, hex(at)

    # fefw: every function a native routine does the work of has an address in every build
    from importlib import util
    spec = util.spec_from_file_location('fefw_config', os.path.join(ROOT, 'recomp', 'games', 'fefw', 'config.py'))
    fefw = util.module_from_spec(spec)
    spec.loader.exec_module(fefw)
    for bid in fefw.BUILDS:
        with tempfile.TemporaryDirectory() as d:
            head = bytearray(0x60)
            head[:4] = b'NSO0'
            head[0x40:0x54] = bytes.fromhex(bid)
            with open(os.path.join(d, 'main'), 'wb') as f:
                f.write(head)
            cfg = load_game('fefw', {'path': os.path.join(d, 'main')})
        assert len(cfg.native_absorbs) == 3 and set(cfg.native_absorbs) <= set(cfg.inline_replace), bid
        moves = fefw.BUILD_ADDRESSES.get(bid, {})
        want = {moves.get(a, a): tuple(moves.get(f, f) for f in fs) for a, fs in fefw.Config.native_absorbs.items()}
        assert cfg.native_absorbs == want, bid
        allocator(cfg)
    print('native_mods_test: ok')


if __name__ == '__main__':
    main()
