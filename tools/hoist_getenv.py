#!/usr/bin/env python3
"""hoist_getenv.py - move per-call `std::getenv` presence tests to file-scope statics.

The audit (`tools/env_audit.py`) and the host profile both point at the same defect class: a diagnostic
`if (std::getenv("X") != nullptr)` placed in a function that runs per instruction, per IO access or per
syscall. A UCRT `getenv` scans the whole environment block on every call - measured 3.56 us with 114
entries - so such a check can consume the majority of a hot loop. Hoisting it is exact, not a cache: nothing
in this process calls setenv/_putenv, so the value cannot change after startup.

The transform is deliberately narrow, so it is safe to review line by line:
  * only presence tests (`getenv("X") != nullptr` / `== nullptr`) are rewritten,
  * a value read (`const char *v = getenv("X")`) is left alone,
  * one block of `static const bool sDiag_X = getenv("X") != nullptr;` is inserted after the last `#include`
    of the file, so no function-scope statement boundaries are touched,
  * every rewritten expression keeps its polarity.

Usage:
    python tools/hoist_getenv.py --dry-run  thirdparty/PS2Recomp/ps2xIOP/src/lle/iop.cpp
    python tools/hoist_getenv.py            thirdparty/PS2Recomp/ps2xIOP/src/lle/iop.cpp [...]
"""

from __future__ import annotations

import argparse
import re
import sys

TEST_RES = (
    (re.compile(r'std::getenv\("([A-Za-z0-9_]+)"\)\s*!=\s*nullptr'), "on"),
    (re.compile(r'std::getenv\("([A-Za-z0-9_]+)"\)\s*==\s*nullptr'), "off"),
)


def hoist(path, dry_run=False):
    with open(path, "r", encoding="utf-8") as fh:
        text = fh.read()
    original = text

    # A UTF-8 BOM is not a directive/comment/blank line, so an unhandled BOM makes the header scan stop at
    # index 0 and the declaration block is inserted above the #include lines (measured: "use of undeclared
    # identifier 'std'" in ps2_gif_arbiter.cpp). Strip it here and put it back on write.
    had_bom = text.startswith("\ufeff")
    if had_bom:
        text = text[1:]

    names = []
    for regex, _ in TEST_RES:
        for match in regex.finditer(text):
            name = match.group(1)
            if name not in names:
                names.append(name)

    if not names:
        print(f"{path}: no per-call presence tests")
        return 0

    for regex, _ in TEST_RES:
        text = regex.sub(lambda m: f"sDiag_{m.group(1)}" if m.group(0).find("!=") >= 0 else f"!sDiag_{m.group(1)}",
                         text)

    # Insert the declaration block inside the file's TOP header region: the leading run of blank lines, comments
    # and preprocessor directives. A plain "after the last #include" is wrong - kernel.cpp includes a generated
    # .inc inside a function body, and a naive scan lands the block in the middle of an initialiser list.
    lines = text.split("\n")
    insert_at = 0
    for index, line in enumerate(lines):
        trimmed = line.strip()
        if not trimmed or trimmed.startswith(("#", "//", "/*", "*")):
            insert_at = index + 1
            continue
        break
    block = [
        "",
        "// Hoisted by tools/hoist_getenv.py: these functions run per instruction / per IO access / per syscall,",
        "// and std::getenv scans the whole environment block on every call (3.56 us/call with 114 entries).",
        "// Nothing in this process calls setenv/_putenv, so reading once is exact.",
    ]
    for name in names:
        block.append(f"static const bool sDiag_{name} = std::getenv(\"{name}\") != nullptr;")
    lines[insert_at:insert_at] = block
    text = "\n".join(lines)
    if had_bom:
        text = "\ufeff" + text

    # `original` still carries the BOM, and so does `text` again at this point, so this compares like with like.
    changed = text != original
    print(f"{path}: {len(names)} test(s) hoisted -> {', '.join('sDiag_' + n for n in names)}")
    if dry_run:
        return 0
    if changed:
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text)
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("files", nargs="+")
    p.add_argument("--dry-run", action="store_true")
    args = p.parse_args(argv)
    rc = 0
    for path in args.files:
        try:
            rc |= hoist(path, args.dry_run)
        except OSError as exc:
            print(f"{path}: {exc}")
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
