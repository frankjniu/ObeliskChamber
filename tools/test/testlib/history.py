# SPDX-License-Identifier: GPL-3.0-or-later
"""work/tests/history.jsonl: one line per case run, so a run can be read against the last good run of the same case on the same PC.

What it flags: a case that passed last time and fails now; error lines not seen in the last good run; first frame, load time and scene
fps that moved more than a set share. These are notes for the report, not failures (the case's own budgets decide pass or fail).
"""
import json
import os

from .machine import WORK

PATH = os.path.join(WORK, 'history.jsonl')


def facts(rec):
    """The numbers of one run worth keeping for later comparison."""
    out = {'first_frame_s': rec.first_frame_s(), 'loads_s': round(sum(e.get('s', 0) for e in rec.loads()), 3) if rec.loads() else None,
           'hitches': rec.count('hitch'), 'errors': sorted({'%s: %s' % (e.get('tag'), e.get('msg', '')[:160]) for e in rec.of('log_error')}),
           'scenes': {n: {'fps': e.get('fps'), 'low1': e.get('low1')} for n, e in rec.scenes().items()},
           'driver': rec.driver(), 'build': (rec.manifest or {}).get('build', '')}
    end = rec.end or {}
    for k in ('peak_ws_mb', 'peak_commit_mb'):
        if k in end:
            out[k] = end[k]
    return out


def append(entry, path=PATH):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'a', encoding='utf-8') as f:
        f.write(json.dumps(entry, sort_keys=True) + '\n')


def load(path=PATH):
    out = []
    if os.path.exists(path):
        with open(path, encoding='utf-8') as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass
    return out


def last(entries, machine, suite, case, passed_only=True):
    for e in reversed(entries):
        if e.get('machine') == machine and e.get('suite') == suite and e.get('case') == case and (e.get('passed') or not passed_only):
            return e
    return None


def last_driver(entries, machine, suite):
    for e in reversed(entries):
        if e.get('machine') == machine and e.get('suite') == suite and e.get('facts', {}).get('driver'):
            return e['facts']['driver']
    return ''


def notes(now, before, pct=5.0):
    """Lines comparing this run's facts with the last good run's."""
    if not before:
        return ['no earlier good run of this case on this PC']
    a, b = before.get('facts', {}), now
    out = ['against the good run of %s (build %s)' % (before.get('time', '?'), a.get('build', '?'))]
    new_errs = [e for e in b.get('errors', []) if e not in set(a.get('errors', []))]
    if new_errs:
        out.append('%d error line(s) the last good run did not have; first: %s' % (len(new_errs), new_errs[0]))

    def moved(label, x, y, higher_is_better):
        if isinstance(x, (int, float)) and isinstance(y, (int, float)) and x:
            d = (y - x) / x * 100.0
            if abs(d) >= pct:
                good = (d > 0) == higher_is_better
                out.append('%s %.2f -> %.2f (%+.1f%%, %s)' % (label, x, y, d, 'better' if good else 'worse'))
    moved('first frame s', a.get('first_frame_s'), b.get('first_frame_s'), False)
    moved('all loads s', a.get('loads_s'), b.get('loads_s'), False)
    moved('peak working set MB', a.get('peak_ws_mb'), b.get('peak_ws_mb'), False)
    for sc, v in b.get('scenes', {}).items():
        moved('%s fps' % sc, a.get('scenes', {}).get(sc, {}).get('fps'), v.get('fps'), True)
    if a.get('driver') and b.get('driver') and a['driver'] != b['driver']:
        out.append('driver changed: %s -> %s' % (a['driver'], b['driver']))
    return out
