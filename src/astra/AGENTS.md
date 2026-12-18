# Testing notes for `src/astra` (frontend, MLIR backend, runtime)

Work on this tree is dominated by build+test cycles, and the full suite takes
minutes. **Test only what your change can reach.**

## Pick the narrowest loop

| Change | Command |
| --- | --- |
| one C runtime module (`runtime/*.c`) | `tests/integration/run_tests.sh ../../build/a <feature>` — pick from the case names that mention the area (`str_`, `dict_`, `list_`, `json`, `sort`, `json_`) |
| `frontend/mlir/*` (emitter) | `tests/mlir/run_tests.sh ../../build/a <case>`, then a filtered integration run |
| `frontend/{lexer,parser,ast}` | `tests/integration/run_tests.sh ../../build/a <feature>` |
| `frontend/{type-checker,name-resolution}` | filtered integration run for the feature (`generics`, `match`, `trait`, `borrow`, `enum`) |
| `frontend/ownership` | `tests/integration/run_tests.sh ../../build/a borrow` / `ownership` |
| only a header comment / docs | nothing; `cmake --build build --target a` to confirm it still compiles |
| shared ABI or struct layout (`a_runtime.h`, `a_runtime_internal.h`) | full `ctest --test-dir build -j$(nproc)` — the one case that earns it |

Rebuild only the target you need: `cmake --build build -j$(nproc) --target a`
(frontend changes) or `--target a-lsp` (LSP only). The staged runtime archive is
rebuilt by cmake's own step, so a runtime edit needs no separate target.

## Rules

- Add or extend a golden case for every behaviour change; do not delete or
  weaken an existing case to make a change pass.
- Before handing off, run the full suite once with `ctest --test-dir build -j$(nproc)`.
- A compile-time-only change (diagnostic wording, formatting) is covered by the
  `.err` / `.out` file of its case, not by the whole suite.
- Do not run `for f in examples/*/*.astra` as a smoke test while iterating — it
  compiles ~50 programs. Run the one example you touched.

## Profiling knobs

- `A_STAGE_TIME=1` prints a per-stage breakdown (`mlir->llvmir`, `opt-pipeline`,
  `llc-object`) to stderr for `a build`/`a run`. Use it before optimizing the
  compiler: a stdlib-heavy program spends roughly a third of its time in each
  of those stages, and the frontend emits ~1.5 s of it.
- `A_NO_FAST_INLINE=1` stops the `a_*_fast` fast paths from being force-inlined.
  Worth ~12% of compile time on large modules and most of the runtime win on hot
  arithmetic loops, so keep it as an A/B knob, not a default.
- Typed cores skip frame push/pop when their body provably cannot call the
  runtime. Recursive ones keep the inline stack guard and skip only the
  traceback recording — test any change there against runaway recursion
  (`fn boom(n: i64) -> i64: return 1 + boom(n + 1)` must raise, not segfault).
