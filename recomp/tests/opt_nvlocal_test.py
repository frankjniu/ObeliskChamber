# SPDX-License-Identifier: GPL-3.0-or-later
"""opt.callee_saved_local ('nvlocal'): x19..x28 in locals that never meet the context after entry, and the functions it leaves as
they are (boundaries it sees in the text). The boundaries program.py decides (landing pads, mod patches, nonabi entries, a CFA in
x19..x28, setjmp-style imports) need a module and are covered by the end-to-end oracle. Run: python recomp/tests/opt_nvlocal_test.py"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from nxrecomp import opt  # noqa: E402

HEAD = 'void f_7100000100(Ctx *__restrict NX_NOESC c) {'
PIECE = 0x7100000180


def fn(*body):
    return '\n'.join([HEAD, '  c->fn = 0x7100000100ULL;'] + list(body) + ['}'])


BASIC = fn('  {  uint64_t a = c->x[31] + (uint64_t)16LL; wr64(a, c->x[19]); wr64(a + 8, c->x[20]);  }',
           '  c->x[19] = (uint64_t)(c->x[0]);',
           '  f_7100000200(c);',
           '  c->x[0] = (uint64_t)(c->x[19] + 8ULL);',
           '  f_7100000300(c);',
           '  {  uint64_t a = c->x[31] + (uint64_t)16LL; c->x[19] = rd64(a); c->x[20] = rd64(a + 8);  }',
           '  return;')


def main():
    out, n = opt.callee_saved_local(BASIC)
    lines = out.split('\n')
    assert n == 2, out
    assert lines[1] == '  c->fn = 0x7100000100ULL;' and lines[2] == '  uint64_t gx19 = c->x[19], gx20 = c->x[20];', out
    body = '\n'.join(lines[3:])
    assert 'c->x[19]' not in body and 'c->x[20]' not in body, out          # never stored, never reloaded after a call
    assert 'gx19 = rd64(a)' in body and 'c->x[0] = (uint64_t)(gx19 + 8ULL);' in body, out

    def same(text, why):
        assert opt.callee_saved_local(text, frozenset({PIECE})) == (text, 0), why

    same(fn('  c->x[19] = (uint64_t)(c->x[0]);', '  c->x[0] = c->x[19];', '  return;'), 'leaf')
    same(fn('  c->x[0] = c->x[1];', '  f_7100000200(c);', '  return;'), 'no x19..x28')
    same(BASIC.replace('  f_7100000300(c);', '  guest_svc(c, 0x1);'), 'SVC')
    same(BASIC.replace('  f_7100000300(c);', '  nx_site_inline(c, 0x7100000120ULL);'), 'site callout')
    same(BASIC.replace('  f_7100000300(c);', '  if (nx_site_midhook(c, 0x7100000120ULL)) return;'), 'mid hook')
    same(BASIC.replace('  c->fn = 0x7100000100ULL;', '  c->fn = 0x7100000100ULL;\n  if (nx_hook_entry(c, 0x7100000100ULL)) return;'),
         'entry hook')
    # the lifter emits no &c->x[n] today; the rule guards a helper that would take one
    same(BASIC.replace('  f_7100000300(c);', '  v_casp(c, &c->x[20], c->x[0]);'), 'address of x20 taken')
    same(BASIC.replace('  f_7100000300(c);', '  f_%x(c); return;' % PIECE), 'branch into a piece of the function')
    same(BASIC.replace('  return;', '  return;\nL_dispatch: switch (jt) {\n  default: call_indirect(c, jt); return; }'), 'br fallback')
    # 'nvlocalv': v8..v15 as V128 locals, unless a helper picks V registers by number at run time
    vt = fn('  { float t = c->v[8].f[0]; vzero(&c->v[8]); c->v[8].f[0] = t; }',
            '  f_7100000200(c);',
            '  v_f3v(&c->v[0], &c->v[8], &c->v[9], F_MUL, 0, 4);',
            '  return;')
    out, n = opt.callee_saved_local(vt, vec=True)
    assert n == 2 and '  V128 gv8 = c->v[8], gv9 = c->v[9];' in out and 'c->v[8]' not in out.split('V128 gv8')[1].split(';', 1)[1], out
    assert '&gv8' in out and 'v_f3v(&c->v[0], &gv8, &gv9' in out, out
    assert opt.callee_saved_local(vt) == (vt, 0), 'vec off: no x19..x28, nothing to do'
    vs = vt.replace('  return;', '  v_tbl(c, 0, 8, 2, 1, 1, 0);\n  return;')
    assert opt.callee_saved_local(vs, vec=True) == (vs, 0), 'v_tbl reads the context'
    for helper in ('v_ldn(c, a, 8, 2, 4, 1)', 'v_stn(c, a, 8, 2, 4, 1)'):   # (c, address, rt, n, size, q) as a64.py emits
        vh = vt.replace('  return;', '  %s;\n  return;' % helper)
        assert opt.callee_saved_local(vh, vec=True) == (vh, 0), helper + ' reads the context'
    for tok in ('  guest_svc(c, 0x1);', '  nx_site_inline(c, 0x7100000120ULL);', '  f_%x(c); return;' % PIECE):
        vb = vt.replace('  f_7100000200(c);', tok)
        assert opt.callee_saved_local(vb, frozenset({PIECE}), vec=True) == (vb, 0), tok
    # x and v locals together: two declarations, x first; v16..v31 and v0..v7 stay in the context
    xv = BASIC.replace('  f_7100000300(c);', '  f_7100000300(c);\n  c->v[0].d[0] = c->v[8].d[0] + c->v[16].d[0];')
    out, n = opt.callee_saved_local(xv, vec=True)
    lines = out.split('\n')
    assert n == 3 and lines[2] == '  uint64_t gx19 = c->x[19], gx20 = c->x[20];' and lines[3] == '  V128 gv8 = c->v[8];', out
    assert 'c->v[0].d[0] = gv8.d[0] + c->v[16].d[0];' in out, out
    # program.touches_cs_unsaved: callee-saved registers touched before they are saved (cold parts, outlined functions)
    from nxrecomp.program import touches_cs_unsaved
    assert not touches_cs_unsaved(BASIC), 'saves first'
    assert touches_cs_unsaved(fn('  c->x[0] = c->x[19];', '  f_7100000200(c); return;')), 'outlined: reads the caller x19'
    assert touches_cs_unsaved(fn('  c->x[20] = (uint64_t)(c->x[0]);', '  return;')), 'sets x20 for the caller'
    assert not touches_cs_unsaved(fn('  c->x[0] = c->x[1];', '  return;')), 'no x19..x28'
    vsave = fn('  {  uint64_t a = c->x[31] + (uint64_t)0LL; wrv(a, &c->v[8], 8); wrv(a + 8, &c->v[9], 8);  }',
               '  v_f3v(&c->v[8], &c->v[0], &c->v[1], F_MUL, 0, 4);', '  return;')
    assert not touches_cs_unsaved(vsave, vec=True)
    vread = fn('  v_f3v(&c->v[0], &c->v[8], &c->v[1], F_MUL, 0, 4);', '  return;')
    assert touches_cs_unsaved(vread, vec=True) and not touches_cs_unsaved(vread), 'v8 only with vec'
    assert touches_cs_unsaved(fn('  {  uint64_t a = c->x[0] + (uint64_t)16LL; wr64(a, c->x[19]); wr64(a + 8, c->x[20]);  }',
                                 '  return;')), 'outlined store of the caller x19 / x20 to memory (base x0) is not a save'
    assert not touches_cs_unsaved(fn('  {  c->x[31] += (uint64_t)-32LL; uint64_t a = c->x[31] + (uint64_t)0LL; wr64(a, c->x[19]); }',
                                     '  c->x[19] = c->x[0];', '  return;')), 'pre-index save on sp'
    vnum = fn('  {  uint64_t a = c->x[0]; v_ldn(c, a, 7, 2, 2, 1);  }', '  return;')
    assert touches_cs_unsaved(vnum, vec=True) and not touches_cs_unsaved(vnum), 'ld2 into v7, v8 picks v8 by number'
    assert touches_cs_unsaved(BASIC.replace('  c->fn = 0x7100000100ULL;', '  c->fn = 0x7100000100ULL;\n  nx_site_inline(c, 0x7100000100ULL);')), \
        'inline site before the first save'
    assert not touches_cs_unsaved(BASIC.replace('  return;', '  nx_site_inline(c, 0x7100000120ULL);\n  return;')), 'site after the save'
    print('opt_nvlocal_test: ok')


if __name__ == '__main__':
    main()
