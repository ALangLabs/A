# Agent instructions for the A toolchain

This repo contains the **A programming language** compiler/toolchain (`a`), LSP (`a-lsp`), runtime, stdlib, docs, examples, and tests. Prefer reading existing docs and nearby code before changing behavior.

## Read first
- [`README.md`](README.md) — overview, CLI quickstart, language/stdlib highlights.
- [`docs/README.md`](docs/README.md) — documentation index.
- [`docs/wiki/stdlib.md`](docs/wiki/stdlib.md) and [`docs/wiki/builtins.md`](docs/wiki/builtins.md) — stdlib API and native builtin reference (current implementation).
- `examples/` — runnable examples by category.

## Build and test (SUPERFAST)
```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DA_WARNINGS_AS_ERRORS=ON -DA_ENABLE_LTO=OFF \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=mold
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```
Or one-shot: `tooling/build/build.sh` (add `--lto` for faster binaries / slower builds). Targeted: `cmake --build build -j$(nproc) --target a` (or `a-lsp`). Build outputs live at the build root; LTO off by default (fastest build). Do NOT use `-DCMAKE_UNITY_BUILD=ON` — it breaks the `run-cache` test.

LLVM and MLIR must come from the **same install** (one prefix, one major version). `cmake/ARequireMlirMatch.cmake` checks this at configure time and stops with `LLVM and MLIR must come from the same install, but these are two prefixes` (or `… these are two major versions`), printing the resolved prefix, version and `LLVM_DIR`/`MLIR_DIR` for both. A mixed pair (LLVM's imported targets from one version, MLIR's archives from another) otherwise configures fine and fails much later in the link with unrelated-looking `undefined reference to llvm::Instruction::setNonNeg` errors.

## Testing: run what your change can affect, not the whole tree

**Default rule: while iterating, run the narrowest check that covers your edit.
Never run the full `ctest` suite for a one-file change, and never run the golden
suites unfiltered unless you touched the compiler's shared front end or you are
handing off / CI is running.**

| You changed | Run this |
| --- | --- |
| one runtime module (`src/astra/runtime/*.c`) | `tests/integration/run_tests.sh build/a <feature>` for the matching cases (e.g. `ownership`, `dict`, `str`, `json`, `sort`), plus `ctest -R tooling-tests` if a tooling unit covers it |
| one emitter/lowering file (`src/astra/frontend/mlir/*`) | `tests/mlir/run_tests.sh build/a <case-substr>`, then `tests/integration/run_tests.sh build/a <feature>` |
| sema / parser / name resolution | `tests/integration/run_tests.sh build/a <feature>` (e.g. `generics`, `match`, `borrow`) |
| LSP (`tools/lsp/`, `builtin_docs*`) | `python3 tools/lsp/smoke_test.py build/a-lsp` |
| `apm/` | `./build/a run apm/selftest.astra`, then `python3 tools/lsp/apm_smoke_test.py build/a-lsp` |
| `docs/`, comments, examples only | nothing; run the one example you touched (`./build/a run examples/<dir>/<file>.astra`) |
| compiler-wide change (Sema types, ABI, runtime structs) | full `ctest --test-dir build -j$(nproc)` — this is the only case that warrants it |

Both golden runners take a case-name substring as their second argument (or
`A_TEST_FILTER` in the environment), e.g.
`tests/integration/run_tests.sh build/a ownership` runs just those cases, and
`tests/mlir/run_tests.sh build/a canonicalize` runs just those. They already
parallelize across cores (`A_TEST_JOBS` overrides, `A_TEST_JOBS=1` for serial).
`ctest` defaults to serial: pass `-j$(nproc)` (`CTEST_PARALLEL_LEVEL` also works).

