# SPDX-License-Identifier: GPL-3.0-or-later
"""The PC's own settings for test runs: work/tests/machine.json (not in the repo; tools/test/machine.example.json shows the keys).

Everything that differs between the desktop and the laptop lives here: where the game is, which ini to start from, where the test saves
are. Game data (saves, the run folder) never goes into the repository; this file only points at it.
"""
import json
import os

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
WORK = os.path.join(REPO, 'work', 'tests')

DEFAULTS = {
    'name': '',                       # "desktop" / "laptop": shown in reports and history
    'exe': os.path.join(REPO, 'game-build', 'fefw', 'build', 'release', 'ObeliskChamber.exe'),
    'run_dir': '',                    # the game's working folder (caches, mods); default: the base ini's folder
    'base_ini': r'C:\ObeliskChamber-run\ObeliskChamber.ini',
    'saves': os.path.join(WORK, 'saves', 'test_build'),   # a whole [fs] save_dir: account\<title>.meta and the slot folders
    'out_root': '',                   # where runs\ and ab\ output folders go (default work\tests); a drive with room for screenshots
    'routes': [],                     # more folders searched for a case's route (.tt), after tools/test/routes and tools/perf/routes
    'python': '',                     # empty: this interpreter
    'timeout_s': 900,                 # a run still going after this is stopped (exit "timeout")
    'keep_focus': True,               # keep the game window in the foreground; a timed A/B run that lost it is left out (launch.FocusKeeper)
    'env': {},                        # NXRT_* variables every run of this PC gets (a case's own win)
    'budgets': {},                    # this PC's limits by suite or suite/case, over the suite's: {"perf": {"scene_min_fps": {"walk": 55}}}
    'gpu_vendor': '',                 # "nvidia" / "amd" / "intel": cases marked for one vendor run only there (empty: from nvidia-smi)
    'preflight': {                    # limits of the check before each run (preflight.py)
        'max_other_cpu_pct': 20,
        'max_gpu_use_pct': 20,
        'min_free_gb': 5,
        'same_driver': 'warn',        # "warn" | "refuse" | "off": the driver differs from the last run of this suite
    },
}


def _merge(base, over):
    out = dict(base)
    for k, v in over.items():
        if isinstance(v, dict) and isinstance(out.get(k), dict):
            out[k] = _merge(out[k], v)
        else:
            out[k] = v
    return out


def load(path=None):
    path = path or os.path.join(WORK, 'machine.json')
    cfg = dict(DEFAULTS)
    if os.path.exists(path):
        with open(path, encoding='utf-8') as f:
            cfg = _merge(cfg, json.load(f))
        cfg['_file'] = path
    else:
        cfg['_file'] = ''
    if not cfg['run_dir']:
        cfg['run_dir'] = os.path.dirname(cfg['base_ini'])
    if not cfg['name']:
        cfg['name'] = os.environ.get('COMPUTERNAME', 'pc').lower()
    return cfg


def out_root(cfg):
    """The folder runs\\ and ab\\ output goes under: machine.json "out_root", else work\\tests (references and the queue stay there)."""
    root = cfg.get('out_root')
    return os.path.join(REPO, root) if root and not os.path.isabs(root) else (root or WORK)


def route_dirs(cfg):
    here = os.path.join(REPO, 'tools', 'test', 'routes')
    return [here, os.path.join(REPO, 'tools', 'perf', 'routes')] + list(cfg.get('routes', []))


def find_route(cfg, name):
    if not name:
        return ''
    if os.path.isabs(name) and os.path.exists(name):
        return name
    for d in route_dirs(cfg):
        p = os.path.join(d, name)
        if os.path.exists(p):
            return os.path.abspath(p)
    raise FileNotFoundError('route %s not found in %s' % (name, ', '.join(route_dirs(cfg))))
