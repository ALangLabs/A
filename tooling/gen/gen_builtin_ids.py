#!/usr/bin/env python3
"""Generate the frontend's runtime builtin-id tables from the runtime enum.

`src/astra/runtime/a_runtime.h` owns the ABI: the order of the `A_BI_*`
enum is what a compiled call site passes as its builtin id. The emitter
(`src/astra/frontend/mlir/mlir_emit_ad.cpp`) needs two tables that must
agree with that order:

  * A-level builtin name (``"matmul"``) -> id, and
  * AST ``BuiltinId`` -> id, for the handful of builtins whose name in
    source differs from the ABI enum entry.

Both used to be hand-written integer literals, so inserting or reordering
an enum entry silently mis-dispatched every builtin. They are generated
now: this script reads the enum order and writes
``src/astra/frontend/codegen/builtin_ids.inc``.

    python3 tooling/gen/gen_builtin_ids.py           # rewrite the .inc
    python3 tooling/gen/gen_builtin_ids.py --check   # exit 1 when stale

`ctest -R codegen-tables` runs the ``--check`` form, so a stale table
fails CI instead of hiding until a runtime dispatch goes wrong.
"""

from __future__ import annotations

import argparse
import difflib
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ENUM_HEADER = ROOT / "src/astra/runtime/a_runtime.h"
OUT_INC = ROOT / "src/astra/frontend/codegen/builtin_ids.inc"

# Enum entries whose A-level name is not simply the lowercased enum suffix.
RENAMED = {
    "A_BI_SADD_OVF": "sadd_overflow",
    "A_BI_SSUB_OVF": "ssub_overflow",
    "A_BI_SMUL_OVF": "smul_overflow",
    "A_BI_UADD_OVF": "uadd_overflow",
    "A_BI_USUB_OVF": "usub_overflow",
    "A_BI_UMUL_OVF": "umul_overflow",
}

# Extra spellings that resolve to an existing entry (aliases the language
# accepts, e.g. the short names `dot`/`matmul` alongside `linalg_dot`).
ALIASES = {
    "f64": "A_BI_FLOAT",
    "i64": "A_BI_INT",
    "dot": "A_BI_LINALG_DOT",
    "matvec": "A_BI_LINALG_MATVEC",
    "matvec_t": "A_BI_LINALG_MATVEC_T",
    "matvec_add_t": "A_BI_LINALG_MATVEC_ADD_T",
    "matmul": "A_BI_LINALG_MATMUL",
    "softmax": "A_BI_LINALG_SOFTMAX",
    "attention": "A_BI_LINALG_ATTENTION",
    "Bytes": "A_BI_BYTES_NEW",
    "bytes": "A_BI_BYTES_NEW",
}

# AST BuiltinId -> runtime enum entry. Only the builtins whose name differs
# between the two enums *and* that the emitter lowers to a runtime id;
# everything else is lowered by the emitter itself (returns -1).
BUILTIN_ID_MAP = [
    ("Print", "A_BI_PRINT"),
    ("Eprint", "A_BI_EPRINT"),
    ("Len", "A_BI_LEN"),
    ("Str", "A_BI_STR"),
    ("Sqrt", "A_BI_SQRT"),
    ("F64", "A_BI_FLOAT"),
    ("I64", "A_BI_INT"),
    ("Abs", "A_BI_ABS"),
    ("Round", "A_BI_ROUND"),
    ("Floor", "A_BI_FLOOR"),
    ("Ceil", "A_BI_CEIL"),
    ("Pow", "A_BI_POW"),
    ("Join", "A_BI_JOIN"),
    ("Map", "A_BI_MAP"),
    ("Filter", "A_BI_FILTER"),
    ("Sum", "A_BI_SUM"),
    ("Any", "A_BI_ANY"),
    ("All", "A_BI_ALL"),
    ("Some", "A_BI_SOME"),
    ("Ok", "A_BI_OK"),
    ("Err", "A_BI_ERR"),
    ("Panic", "A_BI_PANIC"),
    ("Assert", "A_BI_ASSERT"),
    ("AssertEq", "A_BI_ASSERT_EQ"),
    ("DebugRepr", "A_BI_REPR"),
]


def parse_enum(path: Path) -> list[tuple[str, int]]:
    """Return [(A_BI_NAME, value)] in declaration order (A_BI_COUNT excluded)."""
    text = path.read_text()
    start = text.index("enum {", text.index("builtin function ids"))
    end = text.index("\n};", start)
    body = re.sub(r"/\*.*?\*/", "", text[start:end], flags=re.S)
    body = body[len("enum {"):]
    entries: list[tuple[str, int]] = []
    value = 0
    for raw in body.split(","):
        tok = raw.strip()
        if not tok:
            continue
        name, _, explicit = tok.partition("=")
        name = name.strip()
        if not re.fullmatch(r"A_BI_[A-Z0-9_]+", name):
            raise SystemExit(f"unparsed enum entry: {raw!r}")
        if explicit.strip():
            value = int(explicit.strip(), 0)
        entries.append((name, value))
        value += 1
    if not entries or entries[-1][0] != "A_BI_COUNT":
        raise SystemExit(f"{path}: enum does not end in A_BI_COUNT")
    return entries[:-1]


