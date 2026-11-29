#!/usr/bin/env python3
"""hostprof.py - read the host instruction-pointer profile (TOL_SAMPLE_HOST).

The profiler in `src/runtime/host_profiler.cpp` suspends the busiest process thread, reads its RIP and resolves
it through the PDB, printing a cumulative report every N seconds:

    [hostprof] sampling every 2 ms, reporting every 10 s
    [hostprof] cumulative samples=48213 dropped=0
    [hostprof]    12.3%    5929  tol.exe!FUN_001f74e0_0x1f74e0+0x1A2 (FUN_001f74e0_0x1f74e0.cpp:411)

This tool takes the last cumulative block, prints it, and groups it two ways that answer different questions:

  * by module  - is the time in tol.exe (recompiled guest + our runtime) or in a driver?
  * by symbol  - which function; and with `--lines`, which source line inside it.

A *guest-PC* profile cannot do this: the generated code stores `ctx->pc` before every instruction, so a guest
sample reports the guest's instruction whatever the host is busy with. Only the host RIP separates
"the emitted ctx->pc store" from "the runtime call behind it".

Usage:
    python tools/hostprof.py console/runs/latest.log
    python tools/hostprof.py console/runs/latest.log --lines --top 30
"""

from __future__ import annotations

import argparse
import bisect
import os
import re
import sys
from collections import defaultdict

HEADER_RE = re.compile(
    r"\[hostprof\]\s+(?:cumulative|final)\s+samples=(?P<samples>\d+)\s+dropped=(?P<dropped>\d+)"
)

MAP_LINE_RE = re.compile(
    r"^\s+([0-9a-fA-F]{4}):([0-9a-fA-F]{8})\s+(\S+)\s+([0-9a-fA-F]{16})\s+(\S+)\s*$"
)


class LdMap:
    """Address -> symbol from lld's /MAP file.

    A fallback for when DbgHelp cannot resolve an address: every public symbol with its absolute VA and the
    object it came from, so `tol_generated:FUN_001f74e0_0x1f74e0.cpp.obj` still answers "which function".
    Also names ps2_runtime functions, which carry no CodeView in this build.
    """

    def __init__(self, path):
        self.starts = []
        self.rows = []
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = MAP_LINE_RE.match(line)
                if not m:
                    continue
                try:
                    va = int(m.group(4), 16)
                except ValueError:
                    continue
                obj = m.group(5)
                # Only the contributing object name matters; the mangled name is demangled below.
                obj = obj.split(":", 1)[-1] if ":" in obj else obj
                self.starts.append(va)
                self.rows.append((va, m.group(3), obj))
        order = sorted(range(len(self.starts)), key=lambda i: self.starts[i])
        self.starts = [self.starts[i] for i in order]
        self.rows = [self.rows[i] for i in order]

    @staticmethod
    def readable(mangled):
        """`?FUN_001f74e0_0x1f74e0@@YAX...` -> `FUN_001f74e0_0x1f74e0`; `?foo@Bar@@...` -> `Bar::foo`."""
        if not mangled.startswith("?"):
            return mangled
        body = mangled[1:]
        if "@@" in body:
            parts = body.split("@@", 1)[0].split("@")
        else:
            parts = body.split("@")
        parts = [p for p in parts if p]
        if not parts:
            return mangled
        # MSVC layout is ?func@Class@Namespace@@..., i.e. innermost first.
        if len(parts) == 1:
            return parts[0]
        return "::".join(reversed(parts[1:])) + "::" + parts[0]

    def lookup(self, addr):
        i = bisect.bisect_right(self.starts, addr) - 1
        if i < 0:
            return None, 0, None
        va, mangled, obj = self.rows[i]
        # A symbol runs until the next symbol; the last one in a section just clamps.
        nxt = self.starts[i + 1] if i + 1 < len(self.starts) else addr + 1
        if va <= addr < nxt:
            return self.readable(mangled), addr - va, obj
        return None, 0, None
SITE_RE = re.compile(
    r"\[hostprof\]\s+(?P<pct>[\d.]+)%\s+(?P<count>\d+)\s+(?:0x(?P<addr>[0-9A-Fa-f]+)\s+)?"
    r"(?P<sym>.+?)(?:\s+\((?P<file>[^:()]+):(?P<line>\d+)\))?\s*$"
)


