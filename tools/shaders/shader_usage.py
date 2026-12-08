#!/usr/bin/env python3
"""Which translated shaders a player's sessions have drawn with, from files the runtime already keeps. Reads files only.

The pipeline prewarm (runtime/src/gfx/nvn/nvn_prewarm.cpp) appends every graphics pipeline a draw creates to the key file
([nvn] pipeline_keys, default pipeline_keys.bin): the code hashes of its vertex, fragment and geometry shaders plus the rest of the key.
<keys>.seen keeps the session each key was last drawn in. Set up's results.tsv lists every shader translated (the whole game, ~12,000).
This joins the two: how many shaders of each stage were drawn with at least once, in the last N sessions, and never.

Not covered: compute shaders and tessellated draws are never recorded in the key file, and neither are [hdr] ui_nits variants
(alpha_layout / scene_gain keys); a key file started over (record layout change, new build) forgets older sessions.

    python tools/shaders/shader_usage.py --keys pipeline_keys.bin --results <shader cache>/results.tsv [--sessions 5] [--used-out used.txt]
    python tools/shaders/shader_usage.py --self-test

--used-out writes the drawn hashes one per line (most recently drawn first), for nxrt_shader_verify --hashes or a census.
"""
import argparse
import collections
import os
import struct
import sys
import tempfile

KEY_MAGIC = b'NXPKEYS1'
SEEN_MAGIC = b'NXPKSEEN'
STAGES = ('vertex', 'fragment', 'geometry')


