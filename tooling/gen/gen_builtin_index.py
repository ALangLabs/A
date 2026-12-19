#!/usr/bin/env python3
"""Generate docs/builtins.json: one machine-readable index of everything an A
program can call, built from the same tables the compiler and the language
server read, and check that the documentation still covers them.

Sources (all parsed from the tree, none hand-maintained):

  src/astra/frontend/name-resolution/native_modules.hpp
      module -> { public name -> runtime symbol }
  src/astra/frontend/name-resolution/builtin_docs_*.hpp
      the language server's hover/completion table: signature, summary, example
  src/astra/runtime/*.c
      `want_args("name", n, min, max)` gives each builtin's arity range
  src/astra/runtime/a_runtime.c
      the dispatch table, i.e. every builtin the linker actually has
  stdlib/std/**/*.astra
      exported `fn`s, read through `a doc --json` so signatures and docstrings
      are the ones the compiler itself reports

Usage:
  tooling/gen/gen_builtin_index.py                      # write docs/builtins.json
  tooling/gen/gen_builtin_index.py --check               # fail when it is stale
  tooling/gen/gen_builtin_index.py --coverage            # docs coverage report
  tooling/gen/gen_builtin_index.py --coverage --json     # ... as JSON
  tooling/gen/gen_builtin_index.py --a build/a           # compiler for stdlib docs

`--check` and `--coverage` both exit non-zero on a finding, so ctest can run
them and the docs cannot drift from the code.
"""

import argparse
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FRONTEND = os.path.join(ROOT, "src", "astra", "frontend", "name-resolution")
RUNTIME = os.path.join(ROOT, "src", "astra", "runtime")
STDLIB = os.path.join(ROOT, "stdlib", "std")
INDEX_PATH = os.path.join(ROOT, "docs", "builtins.json")

STRING = r'"(?:[^"\\]|\\.)*"'


def read(path):
    with open(path, encoding="utf-8", errors="replace") as handle:
        return handle.read()


def c_unescape(text):
    out = []
    i = 0
    while i < len(text):
        ch = text[i]
        if ch != "\\" or i + 1 >= len(text):
            out.append(ch)
            i += 1
            continue
        nxt = text[i + 1]
        out.append({"n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\"}.get(nxt, nxt))
        i += 2
    return "".join(out)


# ---------------------------------------------------------------- native modules


def parse_native_modules():
    """module -> {"functions": {name: symbol}, "constants": {name: symbol}}."""
    text = read(os.path.join(FRONTEND, "native_modules.hpp"))
    modules = {}
    for match in re.finditer(r"makeSpec\(", text):
        open_paren = match.end() - 1
        depth = 0
        close = open_paren
        for pos in range(open_paren, len(text)):
            if text[pos] == "(":
                depth += 1
            elif text[pos] == ")":
                depth -= 1
                if depth == 0:
                    close = pos
                    break
        name_match = None
        for candidate in re.finditer(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)",\s*$', text[: match.start()].rstrip()):
            name_match = candidate
        if name_match is None:
            continue
        module = name_match.group(1)
        body = text[open_paren : close + 1]
        parts = split_top_level(body[1:-1])
        functions = {}
        constants = {}
        if parts:
            for pair in re.finditer(r'\{\s*"([^"]+)",\s*"([^"]+)"\}', parts[0]):
                functions[pair.group(1)] = pair.group(2)
        if len(parts) > 1:
            for pair in re.finditer(r'\{\s*"([^"]+)",\s*"([^"]+)"\}', parts[1]):
                constants[pair.group(1)] = pair.group(2)
            for single in re.finditer(r'(?<!, )"([A-Za-z_][A-Za-z0-9_]*)"\s*\}', parts[1]):
                constants.setdefault(single.group(1), single.group(1))
        if module:
            modules[module] = {"functions": functions, "constants": constants}
    return modules


def split_top_level(text):
    """Split a brace/paren/bracket-balanced argument list at its top commas."""
    parts = []
    depth = 0
    current = []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(current))
            current = []
            continue
        current.append(ch)
    if "".join(current).strip():
        parts.append("".join(current))
    return parts


# ---------------------------------------------------------------- doc tables


def parse_core_builtins():
    """Names the compiler resolves without a module table.

    Two sources, because they answer different questions: the type checker's
    `isKnownBuiltin` set (`cast`, `ic`, `open`, `stdout`, the dunder
    intrinsics — lowered by sema/emitter directly) and the runtime dispatch
    table in a_runtime.c (what the linked binary actually has, e.g. `f16s`).
    """
    names = set()
    sema = read(os.path.join(ROOT, "src", "astra", "frontend", "type-checker", "sema_internal.hpp"))
    match = re.search(r"inline bool isKnownBuiltin\(const std::string& name\) \{(.*?)\n\}",
                      sema, re.S)
    if match:
        names.update(re.findall(r'"([A-Za-z_][A-Za-z0-9_]*)"', match.group(1)))
    runtime = read(os.path.join(ROOT, "src", "astra", "runtime", "a_runtime.c"))
    names.update(re.findall(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)",\s*[A-Za-z_][A-Za-z0-9_]*\s*\}',
                            runtime))
    core = read(os.path.join(ROOT, "src", "astra", "frontend", "type-checker", "sema_core.cpp"))
    match = re.search(r"static const char\* kBuiltins\[\] = \{(.*?)\};", core, re.S)
    if match:
        names.update(re.findall(r'"([A-Za-z_][A-Za-z0-9_]*)"', match.group(1)))
    # Names the checker branches on by string (`stdout`, `stderr`) are values it
    # types directly, so the doc entry is legitimate even though no table lists
    # them. Grepping the comparison is what keeps this mechanical.
    checker = os.path.join(ROOT, "src", "astra", "frontend", "type-checker")
    for entry in sorted(os.listdir(checker)):
        if not entry.endswith((".cpp", ".hpp")):
            continue
        text = read(os.path.join(checker, entry))
        names.update(re.findall(r'name\s*==\s*"([A-Za-z_][A-Za-z0-9_]*)"', text))
    return names


