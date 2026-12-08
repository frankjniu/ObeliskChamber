#!/usr/bin/env python3
"""Summarise the `pipeline stats:` log lines of [nvn] pipeline_stats (runtime/src/gfx/nvn/nvn_pipeline_stats.cpp).

Each line is one executable of one pipeline: the driver's statistics (names are the driver's own: NVIDIA, AMD and Mesa differ) next to the
register count the console's compiler gave the same shader. This prints one row per shader and pipeline kind with the console's
registers, the PC's registers (the first statistic whose name says registers or VGPRs), their ratio and the other statistics, most
registers first. With --compare it reads two logs (say the translated lighting shader and the edited one, or a SPIR-V pass off and on)
and prints, per shader, every statistic that differs.

Why: registers per thread limit how many warps the GPU keeps in flight. A PC count far above the console's says translation costs
registers; an edit that frees registers is a measured benefit besides fps under the merge rule (CLAUDE.md section 1).

usage: pipeline_stats_report.py <log> [<log> ...] [--hash 6385c299,ee541a5d] [--csv out.csv]
       pipeline_stats_report.py --compare <A log> <B log> [--hash ...]
       pipeline_stats_report.py --self-test
"""
import argparse
import csv
import re
import sys

MARK = 'pipeline stats: '
REG_NAME = re.compile(r'(^|\b)(register|registers|vgpr|vgprs|gpr|gprs)(\b|$)', re.I)


def parse_line(line):
    """One log line -> dict(kind, combo, exe, stage, shader, console_regs, subgroup, stats{name: value}) or None."""
    at = line.find(MARK)
    if at < 0:
        return None
    parts = line[at + len(MARK):].rstrip('\r\n').split(' | ')
    head = parts[0].split(' ', 1)
    r = dict(kind=head[0], combo=head[1] if len(head) > 1 else '', exe='', stage='', shader='-', edited='0', console_regs=0, subgroup=0,
             stats={})
    fixed = {'exe', 'stage', 'shader', 'edited', 'console_regs', 'subgroup'}
    for p in parts[1:]:
        if '=' not in p:
            r['note'] = p
            continue
        k, v = p.split('=', 1)
        k = k.strip()
        if k in fixed and k not in r['stats']:
            r[k] = int(v) if k in ('console_regs', 'subgroup') and v.strip().lstrip('-').isdigit() else v.strip()
        else:
            r['stats'][k] = v.strip()
    return r


def pc_regs(stats):
    """(name, value) of the registers statistic, preferring vector registers (AMD lists VGPRs and SGPRs)."""
    best = None
    for k, v in stats.items():
        if not REG_NAME.search(k) or 'spill' in k.lower() or not v.lstrip('-').isdigit():
            continue
        score = 0 if 'vgpr' in k.lower() else 1 if 'sgpr' not in k.lower() else 3
        if best is None or score < best[0]:
            best = (score, k, int(v))
    return (best[1], best[2]) if best else (None, None)


def read(paths, hashes):
    rows = {}
    for path in paths:
        with open(path, encoding='utf-8', errors='replace') as f:
            for line in f:
                r = parse_line(line)
                if not r or (hashes and not any(r['shader'].startswith(h) for h in hashes)):
                    continue
                rows.setdefault((r['kind'], r['shader'], r['stage']), r)   # the first report of a shader and kind
    return rows


def read_console_regs(path):
    """`sassdecode --census` TSV -> {hash: console registers}: fills the rows the log has as 0 (shaders the runtime made pipelines for
    before the game loaded them, from the key file, have no control section)."""
    out = {}
    with open(path, newline='') as f:
        for r in csv.DictReader(f, delimiter='\t'):
            v = (r.get('console_regs') or '').strip()
            if r.get('hash') and v.isdigit():
                out[r['hash']] = int(v)
    return out


def table(rows, console=None):
    out = []
    for (kind, shader, stage), r in rows.items():
        name, regs = pc_regs(r['stats'])
        cr = r['console_regs'] or None
        if not cr and console:
            cr = next((v for h, v in console.items() if h.startswith(shader) or shader.startswith(h)), None)
        out.append(dict(shader=shader, stage=stage, kind=kind, edited=r['edited'], subgroup=r['subgroup'], console_regs=cr, pc_regs=regs, reg_stat=name or '',
                        ratio=(regs / cr) if regs and cr else None, combo=r['combo'],
                        other='; '.join(f'{k}={v}' for k, v in r['stats'].items() if k != name)))
    out.sort(key=lambda x: (-(x['pc_regs'] or -1), x['shader']))
    return out


