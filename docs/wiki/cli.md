# CLI and tooling

The `a` binary (`./build/a`) is the single entry point. `a-lsp` is the
language server; the VS Code extension wraps both. Both are built by the
default `cmake --build build` (`all` target) — `--target a` builds only
`a`, `--target a-lsp` only the server. CMake option `A_ENABLE_LTO=ON`
enables link-time optimization for Release builds (off by default for
faster dev builds).

## Build requirements

Building `a` needs the LLVM/MLIR development files (the whole `a` dialect,
pass pipeline, and LLVM backend are compiled in) plus a C/C++ toolchain:

- Debian/Ubuntu: `sudo apt-get install -y llvm-18-dev libmlir-18-dev clang-18`
- Fedora: `sudo dnf install llvm-devel mlir-devel clang`
- macOS: `brew install llvm` (pass `-DLLVM_DIR=$(brew --prefix llvm)/lib/cmake/llvm
  -DMLIR_DIR=$(brew --prefix llvm)/lib/cmake/mlir`)

CMake probes the usual `/usr/lib/llvm-<ver>` prefixes; if it cannot find
them it stops with a configure-time error naming the packages. There is no
reduced build. Running the resulting `a` binary needs no LLVM install — only
a link driver (`clang`, `cc`, or `gcc`) at compile-and-link time.

## Commands

| Command | Description |
| --- | --- |
| `a run <file.astra>` | Compile and execute. `-c 'code'` runs inline source. |
| `a build <file.astra> -o <bin>` | Compile to a native executable (default `a.out`). |
| `a check <file.astra>` | Type-check only; `--json` for machine-readable diagnostics. |
| `a test [file\|dir]` | Run `fn test_*()` in a file, or recursively discover test files in a directory/codebase (default: `.`). `--filter <substr>` selects matching test names (in scan mode, files with no matches are skipped). |
| `a fmt <file.astra>` | Format to stdout; `-w` writes in place, `--check` exits nonzero if unformatted, `--indent <n>`. |
| `a doc <file.astra>` | Generate docs (markdown; `--json`, `-o <file>`). |
| `a repl` | Interactive REPL — self-hosted A shell on a TTY, line REPL when piped. |
| `a version` / `a help` | Version and usage. |

## Options

- `-I <dir>` — module search directory (repeatable).
- `--stdlib <dir>` — override stdlib root (else `$A_STDLIB` / auto-detect).
- `-j <n>`, `--jobs <n>`, `--parallel` — parallel module checking.
- `-O0 -O1 -O2 -O3 -Os -Oz -Ofast`, `--opt-level=N` (0..3; out-of-range
  values like `9` or `-1` are rejected), `--optnone` — optimization.
- `--no-color` — plain diagnostics.
- Execution backend — `run`/`test`/`repl` always compile natively (the
  only backend; there is no interpreter). Codegen lowers the checked AST to
  `a`-dialect MLIR and compiles it **in-process** — one path, no fallback:
  parse -> canonicalize -> LLVM IR -> `llvm::PassBuilder` opt ->
  `TargetMachine` -> `.o` -> `clang` link with `libaruntime.a`. Building `a`
  requires the MLIR/LLVM dev packages (see
  [Build requirements](#build-requirements)); running it does not. Scalar
  values are emitted unboxed (`i64`/`f64`/`i1`) wherever Sema proves
  Int/Float/Bool types. `A_MLIR_DUMP=<path>` writes the emitted MLIR text.
  On non-Windows hosts a sibling
  `.ambc`/`.ambc.d` package written by `a precompile` is used
  automatically (`A_AMBC=0` disables). Packages record source mtimes
  (`src` records in `ambc.meta`, `<name>.ambc.srcs` for whole-graph
  packages): a changed or missing source falls through to the normal
  pipeline automatically. Packages written before staleness tracking
  (no `src` records) are still trusted unconditionally.
- `--filter <substr>` — `a test` only: run just the `test_*` functions whose
  name contains the substring (e.g. `a test foo.astra --filter dict`, or
  `a test --filter dict` to select across discovered files). For a single
  file, a filter that matches no tests is an error; in directory scan mode,
  files with no matching tests are skipped and an error is reported only if
  no tests match anywhere.
- `--target <arch>` — the LLVM backend is host-only, so `--target` only
  validates that the spec names this machine: an empty value, `native`,
  `host`, or the host arch (`x86_64`, `arm64`/`aarch64`, and the `x86-64`/
  `amd64`/`x64` spellings) is accepted, and every other target (`i386`,
  `arm`, `riscv64`, `i8086`, …) is rejected with a clear error. A lowers to
  `a`-dialect MLIR (`frontend/mlir/`), compiled in-process and linked
  against `libaruntime.a` via `clang`/`cc` (driver found via `A_LLVM_CC` or
  PATH). `a run` executes natively; `a test`/`a repl` require the host
  target.

### Host platform notes

- **Windows**: `a run`/`a build`/`a test` produce and run PE32+
  executables; `a test` uses the serial path (no fork batching) and the
  runtime thread pool is disabled. Winsock2 provides plain TCP, but TLS
  and zlib stay unavailable (no `dlopen`), `import python:<pkg>` interop
  is stubbed out, and POSIX-only facilities (e.g. `terminal` raw mode)
  degrade.
- **Linux / macOS**: full feature set, including Python interop, TLS/zlib,
  and the parallel runtime/test paths.

Environment: `A_STDLIB`, `A_RUNTIME_C` (path to a_runtime.c overriding the
staged-runtime lookup),
`A_LLVM_CC` (link driver override), `A_MLIR_DUMP` (write the emitted MLIR
text), `A_MLIR_OPT` (pass-pipeline override), `A_AMBC` (`0` disables the
precompiled-package fast path), `A_PARFOR` (`0` disables auto-parallel
loops), `A_JOBS`,
`A_GC` (`0` disables the garbage collector), `A_GC_STATS` (`1` prints
per-collection stats to stderr), `A_GC_DEBUG` (`1` enables collector
stage markers).

## Cache

`a run`/`a build`/`a test` use content-addressed run caching, on by
default: the compiled binary is stored under a central cache root
(`$A_CACHE_DIR` when set, else the platform user-cache directory) and
reused when the module contents, the `a` binary, the LLVM library it loads
(codegen itself), the staged runtime sources and `libaruntime.a`, the codegen
knobs (`A_MLIR_OPT`, `A_LLVM_CPU`, `A_LLVM_ATTRS`, `A_PARFOR`, `A_AMBC`),
and the resolved link driver are unchanged. An `a` rebuild, an LLVM upgrade,
or a linker change therefore invalidates cached binaries. `A_NO_CACHE=1` disables caching; it
applies only to the host target and nothing is written beside your
sources. The per-module object cache (`A_SPLIT_UNITS`/`A_DEBUG_UNITS`,
the former `objcache` split-unit path) was removed — those variables
have no effect.

## Editor support

- `a-lsp` — stdio LSP server: diagnostics, hover, definition, references,
  rename, completion, signature help, formatting, semantic tokens, call/type
  hierarchy, inlay hints, code actions.
- `tools/vscode-a` — VS Code extension (syntax, snippets, tasks
  Run/Build/Test/Check/Format, check-on-save).