def parse_builtin_docs():
    """name -> {signature, summary, example, see_also, source}; the LSP table."""
    docs = {}
    for entry in sorted(os.listdir(FRONTEND)):
        if not re.match(r"builtin_docs(_[a-z0-9]+)?\.hpp$", entry):
            continue
        path = os.path.join(FRONTEND, entry)
        text = read(path)
        for match in re.finditer(
            r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)",\s*\{\s*' + STRING + r"\s*,\s*"
            + STRING + r"\s*,\s*" + STRING,
            text,
            re.S,
        ):
            name = match.group(1)
            literals = re.findall(STRING, match.group(0))
            values = [c_unescape(lit[1:-1]) for lit in literals]
            # literals[0] is the map key and literals[1] the entry's own name
            # field, which repeats it; signature/summary/example/see_also follow.
            docs.setdefault(
                name,
                {
                    "signature": values[2] if len(values) > 2 else "",
                    "summary": values[3] if len(values) > 3 else "",
                    "example": values[4] if len(values) > 4 else "",
                    "see_also": values[5] if len(values) > 5 else "",
                    "source": "src/astra/frontend/name-resolution/" + entry,
                },
            )
    return docs


# ---------------------------------------------------------------- runtime


FUNCTION_DEF = re.compile(
    r"\baval\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*uint64_t\s+n\s*,\s*aval\s*\*\s*argv\s*\)")


def parse_runtime_builtins():
    """(fn_arity, want_names, dispatch) from the runtime sources.

    `fn_arity` is keyed by the C function that contains the `want_args` call,
    which is the only attribution that cannot collide: keying by the string
    the call passes would let `len`/`set` (generic dispatch names) hand their
    range to an unrelated module member. `want_names` keeps the raw strings
    for the orphan check, and `dispatch` is the builtin table.
    """
    fn_arity = {}
    want_names = set()
    for entry in sorted(os.listdir(RUNTIME)):
        if not entry.endswith(".c"):
            continue
        text = read(os.path.join(RUNTIME, entry))
        defs = [(m.start(), m.group(1)) for m in FUNCTION_DEF.finditer(text)]
        for i, (pos, fn) in enumerate(defs):
            end = defs[i + 1][0] if i + 1 < len(defs) else len(text)
            match = re.search(
                r'want_args\(\s*"([A-Za-z_][A-Za-z0-9_.]*)",\s*n,\s*(\d+),\s*(\d+)',
                text[pos:end],
            )
            if not match:
                continue
            want_names.add(match.group(1))
            want_names.add(match.group(1).replace(".", "_"))
            fn_arity.setdefault(fn, (int(match.group(2)), int(match.group(3))))
    dispatch = {}
    table = read(os.path.join(RUNTIME, "a_runtime.c"))
    for match in re.finditer(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)",\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}', table):
        dispatch[match.group(1)] = match.group(2)
    return fn_arity, want_names, dispatch


