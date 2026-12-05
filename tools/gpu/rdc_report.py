# SPDX-License-Identifier: GPL-3.0-or-later
"""Turns a RenderDoc capture (.rdc, from [gfx] renderdoc) into a pass-by-pass report: what the frame does and where its GPU time goes.

Runs on the PC that has RenderDoc, through RenderDoc's own Python API (renderdoc.org/docs/python_api). Two ways:

  1. Inside RenderDoc's UI (always works, it carries the matching Python):
         qrenderdoc.exe --python tools\\gpu\\rdc_report.py
     with the capture and the output folder in environment variables, since the UI passes no arguments to the script:
         set RDC_REPORT_CAPTURE=C:\\...\\work\\captures\\crowd_frame1234.rdc
         set RDC_REPORT_OUT=C:\\...\\work\\captures\\crowd_frame1234.report     (optional; this is the default)
     The UI stays open when the script ends; close it.
  2. A plain Python whose version matches RenderDoc's `pymodules\\renderdoc.pyd`, when the install has one:
         python tools\\gpu\\rdc_report.py --renderdoc "C:\\Program Files\\RenderDoc" capture.rdc [--out DIR] [--no-timing]

Writes into the output folder (default: next to the capture, <capture>.report):
  - report.md: the frame's totals (draws, dispatches, copies, clears and their GPU time), then each pass in frame order with its target,
    its work and its GPU time, then the heaviest passes, fragment shaders and compute shaders;
  - actions.csv: one row per action (event id, kind, name, marker path, pass, element count, targets, GPU microseconds);
  - summary.json: the same totals and per-pass rows, for scripts.
Passes and shaders are named by the runtime's debug labels: run the capture with [nvn] pass_labels = 2 (pNNN WxH cN:format dFormat per
pass, `fs <hash>` per run of draws with one fragment shader, `cs <hash>` per dispatch). Without labels, actions are grouped by the game's
own debug groups.

GPU times come from RenderDoc's EventGPUDuration counter: each action is timed on its own during replay, on this PC, so the numbers
show where the work is, not the frame time in play (no overlap between actions, no async work). Use --no-timing to skip them (faster).
Captures and reports hold game data (shader hashes are fine; textures, buffers and shaders are not): keep them under work\\, never in the
repository.
"""
import argparse
import csv
import json
import os
import re
import sys

PASS_RE = re.compile(r'^p(\d{3,}) ')
FS_RE = re.compile(r'^fs ([0-9a-f]{8})')
CS_RE = re.compile(r'^cs ([0-9a-f]{8})')


def load_renderdoc(install_dir):
    if install_dir:
        for sub in ('pymodules', ''):
            p = os.path.join(install_dir, sub)
            if os.path.isdir(p) and p not in sys.path:
                sys.path.insert(0, p)
        if hasattr(os, 'add_dll_directory') and os.path.isdir(install_dir):
            os.add_dll_directory(install_dir)
    import renderdoc  # noqa: E402  (RenderDoc's module: inside qrenderdoc it is already importable)
    return renderdoc


def flag(rd, name):
    return getattr(rd.ActionFlags, name, 0)


def action_name(a, sf):
    try:
        return a.GetName(sf)          # RenderDoc 1.22 and newer
    except AttributeError:
        return getattr(a, 'name', '')


def kind_of(rd, f):
    if f & flag(rd, 'Drawcall') or f & flag(rd, 'MeshDispatch'):
        return 'draw'
    if f & flag(rd, 'Dispatch'):
        return 'dispatch'
    if f & flag(rd, 'Copy'):
        return 'copy'
    if f & flag(rd, 'Clear'):
        return 'clear'
    if f & flag(rd, 'Resolve'):
        return 'resolve'
    if f & flag(rd, 'Present'):
        return 'present'
    return 'other'


IN_UI = 'pyrenderdoc' in globals()   # run by qrenderdoc --python: the replay system is already up


def succeeded(rd, res):
    ok = rd.ResultCode.Succeeded if hasattr(rd, 'ResultCode') else rd.ReplayStatus.Succeeded   # ResultCode from RenderDoc 1.32
    return res == ok or getattr(res, 'code', None) == ok


def open_capture(rd, path):
    if not IN_UI:
        rd.InitialiseReplay(rd.GlobalEnvironment(), [])
    cap = rd.OpenCaptureFile()
    res = cap.OpenFile(path, '', None)
    if not succeeded(rd, res):
        raise RuntimeError('could not open %s: %s' % (path, res))
    sup = cap.LocalReplaySupport()
    if (sup != rd.ReplaySupport.Supported) if hasattr(rd, 'ReplaySupport') else not sup:
        raise RuntimeError('this PC cannot replay %s (the capture needs its GPU vendor or extensions)' % path)
    res, controller = cap.OpenCapture(rd.ReplayOptions(), None)
    if controller is None:
        raise RuntimeError('replay failed for %s: %s' % (path, res))
    return cap, controller


