#!/usr/bin/env python3
"""How much half-precision work the hottest shaders hold, on the console and in our translation (native fp16 question).

The game's Ampere shaders use packed-half instructions (HADD2, HMUL2, HFMA2, HMNMX2, HSET2/HSETP2, F2FP packs, .F16 texture results).
Our front end (ampere/frontend/AmpereEmit.cs, EmitHalfAmpere and HalfPair) widens each of them to fp32: every source half is unpacked
(GLSL.std.450 UnpackHalf2x16), the op runs twice in fp32 and the result is packed again (PackHalf2x16). Native fp16 would remove those
conversions. Whether that is worth building depends on how much of the hot shaders is half math: this tool counts it.

Inputs:
  --sass   the TSV of `sassdecode --census <corpus> --hashes ...` (console side: instructions by class, console registers)
  --spirv  the shader cache's spirv folder (PC side: SPIR-V instructions, PackHalf2x16 / UnpackHalf2x16 calls, Float16 capability)
  --edited optional: the cache's `edited` folder (lighting_edit.py's modules); counted as well where present
Both sides are keyed by the code hash (first 16 hex of SHA-1 of the code area); --hashes takes prefixes. Nothing here holds game data:
the files are read where they are and only counts are printed.

usage: fp16_census.py --hashes 6385c299,ee541a5d,8ab94383 --spirv <cache>/spirv [--edited <cache>/edited] [--sass census.tsv]
       fp16_census.py --self-test
"""
import argparse
import csv
import os
import re
import struct
import sys

OP_EXT_INST_IMPORT, OP_EXT_INST, OP_CAPABILITY, OP_FUNCTION, OP_FCONVERT = 11, 12, 17, 54, 115
GLSL_PACK_HALF, GLSL_UNPACK_HALF = 58, 62
CAP_FLOAT16 = 9
CANDIDATE_SHARE = 10.0   # % of console instructions that are half ALU or half conversions: worth a timing variant (bigwins gpu.md idea 1)


def spirv_counts(words):
    """dict(instructions in functions, pack, unpack, fconvert, float16 capability) of one module (a list of u32 words)."""
    if len(words) < 5 or words[0] != 0x07230203:
        raise ValueError('not a SPIR-V module')
    glsl = set()
    n = pack = unpack = fconv = 0
    f16 = False
    in_fn = False
    i = 5
    while i < len(words):
        op, length = words[i] & 0xffff, words[i] >> 16
        if length == 0:
            raise ValueError(f'zero-length instruction at word {i}')
        if op == OP_EXT_INST_IMPORT:
            name = struct.pack(f'<{length - 2}I', *words[i + 2:i + length]).split(b'\0', 1)[0]
            if name == b'GLSL.std.450':
                glsl.add(words[i + 1])
        elif op == OP_CAPABILITY and words[i + 1] == CAP_FLOAT16:
            f16 = True
        elif op == OP_FUNCTION:
            in_fn = True
        if in_fn:
            n += 1
            if op == OP_EXT_INST and length >= 5 and words[i + 3] in glsl:
                if words[i + 4] == GLSL_PACK_HALF:
                    pack += 1
                elif words[i + 4] == GLSL_UNPACK_HALF:
                    unpack += 1
            elif op == OP_FCONVERT:
                fconv += 1
        i += length
    return dict(spv_instructions=n, pack_half=pack, unpack_half=unpack, fconvert=fconv, float16_cap=f16)


def read_spv(path):
    data = open(path, 'rb').read()
    if len(data) % 4:
        raise ValueError(f'{path}: size not a multiple of 4')
    return list(struct.unpack(f'<{len(data) // 4}I', data))


def find(folder, prefix):
    if not folder or not os.path.isdir(folder):
        return None
    hits = sorted(f for f in os.listdir(folder) if f.endswith('.spv') and f.lower().startswith(prefix.lower()))
    if len(hits) > 1:
        print(f'note: {prefix} matches {len(hits)} modules in {folder}; using {hits[0]} (give a longer prefix)', file=sys.stderr)
    return os.path.join(folder, hits[0]) if hits else None


