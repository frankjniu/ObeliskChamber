#!/usr/bin/env python3
"""Instruction forms that only shaders the player never drew use: where an unchecked shader could hold a translation the drawn ones do not test.

The translator works instruction by instruction, so a check of the shaders a player's sessions drew covers every instruction form those
shaders hold. A never-drawn variant built from the same forms is covered by the same evidence; a form no drawn shader has is not. This
joins sassdecode --forms (every form per console block) with shader_usage.py --used-out (the drawn hashes) and lists:
  - forms only never-drawn shaders use (stage, form, how many shaders, occurrences, example hashes): check these on purpose;
  - with --rare N, forms drawn shaders use in fewer than N shaders (thin evidence).
Compute shaders are not in the key file (shader_usage.py), so they are left out unless --include-compute.

    sassdecode --forms <corpus> --out forms.tsv
    python tools/shaders/shader_usage.py --keys pipeline_keys.bin --results <cache>/results.tsv --used-out used.txt
    python tools/shaders/instruction_forms.py --forms forms.tsv --used used.txt [--rare 3] [--out forms_report.tsv]
    python tools/shaders/instruction_forms.py --self-test

Hashes are matched on their first 16 hex digits (the shader cache's code hash; the corpus may list longer ones). Reads files only.
"""
import argparse
import collections
import os
import sys
import tempfile


def read_forms(path):
    """{(stage, form): {hash16: count}} and {hash16: stage}."""
    by_form = collections.defaultdict(dict)
    stage_of = {}
    with open(path, encoding='utf-8') as f:
        header = f.readline().rstrip('\r\n').split('\t')
        if header[:4] != ['hash', 'stage', 'form', 'count']:
            raise ValueError('%s is not sassdecode --forms output' % path)
        for line in f:
            c = line.rstrip('\r\n').split('\t')
            if len(c) < 4:
                continue
            h = c[0].strip().lower()[:16]
            stage_of[h] = c[1]
            by_form[(c[1], c[2])][h] = by_form[(c[1], c[2])].get(h, 0) + int(c[3])
    return by_form, stage_of


def read_used(path):
    with open(path, encoding='utf-8') as f:
        return {l.strip().lower()[:16] for l in f if l.strip()}


def analyse(by_form, stage_of, used, include_compute=False, rare=0):
    """(only_unused rows, rare rows, totals). Rows: (stage, form, shaders, occurrences, examples)."""
    only, thin = [], []
    for (stage, form), per in by_form.items():
        if stage == 'cs' and not include_compute:
            continue
        drawn = [h for h in per if h in used]
        if not drawn:
            ex = sorted(per, key=lambda h: -per[h])[:3]
            only.append((stage, form, len(per), sum(per.values()), ex))
        elif rare and len(drawn) < rare:
            thin.append((stage, form, len(drawn), sum(per[h] for h in drawn), sorted(drawn)[:3]))
    key = lambda r: (-r[2], r[0], r[1])
    only.sort(key=key)
    thin.sort(key=lambda r: (r[2], r[0], r[1]))
    shaders = {h for h, s in stage_of.items() if include_compute or s != 'cs'}
    never = {h for h in shaders if h not in used}
    affected = set()
    for stage, form, _, _, _ in only:
        affected.update(h for h in by_form[(stage, form)] if h in never)
    return only, thin, (len(shaders), len(shaders) - len(never), len(never), len(affected))


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--forms')
    ap.add_argument('--used')
    ap.add_argument('--rare', type=int, default=0, help='also list forms drawn shaders use in fewer than N shaders')
    ap.add_argument('--include-compute', action='store_true')
    ap.add_argument('--out', help='TSV of both lists')
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    if not a.forms or not a.used:
        ap.error('--forms and --used are needed')
    by_form, stage_of = read_forms(a.forms)
    used = read_used(a.used)
    only, thin, (n, drawn, never, affected) = analyse(by_form, stage_of, used, a.include_compute, a.rare)
    print('%d shaders in the corpus (%s), %d drawn, %d never drawn' % (n, 'compute included' if a.include_compute else 'compute left out',
                                                                      drawn, never))
    print('%d instruction forms appear only in never-drawn shaders; %d never-drawn shaders hold at least one of them' % (len(only), affected))
    print('%-5s %-40s %8s %10s  %s' % ('stage', 'form', 'shaders', 'count', 'examples'))
    for st, form, ns, occ, ex in only[:60]:
        print('%-5s %-40s %8d %10d  %s' % (st, form, ns, occ, ','.join(ex)))
    if len(only) > 60:
        print('... %d more (--out lists all)' % (len(only) - 60))
    if a.rare:
        print('\n%d forms drawn shaders use in fewer than %d shaders' % (len(thin), a.rare))
        for st, form, ns, occ, ex in thin[:40]:
            print('%-5s %-40s %8d %10d  %s' % (st, form, ns, occ, ','.join(ex)))
    if a.out:
        with open(a.out, 'w', newline='\n') as f:
            f.write('list\tstage\tform\tshaders\tcount\texamples\n')
            for name, rows in (('only_never_drawn', only), ('rare_in_drawn', thin)):
                for st, form, ns, occ, ex in rows:
                    f.write('%s\t%s\t%s\t%d\t%d\t%s\n' % (name, st, form, ns, occ, ','.join(ex)))
        print('wrote %s' % a.out)
    return 0


def self_test():
    with tempfile.TemporaryDirectory() as td:
        fp = os.path.join(td, 'forms.tsv')
        with open(fp, 'w', newline='\n') as f:
            f.write('hash\tstage\tform\tcount\n')
            rows = [('aaaaaaaaaaaaaaaa0000', 'ps', 'FADD', 5), ('aaaaaaaaaaaaaaaa0000', 'ps', 'HFMA2.MMA', 2),
                    ('bbbbbbbbbbbbbbbb', 'ps', 'FADD', 3), ('bbbbbbbbbbbbbbbb', 'ps', 'TEX.B.LL', 1),
                    ('cccccccccccccccc', 'ps', 'TEX.B.LL', 4), ('cccccccccccccccc', 'ps', 'FSETP.GE.AND', 1),
                    ('dddddddddddddddd', 'cs', 'ATOMG.ADD', 1)]
            for r in rows:
                f.write('%s\t%s\t%s\t%d\n' % r)
        up = os.path.join(td, 'used.txt')
        with open(up, 'w') as f:
            f.write('AAAAAAAAAAAAAAAA\n')            # drawn: a (upper case, 16 digits); b, c never; d compute
        by_form, stage_of = read_forms(fp)
        used = read_used(up)
        only, thin, tot = analyse(by_form, stage_of, used, rare=2)
        forms = {(r[0], r[1]): r for r in only}
        assert set(forms) == {('ps', 'TEX.B.LL'), ('ps', 'FSETP.GE.AND')}, forms
        assert forms[('ps', 'TEX.B.LL')][2] == 2 and forms[('ps', 'TEX.B.LL')][3] == 5
        assert only[0][1] == 'TEX.B.LL'                  # most shaders first
        assert tot == (3, 1, 2, 2), tot                  # compute left out; b and c both hold an unseen form
        assert {r[1] for r in thin} == {'FADD', 'HFMA2.MMA'}
        only_c, _, tot_c = analyse(by_form, stage_of, used, include_compute=True)
        assert ('cs', 'ATOMG.ADD') in {(r[0], r[1]) for r in only_c} and tot_c[0] == 4
    print('self-test passed')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
