#!/usr/bin/env python3
"""Fail when the runtime defines an `a_*` symbol nothing else in the tree uses.

The A runtime links into every compiled program, so an orphaned export is
dead weight in the archive and a fiction for anyone reading `a_runtime.h`.
The first over-engineering sweep (f50bcdb) made the obvious cases `static`;
this check keeps the property instead of re-deriving it by hand.

Two classes are reported and only the first fails:

  * **dead** — nothing anywhere in the tree calls the symbol, not even the
    module that defines it. Remove it.
  * **in-file only** — the symbol is exported but referenced only from its
    own translation unit, so it could be `static` (this is the class the
    first over-engineering sweep, f50bcdb, cleared the obvious cases of).
    Listed for the next pass, not an error: turning one `static` changes a
    shared header, and a batch of them belongs in its own change.

A reference is a call, an address-taken use (`{"linalg_dot", bi_linalg_dot}`),
or a string the MLIR emitter turns into a call (`callI64("a_dict_at", ...)`).
A bare prototype is not a reference; in-file references are counted too.

    python3 tooling/gen/find_unreferenced_runtime_exports.py --check
    ctest -R runtime-exports

Settle each hit by making the definition `static`, deleting it, or adding it
to KEEP with the reason it is part of the runtime's external surface.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / "src/astra/runtime"
SCAN_DIRS = ["src", "tools", "apm", "stdlib", "tests", "examples"]

# name -> why an unreferenced definition is intentional. Empty today: every
# non-static a_* definition is referenced from another file. Add an entry
# only for a symbol that must stay external without a caller in this tree.
KEEP: dict[str, str] = {}

# `aval a_thing(aval, int);` — a plain declaration, not a use.
PROTOTYPE_RE = re.compile(r"^\s*[\w \t\*]+\b\w+\s*\([^;{}]*\)\s*;\s*$")

DEF_RE = re.compile(
    r"^(?!static)[A-Za-z_][\w \t\*]*?\b(a_\w+)\s*\([^;{]*\)\s*\{", re.M)


def definitions() -> dict[str, list[Path]]:
    out: dict[str, list[Path]] = {}
    for path in sorted(RUNTIME.glob("*.c")):
        text = path.read_text()
        # Strip block comments and strings so a prototype in a comment or a
        # mention in a panic string is not read as a definition.
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        text = re.sub(r'"(\\.|[^"\\])*"', '""', text)
        for m in DEF_RE.finditer(text):
            out.setdefault(m.group(1), []).append(path)
    return out


def tree_texts() -> dict[Path, str]:
    texts: dict[Path, str] = {}
    for d in SCAN_DIRS:
        base = ROOT / d
        if not base.is_dir():
            continue
        for path in base.rglob("*"):
            if not path.is_file():
                continue
            if path.suffix not in {".c", ".h", ".hpp", ".cpp", ".astra", ".md", ".sh", ".py"}:
                continue
            if "vendor" in path.parts:
                continue
            try:
                texts[path] = path.read_text(errors="ignore")
            except OSError:
                continue
    return texts


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true",
                    help="exit 1 when an exported a_* symbol has no reference")
    args = ap.parse_args()
    if not args.check:
        ap.print_help()
        return 2

    defs = definitions()
    texts = tree_texts()
    defining_files = {p for paths in defs.values() for p in paths}
    # One pass over the tree: every occurrence of any candidate name, skipping
    # bare prototypes and noting whether it came from the defining file.
    name_re = re.compile(r"\b(%s)\b" % "|".join(sorted(map(re.escape, defs))))
    used_elsewhere = dict.fromkeys(defs, False)
    used_in_file = dict.fromkeys(defs, False)
    for path, text in texts.items():
        same_file = path in defining_files
        for line in text.splitlines():
            if not name_re.search(line):
                continue
            prototype = PROTOTYPE_RE.match(line) is not None
            for m in name_re.finditer(line):
                name = m.group(1)
                if name in KEEP:
                    continue
                if prototype:
                    continue  # a declaration alone keeps nothing alive
                if same_file:
                    used_in_file[name] = True
                else:
                    used_elsewhere[name] = True

    problems: list[str] = []
    in_file_only: list[str] = []
    for name, where in sorted(defs.items()):
        if name in KEEP or used_elsewhere[name]:
            continue
        label = "%s (%s)" % (name, ", ".join(sorted(p.name for p in where)))
        if used_in_file[name]:
            in_file_only.append(label)
        else:
            problems.append(label + " is defined but referenced nowhere")
    if in_file_only:
        print("runtime exports: %d exported but used only inside their own file "
              "(candidates for `static`):" % len(in_file_only))
        for item in in_file_only:
            print("  " + item)
    if problems:
        for p in problems:
            print("runtime-exports: " + p, file=sys.stderr)
        print("\ndelete the definition, make it static, or record why it stays "
              "external in KEEP (tooling/gen/find_unreferenced_runtime_exports.py).",
              file=sys.stderr)
        return 1
    print("runtime exports: %d non-static a_* definitions, all referenced" % len(defs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
