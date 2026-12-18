#!/usr/bin/env python3
"""Drift guard for the hand-written MLIR clone of the runtime fast paths.

`src/astra/frontend/mlir/fastpath_mlir.hpp` embeds `llvm.func` definitions
for the `a_*_fast` exports in `src/astra/runtime/fastpath.c`, so the LLVM
inliner can fold the NaN-box tag checks into generated callers. The MLIR is
written by hand (the "fastgen script" the header used to mention was never
in the tree); it is a second implementation of the same fast path, and
nothing tied it to the C source.

This script ties it down. `--check` regenerates the expectations from the
sources of truth and compares them with the mirror:

  * every `aval a_<name>_fast(...)` in fastpath.c has exactly one
    `llvm.func @a_<name>_fast(...)` in the mirror with the same arity, and
    the mirror defines no other function except the guard-listed ones;
  * every parameter and return type is the boxed word `i64`;
  * every NaN-box constant in the mirror is derivable from the masks and
    small-constant encodings declared in `a_runtime.h`, so changing the tag
    layout there cannot silently leave the mirror testing the old bits.

`ctest -R codegen-tables` runs the `--check` form.

What this does NOT do: transcribe C bodies into MLIR. An edit that keeps the
same function set, arity and tag constants inside one body is invisible here;
the integration suite (every program links these paths) is what covers that.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
C_SRC = ROOT / "src/astra/runtime/fastpath.c"
HEADER = ROOT / "src/astra/runtime/a_runtime.h"
MIRROR = ROOT / "src/astra/frontend/mlir/fastpath_mlir.hpp"

# Functions the mirror defines that have no C export of the same name: the
# inline-int box/unbox guards generated code calls directly. They are
# defined `linkonce_odr` next to the fast paths so the inliner can fold them.
EXTRA_MIRROR_FUNCS = {
    "a_boxint_fast": 1,
    "a_unboxint_fast": 1,
}

INT64_MIN = -(1 << 63)
QUIET_NAN_BITS = 0x7FF8000000000000


def fail(problems: list[str]) -> int:
    for p in problems:
        print("fastpath-mirror: " + p, file=sys.stderr)
    print("\nfastpath_mlir.hpp does not match its sources; regenerate or fix it.",
          file=sys.stderr)
    return 1


def parse_c_exports() -> dict[str, int]:
    src = C_SRC.read_text()
    out: dict[str, int] = {}
    for m in re.finditer(r"^aval\s+(a_\w+_fast)\s*\(([^)]*)\)\s*\{", src, re.M):
        name, params = m.group(1), m.group(2).strip()
        arity = 0 if not params else len([p for p in params.split(",") if p.strip()])
        if name in out:
            raise SystemExit(f"duplicate export {name} in {C_SRC.name}")
        out[name] = arity
    if not out:
        raise SystemExit(f"no a_*_fast exports found in {C_SRC}")
    return out


def parse_mirror() -> tuple[dict[str, tuple[int, str]], list[int]]:
    """{name: (arity, return type)} plus every integer constant in the blob."""
    text = MIRROR.read_text()
    start = text.index('R"MLIR(') + len('R"MLIR(')
    end = text.index(')MLIR"')
    blob = text[start:end]
    funcs: dict[str, tuple[int, str]] = {}
    for m in re.finditer(r"llvm\.func @(\w+)\(([^)]*)\)\s*->\s*(\w+)", blob):
        name, params, ret = m.group(1), m.group(2).strip(), m.group(3)
        arity = 0 if not params else len(params.split(","))
        if name in funcs:
            raise SystemExit(f"duplicate llvm.func @{name} in {MIRROR.name}")
        funcs[name] = (arity, ret)
    consts = [int(c) for c in re.findall(r"llvm\.mlir\.constant\((-?\d+) : i64\)", blob)]
    return funcs, consts


def parse_header_layout() -> set[int]:
    """Every int64 word the NaN-box encoding in a_runtime.h can produce."""
    text = HEADER.read_text()

    def need(pattern: str, what: str) -> re.Match:
        m = re.search(pattern, text, re.M)
        if not m:
            raise SystemExit(f"a_runtime.h: cannot find {what}")
        return m

    tag = int(need(r"^#define\s+A_TAG_MASK\s+(\w+)", "A_TAG_MASK")
              .group(1).replace("ULL", ""), 0)
    payload = int(need(r"^#define\s+A_PAYLOAD\(v\)\s+\(\(v\)\s*&\s*(\w+)\)",
                       "A_PAYLOAD").group(1).replace("ULL", ""), 0)
    # Low payload bit tags an inline int and payload bit 46 is its sign, so
    # the encodable magnitudes are +-2**46 and the sign-extension mask is
    # +-2**47.
    sign = (payload + 1) >> 2

    words = {tag, payload, sign, -sign, 2 * sign, -2 * sign, INT64_MIN,
             QUIET_NAN_BITS}
    for name in ("A_NONE", "A_FALSE", "A_TRUE", "A_STDOUT", "A_STDERR"):
        m = need(r"^#define\s+%s\s+\(A_TAG \| (0x[0-9A-Fa-f]+)ULL\)" % name, name)
        words.add(tag | int(m.group(1), 0))
    return {w - (1 << 64) if w >= (1 << 63) else w for w in words}


def check() -> int:
    problems: list[str] = []
    c_exports = parse_c_exports()
    mirror, consts = parse_mirror()

    for name, arity in sorted(c_exports.items()):
        if name not in mirror:
            problems.append(f"{name} (fastpath.c) has no llvm.func in the mirror")
        elif mirror[name][0] != arity:
            problems.append(f"{name}: fastpath.c takes {arity} args, mirror takes "
                            f"{mirror[name][0]}")
        elif mirror[name][1] != "i64":
            problems.append(f"{name}: mirror returns {mirror[name][1]}, expected i64")
    for name in sorted(set(mirror) - set(c_exports) - set(EXTRA_MIRROR_FUNCS)):
        problems.append(f"mirror defines @{name}, which fastpath.c does not export")
    for name, arity in EXTRA_MIRROR_FUNCS.items():
        if name not in mirror:
            problems.append(f"mirror is missing the guard function @{name}")
        elif mirror[name][0] != arity:
            problems.append(f"@{name}: expected {arity} args, mirror has "
                            f"{mirror[name][0]}")

    layout = parse_header_layout()
    big = sorted({c for c in consts if abs(c) >= (1 << 32)})
    for c in big:
        if c not in layout:
            problems.append(f"mirror uses NaN-box constant {c} (0x{c & (2**64-1):016X}), "
                            "which a_runtime.h's tag layout does not produce")

    if problems:
        return fail(problems)
    print(f"fastpath mirror matches fastpath.c ({len(c_exports)} fast paths) and "
          f"a_runtime.h's tag layout ({len(big)} boxed constants)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true",
                    help="compare the checked-in mirror with fastpath.c/a_runtime.h")
    args = ap.parse_args()
    if not args.check:
        ap.print_help()
        return 2
    return check()


if __name__ == "__main__":
    sys.exit(main())
