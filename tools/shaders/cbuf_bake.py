#!/usr/bin/env python3
"""Bake constant-buffer words that never change into a translated shader as constants (constant-buffer specialisation).

The runtime's [nvn] cbuf_census (runtime/src/gfx/nvn/nvn_cbuf_census.cpp) writes cbuf_census_<hash>.tsv: for each constant bank
a shader reads and each 32-bit word of it, whether the word kept one value over a window of play. This tool takes the shader's
SPIR-V from the Set up cache and replaces every load of such a word with the value the census saw, as a constant, so the
driver's compiler can fold it (the question this answers: does the NVIDIA driver then give the shader fewer registers; compare
with `nxrt_shader_verify --stats`, tools/shaders/README.md, "Constant-buffer census and bake").

How our back end lays out constant buffers (tools/shaders/backend/Resources.cs, Memory.cs): every bank c[k] is a Uniform
variable of a Block struct { vec4 data[4096]; } (std140, ArrayStride 16), named "<stage>_c<k>" with its DescriptorSet and
Binding, and a read is OpAccessChain(variable, 0, vec4 index, component) -> pointer to a 32-bit scalar, then OpLoad. A chain
whose indexes are all OpConstants names word 4 * index + component (a chain without the component, a whole vec4, names four
words). Such an OpLoad whose words are all baked is replaced, in place and with the same result id, by an OpBitcast to the load's
own type of a 32-bit unsigned integer OpConstant holding the census's bits (a vec4: of an OpConstantComposite of four, as a uvec4),
declared before the first function; a load of an integer type becomes an OpConstant of that type directly. The bits go in as integers
because a float OpConstant holding a denormal or a NaN with a payload may not survive a driver's constant folding (flushed to zero,
quieted or canonicalised), while an integer bit pattern and a bitcast keep them. Everything else stays:
loads through a computed index, words that changed, other banks, and the access chains themselves (dead after the bake, so the
module still declares and "uses" the same bindings and the shader verifier matches A and B binding for binding).

Which words: rows of the selected banks (--banks, default all in the TSV) that the SPIR-V reads with constant indices
(static = yes), were seen (draws >= --min-draws), never changed (constant = yes) and that no GPU write, unbound draw or short
binding put in doubt (updated = no and reason empty or "-", when the census has those columns). With several census TSVs (several sessions:
other resolution, other map, other settings) a word must be constant in each and, by default, have the same value in each;
--session-words also bakes a word that is constant within every session but differs between them, with the first TSV's value
(a "per-session" word: right for that session only; a runtime specialisation would have to key on it).

Writes <out>.spv and <out>.baked.tsv (bank, set, binding, word, first, constant: the words baked and their values, the format
nxrt_shader_verify --cbuf-values reads, so the reference module gets the same words in its buffers), and copies the input folder's
results.tsv beside the output when the output folder has none (the verifier matches bindings through it). Then runs spirv-val on the
output when it is on PATH (or --spirv-val): `spirv-val --target-env vulkan1.3 <out>.spv`, the harness's default target.

usage: cbuf_bake.py --spv <cache>/spirv/<hash>.spv --census cbuf_census_<hash>.tsv [--census more.tsv ...] --out <dir>/<hash>.spv
                    [--banks 3,24] [--min-draws 1] [--session-words] [--spirv-val exe | --no-val]
       cbuf_bake.py --self-test
Nothing from a game is in this file: the self-test builds its own small module.
"""
import argparse
import csv
import os
import shutil
import struct
import subprocess
import sys
import tempfile

MAGIC = 0x07230203

# opcodes
OP_NAME = 5
OP_EXTINST_IMPORT = 11
OP_MEMORY_MODEL = 14
OP_ENTRY_POINT = 15
OP_EXECUTION_MODE = 16
OP_CAPABILITY = 17
OP_TYPE_VOID = 19
OP_TYPE_INT = 21
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_ARRAY = 28
OP_TYPE_STRUCT = 30
OP_TYPE_POINTER = 32
OP_TYPE_FUNCTION = 33
OP_CONSTANT = 43
OP_CONSTANT_COMPOSITE = 44
OP_FUNCTION = 54
OP_FUNCTION_END = 56
OP_BITCAST = 124
OP_VARIABLE = 59
OP_LOAD = 61
OP_STORE = 62
OP_ACCESS_CHAIN = 65
OP_IN_BOUNDS_ACCESS_CHAIN = 66
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72
OP_LABEL = 248
OP_RETURN = 253

