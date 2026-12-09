# SPDX-License-Identifier: GPL-3.0-or-later
"""The checks a case can ask for (its "expect" block, docs/TESTING.md). Each returns (ok, detail).

They read what one run left behind: its exit code, its run record (runrecord.py), its log, its screenshots' thumbnails, the crash and
freeze reports, and the change in its save folder. A check that cannot be made (no run record, no thumbnails) fails with the reason,
so a broken setup never reads as a pass.
"""
import fnmatch
import os
import re

from . import routelint, runfacts
import struct
import subprocess
import sys

KNOWN_ERRORS = os.path.join(os.path.dirname(__file__), '..', 'known_errors.txt')
SHOT_DIFF = os.path.join(os.path.dirname(__file__), '..', '..', 'perf', 'shot_diff.py')


def load_known(path=KNOWN_ERRORS):
    """Regexes of error and warning lines that are expected (one per line, '#' comments): not counted as new problems."""
    out = []
    if os.path.exists(path):
        with open(path, encoding='utf-8') as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith('#'):
                    out.append(re.compile(line))
    return out


def _known(msg, known):
    return any(r.search(msg) for r in known)


def read_thumb(path):
    """(w, h, rgb bytes) of a `<shot>.png.thumb` file ([gfx] screenshot_thumb), as tools/perf/shot_diff.py reads it"""
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 16 or data[:8] != b'NXTHUMB1':
        return None
    w, h = struct.unpack('<II', data[8:16])
    px = data[16:]
    return (w, h, px) if len(px) == w * h * 3 else None


def thumb_stats(t):
    """mean and spread of the brightness, and the share of magenta pixels (the colour of a missing texture)"""
    w, h, px = t
    n = w * h
    lum = [(px[i] * 3 + px[i + 1] * 6 + px[i + 2]) / 10 for i in range(0, n * 3, 3)]
    mean = sum(lum) / n
    var = sum((x - mean) ** 2 for x in lum) / n
    magenta = sum(1 for i in range(0, n * 3, 3) if px[i] > 200 and px[i + 1] < 60 and px[i + 2] > 200) / n
    return mean, var ** 0.5, magenta


class Context:
    """What the checks read: filled by the runner after a launch."""

    def __init__(self, result, record, case_dir, crash_text='', freeze_text='', save_diff=None, known=None, tt_result=None,
                 ref_dirs=None):
        self.result = result            # launch.run's dict
        self.rec = record               # runrecord.RunRecord
        self.case_dir = case_dir
        self.crash_text = crash_text
        self.freeze_text = freeze_text
        self.save_diff = save_diff or {'added': [], 'removed': [], 'changed': []}
        self.known = known if known is not None else load_known()
        self.tt = tt_result or {}
        self.ref_dirs = ref_dirs or []  # this case's saved reference screenshot runs on this PC (testrun.py --save-refs), oldest first
        self._log = None

    def log_text(self):
        if self._log is None:
            p = self.result.get('log', '')
            self._log = open(p, encoding='utf-8', errors='replace').read() if p and os.path.exists(p) else ''
        return self._log


def c_exit(ctx, want):
    code = ctx.result.get('exit')
    want = want if isinstance(want, list) else [want]
    return code in want, 'exit %s (want %s)' % ('timeout' if code is None else code, ' or '.join(map(str, want)))


def c_record(ctx, _):
    if not ctx.rec.present:
        return False, 'no run record at %s: the build has no run record, or the run ended before it started' % ctx.rec.path
    return True, '%d events, manifest %s, exit summary %s' % (len(ctx.rec.events), 'yes' if ctx.rec.manifest else 'no',
                                                             'yes' if ctx.rec.end else 'no')


def c_no_crash(ctx, _):
    code = ctx.result.get('exit')
    if code == 4 or (code is not None and code > 255) or ctx.crash_text:
        first = ctx.crash_text.splitlines()[0] if ctx.crash_text else 'exit %s' % code
        return False, 'crashed: ' + first
    return True, 'no crash'


