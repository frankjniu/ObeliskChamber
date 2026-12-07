#!/usr/bin/env python3
"""Set up's lighting shader step (run for every player; it was an experimental Set up box until its A/B).

The game's deferred lighting pass is one large fragment shader. On PC it is the most expensive single draw of a frame
(about 17% of the GPU frame at 4K in the 0.3.1 traces). This tool takes the player's own translated copy of that shader
from the shader cache, decompiles it to GLSL with spirv-cross, makes two edits to the text, compiles it again with
glslang and writes the result to a folder beside the cache. The runtime uses a module from that folder in place of the
translated one ([nvn] edited_shaders). The translated shader is never changed, and nothing here contains game code:
the edits are rules applied to whatever the player's shader decompiles to.

The edits:
  probes       The loop over reflection probes reads two cube maps for every probe near the pixel, also when the probe's
               weight at the pixel is 0. Such a probe adds exactly nothing (weight * log2(colour)), so its box projection
               and cube-map reads go behind `if (weight > 0.0)`. The result is the same.
  fake_loops   The translator turns the shader's jump tables (BRX) into a chain of compares and gotos, and the structuring step
               then wraps an if/else in a do-while that runs at most twice, steered by flags, so the else can be reached again.
               The driver cannot see that the flag paths exclude each other, so values set under one flag stay live across the
               loop's back edge, which costs registers (the shader is limited by registers per thread). Four such loops (a sun-
               shadow cascade switch and its inner loop, a second cascade switch, the light-type switch inside the light loop) become plain blocks: each body still
               runs once, in the same order. Exact. Off by default (--edits) until measured.
  sink_after_lights  Statements before the light loop whose results the light loops neither read nor change (sun shadow
               cascades, sky and ambient terms) move to just after it, in their own order, at the same block level: the
               same work on the same inputs, so exact (checked bit-exact on finite inputs against fake_loops, Dec 7). Needs
               fake_loops first. Off (--edits only): the driver gave the shader more registers with it (167 against 163).
  sun_shadows  The sun shadow filter reads 25 samples per pixel. Five spread-out samples are read first; the full 25 are
               read only where those five disagree (the soft edge of a shadow). Not exact: a shadow thinner than the
               filter that all five miss would change.

A shader this was not written for is left alone: the edit is applied only to a module whose SHA-256 is in TESTED (unless
--allow-untested), and only when every anchor it expects is found. A translator update changes the module's SHA-256; then, when the
shader verifier (nxrt_shader_verify, runtime/apps/shader_verify.cpp) is at hand, the exact edits alone are made first and run against the
translated shader on the GPU with the same seeded finite inputs (--finite): only if every output word matches is that checked module
written, with the exact edits alone (sun_shadows, not exact, and fake_loops, which the verifier's loop budget can't compare, wait for a
review of the new translation and a new TESTED hash). Otherwise the shader is left alone and edit.json says why, so a translator update can no longer drop the edit without a word. Measured on an RTX 3090 Ti at 4K DLAA: the pass went
from 1.85 ms to 1.30 ms and a walk through the town from 88.3 to 90.9 fps, with matching screenshots.

usage: lighting_edit.py --spirv <shader cache>/spirv --out <shader cache>/edited [--spirv-cross exe] [--glslang exe] [--verify exe] [--edits a,b,..]
       lighting_edit.py --self-test
Exit code 0: done (a shader left alone is not an error; the lines say what happened). 1: bad arguments or missing tools.
"""
import argparse
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

TOOL_VERSION = 4

# hash of the game's shader (the cache's file name) -> the edits to make, in order (Set up's default; --edits picks others)
TARGETS = {
    "6385c299b541c5be": ("sun_shadows", "probes"),
}

# SHA-256 of the translated modules (shader_cache/spirv/<hash>.spv) the edits were measured on
TESTED = {
    "6385c299b541c5be": {
        "46d146908da5b40a570c9651fee963b532a94733724a86ce572919d5d6257ebd",
    },
}

SUN_PROBES = 5


class Skip(Exception):
    """The shader is not the shape this edit was written for; it is left alone."""


def _need(cond, what):
    if not cond:
        raise Skip(what)


# ---------------------------------------------------------------------------------------------------------------------
# edit: sun shadow filter

_TAP_A = re.compile(r'^(\s*)bool (_\d+) = texture\((fp_t_\w+), (vec2\(.*\))\)\.x >= (_\d+);$')
_TAP_B = re.compile(r'^(\s*)if \(!\(texture\((fp_t_\w+), (vec2\(.*\))\)\.x >= (_\d+)\)\)$')
_TAP_ANY = re.compile(r'texture\(fp_t_\w+, vec2\(.*\)\)\.x >= _\d+')
_DECL = re.compile(r'^(\s*)(precise float|float|int|bool|uint|vec2|vec3|vec4) (_\d+) = (.*);$')
_PRECISE = re.compile(r'^\s*precise float (_\d+) = (.*);$')
_TAP_UV = re.compile(r'vec2\(fma\(fma\((_\d+), (-?[\d.e+-]+), (-?_\d+)\), (_\d+), (_\d+)\), '
                     r'fma\(fma\((_\d+), (-?[\d.e+-]+), (-?_\d+)\), (_\d+), (_\d+)\)\)$')


def _hoist(body, ind):
    """Declarations inside `body` become plain assignments; returns (declarations to put before it, the new body)."""
    decls, real = [], []
    for l in body:
        m = _DECL.match(l)
        if m:
            decls.append(f"{ind}{m[2]} {m[3]};")
            real.append(f"{m[1]}{m[3]} = {m[4]};")
        else:
            real.append(l)
    return decls, real


