# SPDX-License-Identifier: GPL-3.0-or-later
"""Starts the game for one run and waits for it, with everything a run needs set through the environment.

Same conventions as tools/perf/ab_run.ps1: the game runs in the run folder (its caches and mods), `--ini` names the run's ini copy and
`--log` its own log; NXRT_<SECTION>_<KEY> variables set any ini key for this run only (the environment wins over the ini).
"""
import ctypes
import os
import subprocess
import threading
import time

# exit codes of a scripted run (runtime/docs/CONFIG_DEV.md, [test] script)
EXIT_NAMES = {0: 'pass', 1: 'fail', 2: 'script error', 4: 'crash', 5: 'freeze', 6: 'ended early', 124: 'wall timeout', 3: 'cpu not supported'}


class KeepAwake:
    """No display or system sleep while runs go (a display that went off once paused a whole overnight queue for 5 hours)."""
    ES_CONTINUOUS, ES_SYSTEM_REQUIRED, ES_DISPLAY_REQUIRED = 0x80000000, 0x00000001, 0x00000002

    def __enter__(self):
        try:
            ctypes.windll.kernel32.SetThreadExecutionState(self.ES_CONTINUOUS | self.ES_SYSTEM_REQUIRED | self.ES_DISPLAY_REQUIRED)
        except (AttributeError, OSError):
            pass
        return self

    def __exit__(self, *a):
        try:
            ctypes.windll.kernel32.SetThreadExecutionState(self.ES_CONTINUOUS)
        except (AttributeError, OSError):
            pass


class FocusKeeper:
    """Keeps the game window in the foreground for the whole run (Kai, Dec 8 2026: "make sure tests keep focus").

    Route presses go in inside the game and work without the focus, but a window behind another program can be throttled or occluded,
    and a person watching the PC sees the wrong window. Every second: when the foreground window belongs to another process, raise the
    game's top-level window again. A sample with no foreground window (lock screen, UAC desktop, a switch in progress) or a hung game
    window is skipped, and only two samples in a row away count as a loss, so one unlucky sample doesn't drop a good run. Losses count
    only after the game's window first had the foreground. Counts go to focus.txt and the run result ('focus_lost_s', 'focus_losses');
    `testrun.py ab` leaves out a timed run with a loss. Machine file "keep_focus": false turns raising and counting off. Windows only."""

    def __init__(self, pid, case_dir, enabled=True, period_s=1.0):
        self.pid, self.period_s = pid, period_s
        self.path = os.path.join(case_dir, 'focus.txt')
        self.lost_s, self.losses, self.raises_failed, self.seen_window = 0.0, 0, 0, False
        self._stop = threading.Event()
        self._t = threading.Thread(target=self._loop, daemon=True)
        self.user32 = None
        self.note = 'off (machine file keep_focus = false)' if not enabled else 'not checked (not Windows)'
        if not enabled:
            return
        try:
            from ctypes import wintypes as w
            u, k = ctypes.windll.user32, ctypes.windll.kernel32
        except (AttributeError, ImportError, OSError):
            return
        self.w = w
        self._enum_proc = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
        for name, res, args in (
                ('GetForegroundWindow', w.HWND, ()),
                ('GetWindow', w.HWND, (w.HWND, w.UINT)),
                ('GetWindowThreadProcessId', w.DWORD, (w.HWND, ctypes.POINTER(w.DWORD))),
                ('IsWindowVisible', w.BOOL, (w.HWND,)),
                ('IsWindow', w.BOOL, (w.HWND,)),
                ('IsIconic', w.BOOL, (w.HWND,)),
                ('IsHungAppWindow', w.BOOL, (w.HWND,)),
                ('ShowWindow', w.BOOL, (w.HWND, ctypes.c_int)),
                ('SetForegroundWindow', w.BOOL, (w.HWND,)),
                ('BringWindowToTop', w.BOOL, (w.HWND,)),
                ('AttachThreadInput', w.BOOL, (w.DWORD, w.DWORD, w.BOOL)),
                ('EnumWindows', w.BOOL, (self._enum_proc, w.LPARAM))):
            f = getattr(u, name)
            f.restype, f.argtypes = res, args
        k.GetCurrentThreadId.restype = w.DWORD
        self.user32, self.kernel32 = u, k
        self.note = ''

    def __enter__(self):
        if self.user32 is not None:
            self._t.start()
        return self

    def __exit__(self, *a):
        self._stop.set()
        if self._t.is_alive():
            self._t.join(timeout=5)
        try:
            with open(self.path, 'w', encoding='utf-8') as f:
                f.write((self.note or 'window seen %s, focus lost %d times, %.0f s away, raises refused %d'
                         % (self.seen_window, self.losses, self.lost_s, self.raises_failed)) + '\n')
        except OSError:
            pass

    def _pid_of(self, hwnd):
        pid = self.w.DWORD()
        self.user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        return pid.value

    def _game_window(self):
        u, found = self.user32, []

        def cb(hwnd, _):
            try:
                if self._pid_of(hwnd) == self.pid and u.IsWindowVisible(hwnd) and not u.GetWindow(hwnd, 4):  # GW_OWNER 4: top level
                    found.append(hwnd)
                    return False                       # stop at the first
            except Exception:                          # an error inside the callback would only stop the enumeration
                pass
            return True
        u.EnumWindows(self._enum_proc(cb), 0)
        return found[0] if found else None

    def _raise(self, hwnd):
        u = self.user32
        # Windows lets only the foreground process give the foreground away; attaching to its input queue for the call is the usual way
        fg = u.GetForegroundWindow()
        fg_tid = u.GetWindowThreadProcessId(fg, None) if fg else 0
        me = self.kernel32.GetCurrentThreadId()
        attached = bool(fg_tid) and fg_tid != me and bool(u.AttachThreadInput(me, fg_tid, True))
        try:
            if u.IsIconic(hwnd):
                u.ShowWindow(hwnd, 9)                  # SW_RESTORE
            ok = u.SetForegroundWindow(hwnd)
            u.BringWindowToTop(hwnd)
        finally:
            if attached:
                u.AttachThreadInput(me, fg_tid, False)
        if not ok:
            self.raises_failed += 1

    def _loop(self):
        u = self.user32
        had, away, streak = False, False, 0
        while not self._stop.wait(self.period_s):
            try:
                hwnd = self._game_window()
                if not hwnd or not u.IsWindow(hwnd) or u.IsHungAppWindow(hwnd):
                    streak = 0
                    continue                           # starting, closing, or hung (a ghost window would read as a loss)
                self.seen_window = True
                fg = u.GetForegroundWindow()
                if not fg:
                    continue                           # no foreground window: lock screen, secure desktop, a switch in progress
                if self._pid_of(fg) == self.pid:
                    had, away, streak = True, False, 0
                    continue
                self._raise(hwnd)
                if not had:
                    continue                           # the game's window hasn't had the foreground yet: raised, not a loss
                streak += 1
                if streak < 2:
                    continue
                if not away:
                    self.losses += 1
                    away = True
                    self.lost_s += self.period_s       # the first sample of this loss
                self.lost_s += self.period_s
            except Exception:                          # never let the keeper end the run; it only stops counting this sample
                continue