DEC_BLOCK = 2
DEC_ARRAY_STRIDE = 6
DEC_LOCATION = 30
DEC_BINDING = 33
DEC_DESCRIPTOR_SET = 34
DEC_OFFSET = 35
SC_UNIFORM = 2


def parse(words):
    """[(opcode, operand words list, word offset)] of a module, header excluded."""
    if len(words) < 5 or words[0] != MAGIC:
        raise ValueError("not a SPIR-V module (magic)")
    out = []
    i = 5
    while i < len(words):
        n = words[i] >> 16
        op = words[i] & 0xFFFF
        if n == 0 or i + n > len(words):
            raise ValueError("malformed instruction at word %d" % i)
        out.append((op, list(words[i + 1:i + n])))
        i += n
    return out


def encode(op, operands):
    return [((len(operands) + 1) << 16) | op] + list(operands)


def read_spv(path):
    data = open(path, "rb").read()
    if len(data) % 4:
        raise ValueError("%s: size is not a multiple of 4" % path)
    return list(struct.unpack("<%dI" % (len(data) // 4), data))


def write_spv(path, words):
    with open(path, "wb") as f:
        f.write(struct.pack("<%dI" % len(words), *words))


def read_census(path):
    """(bank, set, binding, word) -> {first, constant, static, draws} from a census TSV (by header names)."""
    rows = {}
    with open(path, newline="") as f:
        r = csv.DictReader(f, delimiter="\t")
        need = {"bank", "set", "binding", "word", "first"}
        if not need.issubset(r.fieldnames or []):
            raise ValueError("%s: needs columns %s" % (path, ", ".join(sorted(need))))
        for row in r:
            key = (int(row["bank"]), int(row["set"]), int(row["binding"]), int(row["word"]))
            draws = row.get("draws", "1")
            reason = (row.get("reason") or "-").strip()
            rows[key] = {
                "first": int(row["first"], 16) & 0xFFFFFFFF,
                "constant": row.get("constant", "yes") == "yes",
                "static": row.get("static", "yes") == "yes",
                "draws": int(draws) if draws.isdigit() else 0,
                # a GPU write may have changed it unseen, or a draw had the bank unbound or too short (census columns; older TSVs: none)
                "doubt": row.get("updated", "no") == "yes" or reason not in ("", "-"),
            }
    return rows


def choose_words(censuses, banks, min_draws, session_words):
    """{(set, binding, word): (bank, value)} to bake, and counts for the report."""
    first = censuses[0]
    chosen = {}
    differ = 0
    for key, row in first.items():
        bank, s, b, w = key
        if banks is not None and bank not in banks:
            continue
        ok = True
        values = set()
        for c in censuses:
            r = c.get(key)
            if not r or not r["static"] or not r["constant"] or r.get("doubt") or r["draws"] < min_draws:
                ok = False
                break
            values.add(r["first"])
        if not ok:
            continue
        if len(values) > 1:
            differ += 1
            if not session_words:
                continue
        chosen[(s, b, w)] = (bank, row["first"])
    return chosen, differ


def bake(words, chosen):
    """The module with the chosen words' loads replaced. Returns (new words, report dict)."""
    insts = parse(words)
    bound = words[3]
    set_of, binding_of, names = {}, {}, {}
    types = {}          # id -> (opcode, operands)
    constants = {}      # id -> 32-bit value of a scalar integer OpConstant
    pointers = {}       # pointer type id -> (storage class, pointee)
    variables = {}      # id -> (pointer type, storage class)
    int_types = {}      # signedness -> id of OpTypeInt 32
    uvec4 = None        # id of OpTypeVector (uint 32) 4
    for op, a in insts:
        if op == OP_TYPE_INT and len(a) == 3 and a[1] == 32:
            int_types.setdefault(a[2], a[0])
        if op == OP_DECORATE and len(a) >= 3:
            if a[1] == DEC_DESCRIPTOR_SET:
                set_of[a[0]] = a[2]
            elif a[1] == DEC_BINDING:
                binding_of[a[0]] = a[2]
        elif op == OP_NAME:
            raw = struct.pack("<%dI" % (len(a) - 1), *a[1:])
            names[a[0]] = raw.split(b"\0", 1)[0].decode("utf-8", "replace")
        elif op in (OP_TYPE_INT, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_ARRAY, OP_TYPE_STRUCT):
            types[a[0]] = (op, a[1:])
        elif op == OP_TYPE_POINTER:
            pointers[a[0]] = (a[1], a[2])
        elif op == OP_CONSTANT and len(a) == 3:
            constants[a[1]] = a[2]
        elif op == OP_VARIABLE:
            variables[a[1]] = (a[0], a[2])

    # the uniform blocks with chosen words: variable id -> (set, binding)
    wanted_sb = {(s, b) for (s, b, _w) in chosen}
    targets = {}
    for v, (_pt, sc) in variables.items():
        if sc != SC_UNIFORM or v not in set_of or v not in binding_of:
            continue
        if (set_of[v], binding_of[v]) in wanted_sb:
            targets[v] = (set_of[v], binding_of[v])

    for tid, (op, a) in types.items():
        if op == OP_TYPE_VECTOR and a[0] == int_types.get(0) and a[1] == 4 and uvec4 is None:
            uvec4 = tid

    def scalar32(tid):
        t = types.get(tid)
        return t is not None and t[0] in (OP_TYPE_INT, OP_TYPE_FLOAT) and t[1][0] == 32

    def is_int(tid):
        return types.get(tid, (None,))[0] == OP_TYPE_INT

    # access chains into a target with constant indexes: chain id -> (set, binding, [words])
    chains = {}
    dynamic_chains = 0
    for op, a in insts:
        if op not in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) or len(a) < 3 or a[2] not in targets:
            continue
        idx = a[3:]
        vals = [constants.get(i) for i in idx]
        if len(idx) < 2 or any(v is None for v in vals) or vals[0] != 0:
            dynamic_chains += 1
            continue
        s, b = targets[a[2]]
        if len(idx) == 2:
            ws = [4 * vals[1] + c for c in range(4)]
        elif len(idx) == 3 and vals[2] < 4:
            ws = [4 * vals[1] + vals[2]]
        else:
            dynamic_chains += 1
            continue
        chains[a[1]] = (s, b, ws)

    new_types = []      # types the bake needs that the module lacks (uint, uvec4), before new_consts
    new_consts = []     # instructions to add before the first function
    removed = set()     # instruction positions to drop
    in_place = {}       # instruction position -> the instruction that replaces it (an OpBitcast)
    replaced = 0
    kept = 0
    baked_words = {}
    uint_consts = {}    # value -> id of a uint OpConstant this bake added

    def new_id():
        nonlocal bound
        bound += 1
        return bound - 1

    def uint_type():
        if 0 not in int_types:
            int_types[0] = new_id()
            new_types.append(encode(OP_TYPE_INT, [int_types[0], 32, 0]))
        return int_types[0]

    def uint_const(v):
        if v not in uint_consts:
            uint_consts[v] = new_id()
            new_consts.append(encode(OP_CONSTANT, [uint_type(), uint_consts[v], v]))
        return uint_consts[v]

    def uvec4_type():
        nonlocal uvec4
        if uvec4 is None:
            u = uint_type()
            uvec4 = new_id()
            new_types.append(encode(OP_TYPE_VECTOR, [uvec4, u, 4]))
        return uvec4

    for pos, (op, a) in enumerate(insts):
        if op != OP_LOAD or len(a) < 3 or a[2] not in chains:
            continue
        rtype, rid, ptr = a[0], a[1], a[2]
        s, b, ws = chains[ptr]
        if not all((s, b, w) in chosen for w in ws):
            kept += 1
            continue
        vals = [chosen[(s, b, w)][1] for w in ws]
        if len(ws) == 1 and scalar32(rtype):
            if is_int(rtype):
                new_consts.append(encode(OP_CONSTANT, [rtype, rid, vals[0]]))        # an integer constant keeps its bits
                removed.add(pos)
            else:
                in_place[pos] = encode(OP_BITCAST, [rtype, rid, uint_const(vals[0])])
        elif len(ws) == 4 and types.get(rtype, (None,))[0] == OP_TYPE_VECTOR and types[rtype][1][1] == 4 and scalar32(types[rtype][1][0]):
            comp_type = types[rtype][1][0]
            if is_int(comp_type):
                ids = []
                for v in vals:
                    ids.append(new_id())
                    new_consts.append(encode(OP_CONSTANT, [comp_type, ids[-1], v]))
                new_consts.append(encode(OP_CONSTANT_COMPOSITE, [rtype, rid] + ids))
                removed.add(pos)
            else:
                ids = [uint_const(v) for v in vals]
                cid = new_id()
                new_consts.append(encode(OP_CONSTANT_COMPOSITE, [uvec4_type(), cid] + ids))
                in_place[pos] = encode(OP_BITCAST, [rtype, rid, cid])
        else:
            kept += 1
            continue
        replaced += 1
        for w in ws:
            baked_words[(s, b, w)] = chosen[(s, b, w)]

    out = list(words[:5])
    out[3] = bound
    inserted = False
    for pos, (op, a) in enumerate(insts):
        if op == OP_FUNCTION and not inserted:
            for c in new_types + new_consts:
                out.extend(c)
            inserted = True
        if pos in removed:
            continue
        if pos in in_place:
            out.extend(in_place[pos])
            continue
        out.extend(encode(op, a))
    if not inserted and (new_consts or new_types):
        raise ValueError("no function in the module")
    report = {
        "targets": sorted("%s (set %d binding %d)" % (names.get(v, "%" + str(v)), s, b) for v, (s, b) in targets.items()),
        "chains": len(chains),
        "dynamic_chains": dynamic_chains,
        "loads_replaced": replaced,
        "loads_kept": kept,
        "words_baked": len(baked_words),
        "baked": baked_words,
    }
    return out, report


def write_baked_tsv(path, baked):
    with open(path, "w", newline="") as f:
        f.write("bank\tset\tbinding\tword\tfirst\tconstant\n")
        for (s, b, w), (bank, v) in sorted(baked.items(), key=lambda kv: (kv[1][0], kv[0])):
            f.write("%d\t%d\t%d\t%d\t0x%08x\tyes\n" % (bank, s, b, w, v))


def find_spirv_val(arg):
    if arg:
        return arg
    exe = shutil.which("spirv-val")
    if exe:
        return exe
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        for name in ("spirv-val.exe", "spirv-val"):
            p = os.path.join(sdk, "Bin", name)
            if os.path.exists(p):
                return p
    return None


def validate(exe, path):
    r = subprocess.run([exe, "--target-env", "vulkan1.3", path], capture_output=True, text=True)
    return r.returncode == 0, (r.stdout + r.stderr).strip()


def run(args):
    words = read_spv(args.spv)
    censuses = [read_census(p) for p in args.census]
    banks = None if not args.banks else {int(x, 0) for x in args.banks.split(",") if x.strip()}
    chosen, differ = choose_words(censuses, banks, args.min_draws, args.session_words)
    out, rep = bake(words, chosen)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    write_spv(args.out, out)
    tsv = os.path.splitext(args.out)[0] + ".baked.tsv"
    write_baked_tsv(tsv, rep["baked"])
    # the verifier matches bindings through each folder's results.tsv: give the output folder the input's, when it has none
    res_in = os.path.join(os.path.dirname(os.path.abspath(args.spv)), "results.tsv")
    res_out = os.path.join(os.path.dirname(os.path.abspath(args.out)), "results.tsv")
    if os.path.exists(res_in) and not os.path.exists(res_out):
        shutil.copyfile(res_in, res_out)
        print("copied %s beside the output (nxrt_shader_verify reads it)" % res_in)
    print("blocks: %s" % (", ".join(rep["targets"]) or "none"))
    print("words chosen %d (%d differ between the census files: %s); constant-index chains %d, computed-index chains %d"
          % (len(chosen), differ, "baked with the first file's value" if args.session_words else "left out", rep["chains"], rep["dynamic_chains"]))
    print("loads replaced %d, loads of these blocks kept %d; words baked %d" % (rep["loads_replaced"], rep["loads_kept"], rep["words_baked"]))
    print("wrote %s and %s" % (args.out, tsv))
    if args.no_val:
        return 0
    exe = find_spirv_val(args.spirv_val)
    if not exe:
        print("spirv-val not found (PATH, VULKAN_SDK): not validated; run spirv-val --target-env vulkan1.3 %s" % args.out)
        return 0
    ok, msg = validate(exe, args.out)
    print("spirv-val --target-env vulkan1.3: %s%s" % ("ok" if ok else "FAILED", "" if ok else "\n" + msg))
    return 0 if ok else 1


# ---- self-test: a small module of our own in the translator's layout ------------------------------------------------------------

def _str_words(s):
    b = s.encode() + b"\0"
    b += b"\0" * (-len(b) % 4)
    return list(struct.unpack("<%dI" % (len(b) // 4), b))


def build_test_module():
    """A fragment shader reading two banks the way the translator does: fp_c3 (set 0 binding 22) words 0, 1, 4, 5, 12, 13 and a whole
    vec4 at index 2, a computed-index read of fp_c3, and fp_c1 (set 0 binding 20) word 0. Writes their sum to output 0."""
    ids = {}
    nxt = [1]

    def new(name):
        ids[name] = nxt[0]
        nxt[0] += 1
        return ids[name]

    for n in ("void", "fnvoid", "float", "v4", "int", "uint", "uint4096", "arr", "blk", "pblk", "pf", "pv4", "pout", "out",
              "c3", "c1", "pin", "fin", "i0", "i1", "i2", "i5", "u4096", "main", "label",
              "ac0", "ac1", "ac5", "acv", "ld0", "ld1", "ld5", "ldv", "fidx", "iidx", "acd", "ldd", "acc1", "ldc1",
              "s1", "s2", "s3", "s4", "e0", "res", "vres", "i3",
              "ac4", "ld4", "ac12", "ld12", "ac13", "ld13", "s5", "s6", "s7"):
        new(n)
    I = ids
    m = []
    m += encode(OP_CAPABILITY, [1])                       # Shader
    m += encode(OP_MEMORY_MODEL, [0, 1])                  # Logical GLSL450
    m += encode(OP_ENTRY_POINT, [4, I["main"]] + _str_words("main") + [I["out"], I["fin"]])   # Fragment
    m += encode(OP_EXECUTION_MODE, [I["main"], 7])        # OriginUpperLeft
    m += encode(OP_NAME, [I["c3"]] + _str_words("fp_c3"))
    m += encode(OP_NAME, [I["c1"]] + _str_words("fp_c1"))
    m += encode(OP_DECORATE, [I["arr"], DEC_ARRAY_STRIDE, 16])
    m += encode(OP_DECORATE, [I["blk"], DEC_BLOCK])
    m += encode(OP_MEMBER_DECORATE, [I["blk"], 0, DEC_OFFSET, 0])
    m += encode(OP_DECORATE, [I["c3"], DEC_DESCRIPTOR_SET, 0])
    m += encode(OP_DECORATE, [I["c3"], DEC_BINDING, 22])
    m += encode(OP_DECORATE, [I["c1"], DEC_DESCRIPTOR_SET, 0])
    m += encode(OP_DECORATE, [I["c1"], DEC_BINDING, 20])
    m += encode(OP_DECORATE, [I["out"], DEC_LOCATION, 0])
    m += encode(OP_DECORATE, [I["fin"], DEC_LOCATION, 0])
    m += encode(OP_TYPE_VOID, [I["void"]])
    m += encode(OP_TYPE_FUNCTION, [I["fnvoid"], I["void"]])
    m += encode(OP_TYPE_FLOAT, [I["float"], 32])
    m += encode(OP_TYPE_VECTOR, [I["v4"], I["float"], 4])
    m += encode(OP_TYPE_INT, [I["int"], 32, 1])
    m += encode(OP_TYPE_INT, [I["uint"], 32, 0])
    m += encode(OP_CONSTANT, [I["uint"], I["u4096"], 4096])
    m += encode(OP_TYPE_ARRAY, [I["arr"], I["v4"], I["u4096"]])
    m += encode(OP_TYPE_STRUCT, [I["blk"], I["arr"]])
    m += encode(OP_TYPE_POINTER, [I["pblk"], SC_UNIFORM, I["blk"]])
    m += encode(OP_TYPE_POINTER, [I["pf"], SC_UNIFORM, I["float"]])
    m += encode(OP_TYPE_POINTER, [I["pv4"], SC_UNIFORM, I["v4"]])
    m += encode(OP_TYPE_POINTER, [I["pout"], 3, I["v4"]])  # Output
    m += encode(OP_TYPE_POINTER, [I["pin"], 1, I["float"]])  # Input
    for n, v in (("i0", 0), ("i1", 1), ("i2", 2), ("i3", 3), ("i5", 5)):
        m += encode(OP_CONSTANT, [I["int"], I[n], v])
    m += encode(OP_VARIABLE, [I["pblk"], I["c3"], SC_UNIFORM])
    m += encode(OP_VARIABLE, [I["pblk"], I["c1"], SC_UNIFORM])
    m += encode(OP_VARIABLE, [I["pout"], I["out"], 3])
    m += encode(OP_VARIABLE, [I["pin"], I["fin"], 1])
    m += encode(OP_FUNCTION, [I["void"], I["main"], 0, I["fnvoid"]])
    m += encode(OP_LABEL, [I["label"]])
    # word 0 = index 0 comp 0; word 1 = index 0 comp 1; word 5 = index 1 comp 1
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac0"], I["c3"], I["i0"], I["i0"], I["i0"]])
    m += encode(OP_LOAD, [I["float"], I["ld0"], I["ac0"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac1"], I["c3"], I["i0"], I["i0"], I["i1"]])
    m += encode(OP_LOAD, [I["float"], I["ld1"], I["ac1"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac5"], I["c3"], I["i0"], I["i1"], I["i1"]])
    m += encode(OP_LOAD, [I["float"], I["ld5"], I["ac5"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac4"], I["c3"], I["i0"], I["i1"], I["i0"]])   # word 4 (the census says a GPU write hit it)
    m += encode(OP_LOAD, [I["float"], I["ld4"], I["ac4"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac12"], I["c3"], I["i0"], I["i3"], I["i0"]])  # word 12 (a denormal)
    m += encode(OP_LOAD, [I["float"], I["ld12"], I["ac12"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["ac13"], I["c3"], I["i0"], I["i3"], I["i1"]])  # word 13 (a NaN with a payload)
    m += encode(OP_LOAD, [I["float"], I["ld13"], I["ac13"]])
    m += encode(OP_ACCESS_CHAIN, [I["pv4"], I["acv"], I["c3"], I["i0"], I["i2"]])          # words 8..11
    m += encode(OP_LOAD, [I["v4"], I["ldv"], I["acv"]])
    # computed index: int(input) -> c3[idx].x, never baked
    m += encode(OP_LOAD, [I["float"], I["fidx"], I["fin"]])
    m += encode(110, [I["int"], I["iidx"], I["fidx"]])                                       # OpConvertFToS
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["acd"], I["c3"], I["i0"], I["iidx"], I["i0"]])
    m += encode(OP_LOAD, [I["float"], I["ldd"], I["acd"]])
    m += encode(OP_ACCESS_CHAIN, [I["pf"], I["acc1"], I["c1"], I["i0"], I["i0"], I["i0"]])
    m += encode(OP_LOAD, [I["float"], I["ldc1"], I["acc1"]])
    m += encode(129, [I["float"], I["s1"], I["ld0"], I["ld1"]])                              # OpFAdd
    m += encode(129, [I["float"], I["s2"], I["s1"], I["ld5"]])
    m += encode(129, [I["float"], I["s3"], I["s2"], I["ldd"]])
    m += encode(129, [I["float"], I["s4"], I["s3"], I["ldc1"]])
    m += encode(81, [I["float"], I["e0"], I["ldv"], 0])                                      # OpCompositeExtract
    m += encode(129, [I["float"], I["s5"], I["s4"], I["e0"]])
    m += encode(129, [I["float"], I["s6"], I["s5"], I["ld4"]])
    m += encode(129, [I["float"], I["s7"], I["s6"], I["ld12"]])
    m += encode(129, [I["float"], I["res"], I["s7"], I["ld13"]])
    m += encode(80, [I["v4"], I["vres"], I["res"], I["res"], I["res"], I["res"]])   # OpCompositeConstruct
    m += encode(OP_STORE, [I["out"], I["vres"]])
    m += encode(OP_RETURN, [])
    m += encode(OP_FUNCTION_END, [])
    header = [MAGIC, 0x00010000, 0, nxt[0], 0]
    return header + m, ids


def self_test(spirv_val_arg):
    words, I = build_test_module()
    tmp = tempfile.mkdtemp(prefix="cbuf_bake_test_")
    try:
        src = os.path.join(tmp, "in.spv")
        write_spv(src, words)
        census = os.path.join(tmp, "census.tsv")
        f1 = struct.unpack("<I", struct.pack("<f", 1.5))[0]
        header = ("bank\tset\tbinding\tword\toffset\tstatic\tdraws\tdistinct\tconstant\tper_frame_only\tfirst\tvalues\tupdated\tunbound_draws\t"
                  "short_draws\treason\n")
        with open(census, "w") as f:
            rows = [
                (3, 0, 22, 0, "yes", 10, 1, "yes", "-", f1),          # baked
                (3, 0, 22, 1, "yes", 10, 3, "no", "yes", 0),          # changes per frame: kept
                (3, 0, 22, 5, "yes", 10, 1, "yes", "-", 0x40000000),  # baked (2.0)
                (3, 0, 22, 8, "yes", 10, 1, "yes", "-", 0),           # the vec4: all four constant -> composite
                (3, 0, 22, 9, "yes", 10, 1, "yes", "-", 0),
                (3, 0, 22, 10, "yes", 10, 1, "yes", "-", 0),
                (3, 0, 22, 11, "yes", 10, 1, "yes", "-", 0x3f800000),
                (3, 0, 22, 12, "yes", 10, 1, "yes", "-", 0x00000001),  # the smallest denormal: baked as integer bits
                (3, 0, 22, 13, "yes", 10, 1, "yes", "-", 0x7fc00123),  # a quiet NaN with a payload: baked as integer bits
                (1, 0, 20, 0, "yes", 10, 1, "yes", "-", 0x3f000000),  # c1: bank 1, left out by --banks 3
            ]
            f.write(header)
            for bank, s, b, w, st, d, n, c, pf, v in rows:
                f.write("%d\t%d\t%d\t%d\t0x%x\t%s\t%d\t%d\t%s\t%s\t0x%08x\t-\tno\t0\t0\t-\n" % (bank, s, b, w, w * 4, st, d, n, c, pf, v))
            # word 4: one value, but a vkCmdUpdateBuffer hit it (updated = yes): never baked, even with constant = yes in the row
            f.write("3\t0\t22\t4\t0x10\tyes\t10\t1\tyes\t-\t0x3f800000\t-\tyes\t0\t0\tupdate-buffer\n")
        out = os.path.join(tmp, "out.spv")
        ns = argparse.Namespace(spv=src, census=[census], out=out, banks="3", min_draws=1, session_words=False,
                                spirv_val=spirv_val_arg, no_val=True)
        rc = run(ns)
        assert rc == 0
        baked = read_spv(out)
        insts = parse(baked)
        loads = {a[1] for op, a in insts if op == OP_LOAD}
        consts = {a[1]: a[2] for op, a in insts if op == OP_CONSTANT}
        comps = {a[1]: a[2:] for op, a in insts if op == OP_CONSTANT_COMPOSITE}
        casts = {a[1]: (a[0], a[2]) for op, a in insts if op == OP_BITCAST}
        uint_ids = {a[0] for op, a in insts if op == OP_TYPE_INT and a[1:] == [32, 0]}
        const_type = {a[1]: a[0] for op, a in insts if op == OP_CONSTANT}

        def baked_bits(rid):
            """The bits a float load was baked to: OpBitcast of a uint OpConstant (or of a uvec4 composite of them), else None."""
            if rid in loads or rid not in casts:
                return None
            src = casts[rid][1]
            if src in consts:
                return consts[src] if const_type[src] in uint_ids else None
            if src in comps and all(const_type.get(x) in uint_ids for x in comps[src]):
                return [consts[x] for x in comps[src]]
            return None

        problems = []
        if any(op == OP_CONSTANT and a[0] == I["float"] for op, a in insts):
            problems.append("a float OpConstant was emitted (bits must go in as integers)")
        if baked_bits(I["ld0"]) != f1:
            problems.append("word 0 not baked to 1.5 (uint bits + OpBitcast)")
        if baked_bits(I["ld5"]) != 0x40000000:
            problems.append("word 5 not baked to 2.0")
        if baked_bits(I["ld12"]) != 0x00000001:
            problems.append("word 12 (denormal 0x00000001) not baked as its integer bits")
        if baked_bits(I["ld13"]) != 0x7fc00123:
            problems.append("word 13 (NaN 0x7fc00123) not baked as its integer bits")
        if I["ld4"] not in loads:
            problems.append("word 4 (updated = yes) was baked")
        if I["ld1"] not in loads:
            problems.append("word 1 (changes) was baked")
        if I["ldd"] not in loads:
            problems.append("the computed-index load was baked")
        if I["ldc1"] not in loads:
            problems.append("bank 1 was baked although --banks 3")
        if baked_bits(I["ldv"]) != [0, 0, 0, 0x3f800000]:
            problems.append("the vec4 at words 8..11 was not baked to (0, 0, 0, 1) as a bitcast uvec4")
        rows = list(csv.DictReader(open(os.path.splitext(out)[0] + ".baked.tsv"), delimiter="\t"))
        if sorted(int(r["word"]) for r in rows) != [0, 5, 8, 9, 10, 11, 12, 13]:
            problems.append("baked.tsv lists words %s" % [r["word"] for r in rows])
        # several sessions: word 5 differs in the second -> left out unless --session-words
        census2 = os.path.join(tmp, "census2.tsv")
        with open(census) as f:
            text = f.read().replace("0x40000000", "0x40400000")
        with open(census2, "w") as f:
            f.write(text)
        ch, differ = choose_words([read_census(census), read_census(census2)], {3}, 1, False)
        if (0, 22, 5) in ch or differ != 1:
            problems.append("a word that differs between sessions was chosen without --session-words")
        ch, _ = choose_words([read_census(census), read_census(census2)], {3}, 1, True)
        if ch.get((0, 22, 5)) != (3, 0x40000000):
            problems.append("--session-words did not take the first file's value")
        # a reason other than "-" (here: a draw bound the bank too short) also keeps a word out
        census3 = os.path.join(tmp, "census3.tsv")
        with open(census) as f:
            lines = f.read().splitlines(True)
        with open(census3, "w") as f:
            for ln in lines:
                c = ln.split("\t")
                if c[0] == "3" and c[3] == "0":
                    c[-1] = "beyond-size\n"
                f.write("\t".join(c))
        ch, _ = choose_words([read_census(census3)], {3}, 1, False)
        if (0, 22, 0) in ch or (0, 22, 5) not in ch:
            problems.append("a word with reason beyond-size was chosen (or the others were lost)")
        exe = find_spirv_val(spirv_val_arg)
        if exe:
            for p in (src, out):
                ok, msg = validate(exe, p)
                if not ok:
                    problems.append("spirv-val %s: %s" % (os.path.basename(p), msg))
            print("self-test: spirv-val --target-env vulkan1.3 on input and output: %s" % ("ok" if not any("spirv-val" in p for p in problems) else "FAILED"))
        else:
            print("self-test: spirv-val not found: the modules were not validated")
        if problems:
            print("self-test FAILED:\n  " + "\n  ".join(problems))
            return 1
        print("self-test passed")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--spv", help="translated module (<shader cache>/spirv/<hash>.spv)")
    ap.add_argument("--census", action="append", default=[], help="cbuf_census_<hash>.tsv (repeat for several sessions)")
    ap.add_argument("--out", help="output module (<dir>/<hash>.spv); <out>.baked.tsv is written beside it")
    ap.add_argument("--banks", default="", help="comma list of constant banks to bake (c[k] numbers, e.g. 3,24); default: all in the census")
    ap.add_argument("--min-draws", type=int, default=1, help="a word must have been seen in at least this many draws (default 1)")
    ap.add_argument("--session-words", action="store_true", help="also bake words constant within each census file but different between them")
    ap.add_argument("--spirv-val", default=None, help="spirv-val executable (default: PATH, then VULKAN_SDK)")
    ap.add_argument("--no-val", action="store_true", help="do not run spirv-val")
    ap.add_argument("--self-test", action="store_true", help="bake a small synthetic module and check the result")
    args = ap.parse_args()
    if args.self_test:
        return self_test(args.spirv_val)
    if not args.spv or not args.census or not args.out:
        ap.error("--spv, --census and --out are needed (or --self-test)")
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
