# SPDX-License-Identifier: GPL-3.0-or-later
"""Reads a run record (runtime/include/nxrt/runlog.h): the JSON-lines file of one run.

Line 1 is the manifest (k = "manifest"), then events, then the exit summary (k = "end") when the process ended in a way that wrote one.
A line cut by a hard kill is skipped.
"""
import json
import os


class RunRecord:
    def __init__(self, path):
        self.path = path
        self.events = []
        self.manifest = None
        self.end = None
        self.gpu = None
        self.bad_lines = 0
        if not path or not os.path.exists(path):
            return
        with open(path, encoding='utf-8', errors='replace') as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    ev = json.loads(line)
                except ValueError:
                    self.bad_lines += 1
                    continue
                self.events.append(ev)
                k = ev.get('k')
                if k == 'manifest' and self.manifest is None:
                    self.manifest = ev
                elif k == 'end':
                    self.end = ev
                elif k == 'gpu' and self.gpu is None:
                    self.gpu = ev

    @property
    def present(self):
        return bool(self.events)

    def of(self, kind):
        return [e for e in self.events if e.get('k') == kind]

    def count(self, kind):
        return sum(1 for e in self.events if e.get('k') == kind)

    def scenes(self):
        """name -> the last scene_end event of that name"""
        out = {}
        for e in self.of('scene_end'):
            out[e.get('name', '')] = e
        return out

    def loads(self):
        return self.of('load')

    def first_frame_s(self):
        e = self.of('first_frame')
        return e[0].get('t') if e else None

    def driver(self):
        if self.gpu:
            return '%s %s' % (self.gpu.get('driver_name', ''), self.gpu.get('driver', ''))
        tel = self.of('tel_gpu')
        return tel[0].get('driver', '') if tel else ''

    def gauges(self):
        return (self.end or {}).get('gauges', {})

    def telemetry_summary(self):
        """min / mean / max of the telemetry fields over the run (None when there is no telemetry)"""
        tel = self.of('tel')
        if not tel:
            return None
        out = {}
        for key in ('cpu_other', 'cpu_other_cpus', 'cpu_mhz_max', 'gpu_mhz', 'gpu_c', 'gpu_w', 'gpu_use', 'ram_free_mb', 'vram_used_mb'):
            vals = [e[key] for e in tel if isinstance(e.get(key), (int, float))]
            if vals:
                out[key] = (min(vals), sum(vals) / len(vals), max(vals))
        throttles = sorted({e.get('gpu_throttle') for e in tel if e.get('gpu_throttle') not in (None, '0x0')})
        if throttles:
            out['gpu_throttle'] = throttles
        return out