def gpu_times(rd, controller):
    """event id -> seconds, from EventGPUDuration; {} when the driver offers no counter."""
    try:
        if rd.GPUCounter.EventGPUDuration not in controller.EnumerateCounters():
            return {}
        out = {}
        for r in controller.FetchCounters([rd.GPUCounter.EventGPUDuration]):
            out[r.eventId] = r.value.d
        return out
    except Exception as e:  # a driver without timer queries in replay
        print('rdc_report: no GPU times (%s)' % e)
        return {}


def walk(rd, controller, times):
    sf = controller.GetStructuredFile()
    tex = {}
    for t in controller.GetTextures():
        try:
            fmt = t.format.Name()
        except Exception:
            fmt = str(t.format)
        tex[t.resourceId] = '%dx%d %s' % (t.width, t.height, fmt)
    rows = []

    null = rd.ResourceId.Null() if hasattr(rd, 'ResourceId') else None

    def target_of(a):
        outs = [tex.get(o, '') for o in getattr(a, 'outputs', []) if o != null]
        d = getattr(a, 'depthOut', None)
        depth = tex.get(d, '') if d is not None and d != null else ''
        return ' + '.join([x for x in outs if x]), depth

    def visit(a, path):
        name = action_name(a, sf)
        f = a.flags
        if a.children:
            here = path + [name] if (f & flag(rd, 'PushMarker') or not (f & (flag(rd, 'Drawcall') | flag(rd, 'Dispatch')))) else path
            for c in a.children:
                visit(c, here)
            return
        k = kind_of(rd, f)
        if f & flag(rd, 'PopMarker') or (f & flag(rd, 'SetMarker') and k == 'other'):
            return
        pass_name = next((m for m in reversed(path) if PASS_RE.match(m)), '')
        fs = next((FS_RE.match(m).group(1) for m in reversed(path) if FS_RE.match(m)), '')
        cs = next((CS_RE.match(m).group(1) for m in reversed(path) if CS_RE.match(m)), '')
        if k == 'draw':
            elems = int(a.numIndices) * max(1, int(a.numInstances))
        elif k == 'dispatch':
            d = a.dispatchDimension
            elems = int(d[0]) * int(d[1]) * int(d[2])
        else:
            elems = 0
        color, depth = target_of(a)
        rows.append({
            'eid': int(a.eventId), 'kind': k, 'name': name, 'markers': ' / '.join(path), 'pass': pass_name or (path[-1] if path else ''),
            'fs': fs, 'cs': cs, 'elements': elems, 'color': color, 'depth': depth,
            'gpu_us': round(times[a.eventId] * 1e6, 2) if a.eventId in times else '',
        })

    for a in controller.GetRootActions():
        visit(a, [])
    return rows


def summarise(rows):
    kinds = ['draw', 'dispatch', 'copy', 'clear', 'resolve']
    total = {k: {'n': 0, 'us': 0.0} for k in kinds + ['other', 'present']}
    passes, order, fs, cs = {}, [], {}, {}
    for r in rows:
        us = r['gpu_us'] if r['gpu_us'] != '' else 0.0
        total[r['kind']]['n'] += 1
        total[r['kind']]['us'] += us
        p = passes.get(r['pass'])
        if p is None:
            p = passes[r['pass']] = {'pass': r['pass'], 'first_eid': r['eid'], 'us': 0.0, 'color': r['color'], 'depth': r['depth'],
                                     **{k: 0 for k in kinds}}
            order.append(r['pass'])
        if r['kind'] in kinds:
            p[r['kind']] += 1
        p['us'] += us
        if not p['color'] and r['color']:
            p['color'] = r['color']
        if not p['depth'] and r['depth']:
            p['depth'] = r['depth']
        for key, bucket in (('fs', fs), ('cs', cs)):
            if r[key]:
                b = bucket.setdefault(r[key], {'hash': r[key], 'n': 0, 'us': 0.0, 'passes': set()})
                b['n'] += 1
                b['us'] += us
                b['passes'].add(r['pass'])
    for bucket in (fs, cs):
        for b in bucket.values():
            b['passes'] = len(b['passes'])
    return total, [passes[k] for k in order], fs, cs