def c_no_freeze(ctx, _):
    if ctx.result.get('exit') == 5 or ctx.rec.count('freeze') or ctx.freeze_text:
        return False, 'froze (see the freeze report)'
    return True, 'no freeze'


def c_max_new_log_errors(ctx, n):
    errs = [e for e in ctx.rec.of('log_error') if not _known('%s: %s' % (e.get('tag'), e.get('msg')), ctx.known)]
    total = (ctx.rec.end or {}).get('log_errors')
    detail = '%d error line(s) not in known_errors.txt' % len(errs)
    if errs:
        detail += '; first: %s: %s' % (errs[0].get('tag'), errs[0].get('msg', '')[:200])
    if total is not None:
        detail += ' (%s error lines in all)' % total
    return len(errs) <= n, detail


def c_log_contains(ctx, texts):
    log = ctx.log_text()
    missing = [t for t in texts if t not in log]
    return not missing, 'missing in the log: %s' % missing if missing else 'all %d line(s) found' % len(texts)


def c_log_lacks(ctx, texts):
    log = ctx.log_text()
    found = [t for t in texts if t in log]
    return not found, 'found in the log: %s' % found if found else 'none of %d line(s) found' % len(texts)


def c_events_min(ctx, want):
    bad = ['%s %d < %d' % (k, ctx.rec.count(k), v) for k, v in want.items() if ctx.rec.count(k) < v]
    return not bad, '; '.join(bad) if bad else ', '.join('%s %d' % (k, ctx.rec.count(k)) for k in want)


def c_events_max(ctx, want):
    bad = ['%s %d > %d' % (k, ctx.rec.count(k), v) for k, v in want.items() if ctx.rec.count(k) > v]
    return not bad, '; '.join(bad) if bad else ', '.join('%s %d' % (k, ctx.rec.count(k)) for k in want)


def c_scenes(ctx, names):
    have = ctx.rec.scenes()
    missing = [n for n in names if n not in have]
    if missing:
        return False, 'no measurement for scene(s) %s: the route went elsewhere or ended early' % missing
    return True, ', '.join('%s %.1f fps' % (n, have[n].get('fps', 0)) for n in names)


def c_budgets(ctx, b):
    bad, good = [], []
    rec = ctx.rec

    def judge(name, have, limit, higher_is_bad=True):
        if have is None:
            bad.append('%s: not measured' % name)
        elif (have > limit) if higher_is_bad else (have < limit):
            bad.append('%s %.1f (limit %s)' % (name, have, limit))
        else:
            good.append('%s %.1f' % (name, have))
    if 'first_frame_s' in b:
        judge('first frame s', rec.first_frame_s(), b['first_frame_s'])
    if 'load_s_max' in b:
        loads = [e.get('s', 0) for e in rec.loads()]
        judge('longest load s', max(loads) if loads else None, b['load_s_max'])
    for scene, fps in b.get('scene_min_fps', {}).items():
        judge('%s fps' % scene, rec.scenes().get(scene, {}).get('fps'), fps, higher_is_bad=False)
    for scene, ms in b.get('scene_max_worst_ms', {}).items():
        judge('%s worst ms' % scene, rec.scenes().get(scene, {}).get('worst_ms'), ms)
    if 'hitch_lines_max' in b:
        judge('hitch lines', float(rec.count('hitch')), b['hitch_lines_max'])
    end = rec.end or {}
    if 'peak_ws_mb' in b:
        judge('peak working set MB', end.get('peak_ws_mb'), b['peak_ws_mb'])
    if 'peak_commit_mb' in b:
        judge('peak commit MB', end.get('peak_commit_mb'), b['peak_commit_mb'])
    if 'validation_errors' in b:
        v = rec.gauges().get('vk.validation_errors')
        judge('Vulkan validation errors', None if v is None else float(v), b['validation_errors'])
    return not bad, '; '.join(bad + good)


