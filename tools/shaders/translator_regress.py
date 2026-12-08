#!/usr/bin/env python3
"""Shader regression check for a translator update: old translation (A) against new translation (B) on the GPU.

A translator change (a new SHADER_TRANSLATOR_VERSION, an AmpereEmit fix, a Ryujinx sources update) re-translates every shader. This
script finds what the change touched and asks nxrt_shader_verify whether each touched shader still computes the same thing:

  1. Pairs <hash>.spv in the two folders. Byte-identical modules need no GPU run ("same"); a module only on one side is listed
     ("only-a" / "only-b"); every other one is "changed" and goes to the checker.
  2. Runs nxrt_shader_verify --a OLD --b NEW on the changed ones, in batches (a command line has a length limit). If the GPU is lost
     (the checker then lists the rest as not-run), the shader it was on is recorded as an error and the rest are run again without it,
     at most --max-relaunch times.
  3. With --baseline (an A-against-itself report of the OLD folder, such as the Dec 7 desktop run), a shader that passed there and now
     fails or errors is a REGRESSION; one that was already untested/unsupported stays that and is not counted against the update.
  4. Writes <out>/report.tsv (hash, status, detail, baseline status) and <out>/summary.md, and exits 1 when any changed shader fails,
     is nondeterministic only on B, or regresses; 0 otherwise; 2 on a usage or tool error.

--used <list> (one hash per line, e.g. shader_usage.py --used-out) puts the shaders players ever drew first and marks them in the
summary; --only-used checks only those. --skip/--not-used/--may-vary are handed to the checker unchanged (see tools/shaders/README.md).

Local only: both folders are translations of the player's own game and stay on that PC (nothing from them goes in the repo).

usage: translator_regress.py --old <spirv dir> --new <spirv dir> --out <dir> [--verify exe] [--used list.txt] [--only-used]
                             [--baseline aa_report.tsv] [--skip h1,h2] [--not-used list.txt] [--may-vary h1,h2] [--seeds 8]
                             [--batch 300] [--max-relaunch 8]
       translator_regress.py --self-test
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

BAD = ('fail',)                     # always a problem in A-against-B
PASS_LIKE = ('pass', 'same')


def module_hashes(d):
    """{hash: sha256 of the file} for every <hash>.spv in d."""
    out = {}
    for n in os.listdir(d):
        if n.endswith('.spv'):
            with open(os.path.join(d, n), 'rb') as f:
                out[n[:-4]] = hashlib.sha256(f.read()).hexdigest()
    return out


def read_list(path):
    """Hash prefixes, one per line; text after whitespace or # is a comment."""
    out = []
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            h = line.split('#', 1)[0].strip().split()
            if h:
                out.append(h[0])
    return out


def matches(h, prefixes):
    return any(h.startswith(p) for p in prefixes)


def read_report(path):
    """{hash: (status, detail)} from a checker report. Columns are found by the header (hash, status, detail), so a merged
    report with more columns (hash, stage, status, detail) reads right; a file without a status column is refused."""
    out = {}
    with open(path, encoding='utf-8', errors='replace') as f:
        lines = f.read().splitlines()
    head = lines[0].split('\t') if lines else []
    if not head or head[0] != 'hash' or 'status' not in head:
        raise ValueError(f'{path}: no "hash ... status" header line (not a checker report)')
    si = head.index('status')
    di = head.index('detail') if 'detail' in head else None
    for line in lines[1:]:
        p = line.split('\t')
        if len(p) > si and p[0]:
            out[p[0]] = (p[si], p[di] if di is not None and len(p) > di else '')
    return out


def pair(old, new, used=None, only_used=False):
    """(rows {hash: (status, detail)}, changed [hash]) from the two folders' module hashes."""
    rows, changed = {}, []
    for h in sorted(set(old) | set(new)):
        if only_used and used is not None and not matches(h, used):
            continue
        if h not in new:
            rows[h] = ('only-a', 'not in the new translation')
        elif h not in old:
            rows[h] = ('only-b', 'not in the old translation')
        elif old[h] == new[h]:
            rows[h] = ('same', 'byte-identical module')
        else:
            changed.append(h)
    if used is not None:   # drawn shaders first, so a short run still covers what players see
        changed.sort(key=lambda h: (not matches(h, used), h))
    return rows, changed