def fnv_digest(h, rest):
    """digest_of in nvn_prewarm.cpp: FNV-1a 64 over the three hashes (little endian) then the rest bytes."""
    d = 1469598103934665603
    for b in struct.pack('<3Q', *h) + rest:
        d = ((d ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return d


def read_keys(path):
    """[(h0, h1, h2, digest)] from a key file. Record = 3 x u64 + rest bytes, padded to 8 (struct Rec)."""
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 16 or data[:8] != KEY_MAGIC:
        raise ValueError('%s is not a key file (magic %r)' % (path, data[:8]))
    rest_bytes, = struct.unpack_from('<I', data, 8)
    rec = (24 + rest_bytes + 7) // 8 * 8
    out, seen = [], set()
    for off in range(16, len(data) - rec + 1, rec):
        h = struct.unpack_from('<3Q', data, off)
        d = fnv_digest(h, data[off + 24:off + 24 + rest_bytes])
        if d in seen:
            continue
        seen.add(d)
        out.append((h[0], h[1], h[2], d))
    tail = (len(data) - 16) % rec
    return out, tail


def read_seen(path):
    """(last session number, {digest: session}); empty when the file is absent or of another version."""
    if not os.path.exists(path):
        return 0, {}
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 16 or data[:8] != SEEN_MAGIC:
        return 0, {}
    ver, session = struct.unpack_from('<II', data, 8)
    if ver != 1:
        return 0, {}
    m = {}
    for off in range(16, len(data) - 15, 16):
        d, s, _ = struct.unpack_from('<QII', data, off)
        m[d] = s
    return session, m


def read_results(path):
    """{hash int: stage} for every translated shader with SPIR-V (spv_bytes > 0), plus a count of rows without."""
    out, no_spv = {}, 0
    with open(path, encoding='utf-8', errors='replace') as f:
        header = f.readline().rstrip('\n').split('\t')
        col = {n: i for i, n in enumerate(header)}
        if 'hash' not in col or 'stage' not in col:
            raise ValueError('%s has no hash/stage columns' % path)
        for line in f:
            c = line.rstrip('\n').split('\t')
            if len(c) <= col['stage']:
                continue
            try:
                h = int(c[col['hash']].strip()[:16], 16)
            except ValueError:
                continue
            if 'spv_bytes' in col and len(c) > col['spv_bytes'] and c[col['spv_bytes']].strip() in ('', '0'):
                no_spv += 1
                continue
            out[h] = c[col['stage']].strip().lower()
    return out, no_spv


def summarize(keys, seen_session, seen, results, sessions):
    """Per stage: translated, drawn ever, drawn in the last `sessions` sessions. Also the drawn hashes, most recent first."""
    last = {}                                   # hash -> latest session it was drawn in (0 = unknown)
    stage_of_use = {}
    for h0, h1, h2, d in keys:
        s = seen.get(d, 0)
        for i, h in enumerate((h0, h1, h2)):
            if h:
                last[h] = max(last.get(h, 0), s)
                stage_of_use.setdefault(h, STAGES[i])
    recent_from = seen_session - sessions + 1 if seen_session else None
    rows = collections.OrderedDict()
    for st in sorted(set(results.values()) | set(stage_of_use.values())):
        tr = [h for h, s in results.items() if s == st]
        used = [h for h in tr if h in last]
        rec = [h for h in used if recent_from is not None and last[h] >= recent_from]
        rows[st] = (len(tr), len(used), len(rec))
    unknown = [h for h in last if h not in results]   # drawn but not in this results.tsv (another Set up / translator version)
    order = sorted(last, key=lambda h: -last[h])
    return rows, unknown, order, last


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--keys', help='pipeline_keys.bin ([nvn] pipeline_keys)')
    ap.add_argument('--seen', help='default: <keys>.seen')
    ap.add_argument('--results', help="the shader cache's results.tsv")
    ap.add_argument('--sessions', type=int, default=5, help='also count shaders drawn in the last N sessions (default 5)')
    ap.add_argument('--used-out', help='write the drawn hashes, one per line, most recent first')
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    if not a.keys or not a.results:
        ap.error('--keys and --results are needed')
    keys, tail = read_keys(a.keys)
    seen_session, seen = read_seen(a.seen or a.keys + '.seen')
    results, no_spv = read_results(a.results)
    rows, unknown, order, last = summarize(keys, seen_session, seen, results, a.sessions)

    print('key file: %d distinct pipelines%s; sessions recorded: %s' % (
        len(keys), ' (a partial record at the end ignored)' if tail else '', seen_session or 'unknown (no .seen file)'))
    print('results.tsv: %d shaders with SPIR-V (%d rows without)' % (len(results), no_spv))
    hdr = 'stage', 'translated', 'drawn ever', '%', 'last %d sessions' % a.sessions, 'never drawn'
    print('%-22s %10s %10s %6s %16s %11s' % hdr)
    tot = [0, 0, 0]
    for st, (n, u, r) in rows.items():
        tot = [tot[0] + n, tot[1] + u, tot[2] + r]
        note = ' (not recorded)' if st in ('compute', 'tessellationcontrol', 'tessellationevaluation') else ''
        print('%-22s %10d %10d %5.1f%% %16s %11d%s' % (st, n, u, 100.0 * u / n if n else 0.0,
                                                      r if seen_session else '-', n - u, note))
    print('%-22s %10d %10d %5.1f%% %16s %11d' % ('all', tot[0], tot[1], 100.0 * tot[1] / tot[0] if tot[0] else 0.0,
                                                  tot[2] if seen_session else '-', tot[0] - tot[1]))
    if unknown:
        print('%d drawn shaders are not in this results.tsv (recorded under another Set up or translator version)' % len(unknown))
    if a.used_out:
        with open(a.used_out, 'w', newline='\n') as f:
            for h in order:
                f.write('%016x\n' % h)
        print('wrote %d hashes to %s' % (len(order), a.used_out))
    return 0


def self_test():
    rest = 40
    recs = [((0xa, 0xb, 0), b'\1' * rest), ((0xa, 0xc, 0), b'\2' * rest), ((0xa, 0xb, 0), b'\1' * rest),   # 3rd = dup of 1st
            ((0xd, 0xb, 0xe), b'\3' * rest)]
    with tempfile.TemporaryDirectory() as td:
        kp = os.path.join(td, 'k.bin')
        with open(kp, 'wb') as f:
            f.write(KEY_MAGIC + struct.pack('<II', rest, 0))
            for h, r in recs:
                f.write(struct.pack('<3Q', *h) + r + b'\0' * ((24 + rest + 7) // 8 * 8 - 24 - rest))
            f.write(b'\0' * 5)                                   # torn tail
        keys, tail = read_keys(kp)
        assert len(keys) == 3 and tail == 5, (keys, tail)
        d = {k[:3]: k[3] for k in keys}
        with open(kp + '.seen', 'wb') as f:
            f.write(SEEN_MAGIC + struct.pack('<II', 1, 10))
            f.write(struct.pack('<QII', d[(0xa, 0xb, 0)], 10, 0))
            f.write(struct.pack('<QII', d[(0xa, 0xc, 0)], 2, 0))
            f.write(struct.pack('<QII', d[(0xd, 0xb, 0xe)], 3, 0))
        sess, seen = read_seen(kp + '.seen')
        assert sess == 10 and len(seen) == 3
        rp = os.path.join(td, 'results.tsv')
        with open(rp, 'w', newline='\n') as f:
            f.write('hash\tgroup\tstage\tstages_using\tstatus\tms\tspv_bytes\tresources\n')
            for h, st, b in ((0xa, 'vertex', 10), (0xd, 'vertex', 10), (0xf, 'vertex', 10), (0xb, 'fragment', 10),
                             (0xc, 'fragment', 10), (0x10, 'fragment', 0), (0xe, 'geometry', 10), (0x11, 'compute', 10)):
                f.write('%016x\tg\t%s\t-\tok\t1.0\t%d\t-\n' % (h, st, b))
        results, no_spv = read_results(rp)
        assert len(results) == 7 and no_spv == 1
        rows, unknown, order, last = summarize(keys, sess, seen, results, 5)
        assert rows['vertex'] == (3, 2, 1), rows['vertex']        # a (s10) d (s3) drawn; only a in sessions 6-10
        assert rows['fragment'] == (2, 2, 1), rows['fragment']    # b (s10), c (s2)
        assert rows['geometry'] == (1, 1, 0)
        assert rows['compute'] == (1, 0, 0)
        assert not unknown and order[0] in (0xa, 0xb) and last[0xc] == 2
        assert fnv_digest((0, 0, 0), b'') == fnv_digest((0, 0, 0), b'')
    print('self-test passed')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
