#!/usr/bin/env python3
"""sample_profile.py - read the runtime's time-weighted guest-PC profile.

`TOL_SAMPLE_MOVIE=<seconds>` makes the EE run loop record the running guest PC at a wall-clock cadence
and print the top sites per window:

    [sample] every=5s samples=29311 wall=5.002s cyc=... g/s=0.010
    [sample]   tid=1 pc=0x00109144 n=4102 (14.0%)
    ...

This tool sums those windows and resolves each pc through a Ghidra map CSV
(`Name,Start,End,Size`, End exclusive), so the profile answers "which guest function owns the CPU
time" rather than "which pc is counted most often". That distinction matters: the count-weighted
histogram (TOL_PCHIST) ranked the LZSS loop first, while the time-weighted one is what says where
the wall second actually goes.

Usage:
    python tools/sample_profile.py console/runs/latest.log
    python tools/sample_profile.py a.log b.log --map config/map.csv --top 25
"""

from __future__ import annotations

import argparse
import bisect
import os
import re
import sys
from collections import defaultdict

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

HEADER_RE = re.compile(
    r"\[sample\]\s+(?:every=(?P<every>\d+)s|updates\s+\d+->\d+)\s+samples=(?P<samples>\d+)\s+"
    r"wall=(?P<wall>[\d.]+)s\s+cyc=(?P<cyc>\d+)\s+g/s=(?P<gs>[\d.]+)"
)
SITE_RE = re.compile(r"\[sample\]\s+tid=(?P<tid>-?\d+)\s+pc=0x(?P<pc>[0-9A-Fa-f]+)\s+n=(?P<n>\d+)\s+\((?P<pct>[\d.]+)%\)")


class MapIndex:
    """Name lookup over a Ghidra map CSV (rows sorted or not).

    The corpus map also carries Ghidra *label* rows inside a function (`caseD_6`, `switchD_1`, `default`,
    `label_...`). A pc that lands in one of those is not a function of its own, so they are skipped here:
    the lookup answers "which function owns this address", which is what a profile should report.
    """

    LABEL_RE = re.compile(r"^(caseD?|switchD?|default|label|LAB_|joined_|code_r|unique_|thunk_|entry)")

    def __init__(self, path):
        self.starts = []
        self.rows = []
        skipped = 0
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            header = fh.readline()
            if "Start" not in header:
                raise SystemExit(f"{path}: expected a header with Start/End, got {header!r}")
            for line in fh:
                parts = line.rstrip("\n").split(",")
                if len(parts) < 4:
                    continue
                name, start, end = parts[0], parts[1], parts[2]
                try:
                    s = int(start, 16) if start.lower().startswith("0x") else int(start)
                    e = int(end, 16) if end.lower().startswith("0x") else int(end)
                except ValueError:
                    continue
                if self.LABEL_RE.match(name):
                    skipped += 1
                    continue
                self.starts.append(s)
                self.rows.append((s, e, name))
        self.skipped = skipped
        order = sorted(range(len(self.starts)), key=lambda i: self.starts[i])
        self.starts = [self.starts[i] for i in order]
        self.rows = [self.rows[i] for i in order]

    def lookup(self, pc):
        i = bisect.bisect_right(self.starts, pc) - 1
        if i < 0:
            return None, 0
        s, e, name = self.rows[i]
        if pc < e:
            return name, pc - s
        return None, 0


def parse(path):
    windows = []
    cur = None
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if "[sample]" not in line:
                continue
            m = HEADER_RE.search(line)
            if m:
                cur = {"wall": float(m.group("wall")), "cyc": int(m.group("cyc")),
                       "gs": float(m.group("gs")), "samples": int(m.group("samples")), "sites": []}
                windows.append(cur)
                continue
            s = SITE_RE.search(line)
            if s and cur is not None:
                cur["sites"].append((int(s.group("tid")), int(s.group("pc"), 16), int(s.group("n"))))
    return windows


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("logs", nargs="+")
    p.add_argument("--map", default=os.path.join(ROOT, "config", "map.csv"),
                   help="Ghidra function map CSV (default config/map.csv)")
    p.add_argument("--top", type=int, default=20)
    args = p.parse_args(argv)

    index = MapIndex(args.map) if os.path.isfile(args.map) else None

    for path in args.logs:
        windows = parse(path)
        if not windows:
            print(f"{path}: no [sample] windows (run with TOL_SAMPLE_MOVIE=<seconds>)")
            continue

        # Each window prints its top 10 sites with raw counts AND the window's total sample count, so the
        # share of a listed site is exactly n / samples - no scaling or guessing is needed. Weight each
        # window's share by that window's wall duration to get time, which is what a profile is for.
        per_func = defaultdict(float)
        per_pc = defaultdict(float)
        total_secs = 0.0
        accounted_secs = 0.0
        for w in windows:
            if w["samples"] <= 0 or w["wall"] <= 0.0:
                continue
            total_secs += w["wall"]
            listed = 0
            for tid, pc, n in w["sites"]:
                secs = (n / w["samples"]) * w["wall"]
                listed += n
                per_pc[pc] += secs
                if index:
                    name, off = index.lookup(pc)
                    per_func[(name or "<unmapped>", (off // 16) * 16)] += secs
            accounted_secs += (listed / w["samples"]) * w["wall"]

        print(f"== {path}")
        print(f"   windows={len(windows)} wall={total_secs:.1f}s  top-10 coverage={100.0 * accounted_secs / total_secs if total_secs else 0:.1f}%")
        if total_secs > 0:
            print(f"   mean g/s={sum(w['gs'] * w['wall'] for w in windows if w['wall'] > 0) / total_secs:.3f}"
                  f"   mean fps={60.0 * sum(w['gs'] * w['wall'] for w in windows if w['wall'] > 0) / total_secs:.1f}")
        if index:
            print(f"   {'time%':>6}  {'seconds':>8}  {'function':<28} offset")
            for (name, off), secs in sorted(per_func.items(), key=lambda kv: -kv[1])[: args.top]:
                share = 100.0 * secs / total_secs if total_secs else 0.0
                print(f"   {share:5.1f}%  {secs:8.2f}s  {name:<28} +0x{off:04X}")
        else:
            for pc, secs in sorted(per_pc.items(), key=lambda kv: -kv[1])[: args.top]:
                share = 100.0 * secs / total_secs if total_secs else 0.0
                print(f"   {share:5.1f}%  {secs:8.2f}s  0x{pc:08X}")
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