def arity_for(symbol, name, fn_arity, dispatch):
    """The want_args range of the function that actually implements `symbol`.

    Resolution goes through the builtin table and the C naming convention,
    never through a bare short name, so a generic `len`/`set` cannot lend its
    range to `collections.len` or `json.set`. Unknown stays unknown (None).
    """
    for candidate in (dispatch.get(symbol), dispatch.get(name), symbol,
                      "bi_" + symbol, "bi_" + symbol + "_builtin"):
        if candidate and candidate in fn_arity:
            return fn_arity[candidate]
    return None


# ---------------------------------------------------------------- stdlib


def discover_stdlib_files():
    files = []
    for base, dirs, names in os.walk(STDLIB):
        dirs.sort()
        for name in sorted(names):
            if not name.endswith(".astra"):
                continue
            if name.startswith("_check") or name == "selftest.astra":
                continue
            files.append(os.path.join(base, name))
    return files


def module_name_for(path):
    rel = os.path.relpath(path, STDLIB)
    rel = rel[: -len(".astra")]
    if rel.endswith("/__init__"):
        rel = rel[: -len("/__init__")]
    return "std:" + rel.replace(os.sep, ".")


def return_annotations(text):
    """name -> declared return type, from `fn name(...) -> T:` in the source.

    `a doc --json` carries parameter names/types but not the return type, so the
    annotation is read from the declaration itself; an unannotated return stays
    None rather than guessing from the body.
    """
    out = {}
    for match in re.finditer(r"fn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*->\s*([^:\n]+):", text):
        out.setdefault(match.group(1), match.group(3).strip())
    return out