def c_shots_not_blank(ctx, _):
    folder = ctx.result.get('shots', '')
    thumbs = sorted(f for f in os.listdir(folder) if f.endswith('.thumb')) if os.path.isdir(folder) else []
    if not thumbs:
        return False, 'no screenshot thumbnails in %s' % folder
    bad = []
    for t in thumbs:
        th = read_thumb(os.path.join(folder, t))
        if not th:
            bad.append('%s unreadable' % t)
            continue
        mean, spread, magenta = thumb_stats(th)
        if spread < 3:
            bad.append('%s is one flat colour (brightness %.0f)' % (t[:-10], mean))
        elif magenta > 0.05:
            bad.append('%s is %.0f%% magenta (missing textures)' % (t[:-10], magenta * 100))
    return not bad, '; '.join(bad) if bad else '%d screenshot(s) look like pictures' % len(thumbs)


def c_crash_report_contains(ctx, texts):
    if not ctx.crash_text:
        return False, 'no crash report'
    missing = [t for t in texts if t not in ctx.crash_text]
    return not missing, 'missing in the crash report: %s' % missing if missing else 'crash report has %s' % texts


def c_end_reason(ctx, want):
    end = ctx.rec.end
    if not end:
        return False, 'no exit summary in the run record'
    want = want if isinstance(want, list) else [want]
    return end.get('reason') in want, 'ended: %s (want %s)' % (end.get('reason'), ' or '.join(want))


def _match(paths, pattern):
    return [p for p in paths if fnmatch.fnmatch(p, pattern)]


def c_save_changes(ctx, want):
    """{"added": [globs that must match an added file], "changed": [...], "unchanged": [globs no changed/removed file may match],
    "removed": [...], "none": true (nothing changed at all), "no_removed": true (no file removed)}"""
    d = ctx.save_diff
    bad = []
    if want.get('none') and (d['added'] or d['removed'] or d['changed']):
        bad.append('the save folder changed: %s' % {k: v[:5] for k, v in d.items() if v})
    if want.get('no_removed') and d['removed']:
        bad.append('file(s) removed: %s' % d['removed'][:5])
    for kind in ('added', 'changed', 'removed'):
        for g in want.get(kind, []):
            if not _match(d[kind], g):
                bad.append('nothing %s matches %s' % (kind, g))
    for g in want.get('unchanged', []):
        hit = _match(d['changed'] + d['removed'], g)
        if hit:
            bad.append('%s changed: %s' % (g, hit[:5]))
    summary = 'added %d, changed %d, removed %d' % (len(d['added']), len(d['changed']), len(d['removed']))
    return not bad, '; '.join(bad + [summary])


def c_tt_verdict(ctx, want):
    v = ctx.tt.get('verdict')
    want = want if isinstance(want, list) else [want]
    msg = ctx.tt.get('message', '')
    return v in want, 'script verdict %s (want %s)%s' % (v, ' or '.join(want), (': ' + msg[:200]) if msg and v not in want else '')