def parse(path):
    """Return (samples, dropped, [(count, symbol, file, line)]) from the LAST cumulative/final block."""
    best = None
    current = None
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            h = HEADER_RE.search(line)
            if h:
                current = {
                    "samples": int(h.group("samples")),
                    "dropped": int(h.group("dropped")),
                    "sites": [],
                }
                best = current
                continue
            s = SITE_RE.search(line)
            if s and current is not None:
                current["sites"].append(
                    (
                        int(s.group("count")),
                        s.group("sym").strip(),
                        (s.group("file") or "").strip(),
                        int(s.group("line")) if s.group("line") else 0,
                        int(s.group("addr"), 16) if s.group("addr") else 0,
                    )
                )
    return best


def split_symbol(sym):
    """'tol.exe!FUN_001f74e0_0x1f74e0+0x1A2' -> ('tol.exe', 'FUN_001f74e0_0x1f74e0')."""
    module = ""
    rest = sym
    if "!" in rest:
        module, rest = rest.split("!", 1)
    func = rest.split("+", 1)[0]
    return module, func


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("logs", nargs="+")
    p.add_argument("--top", type=int, default=25)
    p.add_argument("--lines", action="store_true", help="group to source line instead of function")
    p.add_argument("--map", default=None,
                   help="lld /MAP file for offline name resolution (default: build/tol2/src/runtime/tol.map)")
    args = p.parse_args(argv)

    map_path = args.map
    if map_path is None:
        candidate = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                                 "build", "tol2", "src", "runtime", "tol.map")
        if os.path.isfile(candidate):
            map_path = candidate
    ldmap = None
    if map_path and os.path.isfile(map_path):
        try:
            ldmap = LdMap(map_path)
        except OSError:
            ldmap = None

    rc = 0
    for path in args.logs:
        block = parse(path)
        if not block or not block["sites"]:
            print(f"{path}: no [hostprof] block (run with TOL_SAMPLE_HOST=1)")
            rc = 1
            continue

        total = block["samples"]
        listed = sum(c for c, _, _, _, _ in block["sites"])

        # Prefer the in-process DbgHelp name (it has file:line); fall back to the map, which also covers
        # ps2_runtime symbols that carry no CodeView.
        resolved = []
        for count, sym, file, line, addr in block["sites"]:
            label = sym
            if ldmap is not None and addr:
                name, offset, obj = ldmap.lookup(addr)
                if name:
                    map_label = f"{name}+0x{offset:X}"
                    if obj:
                        map_label += f" [{obj}]"
                    # Use the map label when DbgHelp produced only "module+0xADDR".
                    if "!" not in sym or sym.split("!")[-1].startswith("0x"):
                        label = map_label
            resolved.append((count, label, file, line, addr))

        print(f"== {path}")
        print(f"   samples={total} dropped={block['dropped']} listed={listed} "
              f"({100.0 * listed / total if total else 0:.1f}% of samples in the printed top-N)"
              f"{'' if ldmap else '   (no map: names as printed by the runtime)'}")

        print("\n   by module")
        by_module = defaultdict(int)
        for count, sym, _, _, _ in resolved:
            module, _ = split_symbol(sym)
            by_module[module or "<unknown>"] += count
        for module, count in sorted(by_module.items(), key=lambda kv: -kv[1]):
            print(f"   {100.0 * count / total if total else 0:5.1f}%  {count:8d}  {module}")

        key = (lambda t: (t[1], t[2], t[3])) if args.lines else (lambda t: t[1])
        grouped = defaultdict(int)
        sample = {}
        for count, sym, file, line, _ in resolved:
            k = key((count, sym, file, line))
            grouped[k] += count
            if k not in sample:
                sample[k] = (sym, file, line)

        print(f"\n   by {'source line' if args.lines else 'function'}")
        for k, count in sorted(grouped.items(), key=lambda kv: -kv[1])[: args.top]:
            share = 100.0 * count / total if total else 0.0
            sym, file, line = sample[k]
            where = f"  ({file}:{line})" if file and args.lines else ""
            print(f"   {share:5.1f}%  {count:8d}  {sym}{where}")
        print()
    return rc


if __name__ == "__main__":
    sys.exit(main())