def print_table(t):
    print(f"{'shader':18} {'stage':5} {'kind':22} {'ed':2} {'console':>7} {'pc':>5} {'ratio':>6}  other statistics")
    for x in t:
        ratio = f"{x['ratio']:.2f}" if x['ratio'] else '-'
        print(f"{x['shader']:18} {x['stage']:5} {x['kind']:22} {x['edited']:2} {x['console_regs'] or '-':>7} {x['pc_regs'] if x['pc_regs'] is not None else '-':>5} "
              f"{ratio:>6}  {x['other'][:160]}")
    have = [x for x in t if x['ratio']]
    if have:
        rs = sorted(x['ratio'] for x in have)
        print(f"\n{len(t)} rows; with both counts {len(have)}: PC/console registers median {rs[len(rs) // 2]:.2f}, "
              f"range {rs[0]:.2f}-{rs[-1]:.2f}; register statistic named '{have[0]['reg_stat']}'")
        if any(x['subgroup'] and x['subgroup'] != 32 for x in have):
            print("note: some executables run wider than 32 lanes (AMD wave64): their registers are not comparable with the console's")
    else:
        print(f"\n{len(t)} rows; no row has both register counts (the driver may name no register statistic)")


def compare(a_rows, b_rows):
    keys = sorted(set(a_rows) & set(b_rows), key=lambda k: (k[1], k[0], k[2]))
    print(f"{len(keys)} shader/kind pairs in both logs ({len(set(a_rows) - set(b_rows))} only in A, {len(set(b_rows) - set(a_rows))} only in B)")
    changed = 0
    for k in keys:
        a, b = a_rows[k]['stats'], b_rows[k]['stats']
        diffs = [(n, a.get(n, '-'), b.get(n, '-')) for n in sorted(set(a) | set(b)) if a.get(n) != b.get(n)]
        if not diffs:
            continue
        changed += 1
        print(f"{k[1]} {k[2]} {k[0]}:")
        for n, va, vb in diffs:
            print(f"    {n}: {va} -> {vb}")
    print(f"{changed} of {len(keys)} differ")


def self_test():
    nv = ("12:00:01.123 I nvn.pipe pipeline stats: graphics vs=aaaa000011112222 fs=6385c299b541c5be | exe=Fragment Shader | stage=fs | "
          "shader=6385c299b541c5be | console_regs=168 | subgroup=32 | Register Count=165 | Instruction Count=60600 | Spill Bytes=0")
    amd = ("pipeline stats: compute cs=ee541a5d00000000 | exe=CS | stage=cs | shader=ee541a5d00000000 | console_regs=64 | subgroup=64 | "
           "SGPRs=40 | VGPRs=96 | Spilled SGPRs=0")
    none = "pipeline stats: graphics vs=bbbb000011112222 | the driver reports no executables"
    r = parse_line(nv)
    assert r['kind'] == 'graphics' and r['shader'] == '6385c299b541c5be' and r['console_regs'] == 168 and r['stage'] == 'fs', r
    assert pc_regs(r['stats']) == ('Register Count', 165), pc_regs(r['stats'])
    assert pc_regs(parse_line(amd)['stats']) == ('VGPRs', 96)
    assert parse_line(none)['note'] == 'the driver reports no executables'
    assert parse_line('unrelated line') is None
    rows = {(x['kind'], x['shader'], x['stage']): x for x in map(parse_line, (nv, amd))}
    t = table(rows)
    assert t[0]['pc_regs'] == 165 and abs(t[0]['ratio'] - 165 / 168) < 1e-9 and t[1]['pc_regs'] == 96, t
    sp = parse_line(amd.replace('SGPRs=40 | VGPRs=96', 'Spilled VGPRs=4 | VGPRs=96'))
    assert pc_regs(sp['stats']) == ('VGPRs', 96), pc_regs(sp['stats'])
    ed = parse_line(nv.replace('| console_regs', '| edited=1 | console_regs'))
    assert ed['edited'] == '1' and 'edited' not in ed['stats'], ed
    b = parse_line(nv.replace('Register Count=165', 'Register Count=128'))
    assert b['stats']['Register Count'] == '128'
    print('self-test passed')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('logs', nargs='*')
    ap.add_argument('--hash', default='', help='shader hash prefixes, comma separated')
    ap.add_argument('--csv', help='also write the table as CSV')
    ap.add_argument('--sass', help='sassdecode --census TSV: console registers for rows the log has as 0')
    ap.add_argument('--compare', nargs=2, metavar=('A', 'B'))
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    hashes = [h for h in re.split(r'[,\s]+', a.hash) if h]
    if a.compare:
        compare(read([a.compare[0]], hashes), read([a.compare[1]], hashes))
        return 0
    if not a.logs:
        ap.error('give one or more logs, --compare A B, or --self-test')
    t = table(read(a.logs, hashes), read_console_regs(a.sass) if a.sass else None)
    print_table(t)
    if a.csv:
        with open(a.csv, 'w', newline='') as f:
            w = csv.DictWriter(f, fieldnames=list(t[0].keys()) if t else ['shader'])
            w.writeheader()
            w.writerows(t)
    return 0


if __name__ == '__main__':
    sys.exit(main())
