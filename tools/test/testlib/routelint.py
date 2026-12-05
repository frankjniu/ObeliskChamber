# SPDX-License-Identifier: GPL-3.0-or-later
"""Finds route timing that only works on a warm boot (docs/TESTING.md, check `route_waits_for_load`).

`@at` counts host milliseconds from the launch (or the last `@origin`), and `@sleep` from its own step. A boot with cold files (the first
run after a build, or after Windows dropped the game files from its cache) can take seconds longer and load an area in more parts, so a
walk timed from the launch then starts on a loading screen and is lost (desktop, Dec 5: a first run's walk ran during the second part of
Continue's load). A route that waits with `@loaded` before it moves, and times what follows from there (`@sleep`, or `@at` after an
`@origin`), walks the same on every boot.
"""
import re

_MOVE = re.compile(r'^stick\s+(left|right)\s+(\S+)\s+(\S+)', re.I)


def _moves(line):
    m = _MOVE.match(line)
    if not m:
        return False
    try:
        return float(m.group(2)) != 0 or float(m.group(3)) != 0
    except ValueError:
        return True


def lint_text(text):
    """[(line number, problem)] for one route's text."""
    issues = []
    loaded_line = 0          # the last @loaded
    origin_after = False     # an @origin since that @loaded
    told_early = False       # one note for the moves before the first load is enough
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        kw = line.split()[0].lower()
        if kw == '@loaded':
            loaded_line, origin_after = n, False
        elif kw == '@origin':
            origin_after = True
        elif kw == '@at' and loaded_line and not origin_after:
            issues.append((n, '@at counts from the launch, not from the load the @loaded at line %d waited for: a slow boot shifts '
                              'it (put @origin after that @loaded, and count the @at times from there)' % loaded_line))
            origin_after = True      # one note per @loaded is enough
        elif _moves(line) and not loaded_line and not told_early:
            issues.append((n, 'moves the stick before any @loaded: on a slow (cold) boot the area may still be loading, and the move is '
                              'lost (wait with @loaded <quiet ms> draws=100 first)'))
            told_early = True
    return issues


def lint_file(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        return lint_text(f.read())