Useful targeted checks:
- Integration/golden suite: `tests/integration/run_tests.sh build/a [name-filter]` (cases in `tests/integration/cases/`: `*.astra` plus optional `.out/.in/.err/.exit/.flags`; `.flags` with `check` runs `a check`). Runs one case per process, in parallel.
- MLIR golden suite: `tests/mlir/run_tests.sh build/a [name-filter]` (cases in `tests/mlir/cases/`: `*.mlir`/`*.ambc` plus optional `.args/.out/.err/.exit/.skip/.normalize.sed`).
- CTest targets defined in `tests/CMakeLists.txt`: `language-suite`, `mlir-tests`, `tooling-tests`, `tooling-cli`, `language-server-smoke` and `language-server-apm-smoke` when Python 3 is available, plus the runtime-mode entries `env-modes-regions0`, `env-modes-gc0` and `env-modes-par1`.
- **Runtime modes have coverage now.** The runtime selects a different allocator/reclaimer path per mode, and `env-modes-*` run the allocation-relevant slice of `tests/integration/cases/` in each: `A_REGIONS=0` (regions off, pure mark-sweep), `A_GC=0` (no collector) and `A_PAR=1` (serial kernel pool). If you change `runtime/gc.c`, `runtime/region.c`, `runtime/core_util.c` allocation or `runtime/rt_pool.c`, run `tests/integration/run_env_modes.sh build/a all` as well as the default-mode suite — the default mode exercises none of the other three.
- The runtime is instrumented in the `sanitizers` job: `cmake/aruntime.cmake` mirrors any `-fsanitize=…` already in `CMAKE_C_FLAGS`/`CMAKE_CXX_FLAGS` onto the `libaruntime.a` compile line and records them in `astralib/sanitize.flags`, which the program link replays. `tests/integration/run_sanitizer_probe.sh <build-dir>` (ctest name `sanitizer-runtime-probe`, sanitizer configures only) proves it by tripping a deliberate out-of-bounds write *inside* the runtime. A Release configure writes no flags, so Release links are unchanged.
- LSP smoke test directly: `python3 tools/lsp/smoke_test.py build/a-lsp`.
- Examples sanity: `for f in examples/*/*.astra; do ./build/a run "$f" >/dev/null || echo "FAIL $f"; done` (pick specific categories when faster).

CI (`.github/workflows/ci.yml`) builds with `-DA_WARNINGS_AS_ERRORS=ON`, runs ctest, checks version consistency across `CMakeLists.txt`, `src/astra/frontend/driver/version.hpp`, `tools/lsp/server.cpp` (`kServerVersion`), and `tools/vscode-a/package.json`, and runs an ASan/UBSan integration pass.


