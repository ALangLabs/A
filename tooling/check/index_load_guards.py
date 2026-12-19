#!/usr/bin/env python3
"""List every place the MLIR emitter lowers an index *load*, with the guard
that licenses it.

A load fast path that skips a kind or storage test is unsound even when the
site that was changed is correct: the same load is reachable from a second
emitted site (an element store, a proven scalar read, a loop-invariant read)
and only one of them gets the guard. This script enumerates the sites
mechanically instead of trusting a reading of the ones someone remembered.

Usage:
    python3 tooling/check/index_load_guards.py            # print the table
    python3 tooling/check/index_load_guards.py --check    # exit 1 if a site
                                                          # has no guard nearby

Each site is reported with the nearest preceding guard line: an `icmp`/`and`
test on the object or array header, a `cond_br` into a slow block, or the
`A_NONE` sentinel a runtime helper returns for "not answerable here".

This is an inventory for a reviewer to read, not a proof: a site can match a
guard that tests something else. --check only catches a new site with no
guard anywhere near it.
"""

import re
import sys
from pathlib import Path

EMITTER = Path("src/astra/frontend/mlir/mlir_emit_ad.cpp")

# Load helpers the emitter may call. A new fast load must be added here, which
# is the point: the list is the enumeration.
LOAD_HELPERS = (
    "a_getitem",
    "a_dict_at",
    "a_dict_at_i64",
    "a_dict_at_f64",
    "a_nd_at",
)

GUARD = re.compile(
    r"icmp|llvm\.and|cond_br|A_NONE|dict_find_cstr|->type !=|h\.len"
)


def main(argv: list[str]) -> int:
    check = "--check" in argv
    src = EMITTER.read_text().splitlines()

    sites = []
    for i, line in enumerate(src):
        for helper in LOAD_HELPERS:
            if f'"{helper}"' in line and "callI64" in line:
                sites.append((i + 1, helper, line.strip()))
                break

    unguarded = []
    width = max((len(h) for _, h, _ in sites), default=0)
    for lineno, helper, _ in sites:
        guard = None
        for back in range(1, 41):
            if lineno - back < 0:
                break
            text = src[lineno - back - 1]
            if GUARD.search(text) and ("if " in text or "fn_ <<" in text or "//" in text):
                guard = text.strip()
                break
        if guard is None:
            unguarded.append((lineno, helper))
            guard = "*** NO GUARD WITHIN 40 LINES ***"
        print(f"{lineno:6d}  {helper:<{width}}  {guard[:120]}")

    print(f"\n{len(sites)} index-load sites; {len(unguarded)} without a nearby guard")
    if check and unguarded:
        for lineno, helper in unguarded:
            print(f"unguarded: {EMITTER}:{lineno} {helper}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