def game_running(exe_name='ObeliskChamber.exe'):
    try:
        out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq %s' % exe_name, '/NH'], capture_output=True, text=True, timeout=20).stdout
        return exe_name.lower() in out.lower()
    except (OSError, subprocess.SubprocessError):
        return False


# Output files the game writes relative to its working folder (the run folder): given relative, they go into the case folder instead,
# so back-to-back runs don't overwrite each other's (frame times, sampling profiler stacks).
CASE_FILES = ('NXRT_DIAG_FRAME_CSV', 'NXRT_PROF_SAMPLE_OUT')


def run(cfg, exe, ini, case_dir, env_extra, timeout_s, run_tag):
    """One launch. Returns a dict: exit code (None when stopped at the timeout), seconds, paths of the log and the run record."""
    log = os.path.join(case_dir, 'ObeliskChamber.log')
    events = os.path.join(case_dir, 'run_events.jsonl')
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('NXRT_')}   # nothing left over from the shell
    env.update({k: str(v) for k, v in cfg.get('env', {}).items()})
    base = {
        'NXRT_LOG': log,                                   # an ini's [log] path wins over --log; the environment wins over both
        'NXRT_DIAG_RUN_EVENTS': events,
        'NXRT_TEST_OUT': os.path.join(case_dir, 'tt'),
        'NXRT_TEST_SHOT_DIR': os.path.join(case_dir, 'shots'),
        'NXRT_GFX_SCREENSHOT_THUMB': 'true',               # tools/perf/shot_diff.py and the blank check read the thumbnails
        'NXRT_INPUT_JC2_MOUSE': 'off',                     # the PC mouse over the window would move the menus' cursor under the presses
    }
    env.update(base)
    for k, v in env_extra.items():
        v = str(v).replace('{run}', run_tag).replace('{case_dir}', case_dir)
        if v == '':
            env.pop(k, None)                               # the runtime counts an empty variable as not set anyway
        else:
            env[k] = v
    for k in CASE_FILES:        # a relative output file goes into the case folder, not the run folder every run shares
        if k in env and not os.path.isabs(env[k]):
            env[k] = os.path.join(case_dir, env[k])
    with open(os.path.join(case_dir, 'env.txt'), 'w', encoding='utf-8') as f:
        for k in sorted(env):
            if k.startswith('NXRT_'):
                f.write('%s=%s\n' % (k, env[k]))
    t0 = time.time()
    p = subprocess.Popen([exe, '--ini', ini, '--log', log], cwd=cfg['run_dir'], env=env)
    with FocusKeeper(p.pid, case_dir, cfg.get('keep_focus', True)) as focus:
        try:
            code = p.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            p.kill()
            try:
                p.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass
            code = None
    # a code above 255 from Windows (0xC0000005 ...) is an unhandled crash the handler did not catch
    return {'exit': code, 'seconds': time.time() - t0, 'log': log, 'events': events,
            'tt': os.path.join(case_dir, 'tt'), 'shots': os.path.join(case_dir, 'shots'),
            'focus_lost_s': focus.lost_s, 'focus_losses': focus.losses}