def write_report(out, capture, rows, timed):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'actions.csv'), 'w', newline='', encoding='utf-8') as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()) if rows else ['eid'])
        w.writeheader()
        w.writerows(rows)
    total, passes, fs, cs = summarise(rows)
    with open(os.path.join(out, 'summary.json'), 'w', encoding='utf-8') as f:
        json.dump({'capture': os.path.basename(capture), 'timed': timed, 'total': total, 'passes': passes,
                   'fs': sorted(fs.values(), key=lambda b: -b['us']), 'cs': sorted(cs.values(), key=lambda b: -b['us'])}, f, indent=1)
    ms = lambda us: '%.3f' % (us / 1000.0) if timed else '-'  # noqa: E731
    L = ['# GPU capture report: %s' % os.path.basename(capture), '']
    L.append('GPU times: ' + ('EventGPUDuration, each action timed alone in replay on this PC (where the work is, not play frame time).'
                             if timed else 'not measured (--no-timing, or the driver offered no counter).'))
    L += ['', '## Totals', '', '| Kind | Count | GPU ms |', '|---|---|---|']
    all_us = sum(t['us'] for t in total.values())
    for k, t in total.items():
        if t['n']:
            L.append('| %s | %d | %s |' % (k, t['n'], ms(t['us'])))
    L.append('| all | %d | %s |' % (sum(t['n'] for t in total.values()), ms(all_us)))
    L += ['', '## Passes in frame order', '', '| # | Pass | First event | Draws | Dispatches | Copies | Clears | Colour | Depth | GPU ms |',
          '|---|---|---|---|---|---|---|---|---|---|']
    for i, p in enumerate(passes):
        L.append('| %d | %s | %d | %d | %d | %d | %d | %s | %s | %s |' % (i, p['pass'] or '(no group)', p['first_eid'], p['draw'], p['dispatch'],
                                                                     p['copy'], p['clear'], p['color'], p['depth'], ms(p['us'])))
    if timed:
        L += ['', '## Heaviest passes', '', '| Pass | GPU ms | Share |', '|---|---|---|']
        for p in sorted(passes, key=lambda p: -p['us'])[:15]:
            L.append('| %s | %s | %.1f%% |' % (p['pass'] or '(no group)', ms(p['us']), 100.0 * p['us'] / all_us if all_us else 0.0))
    for title, bucket in (('Fragment shaders (fs labels)', fs), ('Compute shaders (cs labels)', cs)):
        if bucket:
            L += ['', '## ' + title, '', '| Hash | Actions | Passes | GPU ms |', '|---|---|---|---|']
            for b in sorted(bucket.values(), key=lambda b: (-b['us'], -b['n']))[:20]:
                L.append('| %s | %d | %d | %s |' % (b['hash'], b['n'], b['passes'], ms(b['us'])))
    if not fs and not cs and not any(PASS_RE.match(p['pass']) for p in passes):
        L += ['', 'No runtime pass labels found: take the capture with `[nvn] pass_labels = 2` to get passes and shaders by name.']
    with open(os.path.join(out, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(L) + '\n')
    return os.path.join(out, 'report.md')


def main(argv):
    ap = argparse.ArgumentParser(prog='rdc_report', description=__doc__.split('\n')[0])
    ap.add_argument('capture', nargs='?', default=os.environ.get('RDC_REPORT_CAPTURE', ''))
    ap.add_argument('--out', default=os.environ.get('RDC_REPORT_OUT', ''))
    ap.add_argument('--renderdoc', default=os.environ.get('RDC_REPORT_RENDERDOC', ''), help='RenderDoc install folder (plain Python only)')
    ap.add_argument('--no-timing', action='store_true', default=os.environ.get('RDC_REPORT_NO_TIMING', '') == '1')
    a = ap.parse_args(argv)
    if not a.capture:
        raise RuntimeError('no capture: give its path, or set RDC_REPORT_CAPTURE')
    rd = load_renderdoc(a.renderdoc)
    cap, controller = open_capture(rd, a.capture)
    try:
        times = {} if a.no_timing else gpu_times(rd, controller)
        rows = walk(rd, controller, times)
    finally:
        controller.Shutdown()
        cap.Shutdown()
        if not IN_UI:
            rd.ShutdownReplay()
    out = a.out or os.path.splitext(a.capture)[0] + '.report'
    path = write_report(out, a.capture, rows, bool(times))
    print('rdc_report: %d actions, report in %s' % (len(rows), path))


if __name__ == '__main__' or IN_UI:
    # inside qrenderdoc, sys.argv holds the UI's own arguments: take everything from the environment then
    main([] if IN_UI else sys.argv[1:])
