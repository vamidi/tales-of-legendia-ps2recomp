#!/usr/bin/env python3
"""turncost.py - read a tol.exe run log and report the boot performance picture.

The runtime prints one `[turncost]` line every 200 presenter iterations
(thirdparty/.../ps2_runtime.cpp). That line already carries everything needed to
separate "the game is slow" from "the game is blocked":

    guest=...% paceWait=...% presenter=...%   -> where the wall second went
    dcyc=... g/s=0.035                        -> emulated EE cycles per wall second,
                                                 as a fraction of the real 294.912 MHz
    guestEntries=... gsw=... gif=...          -> guest call rate, GS register writes, GIF packets

and `loader` = the port's own loader state / mainIters counters.

Derived facts this tool reports, per phase:
  * display frame rate = 60 * g/s (the window presents once per guest VBlank, so the
    presented rate is the guest's frame rate, NOT the presenter's loop rate),
  * guest function entries per second,
  * GS register writes and GIF packets per second,
  * the share of the wall second that is guest execution vs pacing sleep vs presenter.

`presents` is the presenter's LOOP iteration count (~500/s with a 1 ms idle sleep),
not a frame count - it must never be reported as FPS. Use `60 * g/s`.

Usage:
    python tools/turncost.py logs/logos/s.err
    python tools/turncost.py console/runs/latest.log --quiet
    python tools/turncost.py a.log b.log --compare
"""

from __future__ import annotations

import argparse
import re
import sys

NUMBER = r"(-?[\d.]+)"

LINE_RE = re.compile(
    r"\[turncost\] presents=(?P<presents>\d+) guestEntries=(?P<entries>\d+) paceWaits=(?P<pacewaits>\d+)"
    r".*?guest=" + NUMBER + r"ms\(" + NUMBER + r"%\)"
    r" paceWait=" + NUMBER + r"ms\(" + NUMBER + r"%\)"
    r" presenter=" + NUMBER + r"ms\(" + NUMBER + r"%\)"
    r".*?cyc=(?P<cyc>\d+) dcyc=(?P<dcyc>\d+) g/s=(?P<gs>[\d.]+)"
    r".*?gsw=(?P<gsw>\d+)\(\+(?P<dgsw>\d+)\) gif=(?P<gif>\d+)\(\+(?P<dgif>\d+)\)"
    r".*?loader state=(?P<lstate>\d+) chan=(?P<lchan>\d+) alive=(?P<lalive>\d+) mainIters=(?P<iters>\d+)"
)

EE_CLOCK_HZ = 294_912_000.0


class Sample:
    __slots__ = (
        "presents", "entries", "pacewaits", "guest_pct", "pace_pct", "pres_pct",
        "cyc", "dcyc", "gs", "gsw", "dgsw", "gif", "dgif",
        "lstate", "lalive", "iters",
    )

    def __init__(self, m):
        self.presents = int(m.group("presents"))
        self.entries = int(m.group("entries"))
        self.pacewaits = int(m.group("pacewaits"))
        self.guest_pct = float(m.group(5))
        self.pace_pct = float(m.group(7))
        self.pres_pct = float(m.group(9))
        self.cyc = int(m.group("cyc"))
        self.dcyc = int(m.group("dcyc"))
        self.gs = float(m.group("gs"))
        self.gsw = int(m.group("gsw"))
        self.dgsw = int(m.group("dgsw"))
        self.gif = int(m.group("gif"))
        self.dgif = int(m.group("dgif"))
        self.lstate = int(m.group("lstate"))
        self.lalive = int(m.group("lalive"))
        self.iters = int(m.group("iters"))


def read_samples(path):
    out = []
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if "[turncost]" not in line:
                continue
            m = LINE_RE.search(line)
            if m:
                out.append(Sample(m))
    return out


