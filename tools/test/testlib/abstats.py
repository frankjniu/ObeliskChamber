# SPDX-License-Identifier: GPL-3.0-or-later
"""A against B from run records: per-scene medians and ranges, the merge rule's verdict (CLAUDE.md section 1), and early stopping.

Each side is a list of runrecord.RunRecord, one per run that passed. A metric is "apart" when the two sides' ranges (min..max) do not
overlap, which is the bar the merge rule uses; overlapping ranges are noise however far the medians are.
"""
import statistics

# metric: (label, higher is better)
SCENE_METRICS = [
    ('fps', 'mean fps', True),
    ('low1', '1% low fps', True),
    ('worst_ms', 'worst frame ms', False),
    ('replay_ms', 'render thread replay ms', False),
    ('over50', 'frames over 50 ms', False),
]


def _side_values(records, get):
    out = []
    for r in records:
        v = get(r)
        if isinstance(v, (int, float)):
            out.append(float(v))
    return out


def compare_values(a, b, higher_is_better):
    """{'a': (median, lo, hi, n), 'b': ..., 'delta_pct', 'apart', 'direction': 'better'|'worse'|'same'} for B against A"""
    if not a or not b:
        return None
    ma, mb = statistics.median(a), statistics.median(b)
    delta = (mb - ma) / ma * 100.0 if ma else 0.0
    apart = max(a) < min(b) or max(b) < min(a)
    if mb == ma:
        direction = 'same'
    else:
        direction = 'better' if (mb > ma) == higher_is_better else 'worse'
    return {'a': (ma, min(a), max(a), len(a)), 'b': (mb, min(b), max(b), len(b)), 'delta_pct': delta, 'apart': apart,
            'direction': direction}


def compare(recs_a, recs_b):
    """[{'scene', 'metric', 'label', ...compare_values}] for every scene both sides measured, then whole-run rows (loads, hitches)."""
    rows = []
    scenes = []
    for r in recs_a + recs_b:
        for name in r.scenes():
            if name not in scenes:
                scenes.append(name)
    for sc in scenes:
        for key, label, hib in SCENE_METRICS:
            c = compare_values(_side_values(recs_a, lambda r: r.scenes().get(sc, {}).get(key)),
                               _side_values(recs_b, lambda r: r.scenes().get(sc, {}).get(key)), hib)
            if c:
                c.update({'scene': sc, 'metric': key, 'label': label})
                rows.append(c)
    whole = [
        ('loads_s', 'all loads s', False, lambda r: sum(e.get('s', 0) for e in r.loads()) if r.loads() else None),
        ('first_frame_s', 'first frame s', False, lambda r: r.first_frame_s()),
        ('hitches', 'hitch lines', False, lambda r: r.count('hitch') if r.present else None),
        ('peak_ws_mb', 'peak working set MB', False, lambda r: (r.end or {}).get('peak_ws_mb')),
    ]
    for key, label, hib, get in whole:
        c = compare_values(_side_values(recs_a, get), _side_values(recs_b, get), hib)
        if c:
            c.update({'scene': '(run)', 'metric': key, 'label': label})
            rows.append(c)
    return rows


def verdict(rows, shots_differ=None):
    """The merge rule's reading of one batch: (word, reasons).

    "worse": some metric is worse with the ranges apart (never worse beyond noise fails); "gain": nothing worse beyond noise and a
    scene's mean fps or 1% low is better with the ranges apart; "leans": every scene's mean fps median is at least A's (a second batch
    or machine must lean the same way before it counts); "noise": none of these. Pictures that differ make it "not exact" whatever the
    numbers say, unless the change is meant to look different (the PR has to say so)."""
    reasons = []
    if shots_differ:
        reasons.append('pictures differ beyond run-to-run noise: %s' % ', '.join(shots_differ[:5]))
    worse = [r for r in rows if r['apart'] and r['direction'] == 'worse']
    gains = [r for r in rows if r['apart'] and r['direction'] == 'better' and r['metric'] in ('fps', 'low1')]
    fps = [r for r in rows if r['metric'] == 'fps']
    if worse:
        reasons += ['%s %s worse: %+.1f%% (ranges apart)' % (r['scene'], r['label'], r['delta_pct']) for r in worse]
        word = 'worse'
    elif gains:
        reasons += ['%s %s %+.1f%% (ranges apart)' % (r['scene'], r['label'], r['delta_pct']) for r in gains]
        word = 'gain'
    elif fps and all(r['direction'] in ('better', 'same') for r in fps) and any(r['direction'] == 'better' for r in fps):
        reasons.append('every scene leans B (mean fps), ranges overlap: needs a second batch or machine leaning the same way, '
                       'and a measured benefit besides fps')
        word = 'leans'
    else:
        word = 'noise'
        reasons.append('no metric apart')
    if shots_differ:
        word = 'not exact' if word != 'worse' else word
    if len(reasons) > 8:
        reasons = reasons[:8] + ['and %d more (the table below)' % (len(reasons) - 8)]
    return word, reasons


def should_stop(rows, pairs, min_pairs=3, stop_on_gain=False):
    """(stop, why) after `pairs` A/B pairs: stop early on a clear loss (it cannot merge; more runs only cost time), and, when asked,
    on a clear gain. Never before min_pairs (2 runs a side are too few for ranges to mean much)."""
    if pairs < min_pairs:
        return False, ''
    word, reasons = verdict(rows)
    if word == 'worse':
        return True, 'clearly worse after %d pairs: %s' % (pairs, reasons[0])
    if stop_on_gain and word == 'gain':
        return True, 'clear gain after %d pairs: %s' % (pairs, reasons[0])
    return False, ''


def markdown(rows, names=('A', 'B')):
    out = ['| scene | metric | %s median (range) | %s median (range) | B vs A | |' % names, '|---|---|---|---|---|---|']
    for r in rows:
        a, b = r['a'], r['b']
        mark = ('**apart, %s**' % r['direction']) if r['apart'] else 'overlap'
        out.append('| %s | %s | %.2f (%.2f-%.2f, n=%d) | %.2f (%.2f-%.2f, n=%d) | %+.1f%% | %s |' % (
            r['scene'], r['label'], a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], r['delta_pct'], mark))
    return '\n'.join(out)