def lost_on(batch, got):
    """The shader the device was lost on: the last one with a result in batch order before the first not-run."""
    last = None
    for h in sorted(batch):   # the checker runs its hashes sorted, whatever order they were given in
        st = got.get(h, ('missing', ''))[0]
        if st == 'not-run':
            return last
        last = h
    return None


def run_checker(verify, a, b, todo, out_dir, extra, batch_size, max_relaunch, log, timeout_s=3600):
    """{hash: (status, detail)} for every hash in todo. A lost GPU, a crash or a hang blames one shader (skipped from then on) and
    runs the rest of the batch again, at most max_relaunch times."""
    res, relaunch, n = {}, 0, 0
    skip = list(extra.get('skip', []))
    queue = list(todo)
    while queue:
        batch, queue = queue[:batch_size], queue[batch_size:]
        n += 1
        rep = os.path.join(out_dir, f'batch_{n:03d}.tsv')
        if os.path.isfile(rep):
            os.remove(rep)
        cmd = [verify, '--a', a, '--b', b, '--hashes', ','.join(batch), '--seeds', str(extra['seeds']), '--out', rep]
        if skip:
            cmd += ['--skip', ','.join(skip)]
        if extra.get('not_used'):
            cmd += ['--not-used', extra['not_used']]
        if extra.get('may_vary'):
            cmd += ['--may-vary', ','.join(extra['may_vary'])]
        log(f'batch {n}: {len(batch)} shaders')
        how = ''
        try:
            r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', timeout=timeout_s,
                               creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            tail = r.stdout.strip().splitlines()[-1:] if r.stdout else []
            how = f'the checker stopped (exit {r.returncode}{": " + tail[0] if tail else ""})'
        except subprocess.TimeoutExpired:
            how = f'the checker did not finish in {timeout_s} s'
        except OSError as e:
            raise RuntimeError(f'nxrt_shader_verify did not start: {e}')
        try:
            got = read_report(rep) if os.path.isfile(rep) else {}
        except ValueError:
            got = {}
        rest, unanswered = [], []
        for h in sorted(batch):   # the checker's order
            st = got.get(h)
            if st is None:
                if matches(h, skip):
                    res[h] = ('error', res.get(h, ('', 'listed in --skip'))[1])
                else:
                    unanswered.append(h)
            elif st[0] == 'not-run':
                rest.append(h)
            else:
                res[h] = st
        if not rest and not unanswered:
            continue
        # who stopped the run: the shader the device was lost on, else the first one without a row (a crash or hang there)
        bad = lost_on(batch, got) if rest else None
        if bad is None:
            bad = unanswered[0]
            res[bad] = ('error', how + ' on this shader; skipped in later batches')
            unanswered = unanswered[1:]
        else:
            res[bad] = ('error', res.get(bad, ('', ''))[1] + ' [device lost on this shader; skipped in later batches]')
        skip.append(bad)
        relaunch += 1
        again = [h for h in rest + unanswered if h != bad]
        if relaunch > max_relaunch:
            for h in again + queue:
                res[h] = ('not-run', f'more than {max_relaunch} lost GPUs or checker crashes: stopped')
            return res
        log(f'batch {n}: {bad} stopped the checker; skipping it and running the other {len(again)} again')
        queue = again + queue
    return res


def judge(rows, base):
    """Adds the baseline column and the verdict: (rows {hash: (status, detail, base_status, verdict)}, counts)."""
    out, counts = {}, {}
    for h, (st, det) in rows.items():
        bst = base.get(h, ('', ''))[0] if base else ''
        if st in BAD:
            verdict = 'REGRESSION'
        elif st == 'nondeterministic':
            # B-only nondeterminism is new; on A it was already there (a may-vary shader, a race in the shader)
            verdict = 'REGRESSION' if det.startswith('B:') and bst not in ('nondeterministic', 'varies') else 'known'
        elif bst == 'pass' and st not in PASS_LIKE + ('not-used', 'varies', 'not-run'):
            verdict = 'REGRESSION'   # passed against itself before, now unsupported/untested/error/missing against the new one
        elif st in ('only-a', 'only-b', 'error', 'missing', 'not-run', 'unsupported'):
            verdict = 'look'
        else:
            verdict = 'ok'
        out[h] = (st, det, bst, verdict)
        counts[st] = counts.get(st, 0) + 1
    return out, counts