def edit_sun_shadows(src, probes=SUN_PROBES):
    """Each run of 20 or more shadow-map compares against one reference becomes
    `if (the probe samples disagree) { the run as it was } else { the run with every compare a constant }`."""
    defs = {m[1]: m[2] for m in (_PRECISE.match(l) for l in src) if m}
    taps = []
    for i, l in enumerate(src):
        m = _TAP_A.match(l)
        if m:
            taps.append(dict(i=i, end=i, ind=m[1], tex=m[3], uv=m[4], ref=m[5]))
            continue
        m = _TAP_B.match(l)
        if m:
            _need(i + 3 < len(src) and src[i + 1].strip() == '{' and src[i + 3].strip() == '}', "a shadow compare with an unexpected body")
            taps.append(dict(i=i, end=i + 3, ind=m[1], tex=m[2], uv=m[3], ref=m[4]))
    groups = {}
    for t in taps:
        groups.setdefault((t['tex'], t['ref']), []).append(t)
    blocks = [(k, g) for k, g in groups.items() if len(g) >= 20]
    _need(blocks, "no 20-sample shadow filter found")
    rep, n = {}, 0
    for (tex, ref), g in blocks:
        n += 1
        pts = []
        for t in g:
            m = _TAP_UV.match(t['uv'])
            _need(m, "a shadow sample position of an unexpected form")
            a, b = m[3].lstrip('-'), m[8].lstrip('-')
            _need(a in defs and b in defs, "a shadow sample offset is not a simple product")
            oy = re.search(r'\(?(-?[\d.e+-]+)\)?$', defs[a])
            _need(oy, "a shadow sample offset has no constant")
            inl = t['uv'].replace(a, '(' + defs[a] + ')')
            if b != a:
                inl = inl.replace(b, '(' + defs[b] + ')')
            t['inl'] = inl
            pts.append((float(m[2]), float(oy[1])))
        # the probes: the sample nearest the centre, then each time the sample farthest from those chosen
        chosen = [min(range(len(g)), key=lambda j: math.hypot(*pts[j]))]
        while len(chosen) < probes:
            chosen.append(max((j for j in range(len(g)) if j not in chosen),
                              key=lambda j: min(math.hypot(pts[j][0] - pts[c][0], pts[j][1] - pts[c][1]) for c in chosen)))
        first, last, ind = g[0]['i'], g[-1]['end'], g[0]['ind']
        body = src[first:last + 1]
        _need(sum(l.count('{') - l.count('}') for l in body) == 0, "a shadow filter that is not one block")
        decls, real = _hoist(body, ind)
        const = [_TAP_ANY.sub(f'sh{n}_lit', l) for l in real]
        _need(not any('texture(' in l for l in const), "a texture read in the shadow filter that is not a compare")
        pre = decls + [f"{ind}bool sh{n}_p{k} = texture({tex}, {g[j]['inl']}).x >= {ref};" for k, j in enumerate(chosen)]
        pre.append(f"{ind}bool sh{n}_lit = " + ' && '.join(f'sh{n}_p{k}' for k in range(probes)) + ';')
        pre.append(f"{ind}bool sh{n}_mixed = !sh{n}_lit && (" + ' || '.join(f'sh{n}_p{k}' for k in range(probes)) + ');')
        rep[first] = pre + [f"{ind}if (sh{n}_mixed)", f"{ind}{{"] + real + [f"{ind}}}", f"{ind}else", f"{ind}{{"] + const + [f"{ind}}}"]
        for i in range(first + 1, last + 1):
            rep[i] = []
    out = []
    for i, l in enumerate(src):
        out += rep[i] if i in rep else [l]
    return out, f"{n} shadow filter(s) of {len(blocks[0][1])} samples behind {probes} probes"


# ---------------------------------------------------------------------------------------------------------------------
# edit: reflection probe loop

# Names in the decompiled text are the module's own result ids, so they are the same wherever the translator made the same
# module (TESTED). weight; the accumulators' new values; their old values, in the same order.
_PROBE_WEIGHT = '_2220'
_PROBE_NEW = ('_2302', '_2304', '_2306', '_2308', '_2310', '_2312')
_PROBE_OLD = ('_2140', '_2142', '_2144', '_2146', '_2148', '_2150')


def edit_probes(src):
    """In the probe loop, the lines between the weight and the accumulators run only when the weight is above 0."""
    starts = [i for i, l in enumerate(src) if l.strip() == 'float _2232 = _2224;']
    _need(len(starts) == 1, "the probe loop's start was not found")
    a = starts[0] + 1
    ends = [i for i in range(a, min(a + 140, len(src))) if src[i].strip().startswith(f'float {_PROBE_NEW[-1]} = fma({_PROBE_WEIGHT},')]
    _need(len(ends) == 1, "the probe loop's end was not found")
    b = ends[0]
    body = src[a:b + 1]
    _need(src[a].strip().startswith('if ('), "the probe loop does not start with the box test")
    _need(any(l.strip().startswith(f'float {_PROBE_WEIGHT} = ') for l in src[:a]), "the probe weight is not set before the reads")
    _need(sum(l.count('{') - l.count('}') for l in body) == 0, "the probe reads are not one block")
    _need(sum('textureLod(' in l and 'samplerCube' in l for l in body) == 2, "the probe loop does not read two cube maps")
    _need(not any(re.search(r'\._m\d+\[.*\] = ', l) for l in body), "the probe loop writes to a buffer")
    joined = '\n'.join(body)
    for new, old in zip(_PROBE_NEW, _PROBE_OLD):
        # every accumulator is  new = fma(weight, log2(...), old)
        _need(re.search(rf'{new} = fma\({_PROBE_WEIGHT}, log2\(.*\), {old}\);', joined), f"accumulator {new} is not weight * log2(colour) + {old}")
    ind = src[a][:len(src[a]) - len(src[a].lstrip())]
    decls, real = _hoist(body, ind)
    skip = [f"{ind}    {new} = {old};" for new, old in zip(_PROBE_NEW, _PROBE_OLD)]
    new_body = decls + [f"{ind}if ({_PROBE_WEIGHT} > 0.0)", f"{ind}{{"] + real + [f"{ind}}}", f"{ind}else", f"{ind}{{"] + skip + [f"{ind}}}"]
    return src[:a] + new_body + src[b + 1:], "probes with weight 0 skipped"


# ---------------------------------------------------------------------------------------------------------------------
# edit: dispatch loops from the jump tables

# The closing line of each loop, as spirv-cross writes it for the TESTED module (its own result ids); the count of `break;`
# that belong to the loop itself (they jump to its end, which after the edit is where the block ends anyway).
_FAKE_LOOPS = (
    ('} while (_534);', 0),                              # sun shadow cascade switch, outer
    ('} while ((_544 || _542) || _540);', 0),            # sun shadow cascade switch, inner
    ('} while ((_896 || _894) || _892);', 0),            # second cascade switch
    ('} while ((_1484 || _1482) || _1480);', 1),         # light type switch, inside the light loop
)
_LOOP_HEAD = re.compile(r'^(do|for \(.*\)|while \(.*\)|switch \(.*\))$')


def _block_end(src, o):
    """Index of the line closing the block whose '{' line is src[o] (blocks are on lines of their own, as spirv-cross writes them)."""
    d = 0
    for i in range(o, len(src)):
        t = src[i].strip()
        if t == '{':
            d += 1
        elif t == '}' or t.startswith('} while'):
            d -= 1
            if d == 0:
                return i
    raise Skip("a block that does not close")


