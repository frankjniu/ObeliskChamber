#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rematerialize uniform reads inside loops: a SPIR-V edit for register pressure (experiment, offline only).

The console's compiler keeps lighting shader 6385c299 at 124 registers; the driver compiles our translation of it to 167, and by the
Dec 7 desktop run's counts no shader lands between 129 and 148 registers, so getting under 128 is what would raise occupancy
(16 warps per SM instead of 12, on the 3090 Ti). About 100-150 values stay live across its light loops. This edit tests whether values
computed before a loop from uniform data (constant-buffer loads, push constants, descriptor handles, and arithmetic on only those and
constants) are among them: every use of such a value inside a loop gets its own copy of the computation, placed just before the use,
and the copied loads are marked Volatile so the driver's compiler does not hoist them out again. Uniform data does not change during
a draw, so the result is exact (check with nxrt_shader_verify A against B); the cost is more loads inside the loop.

Input and output are SPIR-V binaries. Run `spirv-opt -O` first (the translator's Function variables hide the data flow), and
`spirv-val` after. Nothing from the game is written by this tool except the output module, which stays on the tester's disk like
`edited_shaders_dir`'s files.

    remat_edit.py in.spv out.spv [--no-volatile] [--max-chain 12]
    remat_edit.py --self-test
"""
import argparse
import struct
import sys

# opcodes
OpExtInst, OpMemoryModel, OpFunction, OpFunctionEnd, OpVariable, OpLoad, OpStore = 12, 14, 54, 56, 59, 61, 62
OpAccessChain, OpInBoundsAccessChain = 65, 66
OpVectorShuffle, OpCompositeConstruct, OpCompositeExtract = 79, 80, 81
OpSampledImage, OpPhi, OpLoopMerge, OpLabel = 86, 245, 246, 248
OpTypePointer = 32
CONSTANT_OPS = {1, 41, 42, 43, 44, 45, 46, 48, 49, 50, 51, 52}   # OpUndef, OpConstantTrue..OpSpecConstantOp, OpConstantNull, ...
OpDecorate, OpExtInstImport = 71, 11
DEC_BUFFER_BLOCK = 3
GLSL_IMPURE = {35, 51, 76, 77, 78}   # Modf, Frexp (write through a pointer), InterpolateAt* (read an Input)
# result type + result + only id operands: copied when every operand is uniform-derived
PURE_ID_OPS = {
    124,                       # OpBitcast
    109, 110, 111, 112, 113, 114, 115,   # conversions
    126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142,   # arithmetic, VectorTimesScalar
    148,                       # OpDot
    169,                       # OpSelect
    194, 195, 196, 197, 198, 199, 200,   # shifts and bitwise
    OpCompositeConstruct, OpSampledImage,
}
UNIFORM_CLASSES = {0, 2, 9}   # UniformConstant (handles), Uniform (constant buffers), PushConstant
MA_VOLATILE = 0x1


def words_of(data):
    if len(data) % 4:
        raise ValueError('not a whole number of words')
    w = list(struct.unpack('<%dI' % (len(data) // 4), data))
    if not w or w[0] != 0x07230203:
        raise ValueError('not a SPIR-V module (little-endian)')
    return w


def instructions(w):
    out, i = [], 5
    while i < len(w):
        n = w[i] >> 16
        if n == 0 or i + n > len(w):
            raise ValueError('malformed instruction at word %d' % i)
        out.append(w[i:i + n])
        i += n
    return out


def id_operand_slots(ins):
    """Word indexes (in the instruction) that hold ids this edit may rewrite, or None when the layout is not known (left alone)."""
    op, n = ins[0] & 0xffff, len(ins)
    if op in PURE_ID_OPS or op in (OpAccessChain, OpInBoundsAccessChain):
        return list(range(3, n))
    if op == OpLoad:
        return [3]
    if op == OpStore:
        return [1, 2]
    if op == OpCompositeExtract:
        return [3]
    if op == OpVectorShuffle:
        return [3, 4]
    if op == OpExtInst:
        return list(range(5, n))
    if 164 <= op <= 191:          # logical ops and comparisons: type, result, ids
        return list(range(3, n))
    if 143 <= op <= 147:          # matrix and vector products
        return list(range(3, n))
    return None


def remat_inputs(ins):
    """For an instruction that may be copied: (its id operands, word indexes of them). None: not copyable."""
    op, n = ins[0] & 0xffff, len(ins)
    if op in PURE_ID_OPS or op in (OpAccessChain, OpInBoundsAccessChain):
        return list(range(3, n))
    if op == OpLoad:
        return [3]
    if op == OpCompositeExtract:
        return [3]
    if op == OpVectorShuffle:
        return [3, 4]
    if op == OpExtInst:
        return list(range(5, n))
    return None


def edit(w, volatile=True, max_chain=12):
    """Returns (new words, stats dict)."""
    ins = instructions(w)
    bound = w[3]
    stats = dict(loops=0, uses=0, copies=0, loads=0)
    vulkan_mm = any((i[0] & 0xffff) == OpMemoryModel and len(i) >= 3 and i[2] == 3 for i in ins)
    if vulkan_mm:
        volatile = False   # conservative: under the Vulkan memory model the operand is allowed but means something narrower
    # module-level facts
    ptr_class = {}         # pointer type -> storage class
    global_var_class = {}  # global variable -> storage class
    module_ids = set()     # constants and uniform global variables: usable anywhere, copied as they are
    decorations = {}       # id -> its OpDecorate instructions (a copy gets the same: NoContraction keeps the arithmetic exact)
    buffer_block = set()   # struct types decorated BufferBlock (writable, though in the Uniform class)
    pointee = {}
    glsl_set = set()
    first_fn = next((k for k, i in enumerate(ins) if (i[0] & 0xffff) == OpFunction), len(ins))
    last_deco = None
    for k, i in enumerate(ins[:first_fn]):
        op = i[0] & 0xffff
        if op == OpTypePointer and len(i) >= 4:
            ptr_class[i[1]] = i[2]
            pointee[i[1]] = i[3]
        elif op == OpVariable and len(i) >= 4:
            global_var_class[i[2]] = i[3]
            if i[3] in UNIFORM_CLASSES:
                module_ids.add(i[2])
        elif op in CONSTANT_OPS and len(i) >= 3:
            module_ids.add(i[2])
        elif op == OpDecorate and len(i) >= 3:
            decorations.setdefault(i[1], []).append(i)
            if i[2] == DEC_BUFFER_BLOCK:
                buffer_block.add(i[1])
            last_deco = k
        elif op == 72:   # OpMemberDecorate
            last_deco = k
        elif op == OpExtInstImport and bytes(struct.pack('<%dI' % (len(i) - 2), *i[2:])).split(b'\0')[0] == b'GLSL.std.450':
            glsl_set.add(i[1])
    for v, c in list(global_var_class.items()):   # a Uniform-class block decorated BufferBlock is a writable buffer
        t = None
        for i in ins[:first_fn]:
            if (i[0] & 0xffff) == OpVariable and len(i) >= 4 and i[2] == v:
                t = pointee.get(i[1])
        if t in buffer_block:
            global_var_class[v] = -1
            module_ids.discard(v)
    ctx = dict(decorations=decorations, glsl=glsl_set, new_decos=[])
    out_ins = ins[:first_fn]
    k = first_fn
    while k < len(ins):
        # one function: [OpFunction .. OpFunctionEnd]
        end = k
        while (ins[end][0] & 0xffff) != OpFunctionEnd:
            end += 1
        fn = ins[k:end + 1]
        new_fn, bound = edit_function(fn, bound, module_ids, global_var_class, volatile, max_chain, stats, ctx)
        out_ins += new_fn
        k = end + 1
    if ctx['new_decos']:   # the copies' decorations, after the existing ones (annotations stay in their section)
        at = (last_deco + 1) if last_deco is not None else first_fn
        out_ins = out_ins[:at] + ctx['new_decos'] + out_ins[at:]
    out = w[:5]
    out[3] = bound
    for i in out_ins:
        out += i
    stats['decorations'] = len(ctx['new_decos'])
    return out, stats


def edit_function(fn, bound, module_ids, global_var_class, volatile, max_chain, stats, ctx):
    # blocks in layout order
    blocks = []   # [label, [instructions]]
    head = []
    for i in fn:
        op = i[0] & 0xffff
        if op == OpLabel:
            blocks.append([i[1], [i]])
        elif blocks:
            blocks[-1][1].append(i)
        else:
            head.append(i)
    tail = blocks[-1][1].pop() if blocks and (blocks[-1][1][-1][0] & 0xffff) == OpFunctionEnd else None
    index = {b[0]: n for n, b in enumerate(blocks)}
    # loops: header block .. merge block (exclusive), layout order (structured control flow keeps a construct's blocks together)
    loops = []
    for n, (label, body) in enumerate(blocks):
        for i in body:
            if (i[0] & 0xffff) == OpLoopMerge and i[1] in index:
                loops.append((n, index[i[1]]))
    stats['loops'] += len(loops)
    if not loops:
        return head + [i for b in blocks for i in b[1]] + ([tail] if tail else []), bound
    # where each result is defined, and its instruction
    def_at, def_ins = {}, {}
    for n, (label, body) in enumerate(blocks):
        for i in body:
            if len(i) >= 3 and remat_inputs(i) is not None:
                def_at[i[2]] = n
                def_ins[i[2]] = i
    # whether an id is computed from uniform data only (and how many instructions a copy takes)
    memo = {}

    def chain(v, depth=0):
        if v in module_ids:
            return 0
        if v in memo:
            return memo[v]
        memo[v] = None   # cycles (none expected outside phis) count as not copyable
        i = def_ins.get(v)
        if i is None or depth > 64:
            return None
        op = i[0] & 0xffff
        if op == OpExtInst and (i[3] not in ctx['glsl'] or i[4] in GLSL_IMPURE):
            return None
        if op == OpLoad:
            p = i[3]
            root = p
            while root in def_ins and (def_ins[root][0] & 0xffff) in (OpAccessChain, OpInBoundsAccessChain):
                root = def_ins[root][3]
            if global_var_class.get(root) not in UNIFORM_CLASSES:
                return None
        slots = remat_inputs(i)
        total = 1
        for s in slots:
            c = chain(i[s], depth + 1)
            if c is None:
                return None
            total += c
        memo[v] = total if total <= max_chain else None
        return memo[v]

    def in_loop(n, lp):
        return lp[0] <= n < lp[1]

    nonlocal_bound = [bound]

    def emit_copy(v, into, copies):
        """Appends a copy of v's computation to `into`; returns the copy's id."""
        if v in module_ids:
            return v
        if v in copies:
            return copies[v]
        i = list(def_ins[v])
        for s in remat_inputs(i):
            i[s] = emit_copy(i[s], into, copies)
        nid = nonlocal_bound[0]
        nonlocal_bound[0] += 1
        i[2] = nid
        for d in ctx['decorations'].get(v, []):
            nd = list(d)
            nd[1] = nid
            ctx['new_decos'].append(nd)
        if (i[0] & 0xffff) == OpLoad:
            stats['loads'] += 1
            if volatile:
                if len(i) >= 5:
                    i[4] |= MA_VOLATILE
                else:
                    i.append(MA_VOLATILE)
                    i[0] = (len(i) << 16) | OpLoad
        into.append(i)
        stats['copies'] += 1
        copies[v] = nid
        return nid

    for n, (label, body) in enumerate(blocks):
        containing = [lp for lp in loops if in_loop(n, lp)]
        if not containing:
            continue
        new_body, copies = [], {}
        for i in body:
            op = i[0] & 0xffff
            slots = id_operand_slots(i) if op not in (OpPhi, OpLabel, OpLoopMerge) else None
            if slots:
                pre = []
                for s in slots:
                    v = i[s]
                    if v in module_ids or v not in def_at:
                        continue
                    d = def_at[v]
                    # defined outside some loop that holds this use: the value is live across that loop
                    if not any(not in_loop(d, lp) for lp in containing):
                        continue
                    if chain(v) is None:
                        continue
                    i = list(i)
                    i[s] = emit_copy(v, pre, copies)
                    stats['uses'] += 1
                new_body += pre
            new_body.append(i)
        blocks[n][1] = new_body
    return head + [i for b in blocks for i in b[1]] + ([tail] if tail else []), nonlocal_bound[0]


# ---- self-test: a hand-made module (uniform block, a value computed before a loop, used inside it) -------------------------------

def _asm(*instrs):
    w = [0x07230203, 0x00010300, 0, 0, 0]
    for op, *ops in instrs:
        w.append(((len(ops) + 1) << 16) | op)
        w += ops
    w[3] = max(x for x in w[5:] if x < 1000) + 1
    return w


def self_test():
    # ids: 1 void, 2 fn type, 3 float, 4 struct{float}, 5 ptr Uniform struct, 6 var ubo, 7 ptr Uniform float, 8 int, 9 const 0,
    # 10 bool, 11 const true, 12 fn main, labels 20.., values 30..
    m = _asm(
        (17, 1),                         # OpCapability Shader
        (14, 0, 1),                      # OpMemoryModel Logical GLSL450
        (71, 32, 42),                    # OpDecorate %32 NoContraction
        (19, 1), (33, 2, 1), (22, 3, 32), (30, 4, 3), (32, 5, 2, 4), (59, 5, 6, 2), (32, 7, 2, 3),
        (21, 8, 32, 1), (43, 8, 9, 0), (20, 10), (41, 10, 11),
        (54, 1, 12, 0, 2),
        (248, 20),
        (65, 7, 30, 6, 9),               # %30 = access chain ubo.0
        (61, 3, 31, 30),                 # %31 = load
        (133, 3, 32, 31, 31),            # %32 = fmul %31 %31  (live across the loop)
        (249, 21),
        (248, 21), (246, 23, 22, 0), (249, 24),
        (248, 24), (129, 3, 33, 32, 32), (250, 11, 22, 23),   # use of %32 inside the loop
        (248, 22), (249, 21),
        (248, 23), (253,), (56,),
    )
    out, st = edit(m)
    assert st['loops'] == 1 and st['uses'] == 2 and st['copies'] == 3 and st['loads'] == 1, st
    ins = instructions(out)
    # the loop body now starts with access chain, volatile load, fmul, then the fadd on the copy
    body = [i for i in ins]
    at = next(n for n, i in enumerate(body) if (i[0] & 0xffff) == OpLabel and i[1] == 24)
    ops = [body[at + 1 + j][0] & 0xffff for j in range(4)]
    assert ops == [OpAccessChain, OpLoad, 133, 129], ops
    load = body[at + 2]
    assert len(load) == 5 and load[4] & MA_VOLATILE, load
    fadd = body[at + 4]
    assert fadd[3] == fadd[4] == body[at + 3][2] != 32, fadd
    assert out[3] > m[3]
    decos = [i for i in ins if (i[0] & 0xffff) == OpDecorate]
    assert len(decos) == 2 and decos[1][1] == body[at + 3][2] and decos[1][2] == 42, decos   # the fmul copy keeps NoContraction
    # a value from a non-uniform source is left alone
    out2, st2 = edit(m, max_chain=2)
    assert st2['copies'] == 0, st2
    print('self-test passed')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('inp', nargs='?')
    ap.add_argument('out', nargs='?')
    ap.add_argument('--no-volatile', action='store_true', help='copies without Volatile (the driver may hoist them again)')
    ap.add_argument('--max-chain', type=int, default=12, help='largest computation copied per use, in instructions')
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not a.inp or not a.out:
        ap.error('give in.spv out.spv, or --self-test')
    with open(a.inp, 'rb') as f:
        w = words_of(f.read())
    out, st = edit(w, volatile=not a.no_volatile, max_chain=a.max_chain)
    with open(a.out, 'wb') as f:
        f.write(struct.pack('<%dI' % len(out), *out))
    print(f"loops {st['loops']}, uses rewritten {st['uses']}, instructions copied {st['copies']} (loads {st['loads']}), "
          f"words {len(w)} -> {len(out)}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