def c_route_complete(ctx, _):
    """The route ran to its end: the script wrote its result, ended with a pass at its last step or an @pass, and took every
    screenshot it asked for. A window closed by hand, a game that quit or was killed, or a route stuck at a step fails here, whatever
    the exit code says. On a wall-clock timeout the detail says whether frames still came (a route stuck at a step: a press that
    landed early, a menu that wasn't there) rather than a hang (the freeze watchdog ends a hang with exit 5)."""
    tt = ctx.tt
    if not tt:
        return False, ('no script result (tt\\result.json): the game ended before the script did (window closed, quit or killed, '
                       'exit %s)' % ctx.result.get('exit'))
    total, done = tt.get('steps_total'), tt.get('steps_done')
    where = 'step %s of %s' % (done, total)
    if tt.get('fail_line', -1) not in (-1, 0, None):
        where += ', script line %s' % tt['fail_line']
    v, msg = tt.get('verdict'), tt.get('message', '')
    if v == 'timeout':
        frames, wall = tt.get('frames') or 0, tt.get('wall_s') or 0
        rate = frames / wall if wall else 0
        kind = ('the game was still drawing frames (about %.0f a second over the run), so the route got stuck there: not a hang' % rate
                if frames and rate >= 5 else 'few or no frames came, so it may be a hang the watchdog did not catch')
        return False, 'wall-clock timeout at %s after %s frames in %.0f s: %s' % (where, frames, wall, kind)
    if v != 'pass':
        return False, 'the script ended %s at %s: %s' % (v, where, msg[:200] or '(no message)')
    if not (msg == 'script finished' or msg.startswith('@pass')):
        return False, 'the script passed without finishing (%s) at %s' % (msg[:200], where)
    missing = list(tt.get('missing_shots') or [])
    folder = ctx.result.get('shots', '')
    for name in tt.get('shots') or []:
        if folder and not os.path.exists(os.path.join(folder, name)):
            missing.append(name)
    if missing:
        return False, 'route finished (%s) but %d screenshot(s) were not written: %s' % (where, len(missing), missing[:5])
    return True, 'route finished: %s, %d screenshot(s)' % (msg[:80], len(tt.get('shots') or []))


def c_route_waits_for_load(ctx, _):
    """The route waits for its area with @loaded before it moves, and doesn't time moves from the launch after that (routelint.py):
    otherwise a slow first boot (cold files after a build) loses the walk while the route still passes."""
    path = ctx.tt.get('script') or ctx.result.get('route', '')
    if not path or not os.path.exists(path):
        return False, 'the route file is not known or not found (%s): cannot check its timing' % (path or 'none')
    issues = routelint.lint_file(path)
    if not issues:
        return True, 'moves wait for the load (@loaded), nothing timed from the launch after it'
    return False, '; '.join('line %d %s' % (n, why) for n, why in issues[:3])


def _thumb_names(folder):
    if not folder or not os.path.isdir(folder):
        return set()
    return {f[:-len('.png.thumb')] for f in os.listdir(folder) if f.endswith('.png.thumb')}


def c_shots_match_ref(ctx, _):
    """This run's screenshots against this PC's saved reference runs of the case, with tools/perf/shot_diff.py: a shot differs when
    it is further from the reference than twice the reference runs' own run-to-run noise (and over 1.0 of 255). Needs two reference
    runs for the noise; with none saved yet it passes and says so. The references are game pictures: they live in work\\tests\\refs
    on the PC, never in the repository."""
    refs = [d for d in ctx.ref_dirs if _thumb_names(d)]
    if not refs and not ctx.tt.get('shots') and not _thumb_names(ctx.result.get('shots', '')):
        return True, 'the run took no screenshots: nothing to compare'
    if not refs:
        return True, 'no reference screenshots for this case on this PC yet (save some with run --save-refs): not compared'
    if len(refs) < 2:
        return False, 'one reference run only (%s): save a second with run --save-refs, the noise needs two' % refs[0]
    folder = ctx.result.get('shots', '')
    have = _thumb_names(folder)
    want = _thumb_names(refs[-1]) & _thumb_names(refs[-2])
    missing = sorted(want - have)
    out = os.path.join(ctx.case_dir, 'ref_diffs')
    cmd = [sys.executable, '-I', SHOT_DIFF, '--a', refs[-1], refs[-2], '--b', folder, '--names', 'ref', 'run', '--out', out]
    try:
        text = subprocess.run(cmd, capture_output=True, text=True, timeout=600).stdout
    except (OSError, subprocess.SubprocessError) as e:
        return False, 'shot_diff.py did not run: %r' % e
    with open(os.path.join(ctx.case_dir, 'ref_diff.txt'), 'w', encoding='utf-8') as f:
        f.write(text)
    # one row per shot both have, ending with its verdict; anything but "same within noise" fails (DIFFERS, sizes differ, and
    # "no noise run" when the two references can't be compared with each other: other sizes, a broken thumbnail)
    lines = text.splitlines()
    common = sorted(want & have)
    other = {}
    for name in common:
        row = next((ln.rstrip() for ln in lines if ln.startswith(name + ' ')), '')
        verdict = next((v for v in ('same within noise', 'DIFFERS', 'sizes differ', 'no noise run') if row.endswith(v)), 'not compared')
        if verdict != 'same within noise':
            other.setdefault(verdict, []).append(name)
    bad = []
    if other.get('DIFFERS'):
        bad.append('%d shot(s) differ from the reference beyond its noise: %s (side by side in %s)' % (
            len(other['DIFFERS']), other['DIFFERS'][:5], out))
    if other.get('sizes differ'):
        bad.append('size differs from the reference: %s' % other['sizes differ'][:5])
    if other.get('no noise run'):
        bad.append('the two reference runs can\'t be compared with each other (other sizes or a broken thumbnail), so there is no '
                   'noise figure: save new references: %s' % other['no noise run'][:5])
    if other.get('not compared'):
        bad.append('shot_diff.py gave no verdict for %s (ref_diff.txt)' % other['not compared'][:5])
    if missing:
        bad.append('missing against the reference: %s' % missing[:5])
    compared = len(common)
    if not compared:
        bad.append('no screenshot in common with the reference')
    return not bad, '; '.join(bad) if bad else '%d shot(s) match the reference within its noise (ref_diff.txt)' % compared