def parse_stdlib(a_binary):
    """Exported functions/classes from `a doc --json`, one entry per item."""
    if not os.path.exists(a_binary):
        raise SystemExit("error: no compiler at '%s' (build it, or pass --a)" % a_binary)
    entries = []
    for path in discover_stdlib_files():
        result = subprocess.run(
            [a_binary, "doc", os.path.relpath(path, ROOT), "--json"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            raise SystemExit("error: `a doc --json %s` failed:\n%s" % (path, result.stderr[:2000]))
        try:
            payload = json.loads(result.stdout)
        except json.JSONDecodeError as exc:
            raise SystemExit("error: `a doc --json %s` produced no JSON: %s" % (path, exc))
        module = module_name_for(path)
        rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
        returns = return_annotations(read(path))
        for item in payload.get("items", []):
            name = item.get("name", "")
            if not name or name.startswith("_") or item.get("private"):
                continue
            kind = item.get("kind", "function")
            if kind not in ("function", "class", "trait"):
                continue
            doc = (item.get("doc") or "").strip()
            params = item.get("params") or []
            entries.append(
                {
                    "name": name,
                    "module": module,
                    "kind": kind,
                    "signature": (item.get("signature") or "").strip(),
                    "params": [{"name": p.get("name", ""), "type": (p.get("type") or "").strip()} for p in params],
                    "arity": [len(params), len(params)],
                    "returns": (item.get("returnType") or "").strip() or returns.get(name) or None,
                    "summary": doc.split("\n\n")[0].strip() if doc else "",
                    "documented": bool(doc),
                    "anchor": "%s#%s" % (rel, name),
                }
            )
    entries.sort(key=lambda entry: (entry["module"], entry["name"]))
    return entries


# ---------------------------------------------------------------- index


def build_index(a_binary):
    modules = parse_native_modules()
    docs = parse_builtin_docs()
    fn_arity, want_names, dispatch = parse_runtime_builtins()

    builtins = []
    for module in sorted(modules):
        for name in sorted(modules[module]["functions"]):
            symbol = modules[module]["functions"][name]
            # The docs table is keyed by the resolved symbol (what
            # NativeFunction returns), so a module member's short name has to
            # fall back to it: `trace.end` is documented as `trace_end`.
            info = docs.get(symbol) or docs.get(name) or {}
            range_ = arity_for(symbol, name, fn_arity, dispatch)
            builtins.append(
                {
                    "name": name,
                    "module": module,
                    "symbol": symbol,
                    "arity": list(range_) if range_ else None,
                    "signature": info.get("signature", ""),
                    "summary": info.get("summary", ""),
                    "anchor": "docs/wiki/builtins.md",
                    "doc_source": info.get("source", ""),
                    "documented": bool(info),
                }
            )
    builtins.sort(key=lambda entry: (entry["module"], entry["name"]))

    stdlib = parse_stdlib(a_binary)
    return {
        "schema": 1,
        "generated_by": "tooling/gen/gen_builtin_index.py",
        "note": (
            "Generated from native_modules.hpp, builtin_docs_*.hpp, want_args() in the "
            "runtime, and `a doc --json` over stdlib/std. Do not edit by hand: run the "
            "generator and commit the result."
        ),
        "modules": {
            module: {
                "functions": sorted(modules[module]["functions"]),
                "constants": sorted(modules[module]["constants"]),
            }
            for module in sorted(modules)
        },
        "builtins": builtins,
        "stdlib": stdlib,
    }


def render(index):
    return json.dumps(index, indent=1, ensure_ascii=False, sort_keys=False) + "\n"


# ---------------------------------------------------------------- coverage


def coverage(index, docs, want_names):
    """Findings for the docs-vs-code check, by kind.

    `orphaned_builtin_doc` and `arity_mismatch` are contradictions between the
    docs and the code, so they must always be zero. `undocumented_builtin` and
    `undocumented_stdlib` are the standing backlog: the check keeps them from
    growing (see check_baseline), it does not demand they are already empty.
    """
    findings = {"undocumented_builtin": [], "orphaned_builtin_doc": [], "arity_mismatch": [],
                "undocumented_stdlib": []}

    # The documented surface is every name a program can resolve: module
    # functions and constants, the type checker's own builtins, and the dunder
    # intrinsics (`__debug_repr__`, `__ic_format__`) the formatter and REPL use.
    documented_code = set(parse_core_builtins())
    for module in index["modules"].values():
        documented_code.update(module["functions"])
        documented_code.update(module["constants"])
    for entry in index["builtins"]:
        documented_code.add(entry["symbol"])
        documented_code.add(entry["name"])
        if not entry["documented"]:
            findings["undocumented_builtin"].append("%s.%s" % (entry["module"], entry["name"]))
            continue
        signature = entry["signature"] or ""
        params = signature_arity(signature)
        if params is not None and entry["arity"]:
            low, high = entry["arity"]
            if params < low or params > high:
                findings["arity_mismatch"].append(
                    "%s.%s: docs say %d argument(s), runtime accepts %d..%d"
                    % (entry["module"], entry["name"], params, low, high)
                )

    for name in sorted(docs):
        if name in documented_code or name in want_names or name.startswith("__"):
            continue
        findings["orphaned_builtin_doc"].append(name)

    for entry in index["stdlib"]:
        if not entry["documented"]:
            findings["undocumented_stdlib"].append("%s.%s" % (entry["module"], entry["name"]))

    return findings


BASELINE_PATH = os.path.join(ROOT, "tooling", "gen", "builtin_docs_baseline.json")


def load_baseline():
    if not os.path.exists(BASELINE_PATH):
        return {kind: [] for kind in ("undocumented_builtin", "undocumented_stdlib")}
    with open(BASELINE_PATH, encoding="utf-8") as handle:
        return json.load(handle)


def check_baseline(findings, baseline):
    """The ratchet: contradictions must be zero, the backlog must not grow.

    Returns (new problems, fixed baseline entries). A name that gained docs
    while still sitting in the baseline is also a failure — that is how the
    baseline shrinks, deliberately, in the same commit as the fix.
    """
    problems = []
    problems.extend("orphaned doc entry with no code behind it: %s" % item
                    for item in findings["orphaned_builtin_doc"])
    problems.extend("documented arity contradicts the runtime: %s" % item
                    for item in findings["arity_mismatch"])
    for kind in ("undocumented_builtin", "undocumented_stdlib"):
        known = set(baseline.get(kind, []))
        for item in findings[kind]:
            if item not in known:
                problems.append("new undocumented %s: %s (document it, or add it to "
                                "tooling/gen/builtin_docs_baseline.json with a reason)"
                                % (kind.split("_", 1)[1], item))
        current = set(findings[kind])
        for item in sorted(known - current):
            problems.append("now documented, so drop it from the baseline: %s: %s"
                            % (kind.split("_", 1)[1], item))
    return problems


def signature_arity(signature):
    """Parameter count from a documented signature like `read_file(path)`."""
    match = re.search(r"([A-Za-z_][A-Za-z0-9_.]*)\(([^)]*)\)", signature)
    if not match:
        return None
    inner = match.group(2).strip()
    if not inner:
        return 0
    return len([part for part in split_top_level(inner) if part.strip()])


# ---------------------------------------------------------------- cli


def main(argv):
    parser = argparse.ArgumentParser(description="Generate and check docs/builtins.json.")
    parser.add_argument("--check", action="store_true", help="fail when docs/builtins.json is stale")
    parser.add_argument("--coverage", action="store_true", help="report docs coverage findings")
    parser.add_argument("--json", action="store_true", help="machine-readable findings/report")
    parser.add_argument("--a", default=os.path.join(ROOT, "build", "a"), help="compiler used for `a doc --json`")
    parser.add_argument("--write", action="store_true", help="write docs/builtins.json (default)")
    parser.add_argument("--update-baseline", action="store_true",
                        help="rewrite the undocumented-name baseline from the current tree")
    parser.add_argument("--strict", action="store_true",
                        help="treat every undocumented name as a failure (no baseline)")
    args = parser.parse_args(argv)

    index = build_index(args.a)
    rendered = render(index)
    docs = parse_builtin_docs()
    _fn_arity, want_names, _dispatch = parse_runtime_builtins()
    findings = coverage(index, docs, want_names)
    counts = {kind: len(items) for kind, items in findings.items()}
    total = sum(counts.values())

    if args.update_baseline:
        baseline = {"note": ("Known-undocumented surface. Shrinking this file is always "
                             "allowed; growing it needs a reason. Regenerate with "
                             "tooling/gen/gen_builtin_index.py --update-baseline."),
                    "undocumented_builtin": findings["undocumented_builtin"],
                    "undocumented_stdlib": findings["undocumented_stdlib"]}
        os.makedirs(os.path.dirname(BASELINE_PATH), exist_ok=True)
        with open(BASELINE_PATH, "w", encoding="utf-8") as handle:
            json.dump(baseline, handle, indent=1)
            handle.write("\n")
        print("wrote %s: %d undocumented builtins, %d undocumented stdlib exports"
              % (os.path.relpath(BASELINE_PATH, ROOT), counts["undocumented_builtin"],
                 counts["undocumented_stdlib"]))
        return 0

    if args.coverage:
        if args.strict:
            problems = (["undocumented builtin: %s" % item for item in findings["undocumented_builtin"]]
                        + ["undocumented stdlib export: %s" % item for item in findings["undocumented_stdlib"]]
                        + ["orphaned doc entry: %s" % item for item in findings["orphaned_builtin_doc"]]
                        + ["arity mismatch: %s" % item for item in findings["arity_mismatch"]])
        else:
            problems = check_baseline(findings, load_baseline())
        if args.json:
            print(json.dumps({"counts": counts, "findings": findings, "problems": problems,
                              "builtins": len(index["builtins"]),
                              "stdlib": len(index["stdlib"])}, indent=2))
        else:
            print("builtin index: %d builtins across %d modules, %d stdlib exports"
                  % (len(index["builtins"]), len(index["modules"]), len(index["stdlib"])))
            for kind in sorted(findings):
                print("%s: %d" % (kind, counts[kind]))
                for item in findings[kind][:400]:
                    print("  - %s" % item)
            for problem in problems[:200]:
                print("PROBLEM %s" % problem)
            print("%d problem(s)%s" % (len(problems),
                                       "" if args.strict else " against the checked-in baseline"))
        return 1 if problems else 0

    if args.check:
        current = read(INDEX_PATH) if os.path.exists(INDEX_PATH) else ""
        if current != rendered:
            print("error: docs/builtins.json is stale; run tooling/gen/gen_builtin_index.py",
                  file=sys.stderr)
            return 1
        print("docs/builtins.json is up to date (%d builtins, %d stdlib exports)"
              % (len(index["builtins"]), len(index["stdlib"])))
        return 0

    os.makedirs(os.path.dirname(INDEX_PATH), exist_ok=True)
    with open(INDEX_PATH, "w", encoding="utf-8") as handle:
        handle.write(rendered)
    print("wrote docs/builtins.json: %d builtins across %d modules, %d stdlib exports"
          % (len(index["builtins"]), len(index["modules"]), len(index["stdlib"])))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