## Project layout (high level)
- `apm/` — the A package manager (A modules for manifests, registry/resolution, install, CLI).
- `install/` — user-facing installers: `install.sh` (curl|sh, Linux/macOS) and `install.ps1` (irm|iex, Windows). They pull versioned assets (`a-<platform>.tar.gz|.zip`, `a-language.vsix`) from GitHub Releases; `.github/workflows/release.yml` builds those assets on `v*` tags via `tooling/release/package.sh` (which stages `bin/` + `astralib/` + `stdlib` — everything `a` discovers relative to its exe).
- `src/astra/frontend/` — C++ frontend modules (`a.hpp` umbrella; `diagnostics`, `lexer`, `ast`, `parser`, `name-resolution`, `type-checker`, `ownership`, `mlir`, `tooling`, `pipeline`, `driver`, `cli`), with the A runtime in `src/astra/runtime/`.
- `src/astra/runtime/` — the A runtime: the C modules linked into compiled programs (`a_runtime.h`/`a_runtime.c` + domain modules such as `core_*.c`, `value_*.c`, `methods*.c`, `builtins_*.c`, `bytes_*.c`, `fs.c`, `json.c`, `os.c`, `net.c`, `time.c`, …; see `src/astra/runtime/` for the current set) plus the C++ frontend-support library in `collections/` and `strings/`.
- `stdlib/` — stdlib docs/notes and A-file modules (native execution is delegated to the LLVM/MLIR backends (`src/astra/frontend/`); the A-subset it supports is still growing — confirm via docs/tests when changing behavior).
- `tools/lsp/` — `a-lsp` (stdio LSP) and smoke tests (`smoke_test.py`, `apm_smoke_test.py`); `tools/vscode-a` — VS Code extension.
- `tests/` — integration, IR, and tooling tests; `examples/` — runnable programs; `docs/` — spec/CLI/compiler/stdlib docs.
- `src/astra/` — the A toolchain: the A runtime in `runtime/` (`a_runtime.h` public API + `a_runtime.c` dispatch/printing + modular domain C modules sharing `a_runtime_internal.h`, plus `python.c`, the Python-interop bridge; `cmake/aruntime.cmake` stages copies into `build/astralib/` and prebuilds `libaruntime.a` once at cmake time with the system C compiler — host target only), the C++ frontend in `frontend/` (lex/parse/sema/codegen for `a check`/`a run`/`a build`/`a fmt`/`a doc`, LSP; `frontend/mlir/mlir_emit_ad.cpp` emits `a`-dialect MLIR — the only MLIR emitter), and the in-process MLIR backend in `mlir/` (`a` dialect, lowering passes, `a mlir-opt` pass-debug driver, `.ambc` bytecode packaging). Codegen is one in-process path: MLIR text → LLVM IR → `llvm::PassBuilder` → `TargetMachine` → `.o` → `clang` link against the staged `libaruntime.a` (driver from `A_LLVM_CC` or PATH). Host builds only — `--target` accepts only the host arch. `A_CODEGEN=c`/`asm` are rejected. Non-host arches (`i386`, `arm`, `riscv64`, RISC-V32, `i8086`) are rejected. Supported host OSes are Linux, macOS, and Windows.
- **MLIR backend:** there is exactly one codegen path, in-process, and MLIR 18 (or newer) dev files are a hard configure-time requirement (no `-DA_WITH_MLIR_CORE=0`/stub build): frontend -> `a`-dialect MLIR (`src/astra/frontend/mlir/mlir_emit_ad.cpp`) -> in-process passes (`src/astra/mlir/`: `a` dialect, `a-canonicalize`, `a-lower-typed`, `a-lower-to-llvm`) -> LLVM IR -> `llvm::PassBuilder` -> `TargetMachine` -> `.o`. Scalars are emitted unboxed (`i64`/`f64`/`i1`) for Sema-proven Int/Float/Bool bindings. `A_AMBC=0` disables the `.ambc` precompiled-package fast path (default on; `a test` uses per-module packages too); `A_MLIR_DUMP=<path>` writes the emitted MLIR text. `a precompile <file.astra|dir>` writes `.ambc` packages (per-module output as `<name>.ambc.d/` with `ambc.meta` + `entry.mlir`); `a mlir-opt <file.mlir|file.ambc>` runs the pass pipeline for debugging (`--emit-bytecode`, `--emit-llvmir`, `--no-emit-llvm-dialect`, pass lists like `cse,canonicalize`). See `docs/mlir-architecture.md`.

## Coding and change conventions
- C++20 in `namespace a`; keep headers next to implementations; follow the existing stage/module structure. Keep warnings clean — CI treats warnings as errors.
- Use Conventional-style commit subjects scoped by area when committing (e.g., `fix(sema): ...`, `feat(lsp): ...`). Keep PRs focused on one behavior.
- **Version bumps:** update all version sources together when changing the project version (see CI check above).
- **Stdlib/native member changes:** update `docs/wiki/stdlib.md` / `docs/wiki/builtins.md`, the LSP builtin docs table (`builtin_docs*.hpp` under `src/astra/frontend/name-resolution/`), and add/adjust a runnable example or test coverage when appropriate.
- **Tooling/LSP behavior changes:** extend golden integration cases and/or `tools/lsp/smoke_test.py` as relevant.
- `a build`/`a run`/`a test` lower A to LLVM IR and use `opt`/`llc`/`clang` to produce and (for `run`/`test`) execute a native binary linked with `libaruntime.a` (built from `src/astra/runtime/`). Python interop is discovered at runtime (not linked at build time); some stdlib modules behave differently across interpreter/native backends — validate with the right command path (`a run`, `a test`, `a check`, `a build`).

Do not edit generated/local build artifacts under `build/` unless explicitly requested.