def build_name_table(entries: list[tuple[str, int]]) -> list[tuple[str, int, str]]:
    """[(source_name, value, enum_name)] sorted by value then name."""
    rows: list[tuple[str, int, str]] = []
    by_enum = dict(entries)
    for enum_name, value in entries:
        if enum_name in RENAMED:
            source = RENAMED[enum_name]
        elif enum_name.startswith("A_BI_TIME_"):
            source = enum_name[len("A_BI_TIME_"):].lower()
        else:
            source = enum_name[len("A_BI_"):].lower()
        rows.append((source, value, enum_name))
    unknown = sorted(set(RENAMED) - set(by_enum))
    if unknown:
        raise SystemExit(f"RENAMED names enum entries that no longer exist: {unknown}")
    for source, enum_name in ALIASES.items():
        if enum_name not in by_enum:
            raise SystemExit(f"ALIASES maps {source!r} to a missing entry {enum_name}")
        rows.append((source, by_enum[enum_name], enum_name))
    seen: dict[str, int] = {}
    for source, value, enum_name in rows:
        if source in seen and seen[source] != value:
            raise SystemExit(f"duplicate builtin name {source!r}")
        seen[source] = value
    rows.sort(key=lambda r: (r[1], r[0]))
    return rows


def render(entries: list[tuple[str, int]]) -> str:
    by_enum = dict(entries)
    rows = build_name_table(entries)
    out: list[str] = []
    out.append("// Generated by tooling/gen/gen_builtin_ids.py from the A_BI_* enum in")
    out.append("// src/astra/runtime/a_runtime.h. Do not edit by hand: run")
    out.append("//   python3 tooling/gen/gen_builtin_ids.py")
    out.append("// and commit the result. `ctest -R codegen-tables` fails when this")
    out.append("// file is stale, so an enum reorder cannot silently mis-dispatch builtins.")
    out.append("")
    out.append("// Runtime builtin ids; order must match the enum in a_runtime.h.")
    out.append("inline int builtinRuntimeId(const std::string& name) {")
    out.append("  static const std::unordered_map<std::string, int> kMap = {")
    line = "      "
    for source, value, _enum in rows:
        entry = '{"%s", %d}, ' % (source, value)
        if len(line) + len(entry) > 78:
            out.append(line.rstrip())
            line = "      "
        line += entry
    if line.strip():
        out.append(line.rstrip())
    out.append("  };")
    out.append("  auto it = kMap.find(name);")
    out.append("  return it == kMap.end() ? -1 : it->second;")
    out.append("}")
    out.append("")
    out.append("// AST BuiltinId -> runtime id, -1 when the emitter lowers it itself.")
    out.append("inline int builtinIdForBuiltin(BuiltinId id) {")
    out.append("  switch (id) {")
    for builtin, enum_name in BUILTIN_ID_MAP:
        if enum_name not in by_enum:
            raise SystemExit(f"BUILTIN_ID_MAP names a missing entry {enum_name}")
        out.append("    case BuiltinId::%s: return %d;  // %s"
                   % (builtin, by_enum[enum_name], enum_name))
    out.append("    default: return -1;")
    out.append("  }")
    out.append("}")
    out.append("")
    return "\n".join(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true",
                    help="exit 1 (with a diff) when the checked-in table is stale")
    args = ap.parse_args()
    generated = render(parse_enum(ENUM_HEADER))
    if args.check:
        current = OUT_INC.read_text() if OUT_INC.exists() else ""
        if current != generated:
            sys.stderr.writelines(difflib.unified_diff(
                current.splitlines(True), generated.splitlines(True),
                fromfile=str(OUT_INC.relative_to(ROOT)) + " (checked in)",
                tofile=str(OUT_INC.relative_to(ROOT)) + " (regenerated)"))
            sys.stderr.write(
                "\nbuiltin id table is stale: run `python3 tooling/gen/gen_builtin_ids.py`\n")
            return 1
        print("builtin id table is up to date (%d names)" % len(build_name_table(
            parse_enum(ENUM_HEADER))))
        return 0
    OUT_INC.parent.mkdir(parents=True, exist_ok=True)
    OUT_INC.write_text(generated)
    print("wrote %s" % OUT_INC.relative_to(ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