def edit_fake_loops(src):
    """Each do { if (..) {A} else {B} [if (flag) { continue; } ...] } while (flags); listed in _FAKE_LOOPS becomes { if (..) {A} {B} }.
    The checks below prove the shape, not that A always sets a flag that makes the test false and B clears it again: that was read off the
    TESTED module (reviewed in PR #259), which the result-id anchors stand for. Do not use it with --allow-untested on another module."""
    drop, repl = set(), {}
    for close, nbreak in _FAKE_LOOPS:
        hits = [i for i, l in enumerate(src) if l.strip() == close]
        _need(len(hits) == 1, f"the loop ending '{close}' was not found once")
        w = hits[0]
        # the loop's '{': walk back over balanced blocks
        d, o = 0, None
        for i in range(w, -1, -1):
            t = src[i].strip()
            if t == '}' or t.startswith('} while'):
                d += 1
            elif t == '{':
                d -= 1
                if d == 0:
                    o = i
                    break
        _need(o is not None and o > 0 and src[o - 1].strip() == 'do', f"the loop ending '{close}' does not start with do")
        _need(src[o + 1].strip().startswith('if (') and src[o + 2].strip() == '{', f"the loop ending '{close}' does not start with an if")
        e1 = _block_end(src, o + 2)
        _need(src[e1 + 1].strip() == 'else' and src[e1 + 2].strip() == '{', f"the loop ending '{close}' has no else")
        e2 = _block_end(src, e1 + 2)
        tail = src[e2 + 1:w]
        _need(len(tail) % 4 == 0 and all(tail[k].strip().startswith('if (') and tail[k + 1].strip() == '{' and tail[k + 2].strip() == 'continue;'
                                         and tail[k + 3].strip() == '}' for k in range(0, len(tail), 4)),
              f"the loop ending '{close}' has more after its else than flag tests")
        # breaks and continues that belong to this loop (not to a loop or switch inside it)
        own_break, own_cont, stack, pending = [], [], [], False
        for i in range(o + 1, e2 + 1):
            t = src[i].strip()
            if _LOOP_HEAD.match(t):
                pending = True
            elif t == '{':
                stack.append(pending)
                pending = False
            elif t == '}' or t.startswith('} while'):
                stack.pop()
            elif not any(stack):
                if t == 'break;':
                    own_break.append(i)
                elif t == 'continue;':
                    own_cont.append(i)
        _need(not own_cont, f"the loop ending '{close}' continues from inside its body")
        _need(len(own_break) == nbreak, f"the loop ending '{close}' breaks {len(own_break)} time(s), {nbreak} expected")
        for i in own_break:
            # the break was the block's last statement before the loop's end: nothing runs between it and the end
            k = i + 1
            while k <= e2 and src[k].strip() == '}':
                k += 1
            _need(k == e2 + 1, f"a break in the loop ending '{close}' is not at the end of its body")
            repl[i] = src[i].replace('break;', ';')
        drop |= {o - 1, e1 + 1} | set(range(e2 + 1, w))
        repl[w] = src[w][:len(src[w]) - len(src[w].lstrip())] + '}'
    out = [repl.get(i, l) for i, l in enumerate(src) if i not in drop]
    bal = lambda ls: sum(l.strip() == '{' for l in ls) - sum(l.strip() == '}' or l.strip().startswith('} while') for l in ls)
    _need(bal(out) == bal(src), "the edit left the braces unbalanced")
    return out, f"{len(_FAKE_LOOPS)} dispatch loops made plain blocks"


# ---------------------------------------------------------------------------------------------------------------------
# edit: work used only after the light loop, done after it

_IDENT = re.compile(r'\b[A-Za-z_]\w*\b')
# a declaration (`float _5;`, `precise vec3 _5 = ..;`) or an assignment (`_5 = ..;`, `_5.x = ..;`, `_5[1] += ..;`): the name it sets
_DEF = re.compile(r'^\s*(?:(?:precise|highp|mediump|lowp|const) )*(?:[A-Za-z_]\w* )?([A-Za-z_]\w*)(?:\[[^\]]*\])?(?:\.\w+|\[[^\]]*\])*\s*'
                  r'(?:;|(?:[-+*/%&|^]|<<|>>)?=(?!=))')
_HEADER = re.compile(r'^(if \(.*\)|else|else if \(.*\)|do|for \(.*\)|while \(.*\)|switch \(.*\))$')
# what may not move: leaving the shader or a loop, side effects other than setting a name, derivatives (kept where they were)
_UNMOVABLE = re.compile(r'\b(discard|return|break|continue|demote\w*|terminateInvocation|imageStore|imageAtomic\w*|atomic\w*|barrier|'
                        r'memoryBarrier\w*|EmitVertex|EndPrimitive|dFd\w*|fwidth\w*|interpolateAt\w*|subgroup\w*)\b')


def _opener(src, i):
    """Index of the '{' line that opens the block holding src[i]."""
    d = 0
    for k in range(i - 1, -1, -1):
        t = src[k].strip()
        if t == '}' or t.startswith('} while'):
            d += 1
        elif t == '{':
            if d == 0:
                return k
            d -= 1
    raise Skip("a line outside every block")


def _statements(src, a, b):
    """The statements of the block between lines a and b (exclusive, one block level): [first, last] line pairs. A statement is one
    line, or a header (if, else, do, ...) or a bare '{' with its block, an if with its else chain, a do with its `} while (..);`."""
    out, i = [], a
    while i < b:
        t = src[i].strip()
        if t == '{' or _HEADER.match(t):
            o = i if t == '{' else i + 1
            _need(o < b and src[o].strip() == '{', "a block header without its '{'")
            e = _block_end(src, o)
            while e + 1 < b and _HEADER.match(src[e + 1].strip()) and src[e + 1].strip().startswith('else'):
                _need(src[e + 2].strip() == '{', "an else without its '{'")
                e = _block_end(src, e + 2)
            out.append((i, e))
            i = e + 1
        else:
            _need(t.endswith(';') or not t, "a statement that is not on one line")
            out.append((i, i))
            i += 1
    return out


def edit_sink_after_lights(src):
    """The light loop (a loop over the cluster's light words with the per-light loop inside it) sits in an if; statements of the
    same block before that if whose results the light loops neither read nor change (the sun shadow cascades, the sky and ambient
    terms) move to just after it, in their own order. Each moved statement only moves past statements it shares no name with
    (neither sets what the other reads or sets), and it stays at the same block level, so the same pixels run it with the same
    inputs: the result is the same. Done after fake_loops (with the dispatch loops in place, they keep those values live anyway)."""
    _need(not any(l.strip() == close for close, _ in _FAKE_LOOPS for l in src), "the dispatch loops are still there (needs fake_loops first)")
    closes = [i for i, l in enumerate(src) if l.strip() == '} while (true);']
    heads = {}
    for w in closes:
        o, d = None, 0          # the loop's own '{': walk back over balanced blocks
        for k in range(w, -1, -1):
            t = src[k].strip()
            if t == '}' or t.startswith('} while'):
                d += 1
            elif t == '{':
                d -= 1
                if d == 0:
                    o = k
                    break
        _need(o is not None and o > 0 and src[o - 1].strip() == 'do', "a `while (true)` loop that does not start with do")
        heads[w] = o
    outer = [w for w in closes if any(heads[w] < v < w for v in closes)]
    _need(len(outer) == 1, f"{len(outer)} loop(s) over the light words with a light loop inside, 1 expected")
    w = outer[0]
    lo = heads[w] - 1                      # the `do` line
    io = _opener(src, lo)                  # the '{' of the if that holds the light loops
    _need(io > 0 and src[io - 1].strip().startswith('if ('), "the light loop is not inside an if")
    bo = _opener(src, io - 1)              # the '{' of the block that holds that if
    be = _block_end(src, bo)
    stmts = _statements(src, bo + 1, be)
    ri = [k for k, (f, l) in enumerate(stmts) if f == io - 1]
    _need(len(ri) == 1, "the if around the light loop is not a statement of its block")
    ri = ri[0]
    rf, rl = stmts[ri]
    region = src[rf:rl + 1]
    _need(not any(_UNMOVABLE.search(l) and l.strip() not in ('break;', 'continue;') for l in region),
          "the light loop leaves the shader or has side effects")
    # its break and continue lines belong to loops inside it
    stack, pending = [], False
    for l in region[1:]:
        t = l.strip()
        if _LOOP_HEAD.match(t):
            pending = True
        elif t == '{':
            stack.append(pending)
            pending = False
        elif t == '}' or t.startswith('} while'):
            stack.pop()
        elif t in ('break;', 'continue;'):
            _need(any(stack), "the light loop's if breaks out of its block")
    calls_out = {m[1] for m in (re.match(r'^\w+ (\w+)\((.*)\)$', l) for l in src) if m and re.search(r'\b(out|inout)\b', m[2])}

    def names(f, l):
        defs, uses, unsafe = set(), set(), False
        for t in src[f:l + 1]:
            s = t.strip()
            if _UNMOVABLE.search(s) or any(re.search(rf'\b{c}\(', s) for c in calls_out):
                unsafe = True
            if not _HEADER.match(s):
                m = _DEF.match(s)
                if m:
                    defs.add(m[1])
            uses |= set(_IDENT.findall(s))
        return defs, uses, unsafe

    rdefs, ruses, _ = names(rf, rl)
    later = [(rdefs, ruses)]               # what a statement moves past: the light loops' if and the statements that stay
    sunk = []
    for k in range(ri - 1, -1, -1):
        f, l = stmts[k]
        d, u, unsafe = names(f, l)
        if not d or unsafe or any(d & u2 or u & d2 or d & d2 for d2, u2 in later):
            later.append((d, u))
        else:
            sunk.insert(0, (f, l))
    moved = sum(l - f + 1 for f, l in sunk if src[f].strip())
    _need(any(l > f for f, l in sunk), "nothing but single lines to move after the light loop")
    gone = {i for f, l in sunk for i in range(f, l + 1)}
    out = []
    for i, line in enumerate(src):
        if i not in gone:
            out.append(line)
        if i == rl:
            out += [src[j] for f, l in sunk for j in range(f, l + 1)]
    return out, f"{len(sunk)} statement(s) ({moved} lines) moved after the light loop"


