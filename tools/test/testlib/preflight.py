# SPDX-License-Identifier: GPL-3.0-or-later
"""The check before each run: refuse to start a run whose numbers would be doubtful, instead of finding out hours later.

Checked: the game is not already running; other processes keep the CPU below a limit for 3 s; the GPU is idle (NVIDIA, through
nvidia-smi when it is there); free disk on the output drive; the driver is the one the last run of this suite used (warn or refuse,
machine.json). The display is kept on by the runner itself (launch.KeepAwake), not checked here.
"""
import ctypes
import shutil
import subprocess
import time

from . import launch


def _filetime(ft):
    return (ft.dwHighDateTime << 32) | ft.dwLowDateTime


def system_cpu_pct(seconds=3.0):
    """Busy share of all processors over `seconds` (None off Windows)."""
    try:
        class FT(ctypes.Structure):
            _fields_ = [('dwLowDateTime', ctypes.c_uint32), ('dwHighDateTime', ctypes.c_uint32)]
        k = ctypes.windll.kernel32
        i0, k0, u0, i1, k1, u1 = FT(), FT(), FT(), FT(), FT(), FT()
        k.GetSystemTimes(ctypes.byref(i0), ctypes.byref(k0), ctypes.byref(u0))
        time.sleep(seconds)
        k.GetSystemTimes(ctypes.byref(i1), ctypes.byref(k1), ctypes.byref(u1))
        idle = _filetime(i1) - _filetime(i0)
        total = (_filetime(k1) - _filetime(k0)) + (_filetime(u1) - _filetime(u0))
        return 100.0 * (total - idle) / total if total else None
    except (AttributeError, OSError):
        return None


def nvidia_smi():
    """{'driver': '621.47', 'gpu_use': 3, 'name': ..., 'clock': ...} or None"""
    exe = shutil.which('nvidia-smi')
    if not exe:
        return None
    try:
        out = subprocess.run([exe, '--query-gpu=driver_version,utilization.gpu,name,clocks.gr,temperature.gpu',
                              '--format=csv,noheader,nounits'], capture_output=True, text=True, timeout=20).stdout.strip().splitlines()
    except (OSError, subprocess.SubprocessError):
        return None
    if not out:
        return None
    parts = [p.strip() for p in out[0].split(',')]
    try:
        return {'driver': parts[0], 'gpu_use': int(parts[1]), 'name': parts[2], 'clock': parts[3], 'temp': parts[4]}
    except (IndexError, ValueError):
        return None


def check(cfg, out_dir, last_driver=''):
    """(ok, notes, facts): ok is False when the run should not start; notes are lines for the report; facts go into the summary."""
    lim = cfg.get('preflight', {})
    notes, ok = [], True
    facts = {}
    if launch.game_running():
        ok = False
        notes.append('the game is already running: close it first')
    cpu = system_cpu_pct()
    facts['idle_cpu_pct'] = cpu
    if cpu is not None and cpu > lim.get('max_other_cpu_pct', 20):
        ok = False
        notes.append('other processes keep the CPU %.0f%% busy (limit %s%%): close them or wait' % (cpu, lim.get('max_other_cpu_pct')))
    nv = nvidia_smi()
    if nv:
        facts.update({'driver': nv['driver'], 'gpu': nv['name'], 'idle_gpu_use_pct': nv['gpu_use'], 'gpu_temp_c': nv['temp']})
        if nv['gpu_use'] > lim.get('max_gpu_use_pct', 20):
            ok = False
            notes.append('the GPU is %d%% busy before the run (limit %s%%): something else uses it' % (nv['gpu_use'], lim.get('max_gpu_use_pct')))
        mode = lim.get('same_driver', 'warn')
        if last_driver and mode != 'off' and nv['driver'] not in last_driver:
            msg = 'driver %s differs from the last run of this suite (%s): numbers may not compare' % (nv['driver'], last_driver)
            notes.append(msg)
            if mode == 'refuse':
                ok = False
    try:
        free_gb = shutil.disk_usage(out_dir).free / 2 ** 30
        facts['free_gb'] = round(free_gb, 1)
        if free_gb < lim.get('min_free_gb', 5):
            ok = False
            notes.append('only %.1f GB free on the output drive (limit %s GB)' % (free_gb, lim.get('min_free_gb')))
    except OSError:
        pass
    return ok, notes, facts


def gpu_vendor(cfg):
    if cfg.get('gpu_vendor'):
        return cfg['gpu_vendor'].lower()
    return 'nvidia' if nvidia_smi() else ''
