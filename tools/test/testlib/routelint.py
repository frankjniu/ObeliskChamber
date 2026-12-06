# SPDX-License-Identifier: GPL-3.0-or-later
"""Finds route timing that only works on a warm boot (docs/TESTING.md, check `route_waits_for_load`).

`@at` counts host milliseconds from the script's first frame (or the last `@origin`), `@frame` counts frames from that first frame, and
`@sleep` from its own step. A boot with cold files (the first run after a build, or after Windows dropped the game files from its
cache) can take seconds longer and load an area in more parts, so a walk timed from the start then lands on a loading screen and is lost
(desktop, Dec 5: a first run's walk ran during the second part of Continue's load). A route that waits for its area before it moves
(`@loaded`, or a wait on the game's own state such as `@area` or `@until`) and times what follows from there (`@sleep`, `wait`, or
`@at` after an `@origin`) walks the same on every boot.
"""
import re

_STICK = re.compile(r'^stick\s+(left|right|l|r)\s+(\S+)\s+(\S+)', re.I)
_DIRS = {'LEFT', 'UP', 'RIGHT', 'DOWN'}
# waits on the game's own state: after one of these, what the route does is timed from the game, not from the start
_STATE_WAITS = {'@loaded', '@area', '@world', '@pos', '@warp', '@until', '@mash', '@mashuntil', '@goto'}
_START_TIMED = {'@at', '@frame'}


def _moves(line):
    m = _STICK.match(line)
    if m:
        try:
            return float(m.group(2)) != 0 or float(m.group(3)) != 0
        except ValueError:
            return True
    t = line.split()
    if t and t[0].lower() in ('press', 'hold') and len(t) > 1:
        return any(k.upper() in _DIRS for k in t[1].replace('|', '+').split('+'))
    return False


def lint_text(text):
    """[(line number, problem)] for one route's text."""
    issues = []
    waited_line = 0          # the last wait on the game's state
    waited_kw = ''
    origin_after = False     # an @origin since that wait
    told_early = False       # one note for the moves before the first wait is enough
    pending = None           # an @at / @frame after a wait, without @origin: a problem once something moves on its timing
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        kw = line.split()[0].lower()
        if kw in _STATE_WAITS:
            waited_line, waited_kw, origin_after, pending = n, kw, False, None
        elif kw == '@origin':
            origin_after, pending = True, None
        elif kw in _START_TIMED and waited_line and not origin_after and not pending:
            pending = (n, '%s counts from the script\'s start, not from the %s at line %d: a slow boot shifts the move it times (put '
                          '@origin after that wait and count @at from there, or use @sleep / wait)' % (kw, waited_kw, waited_line))
        elif pending and _moves(line):
            issues.append(pending)
            pending, origin_after = None, True     # one note per wait is enough
        elif _moves(line) and not waited_line and not told_early:
            issues.append((n, 'moves before any wait for the area: on a slow (cold) boot the area may still be loading, and the move is '
                              'lost (wait with @loaded <quiet ms> draws=100 first)'))
            told_early = True
    return issues


def lint_file(path):
    with open(path, encoding='utf-8-sig', errors='replace') as f:     # the script reader skips a BOM too
        return lint_text(f.read())