EDITS = {"sun_shadows": edit_sun_shadows, "probes": edit_probes, "fake_loops": edit_fake_loops, "sink_after_lights": edit_sink_after_lights}
# the edits whose result is the same, word for word: the ones the shader verifier can check on a translation they were not measured on
EXACT_EDITS = ("probes", "fake_loops")


# ---------------------------------------------------------------------------------------------------------------------
# names

_BLOCK_OPEN = re.compile(r'^(layout\(.*\) (?:uniform|buffer) )(\w+)$')
_BLOCK_CLOSE = re.compile(r'^\} (\w+);$')


def keep_block_names(src):
    """The runtime finds out what a uniform or storage block is from its variable's name (support_buffer, fp_c5, fp_s0, ...). In the
    translated module the block type and its variable share that name, which GLSL cannot say, so spirv-cross calls the variable
    <name>_1. Here the type becomes <name>_t and the variable gets the name back, so the compiled module names it as before."""
    out = list(src)
    renames = {}
    i = 0
    while i < len(out):
        m = _BLOCK_OPEN.match(out[i])
        if m and i + 1 < len(out) and out[i + 1].strip() == '{':
            j = i + 2
            while j < len(out) and not out[j].startswith('}'):
                j += 1
            c = _BLOCK_CLOSE.match(out[j]) if j < len(out) else None
            if c and c[1] == m[2] + '_1':
                out[i] = m[1] + m[2] + '_t'
                out[j] = '} ' + m[2] + ';'
                renames[c[1]] = m[2]
            i = j
        i += 1
    if not renames:
        return out
    pat = re.compile(r'\b(' + '|'.join(re.escape(k) for k in renames) + r')\b')
    return [pat.sub(lambda x: renames[x[1]], l) for l in out]


# ---------------------------------------------------------------------------------------------------------------------
# SPIR-V checks (no tools needed)

def _words(data):
    if len(data) < 20 or len(data) % 4:
        raise Skip("not a SPIR-V module")
    w = struct.unpack(f'<{len(data) // 4}I', data)
    if w[0] != 0x07230203:
        raise Skip("not a SPIR-V module")
    return w


def _string(w, i, n):
    b = b''.join(struct.pack('<I', x) for x in w[i:i + n])
    return b.split(b'\0', 1)[0].decode('utf-8', 'replace')


def interface(data):
    """(version, {(set, binding): variable name}, {(storage class, location)}, execution modes) of a module."""
    w = _words(data)
    sets, bindings, locs, storage, modes, names = {}, {}, {}, {}, set(), {}
    i = 5
    while i < len(w):
        op, n = w[i] & 0xffff, w[i] >> 16
        if n == 0:
            raise Skip("a damaged SPIR-V module")
        if op == 5 and n >= 3:       # OpName
            names[w[i + 1]] = _string(w, i + 2, n - 2)
        elif op == 71 and n >= 4:    # OpDecorate
            if w[i + 2] == 34: sets[w[i + 1]] = w[i + 3]
            if w[i + 2] == 33: bindings[w[i + 1]] = w[i + 3]
            if w[i + 2] == 30: locs[w[i + 1]] = w[i + 3]
        elif op == 59 and n >= 4:    # OpVariable
            storage[w[i + 2]] = w[i + 3]
        elif op == 16 and n >= 3:    # OpExecutionMode
            modes.add(w[i + 2])
        i += n
    return (w[1], {(sets[v], bindings[v]): names.get(v, '') for v in sets if v in bindings},
            {(storage.get(v), l) for v, l in locs.items()}, modes)


def check_same_interface(before, after):
    v0, b0, l0, m0 = interface(before)
    v1, b1, l1, m1 = interface(after)
    _need(v1 >= 0x10300, "the compiled module is older than SPIR-V 1.3")
    _need(set(b1) <= set(b0), f"the compiled module binds something the shader does not: {sorted(set(b1) - set(b0))}")
    # the runtime reads what a binding is from its variable's name
    wrong = sorted(f"{k}: {b0[k]!r} became {b1[k]!r}" for k in b1 if b1[k] != b0[k])
    _need(not wrong, "the compiled module names its bindings differently (" + '; '.join(wrong[:4]) + ")")
    _need(l1 == l0, "the compiled module's inputs and outputs differ")
    _need(m1 == m0, "the compiled module's execution modes differ")


# ---------------------------------------------------------------------------------------------------------------------

def find_tool(given, names):
    if given:
        return given if os.path.isfile(given) else None
    dirs = []
    here = os.path.dirname(os.path.abspath(__file__))
    dirs.append(os.path.join(here, 'bin'))                      # the release package: tools/shaders/bin
    if os.environ.get('VULKAN_SDK'):
        dirs.append(os.path.join(os.environ['VULKAN_SDK'], 'Bin'))
        dirs.append(os.path.join(os.environ['VULKAN_SDK'], 'bin'))
    for d in dirs:
        for n in names:
            # a Windows program only where it can start (the Linux package keeps the Windows zip's bin/*.exe)
            for ext in (('.exe', '') if os.name == 'nt' else ('',)):
                p = os.path.join(d, n + ext)
                if os.path.isfile(p):
                    return p
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


