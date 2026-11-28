#!/usr/bin/env python3
"""Build a reverse call graph over the generated corpus and walk callers upward.

Usage: caller_chain.py <target-hex> [maxdepth]
Prints every caller chain from the target up to the first function outside the
target's own 0x10000 page block, which is how a library-internal routine is
traced to the game code that invokes it.
"""
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "output_dense")

# Each generated file declares its own entry address in a comment header:
#   // Address: 0x19a9c0 - 0x19a9f0
ADDR_RE = re.compile(r"^// Address: 0x([0-9a-f]+)", re.MULTILINE)
EDGE_RE = re.compile(r"ctx->pc = 0x([0-9a-fA-F]{5,8})u;")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    target = int(sys.argv[1], 16)
    maxdepth = int(sys.argv[2]) if len(sys.argv) > 2 else 8

    edges = {}          # callee -> set(caller_entry)
    entries = []        # (entry, path)
    for name in sorted(os.listdir(ROOT)):
        if not name.endswith(".cpp"):
            continue
        path = os.path.join(ROOT, name)
        try:
            with open(path, "r", encoding="utf-8", errors="ignore") as fh:
                text = fh.read()
        except OSError:
            continue
        m = ADDR_RE.search(text)
        if not m:
            continue
        entry = int(m.group(1), 16)
        entries.append((entry, name))
        for callee in EDGE_RE.findall(text):
            edges.setdefault(int(callee, 16), set()).add(entry)

    # callers of a target, by entry address
    seen = {target}
    frontier = [(target, [target])]
    print(f"target 0x{target:08X}")
    for depth in range(1, maxdepth + 1):
        nxt = []
        for addr, chain in frontier:
            for caller in sorted(edges.get(addr, ())):
                if caller in seen:
                    continue
                seen.add(caller)
                newchain = chain + [caller]
                print("  " * (depth - 1) + " <- " + " <- ".join(f"0x{a:08X}" for a in reversed(newchain)))
                nxt.append((caller, newchain))
        if not nxt:
            break
        frontier = nxt
    return 0


if __name__ == "__main__":
    sys.exit(main())