def c_reached_play(ctx, want):
    """The run got into play, not only the title or a loading screen: some telemetry sample with `want` draws in a frame (true: the
    default, runfacts.PLAY_DRAWS). A record without the draws figure (an older build) fails: it can't show it."""
    if want is None or want is False:
        return True, 'not checked'
    n = runfacts.PLAY_DRAWS if want is True else int(want)
    ok, detail = runfacts.reached_play(ctx.rec, n)
    return bool(ok), detail


def c_not_vsync_held(ctx, _):
    """No vsync cap on the frame rate (the play settings' vsync wins over the ini): for timing cases meant to run uncapped."""
    why = runfacts.vsync_held(ctx.log_text(), ctx.rec)
    return not why, why or 'no vsync cap warning in the log'


CHECKS = {
    'exit': c_exit,
    'record': c_record,
    'no_crash': c_no_crash,
    'no_freeze': c_no_freeze,
    'max_new_log_errors': c_max_new_log_errors,
    'log_contains': c_log_contains,
    'log_lacks': c_log_lacks,
    'events_min': c_events_min,
    'events_max': c_events_max,
    'scenes': c_scenes,
    'budgets': c_budgets,
    'shots_not_blank': c_shots_not_blank,
    'crash_report_contains': c_crash_report_contains,
    'end_reason': c_end_reason,
    'save_changes': c_save_changes,
    'tt_verdict': c_tt_verdict,
    'route_complete': c_route_complete,
    'route_waits_for_load': c_route_waits_for_load,
    'shots_match_ref': c_shots_match_ref,
    'reached_play': c_reached_play,
    'not_vsync_held': c_not_vsync_held,
}


def run_all(ctx, expect):
    """[(name, ok, detail)] for every check in `expect`, in its order; the run record check always comes first."""
    out = []
    order = ['record'] + [k for k in expect if k != 'record']
    for name in order:
        if name == 'record' and expect.get('record') is False:
            continue
        fn = CHECKS.get(name)
        if not fn:
            out.append((name, False, 'unknown check (tools/test/testlib/checks.py)'))
            continue
        try:
            ok, detail = fn(ctx, expect.get(name, True))
        except Exception as e:   # a broken check must show as a failure, not stop the suite
            ok, detail = False, 'the check itself failed: %r' % e
        out.append((name, bool(ok), detail))
    return out
