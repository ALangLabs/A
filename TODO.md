# TODO

- Native only: the MLIR -> LLVM backend is the sole execution path for
  `a run`, `a build`, `a test`, and `a repl`.
- No bytecode/VM backend is planned; the former `src/astra/frontend/vm/`
  tree was removed.
- Done: `std:kernel_ops` is implemented natively (72 ops in
  `src/astra/runtime/kernels.c`, ids 285-356) with an integration case; the
  remaining ML gap is dtype *storage* (values are still `[f64]`-backed, the
  `dt_*` codecs only round/pack) and autograd.
- Done: generic `class`/`enum` type parameters parse (they were silently
  dropped), and `a fmt` preserves variant/tuple/or patterns and generic enum
  payloads.
- Next: SIMD/vector IR (`vector[T, N]` -> `llvm.vector`) so the fused
  kernels and user loops autovectorize, and `deinit`/drop for deterministic
  memory management.
