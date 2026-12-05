# SPDX-License-Identifier: GPL-3.0-or-later
"""An overnight queue: work/tests/queue/*.json, run in name order, each moved to done/ (or failed/) with its report's folder noted.

A job file is the command line of testrun.py as a list: {"args": ["run", "smoke"]} or {"args": ["ab", "--b", "NXRT_X=1", "--runs", "5"]}.
A file named STOP in the queue folder stops the queue after the job in progress (delete it to let the next queue run).
"""
import datetime
import glob
import json
import os

from .machine import WORK

QDIR = os.path.join(WORK, 'queue')


def add(args, name=''):
    os.makedirs(QDIR, exist_ok=True)
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    path = os.path.join(QDIR, '%s_%s.json' % (stamp, name or args[0]))
    n = 1
    while os.path.exists(path):
        n += 1
        path = os.path.join(QDIR, '%s_%s_%d.json' % (stamp, name or args[0], n))
    with open(path, 'w', encoding='utf-8') as f:
        json.dump({'args': list(args)}, f, indent=1)
    return path


def pending():
    return sorted(glob.glob(os.path.join(QDIR, '*.json')))


def stop_requested():
    return os.path.exists(os.path.join(QDIR, 'STOP'))


def finish(path, ok, note):
    sub = os.path.join(QDIR, 'done' if ok else 'failed')
    os.makedirs(sub, exist_ok=True)
    with open(path, encoding='utf-8') as f:
        job = json.load(f)
    job.update({'finished': datetime.datetime.now().astimezone().isoformat(timespec='seconds'), 'ok': ok, 'note': note})
    dst = os.path.join(sub, os.path.basename(path))
    with open(dst, 'w', encoding='utf-8') as f:
        json.dump(job, f, indent=1)
    os.remove(path)
    return dst


def run(handler):
    """Runs every pending job through handler(args) -> (ok, note), oldest first, until the queue is empty or STOP appears."""
    done = []
    while not stop_requested():
        jobs = pending()
        if not jobs:
            break
        path = jobs[0]
        try:
            with open(path, encoding='utf-8') as f:
                args = json.load(f)['args']
            ok, note = handler(args)
        except Exception as e:   # one broken job must not stop the night
            ok, note = False, 'the job failed to run: %r' % e
        done.append((os.path.basename(path), ok, note))
        finish(path, ok, note)
    return done