def write_out(out_dir, judged, counts, used, header):
    with open(os.path.join(out_dir, 'report.tsv'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('hash\tstatus\tdetail\tbaseline\tverdict\tdrawn\n')
        for h in sorted(judged):
            st, det, bst, v = judged[h]
            drawn = '' if used is None else ('yes' if matches(h, used) else 'no')
            f.write(f'{h}\t{st}\t{det}\t{bst}\t{v}\t{drawn}\n')
    regress = [h for h in sorted(judged) if judged[h][3] == 'REGRESSION']
    look = [h for h in sorted(judged) if judged[h][3] == 'look']
    lines = ['# Translator regression check', '', *header, '',
             '| status | shaders |', '|---|---|']
    lines += [f'| {k} | {counts[k]:,} |' for k in sorted(counts)]
    lines += ['', f'**{len(regress)} regression(s)**' + (':' if regress else '.')]
    for h in regress[:200]:
        st, det, bst, _ = judged[h]
        d = '' if used is None else (' (drawn)' if matches(h, used) else ' (never drawn)')
        lines.append(f'- {h}{d}: {st} (baseline {bst or "none"}): {det}')
    if look:
        lines += ['', f'{len(look)} to look at (only on one side, errors, not run): see report.tsv']
    with open(os.path.join(out_dir, 'summary.md'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    return regress


def find_verify(given):
    if given:
        return given if os.path.isfile(given) else None
    here = os.path.dirname(os.path.abspath(__file__))
    for d in (os.path.join(here, 'bin'), here):
        for n in (('nxrt_shader_verify.exe',) if os.name == 'nt' else ('nxrt_shader_verify',)):
            if os.path.isfile(os.path.join(d, n)):
                return os.path.join(d, n)
    return shutil.which('nxrt_shader_verify')


def self_test():
    t = tempfile.mkdtemp(prefix='trreg_')
    try:
        a, b = os.path.join(t, 'a'), os.path.join(t, 'b')
        os.makedirs(a)
        os.makedirs(b)
        for h, da, db in (('aaaa1111', b'x', b'x'), ('bbbb2222', b'x', b'y'), ('cccc3333', b'x', None),
                          ('dddd4444', None, b'z'), ('eeee5555', b'p', b'q'), ('ffff6666', b'r', b's')):
            if da is not None:
                open(os.path.join(a, h + '.spv'), 'wb').write(da)
            if db is not None:
                open(os.path.join(b, h + '.spv'), 'wb').write(db)
        rows, changed = pair(module_hashes(a), module_hashes(b), used=['ffff'])
        assert rows['aaaa1111'][0] == 'same' and rows['cccc3333'][0] == 'only-a' and rows['dddd4444'][0] == 'only-b', rows
        assert changed == ['ffff6666', 'bbbb2222', 'eeee5555'], changed      # drawn first
        rows2, ch2 = pair(module_hashes(a), module_hashes(b), used=['ffff'], only_used=True)
        assert ch2 == ['ffff6666'] and not rows2, (rows2, ch2)
        # device loss: last result before the first not-run
        got = {'bbbb2222': ('pass', ''), 'eeee5555': ('error', 'GPU error -4'), 'ffff6666': ('not-run', '')}
        assert lost_on(['bbbb2222', 'eeee5555', 'ffff6666'], got) == 'eeee5555'
        assert lost_on(['ffff6666'], {'ffff6666': ('not-run', '')}) is None
        # given in drawn-first order, run sorted: the loss is on 5555, not on 1111 (first given)
        got = {'0000': ('pass', ''), '1111': ('pass', ''), '5555': ('error', 'lost'), 'ffff': ('not-run', '')}
        assert lost_on(['1111', 'ffff', '0000', '5555'], got) == '5555'
        # report reader
        rp = os.path.join(t, 'r.tsv')
        open(rp, 'w').write('hash\tstatus\tdetail\nbbbb2222\tfail\tseed 1: 3 words differ\n')
        assert read_report(rp) == {'bbbb2222': ('fail', 'seed 1: 3 words differ')}
        open(rp, 'w').write('hash\tstage\tstatus\tdetail\nbbbb2222\tfragment\tpass\t8 seeds\n')   # merged report
        assert read_report(rp) == {'bbbb2222': ('pass', '8 seeds')}
        open(rp, 'w').write('bbbb2222\tpass\n')
        try:
            read_report(rp)
            raise AssertionError('a file without a header was read')
        except ValueError:
            pass
        # verdicts
        rows.update({'bbbb2222': ('fail', 'x'), 'eeee5555': ('nondeterministic', 'B: seed 2'),
                     'ffff6666': ('error', 'GPU error'), '11112222': ('nondeterministic', 'A: seed 1'),
                     '33334444': ('untested', 'no output word changed'), '55556666': ('unsupported', 'bindings'),
                     '77778888': ('unsupported', 'depth-only')})
        base = {'ffff6666': ('pass', ''), '33334444': ('untested', ''), '55556666': ('pass', ''), '77778888': ('unsupported', '')}
        j, counts = judge(rows, base)
        assert j['bbbb2222'][3] == 'REGRESSION' and j['eeee5555'][3] == 'REGRESSION' and j['ffff6666'][3] == 'REGRESSION'
        assert j['55556666'][3] == 'REGRESSION' and j['77778888'][3] == 'look'
        assert j['11112222'][3] == 'known' and j['33334444'][3] == 'ok' and j['aaaa1111'][3] == 'ok' and j['cccc3333'][3] == 'look'
        reg = write_out(t, j, counts, ['ffff'], ['old: a', 'new: b'])
        assert reg == ['55556666', 'bbbb2222', 'eeee5555', 'ffff6666'], reg
        s = open(os.path.join(t, 'summary.md')).read()
        assert '4 regression(s)' in s and 'ffff6666 (drawn)' in s, s
        # a fake checker: exercises batching and the device-loss relaunch
        fake = os.path.join(t, 'fake_verify.py')
        open(fake, 'w').write(
            'import sys\n'
            'a = sys.argv[1:]\n'
            'hs = a[a.index("--hashes") + 1].split(",")\n'
            'skip = a[a.index("--skip") + 1].split(",") if "--skip" in a else []\n'
            'out = open(a[a.index("--out") + 1], "w")\n'
            'out.write("hash\\tstatus\\tdetail\\n")\n'
            'lost = False\n'
            'for h in sorted(hs):\n'
            '    if h in skip: continue\n'
            '    if lost: out.write(h + "\\tnot-run\\tthe device was lost earlier in this run\\n"); continue\n'
            '    if h == "lost0000": out.write(h + "\\terror\\tGPU error -4 (device lost: the run stops)\\n"); lost = True; continue\n'
            '    if h == "crash000": out.flush(); sys.exit(3)\n'
            '    out.write(h + "\\tpass\\t8 seeds\\n")\n')
        verify = os.path.join(t, 'fake_verify.cmd' if os.name == 'nt' else 'fake_verify.sh')
        with open(verify, 'w') as f:
            f.write(f'@"{sys.executable}" "{fake}" %*\n' if os.name == 'nt' else f'#!/bin/sh\nexec "{sys.executable}" "{fake}" "$@"\n')
        os.chmod(verify, 0o755)
        todo = ['zzzz0000', 'aaaa0000', 'lost0000', 'yyyy0000', 'crash000', 'bbbb0000', 'cccc0000']
        res = run_checker(verify, a, b, todo, t, {'seeds': 8}, 3, 4, lambda m: None)
        assert res['lost0000'][0] == 'error' and 'device lost' in res['lost0000'][1], res
        assert res['crash000'][0] == 'error' and 'checker stopped' in res['crash000'][1], res
        assert all(res[h][0] == 'pass' for h in ('aaaa0000', 'zzzz0000', 'yyyy0000', 'bbbb0000', 'cccc0000')), res
    finally:
        shutil.rmtree(t, ignore_errors=True)
    print('translator_regress self-test: ok')


def main():
    if '--self-test' in sys.argv[1:]:
        self_test()
        return 0
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--old', required=True, help='spirv folder of the old translation (A): <hash>.spv + results.tsv')
    ap.add_argument('--new', required=True, help='spirv folder of the new translation (B)')
    ap.add_argument('--out', required=True, help='output folder (report.tsv, summary.md, batch_*.tsv)')
    ap.add_argument('--verify', help='nxrt_shader_verify (default: tools/shaders/bin, this folder, PATH)')
    ap.add_argument('--used', help='drawn-shader list (shader_usage.py --used-out): checked first, marked in the summary')
    ap.add_argument('--only-used', action='store_true', help='check only the shaders in --used')
    ap.add_argument('--baseline', help='A-against-itself report of the old folder: tells regressions from shaders that never passed')
    ap.add_argument('--skip', default='', help='hash prefixes the checker must not run (known device losses)')
    ap.add_argument('--not-used', help='checker --not-used list (shaders the port never runs)')
    ap.add_argument('--may-vary', default='', help='checker --may-vary prefixes')
    ap.add_argument('--seeds', type=int, default=8)
    ap.add_argument('--batch', type=int, default=300, help='shaders per checker launch (command-line length)')
    ap.add_argument('--max-relaunch', type=int, default=8, help='lost GPUs / checker crashes before the run stops')
    ap.add_argument('--timeout-s', type=int, default=3600, help='time limit of one checker launch (a hang counts as a crash)')
    a = ap.parse_args()
    for d in (a.old, a.new):
        if not os.path.isdir(d):
            print(f'{d} is not a folder', file=sys.stderr)
            return 2
    if os.path.abspath(a.old) == os.path.abspath(a.new):
        print('--old and --new are the same folder', file=sys.stderr)
        return 2
    verify = find_verify(a.verify)
    if not verify:
        print('nxrt_shader_verify not found (build target nxrt_shader_verify, or pass --verify)', file=sys.stderr)
        return 2
    if a.only_used and not a.used:
        print('--only-used needs --used', file=sys.stderr)
        return 2
    os.makedirs(a.out, exist_ok=True)
    used = read_list(a.used) if a.used else None
    try:
        base = read_report(a.baseline) if a.baseline else None
    except ValueError as e:
        print(e, file=sys.stderr)
        return 2
    rows, changed = pair(module_hashes(a.old), module_hashes(a.new), used, a.only_used)
    print(f'{len(rows) + len(changed):,} shaders: {len(changed):,} changed, '
          f'{sum(1 for r in rows.values() if r[0] == "same"):,} byte-identical', flush=True)
    extra = {'seeds': a.seeds, 'skip': [s for s in a.skip.replace(' ', ',').split(',') if s],
             'not_used': a.not_used, 'may_vary': [s for s in a.may_vary.replace(' ', ',').split(',') if s]}
    try:
        rows.update(run_checker(verify, a.old, a.new, changed, a.out, extra, max(1, a.batch), a.max_relaunch,
                                lambda m: print(m, flush=True), a.timeout_s))
    except RuntimeError as e:
        print(e, file=sys.stderr)
        return 2
    judged, counts = judge(rows, base)
    header = [f'- old (A): `{os.path.abspath(a.old)}`', f'- new (B): `{os.path.abspath(a.new)}`',
              f'- checker: `{verify}`, {a.seeds} seeds' + (f', baseline `{a.baseline}`' if a.baseline else ', no baseline')]
    regress = write_out(a.out, judged, counts, used, header)
    print(open(os.path.join(a.out, 'summary.md'), encoding='utf-8').read())
    return 1 if regress else 0


if __name__ == '__main__':
    sys.exit(main())