def read_sass(path):
    rows = {}
    with open(path, newline='') as f:
        for r in csv.DictReader(f, delimiter='\t'):
            rows[r['hash']] = r
    return rows


def report(hashes, spirv_dir, edited_dir, sass):
    cols = ['hash', 'stage', 'console_regs', 'sass_insts', 'half_alu', 'half_conv', 'tex_f16', 'half_share%',
            'spv_insts', 'unpack', 'pack', 'edited_unpack', 'verdict']
    print('\t'.join(cols))
    for h in hashes:
        s = next((r for k, r in sass.items() if k.lower().startswith(h.lower())), None) if sass else None
        p = find(spirv_dir, h)
        c = spirv_counts(read_spv(p)) if p else None
        e = find(edited_dir, h)
        ec = spirv_counts(read_spv(e)) if e else None
        share = float(s['half_share']) if s else None
        if share is None:
            verdict = 'no console census'
        elif share >= CANDIDATE_SHARE:
            verdict = 'candidate: build a timing variant'
        else:
            verdict = 'little half math'
        row = [h, s['stage'] if s else '-', s['console_regs'] if s else '-', s['instructions'] if s else '-',
               s['half_alu'] if s else '-', s['half_conv'] if s else '-', s['tex_f16'] if s else '-',
               f'{share:.1f}' if share is not None else '-',
               c['spv_instructions'] if c else 'not in cache', c['unpack_half'] if c else '-', c['pack_half'] if c else '-',
               ec['unpack_half'] if ec else '-', verdict]
        print('\t'.join(str(x) for x in row))


def self_test():
    def module(body_ops, f16=False):
        name = b'GLSL.std.450\0'
        name += b'\0' * (-len(name) % 4)
        nw = list(struct.unpack(f'<{len(name) // 4}I', name))
        w = [0x07230203, 0x00010300, 0, 100, 0]
        w += [(2 << 16) | OP_CAPABILITY, 1]
        if f16:
            w += [(2 << 16) | OP_CAPABILITY, CAP_FLOAT16]
        w += [((2 + len(nw)) << 16) | OP_EXT_INST_IMPORT, 1] + nw
        w += [(5 << 16) | OP_FUNCTION, 2, 3, 0, 4]
        for op in body_ops:
            if op == 'pack':
                w += [(6 << 16) | OP_EXT_INST, 5, 6, 1, GLSL_PACK_HALF, 7]
            elif op == 'unpack':
                w += [(6 << 16) | OP_EXT_INST, 5, 6, 1, GLSL_UNPACK_HALF, 7]
            elif op == 'other_ext':
                w += [(6 << 16) | OP_EXT_INST, 5, 6, 1, 31, 7]   # Sqrt
            elif op == 'fconvert':
                w += [(4 << 16) | OP_FCONVERT, 5, 6, 7]
        w += [(1 << 16) | 56]   # OpFunctionEnd
        return w
    c = spirv_counts(module(['unpack', 'unpack', 'pack', 'other_ext', 'fconvert']))
    assert c == dict(spv_instructions=7, pack_half=1, unpack_half=2, fconvert=1, float16_cap=False), c
    assert spirv_counts(module([], f16=True))['float16_cap'] is True
    try:
        spirv_counts([1, 2, 3, 4, 5])
        raise AssertionError('accepted a bad magic')
    except ValueError:
        pass
    print('self-test passed')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--hashes', help='shader code hash prefixes, comma separated (the hottest shaders by GPU time)')
    ap.add_argument('--spirv', help="the shader cache's spirv folder")
    ap.add_argument('--edited', help="the shader cache's edited folder (optional)")
    ap.add_argument('--sass', help='TSV from sassdecode --census (optional)')
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not a.hashes or not (a.spirv or a.sass):
        ap.error('--hashes and at least one of --spirv / --sass')
    hashes = [h for h in re.split(r'[,\s]+', a.hashes) if h]
    report(hashes, a.spirv, a.edited, read_sass(a.sass) if a.sass else None)
    return 0


if __name__ == '__main__':
    sys.exit(main())
