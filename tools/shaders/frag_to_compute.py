#!/usr/bin/env python3
"""Measurement tool: a translated fragment shader rewritten as a compute shader, to see what the driver does with its registers.

NVIDIA's Vulkan driver gives graphics shaders no register limit (no maxrregcount, no SPV_INTEL_maximum_registers). A compute shader
has one implicitly: all threads of a work group must fit on one SM at once (65,536 registers each on Ampere), so 512 threads per group
force at most 128 registers per thread, with spills to local memory if the code needs more. This tool makes such a compute version of
a fragment shader, offline, so `nxrt_shader_verify --stats` can report the driver's register count, binary size and stack/local
memory for it. It answers "how much would it spill at 128?", before any runtime work on running a full-screen pass as compute.

Not a player feature and not exact: the output is only for the driver's statistics. What changes (from spirv-cross GLSL):
  - main() becomes _cs_main(); a new main() sets gl_FragCoord's stand-in from the invocation id, calls it, and writes every
    fragment output (and gl_FragDepth) to one storage buffer in a new descriptor set, so the compiler keeps all the work.
  - stage inputs become globals with a value from the invocation id (not constants, so nothing folds away).
  - discard -> return (only in main; elsewhere the shader is refused); implicit-LOD sampling -> LOD 0 (texture -> textureLod,
    textureOffset -> textureLodOffset); derivatives (dFdx/dFdy/fwidth and Fine/Coarse forms) -> 0. Each count is reported.
  - fragment-only layout lines (early_fragment_tests, gl_FragCoord redeclarations) are dropped.

usage: frag_to_compute.py --in <hash>.spv --out <dir> [--groups 16x32,32x32,8x8] [--spirv-cross exe] [--glslang exe] [--keep]
       frag_to_compute.py --self-test
Each work-group shape gives <dir>/<shape>/<hash>.spv (same file name, so the verifier finds it by hash). Local only: the input is the
player's own translated shader; nothing it makes goes in the repo.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile


class Refuse(Exception):
    pass


def split_args(s, start):
    """s[start] is '('. Returns (list of top-level argument strings, index just past the matching ')')."""
    depth, args, cur, i = 0, [], [], start
    while i < len(s):
        c = s[i]
        if c in '([{':
            depth += 1
            if depth > 1:
                cur.append(c)
        elif c in ')]}':
            depth -= 1
            if depth == 0:
                args.append(''.join(cur).strip())
                return args, i + 1
            cur.append(c)
        elif c == ',' and depth == 1:
            args.append(''.join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    raise Refuse('unbalanced parentheses')


def rewrite_calls(text, name, fn):
    """Replaces every call name(args) (whole word) by fn(args) -> str. Returns (text, count)."""
    out, i, n = [], 0, 0
    pat = re.compile(r'\b' + re.escape(name) + r'\s*\(')
    while True:
        m = pat.search(text, i)
        if not m:
            out.append(text[i:])
            return ''.join(out), n
        args, end = split_args(text, m.end() - 1)
        out.append(text[i:m.start()])
        out.append(fn(args))
        n += 1
        i = end


def convert(src, gx, gy):
    """GLSL of a fragment shader (spirv-cross output) -> (GLSL of a compute shader, notes)."""
    notes = {}
    lines = src.split('\n')
    out, inputs, outputs, sets = [], [], [], set()
    for line in lines:
        t = line.strip()
        for m in re.finditer(r'\bset\s*=\s*(\d+)', t):
            sets.add(int(m.group(1)))
        if re.match(r'layout\s*\(\s*early_fragment_tests\s*\)\s*in\s*;', t) or re.search(r'\bin\s+vec4\s+gl_FragCoord\s*;', t):
            notes['fragment layout lines dropped'] = notes.get('fragment layout lines dropped', 0) + 1
            continue
        m = re.match(r'(layout\s*\([^)]*\)\s*)?((?:flat|noperspective|smooth|centroid|sample)\s+)*in\s+(\w+)\s+(\w+)\s*(\[[^\]]*\])?\s*;$', t)
        if m and not t.startswith('uniform'):
            typ, name, arr = m.group(3), m.group(4), m.group(5) or ''
            inputs.append((typ, name, arr))
            out.append(f'{typ} {name}{arr};')
            continue
        m = re.match(r'layout\s*\(\s*location\s*=\s*(\d+)[^)]*\)\s*out\s+(\w+)\s+(\w+)\s*;$', t)
        if m:
            outputs.append((int(m.group(1)), m.group(2), m.group(3)))
            out.append(f'{m.group(2)} {m.group(3)};')
            continue
        out.append(line)
    text = '\n'.join(out)
    if 'void main()' not in text:
        raise Refuse('no void main()')
    # discard only inside main (it becomes a return of _cs_main)
    body_start = text.index('void main()')
    if 'discard;' in text[:body_start]:
        raise Refuse('discard outside main')
    n_disc = text.count('discard;')
    text = text.replace('discard;', 'return;')
    text = text.replace('void main()', 'void _cs_main()')
    uses_depth = 'gl_FragDepth' in text
    text = re.sub(r'\bgl_FragDepth\b', '_cs_fragdepth', text)
    n_fc = len(re.findall(r'\bgl_FragCoord\b', text))
    text = re.sub(r'\bgl_FragCoord\b', '_cs_fragcoord', text)
    for g in ('gl_HelperInvocation', 'gl_SampleID', 'gl_SamplePosition', 'gl_SampleMaskIn', 'gl_FrontFacing', 'gl_PrimitiveID', 'gl_Layer'):
        if re.search(r'\b' + g + r'\b', text):
            raise Refuse(f'uses {g}')
    # implicit-LOD sampling -> LOD 0; derivatives -> 0
    text, n_tex = rewrite_calls(text, 'texture', lambda a: f'textureLod({a[0]}, {a[1]}, 0.0)')
    text, n_texo = rewrite_calls(text, 'textureOffset', lambda a: f'textureLodOffset({a[0]}, {a[1]}, 0.0, {a[2]})')
    if re.search(r'\btextureProj(Offset)?\s*\(', text):
        raise Refuse('textureProj (implicit LOD) not handled')
    n_der = 0
    for d in ('dFdx', 'dFdy', 'fwidth', 'dFdxFine', 'dFdyFine', 'fwidthFine', 'dFdxCoarse', 'dFdyCoarse', 'fwidthCoarse'):
        text, k = rewrite_calls(text, d, lambda a: f'(({a[0]}) * 0.0)')
        n_der += k
    if re.search(r'\binterpolateAt\w*\s*\(', text):
        raise Refuse('interpolateAt* not handled')
    oset = (max(sets) + 1) if sets else 0
    nout = len(outputs) + (1 if uses_depth else 0)
    head = [f'layout(local_size_x = {gx}, local_size_y = {gy}, local_size_z = 1) in;',
            f'layout(set = {oset}, binding = 0, std430) buffer _CsOut {{ vec4 _cs_out[]; }};',
            'vec4 _cs_fragcoord;', 'float _cs_fragdepth;']
    main = ['void main()', '{',
            '    uvec2 _cs_id = gl_GlobalInvocationID.xy;',
            '    _cs_fragcoord = vec4(vec2(_cs_id) + vec2(0.5), 0.5, 1.0);']
    for typ, name, arr in inputs:
        if arr:
            raise Refuse(f'array input {name}')
        v = {'float': 'float(_cs_id.x) * 0.001', 'vec2': 'vec2(_cs_id) * 0.001', 'vec3': 'vec3(_cs_id, 1u) * 0.001',
             'vec4': 'vec4(_cs_id, _cs_id) * 0.001', 'int': 'int(_cs_id.x)', 'uint': '_cs_id.x', 'ivec2': 'ivec2(_cs_id)',
             'uvec2': '_cs_id', 'ivec4': 'ivec4(_cs_id, _cs_id)', 'uvec4': 'uvec4(_cs_id, _cs_id)'}.get(typ)
        if v is None:
            raise Refuse(f'input type {typ}')
        main.append(f'    {name} = {v};')
    main.append('    _cs_main();')
    main.append(f'    uint _cs_base = (_cs_id.y * 8192u + _cs_id.x) * {max(nout, 1)}u;')
    k = 0
    for loc, typ, name in sorted(outputs):
        cast = {'vec4': name, 'vec3': f'vec4({name}, 0.0)', 'vec2': f'vec4({name}, 0.0, 0.0)', 'float': f'vec4({name})',
                'uvec4': f'uintBitsToFloat({name})', 'ivec4': f'intBitsToFloat({name})', 'uint': f'vec4(uintBitsToFloat({name}))',
                'int': f'vec4(intBitsToFloat({name}))'}.get(typ)
        if cast is None:
            raise Refuse(f'output type {typ}')
        main.append(f'    _cs_out[_cs_base + {k}u] = {cast};')
        k += 1
    if uses_depth:
        main.append(f'    _cs_out[_cs_base + {k}u] = vec4(_cs_fragdepth);')
    main.append('}')
    # the new declarations go after the #version / #extension block
    tl = text.split('\n')
    at = 0
    for i, line in enumerate(tl):
        if line.startswith('#version') or line.startswith('#extension'):
            at = i + 1
    tl[at:at] = head
    text = '\n'.join(tl) + '\n' + '\n'.join(main) + '\n'
    notes.update({'outputs': len(outputs), 'inputs': len(inputs), 'gl_FragCoord uses': n_fc, 'discard -> return': n_disc,
                  'texture -> textureLod': n_tex + n_texo, 'derivatives -> 0': n_der, 'output set': oset,
                  'gl_FragDepth': int(uses_depth)})
    return text, notes


def find_tool(given, names):
    if given:
        return given
    here = os.path.dirname(os.path.abspath(__file__))
    for d in [os.path.join(here, 'bin')] + ([os.path.join(os.environ['VULKAN_SDK'], b) for b in ('Bin', 'bin')]
                                            if os.environ.get('VULKAN_SDK') else []):
        for n in names:
            for ext in (('.exe', '') if os.name == 'nt' else ('',)):
                if os.path.isfile(os.path.join(d, n + ext)):
                    return os.path.join(d, n + ext)
    for n in names:
        if shutil.which(n):
            return shutil.which(n)
    return None


def self_test():
    src = '\n'.join([
        '#version 450', '#extension GL_ARB_separate_shader_objects : require',
        'layout(early_fragment_tests) in;',
        'layout(set = 2, binding = 1) uniform sampler2D tex;',
        'layout(set = 3, binding = 0, std140) uniform cb { vec4 c[4]; } u;',
        'layout(location = 0) in vec2 in_uv;', 'layout(location = 1) flat in uint in_id;',
        'layout(location = 0) out vec4 out0;', 'layout(location = 2) out vec4 out2;',
        'float f(float x) { return x * 2.0; }',
        'void main()', '{',
        '    vec4 a = texture(tex, vec2(in_uv.x, f(gl_FragCoord.y)));',
        '    vec4 b = textureOffset(tex, in_uv, ivec2(1, 0));',
        '    if (a.x < 0.0) { discard; }',
        '    out0 = a + b * dFdx(a.y);', '    out2 = vec4(fwidth(in_uv), 0.0, float(in_id));', '}'])
    text, notes = convert(src, 16, 32)
    assert 'layout(local_size_x = 16, local_size_y = 32' in text
    assert 'early_fragment_tests' not in text and 'discard' not in text
    assert 'textureLod(tex, vec2(in_uv.x, f(_cs_fragcoord.y)), 0.0)' in text, text
    assert 'textureLodOffset(tex, in_uv, 0.0, ivec2(1, 0))' in text
    assert '((a.y) * 0.0)' in text and '((in_uv) * 0.0)' in text
    assert 'layout(set = 4, binding = 0, std430) buffer _CsOut' in text       # past the highest set used
    assert 'void _cs_main()' in text and text.count('void main()') == 1
    assert '_cs_out[_cs_base + 0u] = out0;' in text and '_cs_out[_cs_base + 1u] = out2;' in text
    assert 'in_id = _cs_id.x;' in text and 'vec2 in_uv;' in text
    assert notes['discard -> return'] == 1 and notes['derivatives -> 0'] == 2 and notes['texture -> textureLod'] == 2, notes
    assert text.index('layout(local_size_x') > text.index('#extension')
    for bad in ('float g() { discard; }\nvoid main()\n{\n}', 'void main()\n{\n    vec4 x = textureProj(t, p);\n}',
                'void main()\n{\n    bool h = gl_HelperInvocation;\n}'):
        try:
            convert('#version 450\n' + bad, 16, 32)
            raise AssertionError('accepted: ' + bad)
        except Refuse:
            pass
    print('frag_to_compute self-test: ok')


def main():
    if '--self-test' in sys.argv[1:]:
        self_test()
        return 0
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--in', dest='inp', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--groups', default='16x32,32x32,16x16', help='work-group shapes: 16x32 = 512 threads (<=128 regs on Ampere), '
                    '32x32 = 1024 (<=64), 16x16 = 256 (no limit below 255)')
    ap.add_argument('--spirv-cross')
    ap.add_argument('--glslang')
    ap.add_argument('--keep', action='store_true', help='keep the GLSL next to each module')
    a = ap.parse_args()
    cross = find_tool(a.spirv_cross, ('spirv-cross',))
    glslang = find_tool(a.glslang, ('glslang', 'glslangValidator'))
    if not cross or not glslang:
        print('spirv-cross and glslang are needed (Vulkan SDK)', file=sys.stderr)
        return 2
    h = os.path.splitext(os.path.basename(a.inp))[0]
    tmp = tempfile.mkdtemp(prefix='f2c_')
    try:
        frag = os.path.join(tmp, 'in.frag')
        r = subprocess.run([cross, a.inp, '--version', '450', '--vulkan-semantics', '--output', frag], capture_output=True, text=True)
        if r.returncode != 0:
            print('spirv-cross failed: ' + (r.stderr or r.stdout).strip()[-300:], file=sys.stderr)
            return 1
        src = open(frag, encoding='utf-8').read()
        for shape in a.groups.split(','):
            gx, gy = (int(x) for x in shape.lower().split('x'))
            try:
                text, notes = convert(src, gx, gy)
            except Refuse as e:
                print(f'{shape}: refused ({e})')
                return 1
            d = os.path.join(a.out, shape)
            os.makedirs(d, exist_ok=True)
            comp = os.path.join(d, h + '.comp')
            open(comp, 'w', encoding='utf-8', newline='\n').write(text)
            spv = os.path.join(d, h + '.spv')
            r = subprocess.run([glslang, '-V', '--target-env', 'vulkan1.1', '-S', 'comp', comp, '-o', spv], capture_output=True, text=True)
            if r.returncode != 0:
                print(f'{shape}: glslang failed: ' + (r.stdout + r.stderr).strip()[-600:])
                return 1
            if not a.keep:
                os.remove(comp)
            print(f'{shape} ({gx * gy} threads): {spv}; ' + ', '.join(f'{k} {v}' for k, v in notes.items()))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
