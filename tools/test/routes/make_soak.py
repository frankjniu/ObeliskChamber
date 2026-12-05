# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes soak_walk.tt: Continue, then `minutes` of walking and camera turns in 2-minute scenes (the script language has no loops).

    python -I tools/test/routes/make_soak.py [minutes] [out.tt]      default 30 minutes, soak_walk.tt next to this file
"""
import os
import sys


def route(minutes=30):
    lines = ['# Stability: Continue, then %d minutes of walking and camera turns in 2-minute scenes.' % minutes,
             '# Written by make_soak.py: edit that, not this file. tools/test/suites/stability.json reads the telemetry and peaks.',
             '@timeout 0', '@at 10200', 'press A', '@at 19900', 'press A', '@at 24400', 'press A',
             '@loaded 2000 draws=100 timeout=240000', '@sleep 10000', '@shot 00_start']
    dirs = [(0, 1), (1, 0), (0, -1), (-1, 0)]
    for i in range(max(1, minutes // 2)):
        lines.append('@log SCENE start soak_%02d' % i)
        for j in range(6):
            x, y = dirs[(i + j) % 4]
            lines += ['stick left %d %d' % (x, y), '@sleep 15000']
        lines += ['stick left 0 0', 'stick right 1 0', '@sleep 14000', 'stick right 0 0', '@sleep 1000', '@log SCENE end soak_%02d' % i]
        if i % 5 == 4:
            lines.append('@shot soak_%02d' % i)
    lines += ['@assert events:freeze == 0', '@pass']
    return '\n'.join(lines) + '\n'


if __name__ == '__main__':
    minutes = int(sys.argv[1]) if len(sys.argv) > 1 else 30
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'soak_walk.tt')
    with open(out, 'w', encoding='utf-8') as f:
        f.write(route(minutes))
    print(out)
