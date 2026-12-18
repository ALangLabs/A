# Test suite layout and how to run it cheaply

Two golden runners plus four unit/smoke tests, all registered with CTest:

| ctest name | what it runs | typical time |
| --- | --- | --- |
| `language-suite` | `integration/run_tests.sh` — 164 golden cases, one process each, now parallel | ~7 s warm, ~6 min cold |
| `mlir-tests` | `mlir/run_tests.sh` — `a mlir-opt` pass goldens | ~1 s |
| `tooling-tests` | `a-tooling-tests` C++ unit binary | <1 s |
| `tooling-cli` | `tooling/run_cli_tests.sh` — `a fmt` / `a doc` | <1 s |
| `language-server-smoke`, `language-server-apm-smoke` | LSP protocol smoke tests | <1 s |

## Running a subset

Both golden runners accept a case-name substring as the second positional
argument, or `A_TEST_FILTER` in the environment:

```sh
tests/integration/run_tests.sh ../build/a ownership     # only matching cases
tests/mlir/run_tests.sh ../build/a canonicalize
A_TEST_FILTER=dict tests/integration/run_tests.sh ../build/a
```

Workers default to one per core (`A_TEST_JOBS=1` forces serial output, useful
when debugging a partial line). The runners print per-case reports in discovery
order regardless of the worker count, so output stays comparable.

CTest itself is serial unless told otherwise: `ctest --test-dir build -j$(nproc)`.

## Adding a case

Drop `<name>.astra` in `cases/` (subdirectories allowed; anything under `lib/`
is treated as an import fixture and never run) plus `<name>.out` for expected
stdout. Optional sidecars: `.in` (stdin), `.err` (expected stderr substrings,
one per line), `.exit` (expected exit code), `.flags` (`check` runs `a check`).

Prefer one new focused case over extending the running time of the suite; the
cheap subset a developer runs is only useful if it stays cheap.