def run(cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    return r.returncode, r.stdout.strip()


def edit_text(text, edits):
    src = keep_block_names(text.split('\n'))
    notes = []
    for name in edits:
        src, note = EDITS[name](src)
        notes.append(note)
    return '\n'.join(src), notes


# ---- the compute variant ([nvn] lighting_compute) -------------------------------------------------------------------------------------------
# NVIDIA's Vulkan driver gives a fragment shader as many registers as it likes (168 for the lighting shader, 16 -> 12 warps an SM); a compute
# shader of 512 threads a work group must fit 65,536 registers, so at most 128 (the driver's statistics: 128, no spills). The lighting draw is
# one full-screen triangle into one RGBA16F target, no blending, no depth or stencil, alone in its pass: the runtime can run this variant as a
# dispatch in its place ([nvn] lighting_compute, off by default). Implicit-LOD sampling and derivatives stay as they are: the variant asks for
# derivative groups of 2x2 quads (GL_KHR_compute_shader_derivatives; VK_KHR_compute_shader_derivatives with computeDerivativeGroupQuads,
# which the runtime checks), the same quads a fragment shader has. Not bit-exact by construction: the interpolated input is rebuilt from the
# pixel position (uv = (pixel + 0.5) / size * uv_scale + uv_offset, both pushed by the runtime), so expect last-bit differences;
# screenshots decide. Its one input is that uv (vec2, or vec4 with zw = (0, 1) as the full-screen vertex shader writes).
CS_GROUP = (16, 32)                  # 512 threads: at most 128 registers on NVIDIA (65,536 a SM); both even, as quad derivatives need
CS_FRAG_Z = 0.0                      # gl_FragCoord.z of the full-screen triangle
CS_SET = 3                           # the target's storage image: set 3 binding 0 (the translated shader leaves set 3 empty; the runtime checks)


CS_LAYOUTS = ('quads', 'warp8x4')
# quads: local id = pixel in the 16x32 group, 2x2 derivative quads from the local id (a 32-thread warp covers a 16x2 strip).
# warp8x4: one row of 512 threads; each 32-thread warp covers an 8x4 block of the group, as the rasterizer hands a fragment warp,
#   with linear derivative groups (4 consecutive threads = one 2x2 quad: lane & 3 = (x & 1) + 2 (y & 1)). Needs computeDerivativeGroupLinear.


def fragment_to_compute(src, layout='quads'):
    """GLSL of the (edited) lighting fragment shader -> GLSL of its compute variant, or raises Skip."""
    assert layout in CS_LAYOUTS
    out, inputs, outputs = [], [], []
    for line in src.split('\n'):
        t = line.strip()
        if re.match(r'layout\s*\(\s*early_fragment_tests\s*\)\s*in\s*;', t) or re.search(r'\bin\s+vec4\s+gl_FragCoord\s*;', t):
            continue
        m = re.match(r'(layout\s*\([^)]*\)\s*)?((?:flat|noperspective|smooth|centroid)\s+)*in\s+(\w+)\s+(\w+)\s*;$', t)
        if m and not t.startswith('uniform'):
            inputs.append((m.group(3), m.group(4)))
            out.append(f'{m.group(3)} {m.group(4)};')
            continue
        m = re.match(r'layout\s*\(\s*location\s*=\s*(\d+)[^)]*\)\s*out\s+(\w+)\s+(\w+)\s*;$', t)
        if m:
            outputs.append((int(m.group(1)), m.group(2), m.group(3)))
            out.append(f'{m.group(2)} {m.group(3)};')
            continue
        out.append(line)
    text = '\n'.join(out)
    _need(len(outputs) == 1 and outputs[0][0] == 0 and outputs[0][1] == 'vec4', "one vec4 colour output at location 0")
    # one input, the full-screen uv: a vec2, or a vec4 whose .zw the vertex shader sets to (0, 1) (6385c299: RenderDoc, Dec 7, all 3 vertices)
    _need(len(inputs) == 1 and inputs[0][0] in ('vec2', 'vec4'), "one vec2 or vec4 input (the full-screen uv)")
    _need('void main()' in text, "void main()")
    _need(not re.search(r'\bset\s*=\s*' + str(CS_SET) + r'\b', text), f"set {CS_SET} unused")
    _need('push_constant' not in text, "no push constants")
    for g in ('gl_FragDepth', 'gl_HelperInvocation', 'gl_SampleID', 'gl_SamplePosition', 'gl_SampleMaskIn', 'gl_SampleMask', 'gl_FrontFacing',
              'gl_PrimitiveID', 'gl_Layer', 'gl_ViewportIndex', 'gl_PointCoord', 'gl_ClipDistance'):
        _need(not re.search(r'\b' + g + r'\b', text), f"no {g}")
    _need(not re.search(r'\binterpolateAt\w*\s*\(', text), "no interpolateAt*")
    head_main = text.index('void main()')
    _need('discard;' not in text[:head_main], "discard only in main")
    text = text.replace('discard;', '{ _cs_discarded = true; return; }')
    text = text.replace('void main()', 'void _cs_main()')
    text = re.sub(r'\bgl_FragCoord\b', '_cs_fragcoord', text)
    lines = text.split('\n')
    at = 0
    for i, line in enumerate(lines):
        if line.startswith('#version') or line.startswith('#extension'):
            at = i + 1
    lines[at:at] = [
        '#extension GL_KHR_compute_shader_derivatives : require',
        (f'layout(local_size_x = {CS_GROUP[0]}, local_size_y = {CS_GROUP[1]}, local_size_z = 1) in;' if layout == 'quads' else
         f'layout(local_size_x = {CS_GROUP[0] * CS_GROUP[1]}, local_size_y = 1, local_size_z = 1) in;'),
        'layout(derivative_group_quadsKHR) in;' if layout == 'quads' else 'layout(derivative_group_linearKHR) in;',
        f'layout(set = {CS_SET}, binding = 0, rgba16f) uniform writeonly image2D _cs_target;',
        'layout(push_constant, std430) uniform _CsPush { uvec2 size; vec2 uv_scale; vec2 uv_offset; } _cs_push;',
        'vec4 _cs_fragcoord;', 'bool _cs_discarded = false;']
    o = outputs[0][2]
    if layout == 'quads':
        pick = ['    uvec2 _cs_id = gl_GlobalInvocationID.xy;']
    else:   # warp w = 2 across x 8 down 8x4 blocks; in a warp 4 across x 2 down quads; in a quad x = lane & 1, y = (lane >> 1) & 1
        pick = ['    uint _cs_i = gl_LocalInvocationIndex, _cs_w = _cs_i >> 5u, _cs_q = (_cs_i >> 2u) & 7u;',
                '    uvec2 _cs_l = uvec2((_cs_w & 1u) * 8u + (_cs_q & 3u) * 2u + (_cs_i & 1u), (_cs_w >> 1u) * 4u + (_cs_q >> 2u) * 2u + ((_cs_i >> 1u) & 1u));',
                f'    uvec2 _cs_id = gl_WorkGroupID.xy * uvec2({CS_GROUP[0]}u, {CS_GROUP[1]}u) + _cs_l;']
    main = ['void main()', '{'] + pick + [
            f'    _cs_fragcoord = vec4(vec2(_cs_id) + vec2(0.5), {CS_FRAG_Z!r}, 1.0);']
    for typ, name in inputs:
        # the runtime pushes the scale and offset: y turns over with the viewport ([nvn] lighting_compute_flip)
        uv = '_cs_fragcoord.xy / vec2(_cs_push.size) * _cs_push.uv_scale + _cs_push.uv_offset'
        main.append(f'    {name} = {uv};' if typ == 'vec2' else f'    {name} = vec4({uv}, 0.0, 1.0);')
    main += ['    _cs_main();',   # every lane runs it (the quads' helpers past the edge too); only pixels of the target are stored
             f'    if (!_cs_discarded && all(lessThan(_cs_id, _cs_push.size))) imageStore(_cs_target, ivec2(_cs_id), {o});', '}']
    return '\n'.join(lines) + '\n' + '\n'.join(main) + '\n'


def make_compute(h, glsl, out_dir, glslang, tmp, layout='quads'):
    """Writes <out_dir>/<h>.cs.spv from the edited GLSL; returns its sha256, or raises Skip."""
    comp, spv = os.path.join(tmp, 'variant.comp'), os.path.join(tmp, 'variant.spv')
    open(comp, 'w', encoding='utf-8', newline='\n').write(fragment_to_compute(glsl, layout))
    rc, out = run([glslang, '-V', '--target-env', 'vulkan1.1', '-S', 'comp', comp, '-o', spv])
    if rc != 0 or not os.path.isfile(spv):
        raise Skip(f"glslang could not compile the compute variant: {out.splitlines()[-1] if out else rc}")
    data = open(spv, 'rb').read()
    dst = os.path.join(out_dir, h + '.cs.spv')
    with open(dst + '.tmp', 'wb') as f:
        f.write(data)
    os.replace(dst + '.tmp', dst)
    return hashlib.sha256(data).hexdigest()


def make_module(path, data, edits, cross, glslang, tmp, keep=None, h=''):
    """The edited module's bytes, or raises Skip with the reason."""
    frag, edited, spv = (os.path.join(tmp, n) for n in ('in.frag', 'edited.frag', 'out.spv'))
    for f in (edited, spv):
        if os.path.isfile(f):
            os.remove(f)
    if not os.path.isfile(frag):
        rc, out = run([cross, path, '--version', '450', '--vulkan-semantics', '--output', frag])
        if rc != 0 or not os.path.isfile(frag):
            raise Skip(f"spirv-cross could not decompile it: {out.splitlines()[-1] if out else rc}")
    text, notes = edit_text(open(frag, encoding='utf-8').read(), edits)
    open(edited, 'w', encoding='utf-8', newline='\n').write(text)
    rc, out = run([glslang, '-V', '--target-env', 'vulkan1.1', '-S', 'frag', edited, '-o', spv])
    if rc != 0 or not os.path.isfile(spv):
        raise Skip(f"glslang could not compile the edited shader: {out.splitlines()[-1] if out else rc}")
    new = open(spv, 'rb').read()
    check_same_interface(data, new)
    if keep:
        shutil.copy(edited, os.path.join(keep, h + '.edited.frag'))
    return new, notes


def verify_status(report, h):
    """(status, detail) of hash h in the verifier's report (hash, status, detail per line), or ('error', why)."""
    try:
        lines = open(report, encoding='utf-8', errors='replace').read().splitlines()
    except OSError as e:
        return 'error', f"no report ({e})"
    for line in lines[1:]:
        f = line.split('\t')
        if len(f) >= 2 and f[0].startswith(h):
            return f[1], f[2] if len(f) > 2 else ''
    return 'error', 'the shader is not in the report'


def verify_exact(verify, spirv_dir, h, module, tmp):
    """Runs the shader verifier: the translated shader (A) against `module` (B), same seeded inputs. (status, detail).
    --finite: the game feeds this shader finite textures and constants; the probes edit skips a probe of weight 0, which the plain
    shader multiplies by 0 (0 x inf = NaN there), so it is exact on finite inputs only (desktop check Dec 7: 11 words NaN vs +inf)."""
    bdir = os.path.join(tmp, 'verify_b')
    os.makedirs(bdir, exist_ok=True)
    with open(os.path.join(bdir, h + '.spv'), 'wb') as f:
        f.write(module)
    res = os.path.join(spirv_dir, 'results.tsv')   # B gets A's row for this shader, so its buffers are matched the same way
    if os.path.isfile(res):
        with open(res, encoding='utf-8', errors='replace') as f, open(os.path.join(bdir, 'results.tsv'), 'w', encoding='utf-8') as o:
            for n, line in enumerate(f):
                if n == 0 or line.startswith(h):
                    o.write(line)
    report = os.path.join(tmp, 'verify.tsv')
    try:
        r = subprocess.run([verify, '--a', spirv_dir, '--b', bdir, '--hashes', h, '--seeds', '8', '--finite', '--out', report],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', timeout=300,
                           creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.TimeoutExpired) as e:
        return 'error', f"the shader verifier did not run ({e})"
    status, detail = verify_status(report, h)
    if status == 'error' and r.stdout:
        detail += '; ' + r.stdout.strip().splitlines()[-1]
    return status, detail


def edit_one(h, spirv_dir, out_dir, cross, glslang, allow_untested, keep, edits=None, verify=None, compute=None):
    edits = edits or TARGETS[h]
    path = os.path.join(spirv_dir, h + '.spv')
    if not os.path.isfile(path):
        return f"{h}: not in this shader cache (nothing to do)"
    data = open(path, 'rb').read()
    sha = hashlib.sha256(data).hexdigest()
    tested = sha in TESTED.get(h, ())
    checked = ''
    tmp = tempfile.mkdtemp(prefix='lighting_edit_')
    try:
        if not tested and not allow_untested:
            # fake_loops removes loops, and the verifier's loop budget only compares modules with the same loops: it can't be checked
            exact = tuple(e for e in edits if e in EXACT_EDITS and e != 'fake_loops')
            dropped = [e for e in edits if e not in exact]
            why = (f"{h}: left alone. Your translated shader (sha256 {sha[:16]}) is not one this edit was measured on (a translator "
                   f"update changes it)")
            if not verify:
                return why + "; the shader verifier is not here to check the edit on it. The game uses the translated shader as before."
            if not exact:
                return why + "; none of these edits can be checked by the verifier. The game uses the translated shader as before."
            try:
                new, notes = make_module(path, data, exact, cross, glslang, tmp, keep, h)
            except Skip as e:
                return why + f"; the edit does not fit it ({e}). The game uses the translated shader as before."
            print(f"lighting shader edit: {h}: checking the edit on your translated shader with the shader verifier (up to 5 minutes)", flush=True)
            status, detail = verify_exact(verify, spirv_dir, h, new, tmp)
            if status != 'pass':
                return why + f"; the shader verifier did not pass the exact edits ({status}: {detail}). The game uses the translated shader as before."
            # only the module the verifier checked is written: edits it can't check (sun_shadows, fake_loops) wait for a review
            checked = f"exact edits ({', '.join(exact)}) checked identical by the shader verifier: {detail}" + \
                      (f"; not applied (not checkable): {', '.join(dropped)}" if dropped else '')
            edits = exact
        else:
            try:
                new, notes = make_module(path, data, edits, cross, glslang, tmp, keep, h)
            except Skip as e:
                return f"{h}: left alone ({e}); the game uses the translated shader as before."
        os.makedirs(out_dir, exist_ok=True)
        dst = os.path.join(out_dir, h + '.spv')
        with open(dst + '.tmp', 'wb') as f:
            f.write(new)
        os.replace(dst + '.tmp', dst)
        cs = ''
        if compute:   # [nvn] lighting_compute's variant, from the GLSL just compiled (make_module left it in tmp)
            try:
                cs = 'sha256 ' + make_compute(h, open(os.path.join(tmp, 'edited.frag'), encoding='utf-8').read(), out_dir, glslang, tmp, compute)
                notes = list(notes) + [f'compute variant written ({compute})']
            except (Skip, OSError) as e:
                cs = f'not made ({e})'
                notes = list(notes) + [f'compute variant not made ({e})']
        how = '' if tested else (f" ({checked})" if checked else ' (a shader this edit was not measured on: --allow-untested)')
        return (f"{h}: edited ({'; '.join(notes)}). {len(data) // 4} words in, {len(new) // 4} out{how}",
                sha, hashlib.sha256(new).hexdigest(), checked, list(edits), cs)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def self_test():
    """The two edits on a small made-up shader body (no game code): checks the shape of what they write."""
    def tap(i, form):
        ox, oy = math.cos(i * 2.4) * (0.2 + 0.03 * i), math.sin(i * 2.4) * (0.2 + 0.03 * i)
        a = [f"    precise float _9{i:02d}0 = _20 * {oy!r};", f"    precise float _9{i:02d}1 = _21 * {oy!r};"]
        uv = f"vec2(fma(fma(_21, {ox!r}, -_9{i:02d}0), _30, _31), fma(fma(_20, {ox!r}, _9{i:02d}1), _30, _32))"
        if form == 'a':
            return a + [f"    bool _5{i:02d} = texture(fp_t_cb7_E, {uv}).x >= _33;", f"    int _6{i:02d} = _5{i:02d} ? 1 : 0;"]
        return a + [f"    int _6{i:02d} = 1;", f"    if (!(texture(fp_t_cb7_E, {uv}).x >= _33))", "    {", f"        _6{i:02d} = 0;", "    }"]
    src = ["void main()", "{", "    float _20 = 0.5;", "    float _21 = 0.25;", "    float _30 = 0.01;", "    float _31 = 0.5;", "    float _32 = 0.5;", "    float _33 = 0.5;"]
    for i in range(25):
        src += tap(i, 'a' if i in (0, 20) else 'b')
    src += ["    float _700 = float(" + ' + '.join(f"_6{i:02d}" for i in range(25)) + ") * 0.04;", "}"]
    out, note = edit_sun_shadows(src)
    text = '\n'.join(out)
    assert note.startswith("1 shadow filter(s) of 25 samples"), note
    assert text.count('texture(fp_t_cb7_E') == 25 + SUN_PROBES, text.count('texture(fp_t_cb7_E')
    assert 'if (sh1_mixed)' in text and text.count('sh1_lit') >= 25
    assert text.index('int _600;') < text.index('if (sh1_mixed)')          # declarations moved out of the branch
    assert sum(l.count('{') - l.count('}') for l in out) == 0

    w, new, old = _PROBE_WEIGHT, _PROBE_NEW, _PROBE_OLD
    body = ["    float _2220 = _1;", "    float _2224 = _2;", "    float _2232 = _2224;", "    if (!(!_2198))", "    {", "        _2232 = _3;", "    }",
            "    vec3 _2286 = textureLod(samplerCube(a, s), vec3(_2232), 0.0).xyz;", "    vec3 _2294 = textureLod(samplerCube(b, s), vec3(_2232), 1.0).xyz;"]
    for k, (n_, o_) in enumerate(zip(new, old)):
        body.append(f"    {'' if n_ in ('_2302', '_2308') else 'float '}{n_} = fma({w}, log2(max(_2286.x, 0.001)), {o_});")
    out, note = edit_probes(["void main()", "{"] + body + ["}"])
    text = '\n'.join(out)
    assert 'if (_2220 > 0.0)' in text and '_2312 = _2150;' in text and text.count('textureLod(') == 2
    assert text.index('vec3 _2286;') < text.index('if (_2220 > 0.0)')
    try:
        edit_probes(["void main()", "{", "}"])
        raise AssertionError("an unknown shader was edited")
    except Skip:
        pass
    blk = ["layout(set = 0, binding = 0, std140) uniform support_buffer", "{", "    float _m5[73];", "} support_buffer_1;", "",
           "layout(set = 1, binding = 16, std430) buffer fp_s0", "{", "    uint _m0[];", "} fp_s0_1;", "",
           "void main()", "{", "    float a = support_buffer_1._m5[0] + float(fp_s0_1._m0[1]);", "}"]
    text = '\n'.join(keep_block_names(blk))
    assert "uniform support_buffer_t" in text and "} support_buffer;" in text and "support_buffer._m5[0]" in text and "fp_s0._m0[1]" in text and "_1." not in text, text
    # fake_loops on a made-up skeleton with the four loop ends
    def loop(close, ind, inner, brk=False, tail=2):
        i = ' ' * ind
        b = [f"{i}do", f"{i}{{", f"{i}    if (!_1)", f"{i}    {{", f"{i}        _9 = 1.0;", f"{i}    }}", f"{i}    else", f"{i}    {{"] + inner
        if brk:
            b += [f"{i}        if (_8)", f"{i}        {{", f"{i}            break;", f"{i}        }}"]
        b += [f"{i}    }}"]
        for k in range(tail):
            b += [f"{i}    if (_7{k})", f"{i}    {{", f"{i}        continue;", f"{i}    }}"]
        return b + [f"{i}{close}"]
    sk = (loop('} while ((_544 || _542) || _540);', 8, ["            _5 = 2.0;"])
          + loop('} while ((_896 || _894) || _892);', 8, ["            _6 = 3.0;"])
          + ["        do", "        {"] + loop('} while ((_1484 || _1482) || _1480);', 12, ["                _4 = 4.0;"], brk=True)
          + ["        } while (true);"])
    src = ["void main()", "{"] + loop('} while (_534);', 4, sk, tail=0) + ["}"]
    out, note = edit_fake_loops(src)
    text = '\n'.join(out)
    assert note.startswith("4 dispatch loops"), note
    assert text.count('do') == 1 and 'else' not in text and 'continue;' not in text and 'break;' not in text, text
    assert '} while (true);' in text
    # sink_after_lights on a made-up skeleton: a light-word loop with a light loop inside, in an if
    sk = ["void main()", "{", "    {",
          "        float _50 = _1 * 2.0;",                      # used only after the loops: moves
          "        if (_2)", "        {", "            _51 = _50 + 1.0;", "        }", "        else", "        {", "            _51 = 0.0;", "        }",
          "        float _52 = _1 + 1.0;",                      # read in the light loop: stays
          "        _53 = _4 * 3.0;",                            # set again in the light loop: stays
          "        float _54 = texture(t, vec2(_53)).x;",       # reads what stays and is set in the loop: stays
          "        int _60 = _3 & 255;",
          "        if (!(!(_60 != 0)))", "        {",
          "            do", "            {",
          "                do", "                {", "                    _70 = _70 + _52;", "                    _53 = _70;",
          "                    if (_8)", "                    {", "                        break;", "                    }",
          "                } while (true);",
          "                if (_9)", "                {", "                    break;", "                }",
          "            } while (true);",
          "        }", "        else", "        {", "            _70 = 0.0;", "        }",
          "        out_0 = (_51 + _70) + _54;", "    }", "}"]
    out, note = edit_sink_after_lights(sk)
    assert note.startswith("2 statement(s) (9 lines)"), note
    assert sorted(out) == sorted(sk) and len(out) == len(sk)
    at = {l.strip(): i for i, l in enumerate(out)}
    assert at['_70 = 0.0;'] < at['float _50 = _1 * 2.0;'] < at['_51 = _50 + 1.0;'] < at['out_0 = (_51 + _70) + _54;'], out
    assert at['float _52 = _1 + 1.0;'] < at['int _60 = _3 & 255;'] and at['_53 = _4 * 3.0;'] < at['float _54 = texture(t, vec2(_53)).x;'] < at['int _60 = _3 & 255;']
    for bad in (sk[:3] + ["        } while (_534);"] + sk[3:],                            # dispatch loops still there
                [l.replace('_70 = _70 + _52;', '_70 = _70 + _52 + _51;') for l in sk]):   # the loop reads both: nothing moves
        try:
            edit_sink_after_lights(bad)
            raise AssertionError("sink_after_lights edited a shader it should leave")
        except Skip:
            pass
    tmpd = tempfile.mkdtemp(prefix='lighting_edit_test_')
    try:
        rep = os.path.join(tmpd, 'v.tsv')
        open(rep, 'w').write("hash\tstatus\tdetail\n6385c299b541c5be\tpass\t8 seeds, 4096 output words written\n")
        assert verify_status(rep, '6385c299b541c5be') == ('pass', '8 seeds, 4096 output words written')
        assert verify_status(rep, 'ee541a5d')[0] == 'error'
        assert verify_status(os.path.join(tmpd, 'none.tsv'), 'x')[0] == 'error'
    finally:
        shutil.rmtree(tmpd, ignore_errors=True)
    assert set(EXACT_EDITS) <= set(EDITS) and 'sun_shadows' not in EXACT_EDITS
    # the compute variant, on a made-up fragment shader
    frag = '\n'.join(['#version 450', '#extension GL_EXT_samplerless_texture_functions : require',
                      'layout(set = 1, binding = 2) uniform sampler2D g;', 'layout(location = 0) in vec2 in_uv;',
                      'layout(location = 0) out vec4 color;', 'void main()', '{', '    vec4 a = texture(g, in_uv) + vec4(dFdx(in_uv.x));',
                      '    if (a.w < 0.0) { discard; }', '    color = a * gl_FragCoord.x;', '}'])
    cs = fragment_to_compute(frag)
    assert 'layout(derivative_group_quadsKHR) in;' in cs and 'local_size_x = 16, local_size_y = 32' in cs
    assert cs.index('#extension GL_KHR_compute_shader_derivatives') > cs.index('#extension GL_EXT_samplerless')
    assert 'texture(g, in_uv)' in cs and 'dFdx(in_uv.x)' in cs                  # implicit LOD and derivatives kept (quad groups)
    assert '{ _cs_discarded = true; return; }' in cs and 'void _cs_main()' in cs and cs.count('void main()') == 1
    assert 'color = a * _cs_fragcoord.x;' in cs and 'vec2 in_uv;' in cs and 'vec4 color;' in cs
    assert 'imageStore(_cs_target, ivec2(_cs_id), color);' in cs and 'set = 3, binding = 0, rgba16f' in cs
    csw = fragment_to_compute(frag, 'warp8x4')
    assert 'layout(derivative_group_linearKHR) in;' in csw and 'local_size_x = 512, local_size_y = 1' in csw
    assert 'gl_WorkGroupID.xy * uvec2(16u, 32u) + _cs_l' in csw and 'imageStore(_cs_target, ivec2(_cs_id), color);' in csw
    # the warp8x4 mapping covers the 16x32 group once, and each run of 4 lanes is a 2x2 quad (x from bit 0, y from bit 1)
    cover = set()
    for i in range(512):
        w, q = i >> 5, (i >> 2) & 7
        px, py = (w & 1) * 8 + (q & 3) * 2 + (i & 1), (w >> 1) * 4 + (q >> 2) * 2 + ((i >> 1) & 1)
        cover.add((px, py))
        if i & 3 == 0:
            assert px % 2 == 0 and py % 2 == 0
    assert cover == {(x, y) for x in range(16) for y in range(32)}
    cs4 = fragment_to_compute(frag.replace('in vec2 in_uv;', 'in vec4 in_uv;'))
    assert 'in_uv = vec4(_cs_fragcoord.xy / vec2(_cs_push.size) * _cs_push.uv_scale + _cs_push.uv_offset, 0.0, 1.0);' in cs4
    for bad in (frag.replace('vec4 color;', 'vec4 color;\nlayout(location = 1) out vec4 more;'),
                frag.replace('set = 1', 'set = 3'), frag.replace('gl_FragCoord.x', 'gl_FragDepth'),
                frag.replace('in vec2 in_uv;', 'in vec3 in_uv;'),
                frag.replace('in vec2 in_uv;', 'in vec2 in_uv;\nlayout(location = 1) in vec2 in_b;')):
        try:
            fragment_to_compute(bad)
            raise AssertionError('compute variant accepted a shader it must refuse')
        except Skip:
            pass
    print("lighting_edit self-test: ok")


def main():
    ap = argparse.ArgumentParser(description="Set up's lighting shader step")
    ap.add_argument('--spirv', help="the shader cache's spirv folder (holds <hash>.spv)")
    ap.add_argument('--out', help="where the edited modules go (the runtime reads <shader cache>/edited)")
    ap.add_argument('--spirv-cross', dest='cross')
    ap.add_argument('--glslang')
    ap.add_argument('--verify', help="nxrt_shader_verify (default: tools/shaders/bin, the folder of this script, PATH): checks the edit on a "
                                     "translation it was not measured on")
    ap.add_argument('--allow-untested', action='store_true', help="also edit a module whose SHA-256 is not in TESTED (for developers)")
    ap.add_argument('--keep', help="folder to keep the edited GLSL in (for developers; it is derived from the game's shader, do not share it)")
    ap.add_argument('--edits', help="comma list of edits instead of the default (" + ', '.join(EDITS) + "; for A/B tests)")
    ap.add_argument('--compute', nargs='?', const='quads', choices=CS_LAYOUTS,
                    help="also write <hash>.cs.spv, the compute variant [nvn] lighting_compute runs (off by default in the runtime); "
                         "optional thread layout: quads (default) or warp8x4 (each warp an 8x4 block, linear derivative groups)")
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    if a.self_test:
        self_test()
        return 0
    if not a.spirv or not a.out:
        ap.error("--spirv and --out are needed")
    cross = find_tool(a.cross, ('spirv-cross',))
    glslang = find_tool(a.glslang, ('glslang', 'glslangValidator'))
    if not cross or not glslang:
        print("lighting shader edit: " + ' and '.join(n for n, t in (('spirv-cross', cross), ('glslang', glslang)) if not t)
              + " not found (tools/shaders/bin, the Vulkan SDK's Bin folder, or PATH). Nothing was changed.")
        return 1
    edits = None
    if a.edits:
        edits = tuple(e.strip() for e in a.edits.split(',') if e.strip())
        bad = [e for e in edits if e not in EDITS]
        if bad:
            ap.error("unknown edit(s): " + ', '.join(bad))
    verify = find_tool(a.verify, ('nxrt_shader_verify',))
    if a.keep:
        os.makedirs(a.keep, exist_ok=True)
    done, left = {}, {}
    for h in TARGETS:
        # an edit from an earlier Set up goes first: if this run stops part way (launcher closed during the check), no stale edit stays
        for stale in (os.path.join(a.out, h + '.spv'), os.path.join(a.out, h + '.cs.spv')):
            if os.path.isfile(stale):
                os.remove(stale)
        r = edit_one(h, a.spirv, a.out, cross, glslang, a.allow_untested, a.keep, edits, verify, a.compute)
        if isinstance(r, tuple):
            print("lighting shader edit: " + r[0])
            done[h] = {"input_sha256": r[1], "output_sha256": r[2], "edits": r[4]}
            if r[3]:
                done[h]["verified"] = r[3]
            if r[5]:
                done[h]["compute"] = r[5]
        else:
            print("lighting shader edit: " + r)
            if 'left alone' in r:
                left[h] = r
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, 'edit.json'), 'w', encoding='utf-8') as f:
        json.dump({"tool_version": TOOL_VERSION, "shaders": done, "left_alone": left}, f, indent=1)
    return 0


if __name__ == '__main__':
    sys.exit(main())
