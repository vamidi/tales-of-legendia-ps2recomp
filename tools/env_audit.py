#!/usr/bin/env python3
"""env_audit.py - inventory every std::getenv() in the port, without changing code.

Why: the boot-speed work found `std::getenv` calls on the hottest path in the
runtime (the per-safe-point hook that decides the emulated clock). UCRT getenv
takes the environment lock and linearly scans `_environ` on every call, so a
read inside a per-guest-edge or per-draw path is a performance defect, not just
a style problem. This tool answers, mechanically:

  * every variable name and every site (file:line),
  * which function the site lives in,
  * whether the read is hoisted (`static const` -> read once) or not,
  * how the value is used (presence test, default-on opt-out, or a value read),
  * whether the name appears anywhere else (docs, tools, console, scripts),
  * and which sites are in a hot path.

Usage:
    python tools/env_audit.py scan                  # write docs/env-vars.json + .md
    python tools/env_audit.py hot                   # only non-hoisted sites
    python tools/env_audit.py refs TOL_TRACE_PC     # where else the name appears
    python tools/env_audit.py scan --markdown       # print the table instead of writing

Read-only: it never edits source. The classified audit (A REQUIRED .. F DANGEROUS)
is written by hand into docs/env-vars.md using this output as the inventory.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from collections import defaultdict

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

# Directories scanned for getenv sites, in priority order.
SOURCE_ROOTS = [
    "src",
    os.path.join("thirdparty", "PS2Recomp", "ps2xRuntime", "src"),
    os.path.join("thirdparty", "PS2Recomp", "ps2xIOP", "src"),
    os.path.join("thirdparty", "PS2Recomp", "ps2xRecomp", "src"),
]

# Where a name can also be referenced (to decide "is this documented / driven by tooling").
REFERENCE_ROOTS = ["docs", "tools", "console", ".opencode/skills"]
REFERENCE_FILE_GLOBS = (".md", ".py", ".ps1", ".bat", ".cmd", ".json", ".txt", ".toml")
ROOT_FILES = ["ps2_project_state.md", "AGENTS.md", "README.md"]

EXCLUDE_DIRS = {"build", "out", "data", "logs", ".git", "node_modules", "__pycache__"}

GETENV_RE = re.compile(r'\b(?:std::)?getenv\s*\(\s*"([A-Za-z0-9_]+)"')
# A function definition worth naming: return type + name + params, at low indent.
FUNC_RE = re.compile(
    r"^(?:[A-Za-z_][\w:<>,\*&\s]*?\s+)?(?P<name>[A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\([^;]*$"
)
NAMESPACE_RE = re.compile(r"^\s*namespace\s+([\w:]+)")

HOT_HINTS = (
    # Paths that run per guest instruction / per backward edge / per inter-function call.
    "eeCheckpointDue",
    "checkpointDue",
    "accountCycles",
    "dispatchGuestBranch",
    "Store32",
    "Store64",
    "Store128",
    "processGIFPacket",
    "processDueDeadlines",
    # GS front-end / backend functions that run per primitive or per GIF packet.
    "onPrimitive",
    "onRegisterWrite",
    "draw",
    "flush",
    "present",
)


def iter_sources():
    for rel in SOURCE_ROOTS:
        base = os.path.join(ROOT, rel)
        if not os.path.isdir(base):
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
            for fn in filenames:
                if fn.endswith((".cpp", ".cc", ".cxx", ".c", ".h", ".hpp")):
                    yield os.path.join(dirpath, fn)


def enclosing_function(lines: list[str], index: int) -> tuple[str, str]:
    """Best-effort: the nearest preceding function signature and its namespace."""
    namespace = ""
    for i in range(index, -1, -1):
        m = NAMESPACE_RE.match(lines[i])
        if m:
            namespace = m.group(1)
            break
    for i in range(index, max(-1, index - 400), -1):
        line = lines[i]
        if not line or line[0] in " \t}/#":
            continue
        m = FUNC_RE.match(line.rstrip())
        if m and m.group("name") not in ("if", "for", "while", "switch", "return", "catch"):
            name = m.group("name")
            return name, namespace
    return "?", namespace


def classify_sense(lines: list[str], index: int) -> str:
    """`opt-in` (!= nullptr), `opt-out` (== nullptr), `value` (parsed), `other`."""
    window = " ".join(l.strip() for l in lines[index : index + 4])
    if re.search(r"==\s*nullptr", window):
        return "opt-out"
    if re.search(r"!=\s*nullptr", window):
        return "opt-in"
    if re.search(r"\b(std::string|atoi|atol|atoll|strtoul|strtoull|strtol|strtod|strcmp|strncmp)\b", window):
        return "value"
    if re.search(r"!=|==", window):
        return "value"
    return "other"


def is_hoisted(lines: list[str], index: int) -> bool:
    """Runs once, or per call?

    Hoisted forms in this tree, all of which must come back True:
        static const bool x = std::getenv("V") != nullptr;
        static const uint32_t x = [] { ... std::getenv("V") ... }();
    Not hoisted (per call, a hot-path cost when the caller is hot):
        if (std::getenv("V") != nullptr)
        if (const char *p = std::getenv("V"); p != nullptr)
        const bool x = std::getenv("V") != nullptr;

    Implementation: take the statement that contains the getenv (from the last `;`
    before it) inside a small window and look for `static` in it. Heuristic, but it
    handles the multi-line `static ... = [] { ... }();` initialisers that a plain
    line-back scan misses.
    """
    window = "\n".join(lines[max(0, index - 6) : index + 1])
    here = window.rfind("getenv")
    cut = window.rfind(";", 0, here)
    statement = window[cut + 1 :] if cut >= 0 else window
    return bool(re.search(r"\bstatic\b", statement))


def collect_sites():
    sites = []
    for path in iter_sources():
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                lines = fh.read().splitlines()
        except OSError:
            continue
        rel = os.path.relpath(path, ROOT).replace("\\", "/")
        for i, line in enumerate(lines):
            if "getenv" not in line:
                continue
            for m in GETENV_RE.finditer(line):
                func, ns = enclosing_function(lines, i)
                sites.append(
                    {
                        "name": m.group(1),
                        "file": rel,
                        "line": i + 1,
                        "function": f"{ns}::{func}" if ns else func,
                        "hoisted": is_hoisted(lines, i),
                        "sense": classify_sense(lines, i),
                    }
                )
    return sites


def collect_references(names: set[str]) -> dict[str, list[str]]:
    """Where else each name appears (outside the site itself), for the keep/remove rule."""
    refs: dict[str, list[str]] = defaultdict(list)
    if not names:
        return refs
    pattern = re.compile(r"\b(" + "|".join(sorted(names, key=len, reverse=True)) + r")\b")
    seen = set()

    def scan_file(path: str) -> None:
        if path in seen:
            return
        # Never count the audit's own output as a reference, or every variable looks documented.
        base = os.path.basename(path)
        if base.startswith("env-vars"):
            return
        seen.add(path)
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        except OSError:
            return
        for m in pattern.finditer(text):
            rel = os.path.relpath(path, ROOT).replace("\\", "/")
            if rel in refs[m.group(1)]:
                continue
            refs[m.group(1)].append(rel)

    for root in REFERENCE_ROOTS:
        base = os.path.join(ROOT, root)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
            for fn in filenames:
                if fn.endswith(REFERENCE_FILE_GLOBS):
                    scan_file(os.path.join(dirpath, fn))
    for fn in ROOT_FILES:
        p = os.path.join(ROOT, fn)
        if os.path.isfile(p):
            scan_file(p)
    return refs


def summarise(sites):
    by_name = defaultdict(list)
    for s in sites:
        by_name[s["name"]].append(s)
    unhoisted = [s for s in sites if not s["hoisted"]]
    hot = [
        s
        for s in unhoisted
        if any(h.lower() in s["function"].lower() for h in HOT_HINTS)
    ]
    return by_name, unhoisted, hot


def markdown_table(sites, refs):
    by_name, _, _ = summarise(sites)
    out = []
    out.append("| variable | sites | hoisted | sense | functions | referenced elsewhere |")
    out.append("|---|---|---|---|---|---|")
    for name in sorted(by_name):
        group = by_name[name]
        hoisted = "yes" if all(s["hoisted"] for s in group) else ("mixed" if any(s["hoisted"] for s in group) else "NO")
        senses = sorted({s["sense"] for s in group})
        funcs = sorted({s["function"] for s in group})[:4]
        if len({s["function"] for s in group}) > 4:
            funcs.append("...")
        elsewhere = refs.get(name)
        ref_txt = ", ".join(elsewhere[:3]) + ("..." if elsewhere and len(elsewhere) > 3 else "") if elsewhere else "-"
        out.append(
            f"| `{name}` | {len(group)} | {hoisted} | {', '.join(senses)} | "
            f"{', '.join(f'`{f}`' for f in funcs)} | {ref_txt} |"
        )
    return "\n".join(out)


def cmd_scan(args):
    sites = collect_sites()
    names = {s["name"] for s in sites}
    refs = collect_references(names)
    by_name, unhoisted, hot = summarise(sites)

    print(f"getenv sites        : {len(sites)}")
    print(f"distinct variables  : {len(names)}")
    print(f"not hoisted         : {len(unhoisted)}")
    print(f"not hoisted in a hot-path function: {len(hot)}")
    for s in hot:
        print(f"  HOT  {s['file']}:{s['line']}  {s['function']}  {s['name']} ({s['sense']})")

    payload = {
        "site_count": len(sites),
        "variable_count": len(names),
        "unhoisted_count": len(unhoisted),
        "hot_count": len(hot),
        "variables": {
            name: {
                "sites": by_name[name],
                "referenced_elsewhere": refs.get(name, []),
            }
            for name in sorted(by_name)
        },
    }
    if args.markdown:
        print()
        print(markdown_table(sites, refs))
        return 0

    docs = os.path.join(ROOT, "docs")
    os.makedirs(docs, exist_ok=True)
    json_path = os.path.join(docs, "env-vars.json")
    md_path = os.path.join(docs, "env-vars-inventory.md")
    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=1, sort_keys=True)
    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("# getenv inventory (generated by tools/env_audit.py scan)\n\n")
        fh.write(
            f"{len(sites)} sites, {len(names)} distinct variables, "
            f"{len(unhoisted)} not hoisted, {len(hot)} not hoisted in a hot path.\n\n"
        )
        fh.write(markdown_table(sites, refs))
        fh.write("\n")
    print(f"\nwrote {os.path.relpath(json_path, ROOT)} and {os.path.relpath(md_path, ROOT)}")
    return 0


def cmd_hot(args):
    sites = collect_sites()
    _, unhoisted, hot = summarise(sites)
    print(f"# not hoisted: {len(unhoisted)} of {len(sites)} sites\n")
    current = None
    for s in sorted(unhoisted, key=lambda x: (x["file"], x["line"])):
        if s["file"] != current:
            current = s["file"]
            print(f"\n{current}")
        flag = "HOT " if s in hot else "    "
        print(f"  {flag} {s['line']:>6}  {s['function']:<44} {s['name']} ({s['sense']})")
    return 0


def cmd_refs(args):
    name = args.name
    resp = collect_references({name})
    hits = resp.get(name, [])
    if not hits:
        print(f"{name}: no references outside the getenv site")
        return 0
    print(f"{name}: {len(hits)} files")
    for h in hits:
        print(f"  {h}")
    return 0


def classify(sites, refs):
    """Evidence-based category for one variable (mission categories A-F).

    The rules use only what is on disk: how the value is used, whether the read is hoisted, whether the
    name appears anywhere else, and whether the site sits in a hot-path function. They deliberately do not
    guess at intent - a decision that needs the code path traced stays a candidate, not a removal.
    """
    hoisted = all(s["hoisted"] for s in sites)
    senses = {s["sense"] for s in sites}
    funcs = {s["function"] for s in sites}
    hot = any(
        (not s["hoisted"]) and any(h.lower() in s["function"].lower() for h in HOT_HINTS)
        for s in sites
    )
    referenced = bool(refs)
    name = sites[0]["name"]

    if hot:
        return "F", "hoist (per-call getenv on a hot path: 3.6 us/call standalone)"
    if "opt-out" in senses:
        return "F", "keep; it disables a default-on fix - document, never flip silently"
    if any(k in name for k in ("DUMP", "WATCH", "STALL", "POKE", "JOBFIX", "AUTO_", "FORCE_", "TRY_", "SLOT38")):
        return "C", "development-only switch; candidate removal once its code path is traced"
    if "TRACE" in name or "HOT" in name or "HIST" in name or "PROFILE" in name:
        return "B", "keep; active debugging instrument"
    if not referenced:
        # Single, undocumented site. This is NOT evidence of obsolescence: TOL_GS_WORKER and TOL_GFX_NO_WINDOW
        # look identical by this measure and are load-bearing features. Trace the code path first.
        return "A", "keep; undocumented - add a line to docs/env-vars.md"
    return "A", "keep"


def cmd_classify(args):
    sites = collect_sites()
    names = {s["name"] for s in sites}
    refs = collect_references(names)
    by_name = defaultdict(list)
    for s in sites:
        by_name[s["name"]].append(s)

    rows = []
    for name in sorted(by_name):
        group = by_name[name]
        cat, action = classify(group, refs.get(name, []))
        hot = any(
            (not s["hoisted"]) and any(h.lower() in s["function"].lower() for h in HOT_HINTS)
            for s in group
        )
        hoisted = "yes" if all(s["hoisted"] for s in group) else ("mixed" if any(s["hoisted"] for s in group) else "NO")
        rows.append(
            {
                "name": name,
                "cat": cat,
                "action": action,
                "sites": len(group),
                "hoisted": hoisted,
                "hot": hot,
                "sense": ",".join(sorted({s["sense"] for s in group})),
                "refs": refs.get(name, []),
                "funcs": sorted({s["function"] for s in group}),
                "where": f"{group[0]['file']}:{group[0]['line']}",
            }
        )

    counts = defaultdict(int)
    for r in rows:
        counts[r["cat"]] += 1

    out = []
    out.append("# Environment variables - classified audit\n")
    out.append(
        "Generated by `python tools/env_audit.py classify`. "
        f"{len(sites)} `getenv` sites, {len(rows)} distinct variables.\n"
    )
    out.append(
        "Categories: **A** required, **B** active debugging, **C** development only, **D** obsolete, "
        "**E** redundant, **F** potentially dangerous.\n"
    )
    out.append("| category | variables |\n|---|---|")
    for cat in "ABCDEF":
        out.append(f"| {cat} | {counts.get(cat, 0)} |")
    out.append("")
    out.append(
        "Nothing is removed by this pass. The classification is evidence-based: how the value is used, whether\n"
        "the read is hoisted, whether the name appears in `docs/`, `tools/`, `console/` or the state file, and\n"
        "whether the site is in a hot-path function. It deliberately makes no claim about obsolescence, because\n"
        "`TOL_GS_WORKER` and `TOL_GFX_NO_WINDOW` are indistinguishable from a dead switch under any static rule\n"
        "and are both load-bearing.\n"
    )
    out.append(
        "Removal protocol for any row below: (1) grep every reference, (2) trace the code path the `getenv`\n"
        "guards, (3) check `tools/`, `console/` and the state file for a workflow that sets it, (4) only then\n"
        "delete the read together with its dead branch, (5) rebuild and re-run the regression list in\n"
        "`console/STATE.md`.\n"
    )
    out.append(
        "The actionable subset is the **hot** column: a per-call `getenv` costs 3.6 us standalone (measured with\n"
        "114 environment entries) and `TOL_TRACE_SPIN` + `TOL_NO_CKPT_FADE` alone were ~10 % of every guest safe\n"
        "point until they were hoisted. Those rows name every remaining per-item read.\n"
    )
    for cat in "ABCDEF":
        group = [r for r in rows if r["cat"] == cat]
        if not group:
            continue
        out.append(f"\n## {cat}\n")
        out.append("| variable | sites | hoisted | sense | hot | referenced | first site | action |")
        out.append("|---|---|---|---|---|---|---|---|")
        for r in sorted(group, key=lambda x: x["name"]):
            ref = "-"
            if r["refs"]:
                ref = ", ".join(r["refs"][:2]) + ("+" if len(r["refs"]) > 2 else "")
            out.append(
                f"| `{r['name']}` | {r['sites']} | {r['hoisted']} | {r['sense']} | "
                f"{'YES' if r['hot'] else ''} | {ref} | `{r['where']}` | {r['action']} |"
            )
    text = "\n".join(out) + "\n"

    if args.markdown:
        print(text)
        return 0
    path = os.path.join(ROOT, "docs", "env-vars.md")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)
    print(f"wrote {os.path.relpath(path, ROOT)}  ({len(rows)} variables, "
          f"A={counts.get('A',0)} B={counts.get('B',0)} C={counts.get('C',0)} "
          f"D={counts.get('D',0)} E={counts.get('E',0)} F={counts.get('F',0)})")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("scan", help="inventory every site; write docs/env-vars.json + docs/env-vars-inventory.md")
    sp.add_argument("--markdown", action="store_true", help="print the table instead of writing files")
    sp.set_defaults(func=cmd_scan)

    sp = sub.add_parser("hot", help="list sites that are not hoisted, flagging hot-path functions")
    sp.set_defaults(func=cmd_hot)

    sp = sub.add_parser("refs", help="where a variable name is referenced outside its getenv site")
    sp.add_argument("name")
    sp.set_defaults(func=cmd_refs)

    sp = sub.add_parser("classify", help="write docs/env-vars.md: every variable in categories A-F with a decision")
    sp.add_argument("--markdown", action="store_true", help="print instead of writing the file")
    sp.set_defaults(func=cmd_classify)

    args = p.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
