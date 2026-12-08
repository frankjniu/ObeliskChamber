#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reads the CSV of [prof] submit_timeline (runtime/docs/CONFIG_DEV.md) and says where the GPU was idle and what it waited for.

Every GPU interval (a game submission's first to last stamp, a present command buffer's two stamps) goes on one time line in CPU
nanoseconds (QPC), lined up by the file's VK_EXT_calibrated_timestamps pairs. Each idle gap between them (at least --min-gap-us) is
charged to what started the GPU again:
  late_main       the next submission was not yet queued by main when the GPU ran dry
  late_render     main had queued it, the render thread had not begun recording it
  recording       the render thread was still recording it
  submit          recorded, not yet handed to vkQueueSubmit2 (batched, or the queue lock)
  queued_wait     it was already submitted when the GPU ran dry: the GPU waited on something else (a semaphore wait: the swapchain
                  acquire, the async queue; or the queue held behind a waiting submission)
  present_late    the next GPU item is the present command buffer, submitted after the GPU ran dry
  present_wait    the present command buffer was submitted before, and still started late
  split_parts     ([nvn] split_submit_ms only) GPU time between one submission's split parts
A submission made on the render thread itself has no main stamp, so it is never charged to late_main. CPU-vs-GPU comparisons allow
the calibration's largest max deviation.
and to where it sits: at a frame boundary (the first item of a present's work) or inside a frame.

Usage: submit_timeline.py FILE [--first P] [--last P] [--min-gap-us 5] [--json]
       submit_timeline.py --self-test
"""
import argparse
import bisect
import json
import statistics
import sys


def load(path):
    meta = {}
    cal, subs, pcpu, pgpu = [], [], [], []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            p = line.split(",")
            k = p[0]
            if k == "meta":
                for i in range(1, len(p) - 1, 2):
                    meta[p[i]] = float(p[i + 1])
            elif k == "cal":
                cal.append((int(p[1]), int(p[2]), int(p[3])))
            elif k == "sub":
                v = [int(x) for x in p[1:11]]
                subs.append(dict(present=v[0], serial=v[1], t_enq=v[2], t_rec0=v[3], t_rec1=v[4], t_sub=v[5], gpu0=v[6], gpu1=v[7],
                                 inside=v[8], parts=v[9]))
            elif k == "pcpu":
                v = [int(x) for x in p[1:8]]
                pcpu.append(dict(present=v[0], frame=v[1], t_enter=v[2], t_limited=v[3], t_acquired=v[4], t_qsubmit=v[5], t_presented=v[6]))
            elif k == "pgpu":
                v = [int(x) for x in p[1:4]]
                pgpu.append(dict(frame=v[0], gpu0=v[1], gpu1=v[2]))
    return meta, cal, subs, pcpu, pgpu


class Clock:
    """QPC ticks -> ns, GPU ticks -> CPU ns by the nearest earlier calibration pair."""

    def __init__(self, meta, cal):
        self.qpf = meta.get("qpf", 1e9)
        self.period = meta.get("gpu_period_ns", 1.0)
        self.cal = sorted(cal)
        self.keys = [c[0] for c in self.cal]
        if not self.cal:
            raise SystemExit("no calibration rows: GPU and CPU times cannot be lined up (the device had no calibrated QPC domain)")
        self.tol = max(c[2] for c in self.cal)   # the driver's largest max deviation (ns): the tolerance of CPU-vs-GPU comparisons

    def cpu(self, q):
        return q * 1e9 / self.qpf

    def gpu(self, t):
        """Interpolates between the calibration pairs around t (GPU and QPC clocks drift slightly apart); outside them, the nearest pair."""
        i = bisect.bisect_right(self.keys, t) - 1
        if 0 <= i < len(self.cal) - 1:
            g0, q0, _ = self.cal[i]
            g1, q1, _ = self.cal[i + 1]
            if g1 > g0:
                return self.cpu(q0) + (t - g0) * (self.cpu(q1) - self.cpu(q0)) / (g1 - g0)
        g, q, _ = self.cal[max(0, min(i, len(self.cal) - 1))]
        return self.cpu(q) + (t - g) * self.period


CAUSES = ["late_main", "late_render", "recording", "submit", "queued_wait", "present_late", "present_wait", "split_parts"]


def analyse(meta, cal, subs, pcpu, pgpu, min_gap_us=5.0, first=None, last=None):
    clk = Clock(meta, cal)
    if first is not None or last is not None:   # a range of presents (a scene of the route); a submission recorded at p belongs to p + 1
        lo = first if first is not None else 0
        hi = last if last is not None else 1 << 62
        subs = [x for x in subs if lo <= x["present"] + 1 <= hi]
        pcpu = [x for x in pcpu if lo <= x["present"] <= hi]
        frames = {x["frame"] for x in pcpu}
        pgpu = [x for x in pgpu if x["frame"] in frames]
    frame_to_present = {}
    pcpu = [c for c in pcpu if c["present"]]
    first_by_present = {}
    for c in sorted(pcpu, key=lambda c: c["t_enter"]):
        frame_to_present.setdefault(c["frame"], c)
        first_by_present.setdefault(c["present"], c)   # a present shown again (the game waiting on the player) keeps its first entry
    items = []
    for s in subs:
        if s["gpu1"] <= s["gpu0"]:
            continue
        items.append(dict(kind="sub", present=s["present"], g0=clk.gpu(s["gpu0"]), g1=clk.gpu(s["gpu1"]),
                          t_enq=clk.cpu(s["t_enq"]) if s["t_enq"] else None, t_rec0=clk.cpu(s["t_rec0"]), t_rec1=clk.cpu(s["t_rec1"]),
                          t_sub=clk.cpu(s["t_sub"]) if s["t_sub"] else None, inside=s["inside"] * clk.period))
    for g in pgpu:
        c = frame_to_present.get(g["frame"])
        if g["gpu1"] <= g["gpu0"] or not c:
            continue
        # the present's command buffer belongs to the frame of the game submissions recorded before it: their presents count + 1
        items.append(dict(kind="present", present=c["present"], g0=clk.gpu(g["gpu0"]), g1=clk.gpu(g["gpu1"]),
                          t_sub=clk.cpu(c["t_qsubmit"]), t_acq=clk.cpu(c["t_acquired"]), t_enter=clk.cpu(c["t_enter"])))
    items.sort(key=lambda x: x["g0"])
    if not items:
        raise SystemExit("no GPU intervals in the file")
    min_gap = min_gap_us * 1e3
    tol = clk.tol
    gaps = []
    busy = 0.0
    end = items[0]["g0"]
    prev = None
    for it in items:
        if it["g0"] > end + min_gap:
            gap0, gap1 = end, it["g0"]
            if it["kind"] == "sub":
                if it["t_sub"] is not None and it["t_sub"] <= gap0 + tol:
                    cause = "queued_wait"
                elif it["t_enq"] is not None and it["t_enq"] > gap0:
                    cause = "late_main"
                elif it["t_rec0"] > gap0:
                    cause = "late_render"
                elif it["t_rec1"] > gap0:
                    cause = "recording"
                else:
                    cause = "submit"
            else:
                cause = "present_wait" if it["t_sub"] <= gap0 + tol else "present_late"
            boundary = prev is not None and (it["kind"] == "sub" and prev["kind"] == "present" or
                                             it["kind"] == "sub" and prev["kind"] == "sub" and it["present"] != prev["present"])
            # the frame a gap belongs to, numbered by the present that ends it: a game submission recorded while the presents counter
            # was p goes to the GPU before present p + 1
            frame = it["present"] + 1 if it["kind"] == "sub" else it["present"]
            gaps.append(dict(ms=(gap1 - gap0) * 1e-6, cause=cause, at="frame_boundary" if boundary else "inside_frame",
                             present=frame, before=prev["kind"] if prev else "", next=it["kind"]))
        a = max(it["g0"], end)
        if it["g1"] > a:
            busy += it["g1"] - a
        end = max(end, it["g1"])
        prev = it
    # split_submit_ms: a submission's own idle between its parts (counted as busy above); moved to idle here
    split_idle = sum(it.get("inside", 0.0) for it in items if it["kind"] == "sub")
    busy -= split_idle
    span = end - items[0]["g0"]
    # frame times from the presents' entry times
    pres = sorted(first_by_present.values(), key=lambda c: c["t_enter"])
    ft = {}
    for a, b in zip(pres, pres[1:]):
        if a["present"] and b["present"] == a["present"] + 1:
            ft[b["present"]] = (clk.cpu(b["t_enter"]) - clk.cpu(a["t_enter"])) * 1e-6
    nframes = max(1, len({it["present"] for it in items if it["kind"] == "present"}))
    out = dict(frames=nframes, gpu_span_ms=span * 1e-6, gpu_busy_ms=busy * 1e-6, idle_ms=sum(g["ms"] for g in gaps) + split_idle * 1e-6,
               calibration_tolerance_us=tol * 1e-3)
    if split_idle:
        gaps.append(dict(ms=split_idle * 1e-6, cause="split_parts", at="inside_frame", present=0, before="sub", next="sub"))
    out["per_frame"] = dict(span=out["gpu_span_ms"] / nframes, busy=out["gpu_busy_ms"] / nframes, idle=out["idle_ms"] / nframes)
    by = {}
    for g in gaps:
        k = (g["cause"], g["at"], g["before"] + ">" + g["next"])
        by[k] = by.get(k, 0.0) + g["ms"]
    out["idle_by_cause_ms_per_frame"] = sorted(([c, a, w, round(v / nframes, 4)] for (c, a, w), v in by.items()), key=lambda r: -r[3])
    present_gpu = [it["g1"] - it["g0"] for it in items if it["kind"] == "present"]
    out["present_cmd_gpu_ms"] = dict(median=statistics.median(present_gpu) * 1e-6, max=max(present_gpu) * 1e-6) if present_gpu else None
    if ft:
        med = statistics.median(ft.values())
        idle_by_present = {}
        for g in gaps:
            idle_by_present[g["present"]] = idle_by_present.get(g["present"], 0.0) + g["ms"]
        longf = [p for p, v in ft.items() if v > med]
        shortf = [p for p, v in ft.items() if v <= med]
        def mean_idle(ps):
            return sum(idle_by_present.get(p, 0.0) for p in ps) / max(1, len(ps))
        out["frame_ms"] = dict(median=med, mean=statistics.mean(ft.values()), long_frames=len(longf), short_frames=len(shortf),
                               idle_ms_long_frames=mean_idle(longf), idle_ms_short_frames=mean_idle(shortf))
    acq = [it["t_sub"] - it["t_acq"] for it in items if it["kind"] == "present" and it["t_acq"]]
    if acq:
        out["present_acquire_to_submit_ms_median"] = statistics.median(acq) * 1e-6
    return out


def report(out):
    pf = out["per_frame"]
    print(f"calibration tolerance {out['calibration_tolerance_us']:.2f} us (CPU-vs-GPU comparisons allow this much)")
    print(f"{out['frames']} frames: GPU span {pf['span']:.3f} ms/frame, busy {pf['busy']:.3f}, idle {pf['idle']:.3f} (gaps >= threshold)")
    if out.get("frame_ms"):
        f = out["frame_ms"]
        print(f"frame time median {f['median']:.3f} ms, mean {f['mean']:.3f}; idle in frames above the median {f['idle_ms_long_frames']:.3f} ms, "
              f"at or below {f['idle_ms_short_frames']:.3f} ms ({f['long_frames']} / {f['short_frames']} frames)")
    if out.get("present_cmd_gpu_ms"):
        p = out["present_cmd_gpu_ms"]
        print(f"present command buffer GPU: median {p['median']:.3f} ms, max {p['max']:.3f} ms")
    print("idle by cause (ms/frame), where, GPU item before > after:")
    for c, a, w, v in out["idle_by_cause_ms_per_frame"]:
        print(f"  {v:7.3f}  {c:13s} {a:15s} {w}")


def self_test():
    qpf = 10_000_000  # 100 ns ticks
    period = 1.0      # GPU ticks are ns
    # GPU clock = CPU ns - 1,000,000 (calibration pair at CPU 0)
    off = 1_000_000

    def q(ns):
        return int(ns * qpf / 1e9)

    def g(ns):
        return int(ns - off + 5_000_000)

    rows = ["meta,qpf,%d,gpu_period_ns,%.1f,calibrated,1,first_present,10" % (qpf, period), "cal,%d,%d,0" % (g(5_000_000 + 0), q(5_000_000))]
    # frame 10: sub A [5.0, 7.0] ms CPU (queued 4.0, rec 4.1-4.9, submitted 4.95); gap 7.0-7.5: sub B queued by main at 7.3 (late_main)
    # sub B [7.5, 9.0]; present cmd [9.0, 9.2], submitted at 8.0; gap 9.2-10.0 before frame 11's sub C which was submitted at 9.1 (queued_wait)
    ms = 1_000_000
    rows.append("sub,10,1,%d,%d,%d,%d,%d,%d,0,0" % (q(4.0 * ms), q(4.1 * ms), q(4.9 * ms), q(4.95 * ms), g(5.0 * ms), g(7.0 * ms)))
    rows.append("sub,10,2,%d,%d,%d,%d,%d,%d,0,0" % (q(7.3 * ms), q(7.35 * ms), q(7.4 * ms), q(7.45 * ms), g(7.5 * ms), g(9.0 * ms)))
    rows.append("pcpu,11,100,%d,%d,%d,%d,%d" % (q(7.9 * ms), q(7.9 * ms), q(7.95 * ms), q(8.0 * ms), q(8.1 * ms)))
    rows.append("pgpu,100,%d,%d" % (g(9.0 * ms), g(9.2 * ms)))
    rows.append("sub,11,3,%d,%d,%d,%d,%d,%d,0,0" % (q(8.5 * ms), q(8.6 * ms), q(9.0 * ms), q(9.1 * ms), g(10.0 * ms), g(12.0 * ms)))
    rows.append("pcpu,12,101,%d,%d,%d,%d,%d" % (q(11.9 * ms), q(11.9 * ms), q(11.95 * ms), q(12.3 * ms), q(12.4 * ms)))
    rows.append("pgpu,101,%d,%d" % (g(12.5 * ms), g(12.7 * ms)))
    import tempfile, os
    fd, path = tempfile.mkstemp(suffix=".csv")
    with os.fdopen(fd, "w") as f:
        f.write("\n".join(rows) + "\n")
    try:
        out = analyse(*load(path))
    finally:
        os.unlink(path)
    by = {(c, a): v for c, a, w, v in out["idle_by_cause_ms_per_frame"]}
    nf = out["frames"]
    assert nf == 2, out
    assert abs(by[("late_main", "inside_frame")] * nf - 0.5) < 1e-6, by
    assert abs(by[("queued_wait", "frame_boundary")] * nf - 0.8) < 1e-6, by
    # present 101 submitted at 12.0 ms, GPU ran dry at 12.0 (sub C end): not before the gap start -> present_late
    assert abs(by[("present_late", "inside_frame")] * nf - 0.5) < 1e-6, by
    assert abs(out["gpu_busy_ms"] - (2.0 + 1.5 + 0.2 + 2.0 + 0.2)) < 1e-6, out
    print("self-test passed")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", nargs="?")
    ap.add_argument("--min-gap-us", type=float, default=5.0)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--first", type=int, help="first present (presents counter) to include")
    ap.add_argument("--last", type=int, help="last present to include")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        self_test()
        return
    if not a.file:
        ap.error("a file, or --self-test")
    out = analyse(*load(a.file), min_gap_us=a.min_gap_us, first=a.first, last=a.last)
    if a.json:
        print(json.dumps(out, indent=1))
    else:
        report(out)


if __name__ == "__main__":
    main()