def report(path, samples, quiet=False):
    if not samples:
        print(f"{path}: no [turncost] lines")
        return 1

    # Wall seconds per sample interval = emulated cycles / (g/s * clock).
    rows = []
    artefacts = 0
    for prev, cur in zip(samples, samples[1:]):
        if cur.gs <= 0:
            continue
        # A sample pair printed within the same instant makes the derived g/s explode
        # (guestS/wallS with wallS ~ 0). Physically the emulated clock cannot run far ahead of
        # real time, so anything above this is an artifact of the 200-present sampling, not a
        # speed-up. Counted separately so it cannot flatter the summary.
        if cur.gs > 20.0:
            artefacts += 1
            continue
        dcyc = cur.cyc - prev.cyc
        if dcyc <= 0:
            continue
        wall = dcyc / (cur.gs * EE_CLOCK_HZ)
        rows.append(
            {
                "wall": wall,
                "gs": cur.gs,
                "fps": 60.0 * cur.gs,
                "entries_s": (cur.entries - prev.entries) / wall if wall > 0 else 0,
                "gsw_s": (cur.gsw - prev.gsw) / wall if wall > 0 else 0,
                "gif_s": (cur.gif - prev.gif) / wall if wall > 0 else 0,
                "guest_pct": cur.guest_pct,
                "pace_pct": cur.pace_pct,
                "pres_pct": cur.pres_pct,
                "lstate": cur.lstate,
                "iters_s": (cur.iters - prev.iters) / wall if wall > 0 else 0,
            }
        )

    total_wall = sum(r["wall"] for r in rows)
    span_gs = [r["gs"] for r in rows]
    span_fps = [r["fps"] for r in rows]

    print(f"== {path}")
    print(f"   samples={len(samples)}  covered wall={total_wall:.1f}s  sampling artifacts excluded={artefacts}")
    print(f"   g/s   min={min(span_gs):.3f} median={sorted(span_gs)[len(span_gs)//2]:.3f} max={max(span_gs):.3f}")
    print(f"   FPS   min={min(span_fps):.1f} median={sorted(span_fps)[len(span_fps)//2]:.1f} max={max(span_fps):.1f}   (= 60 * g/s)")
    print(f"   split guest={samples[-1].guest_pct:.1f}% paceWait={samples[-1].pace_pct:.1f}% presenter={samples[-1].pres_pct:.1f}%")
    print(f"   last  cyc={samples[-1].cyc} entries={samples[-1].entries} loader state={samples[-1].lstate} mainIters={samples[-1].iters}")

    if not quiet:
        # Coarse timeline: group consecutive samples by loader state and g/s band.
        print("   timeline (wall offset, g/s, fps, guest/pace/pres %, entries/s, gsw/s, gif/s, loader):")
        offset = 0.0
        bucket = None
        agg = []

        def flush(bucket, agg, offset_start, offset_end):
            if not agg:
                return
            n = len(agg)
            avg = lambda k: sum(r[k] for r in agg) / n
            print(
                f"     {offset_start:7.1f}s..{offset_end:7.1f}s  g/s={avg('gs'):.3f}  fps={avg('fps'):5.1f}"
                f"  guest={avg('guest_pct'):5.1f}% pace={avg('pace_pct'):5.1f}% pres={avg('pres_pct'):4.1f}%"
                f"  ent/s={avg('entries_s'):8.0f}  gsw/s={avg('gsw_s'):10.0f}  gif/s={avg('gif_s'):7.0f}"
                f"  loader={bucket}"
            )

        start = 0.0
        for r in rows:
            band = "fast" if r["gs"] >= 0.5 else ("mid" if r["gs"] >= 0.1 else "slow")
            key = (r["lstate"], band)
            if bucket is None:
                bucket, agg, start = key, [r], offset
            elif key != bucket:
                flush(bucket, agg, start, offset)
                bucket, agg, start = key, [r], offset
            else:
                agg.append(r)
            offset += r["wall"]
        flush(bucket, agg, start, offset)

    return 0


def compare(path_a, path_b, quiet=False):
    """Side-by-side phase comparison of two runs (before / after)."""
    sa, sb = read_samples(path_a), read_samples(path_b)
    if not sa or not sb:
        print("compare needs [turncost] lines in both logs")
        return 1

    def overall(s):
        # Clamp the same sampling artifact the timeline uses, or one degenerate pair flatters
        # "max" by five orders of magnitude.
        gs = [x.gs for x in s if 0.0 < x.gs <= 20.0]
        return {
            "g/s median": sorted(gs)[len(gs) // 2] if gs else 0.0,
            "g/s p90": sorted(gs)[int(len(gs) * 0.9)] if gs else 0.0,
            "g/s max": max(gs) if gs else 0.0,
            "entries": s[-1].entries,
            "gsw": s[-1].gsw,
            "gif": s[-1].gif,
            "mainIters": s[-1].iters,
            "loader": s[-1].lstate,
            "guest%": s[-1].guest_pct,
            "pace%": s[-1].pace_pct,
        }

    a, b = overall(sa), overall(sb)
    print(f"== compare\n   A = {path_a}\n   B = {path_b}\n")
    print(f"   {'metric':<14} {'A':>12} {'B':>12}   change")
    for k in a:
        av, bv = a[k], b[k]
        if isinstance(av, float):
            chg = f"{bv / av:.2f}x" if av else "n/a"
            print(f"   {k:<14} {av:>12.3f} {bv:>12.3f}   {chg}")
        else:
            print(f"   {k:<14} {av:>12} {bv:>12}   {bv - av:+d}")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("logs", nargs="+")
    p.add_argument("--quiet", action="store_true", help="summary only, no timeline")
    p.add_argument("--compare", action="store_true", help="compare exactly two logs (A before, B after)")
    args = p.parse_args(argv)

    if args.compare:
        if len(args.logs) != 2:
            print("--compare takes exactly two logs: <before> <after>")
            return 2
        return compare(args.logs[0], args.logs[1])

    rc = 0
    for path in args.logs:
        rc |= report(path, read_samples(path), args.quiet)
        print()
    return rc


if __name__ == "__main__":
    sys.exit(main())
