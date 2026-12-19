# Documentation

- [wiki/](wiki/index.md) — technical wiki covering the whole toolchain:
  architecture, compiler frontend, LLVM backend, runtime, stdlib, kernels,
  editor tooling, tests, examples, and benchmarks.

- [builtins.json](builtins.json) — generated, machine-readable index of every
  builtin and stdlib export (name, module, arity, signature, summary, doc
  anchor). Regenerate with `tooling/gen/gen_builtin_index.py`.

Design documents:

- [mlir-architecture.md](mlir-architecture.md) — Mojo/KGEN-style in-process
  MLIR architecture (`src/astra/mlir/`), `a` dialect, lowering passes,
  `.ambc` bytecode packages, and implementation status.
- [mlir-typed-values-design.md](mlir-typed-values-design.md) — typed-values
  (`!a.int`/`!a.float`/…) design for the `a` dialect.
- [runtime-typed-abi.md](runtime-typed-abi.md) — typed runtime ABI notes.
- [c-abi-design.md](c-abi-design.md) — `extern fn`: the shipped flat scalar C
  ABI, plus the designed (not implemented) pointer/length, ownership, and GC
  rules for a wider FFI.
- [mojo-kgen-notes.md](mojo-kgen-notes.md) / [mojo-gap-analysis.md](mojo-gap-analysis.md)
  — Mojo/KGEN reference notes and gap analysis motivating the MLIR work.
