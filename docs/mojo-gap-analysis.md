# Mojo gap analysis and roadmap

Goal: identify what Mojo does (from the OSS mirror at `/tmp/mojo-ref`), map each
capability onto A's current implementation, and prioritize the work needed for
parity. Sources: `src/astra/frontend/**` (A), `/tmp/mojo-ref/Mojo/**`
(Mojo stdlib, docs, proposals; the Mojo compiler itself is closed-source —
only design docs under `Mojo/docs/compiler/` are public).

> Note: this is a historical analysis. References to `llvm/llvm_emit.cpp`
> below point at the legacy LLVM emitter, which has since been deleted —
> MLIR lowering (`frontend/mlir/`) is now the only backend. The analysis
> itself is unchanged.

## 1. What the Mojo OSS repo actually contains

The compiler is **not** in the repo (MLIR-based, closed). Public surface:

- `Mojo/stdlib/std/` — the full stdlib *in Mojo source* (~60 modules):
  `builtin` (traits like `Copyable`/`Moveable`/`ImplicitlyCopyable`,
  `AnyType`, literals, `SIMDLength`), `memory` (`Pointer`, `UnsafePointer`,
  `MaybeUninit`, `alloc`), `origin` (`ImmOrigin`/`MutOrigin`/`AnyOrigin`),
  `collections`, `math`, **`simd.mojo`** (~4,500 lines: `Simd`/`Int`/`Float`
  vector types, element-wise ops, shuffles, reductions, intrinsics via
  `std.sys.llvm_intrinsic`), `algorithm/backend/{cpu,tile,unswitch,
  vectorize}` (autovectorization hints the compiler consumes),
  `python` (`PythonObject`, `ConvertibleToPython`), `ffi`, `traits`,
  `reflection` (`reflect[T]` comptime reflection), `compile`
  (`compile_info` → asm/LLVM-IR/object inspection), `runtime`, `sys`
  (`is_gpu`, `dtype_of`, `size_of`, `align_of`, `bit_width_of`,
  `_RegisterPackType`), `_plugin/{cuda,hip,metal}` (GPU plugins),
  `_gpu/primitives`, `testing/prop` (property-based testing), `subprocess`,
  `tempfile`, `logger`, `benchmark`, `itertools`, `complex`, `stat`.
- `Mojo/docs/site/` — full manual + language reference:
  parameterization (`docs/site/manual/parameters/`), metaprogramming
  (`metaprogramming/{comptime-evaluation,constraints,materialization,
  reflection}.mdx`), generics, traits, lifecycle/ownership
  (`lifecycle/{life,death,destruction-transfer,explicit-destroy,
  initialization,trivial}`), errors (typed/variant/parametric-raises/
  context managers), `c-ffi`, operators; reference pages for
  `comptime if/for/match` (`reference/compound-statements.mdx`), decorators,
  cheat-sheets.
- `Mojo/docs/compiler/` — internal design docs: `DesignOverview.md`,
  `arcana/{Generics,WitnessElaboration,Thunks,Conformance}.md`,
  `overviews/{Interpreter,MojoREPL,ParallelElaboration,Variadics,
  LifeOfMojoRegPassableArgs}.md`, `manual/{ParameterSugar,PassesAndIR,
  MojoNotes}.md`. Useful for understanding *how* Mojo compiles even though
  the sources aren't public.
- `Mojo/proposals/` — RFCs: `async-design.md` (**async is still a draft**;
  Mojo has an internal unfinished stackless-coroutine implementation, not a
  stable feature), `value-ownership.md`, `origin-design.md`,
  `unsafe-pointer-v2.md`, `lifetimes-and-provenance.md`, `trait_composition`,
  `where_clauses`, `variadics-design`, `enums`, `pattern-matching`,
  `parametric_alias`, `project-manifest-and-build-tool`.
- `max/` — GPU kernel library (`max.kernels` matmul etc.) showing how Mojo is
  actually used for accelerator programming.

## 2. Mojo headline features vs A's state

### 2.1 Parametric types / generics

- **Mojo**: `fn f[T: Trait](x: T)`, `struct Tensor[rank: Int, dtype: DType]`;
  parameters can be types, values, or bools; automatic parameterization,
  aliases, partial binding, `rebind` (`docs/site/manual/parameters/`,
  `proposals/parameter-binding-syntax.md`, `parametric_alias.md`).
- **A**: `fn id<T>(x: T) -> T`, `<T: Trait>` bounds, `class`/`enum`/`trait`/
  `impl`/`type` all exist (`docs/wiki/declarations.md`,
  `src/astra/frontend/type-checker/sema.hpp` `typeParams`/`typeParamVars`
  on `FnSig`/`StructSym`/`EnumInfo`). `where` constraints **work**
  (`sema` + `tests/integration/cases/*where*`); traits support inheritance.
  **Gap**: no comptime *value* parameters (see 2.2), no aliases-as-parameters,
  no automatic parameterization, trait bounds are checked but there is no
  witness/constraint elaboration system like Mojo's `arcana/WitnessElaboration`.

### 2.2 Comptime metaprogramming

- **Mojo**: `comptime if/for/match`, `Comptime[T]` wrapper, comptime aliases,
  `reflect[T]` field/method reflection, materialization of comptime values,
  constraint implication for generic calls (`docs/site/manual/
  metaprogramming/**`, `docs/compiler/arcana/Generics.md`).
- **A**: `comptime` params are **parsed but not implemented** —
  `docs/wiki/declarations.md:80-85`: "call-site specialization is not
  implemented … comptime functions are effectively unusable today."
  `stdlib/std/comptime/comptime.astra` is a stub (`comptime_version() -> "0.0.1"`,
  runtime `type_tag` helpers). AST already has `ComptimeParam`
  (`ast/stmts.hpp`, `parser/parser_decl.cpp:53-122`); `llvm_emit.cpp:330`
  reads them into `FnInfo::paramNames`.
- **Priority: P0** — this is Mojo's single biggest differentiator and A's
  largest known hole. Implementation path: specialize at the module-graph
  level — clone `FnDecl`/AST per comptime binding before `Sema::analyze`
  (in `pipeline.cpp` `runFrontendPipeline`), so the emitter gets
  specialization for free; then add `comptime if/for` as sugar that
  evaluates a pure-A interpreter subset at parse/sema time.

### 2.3 SIMD / vectorization

- **Mojo**: `std.simd` fixed-width SIMD types lowered to LLVM vectors +
  intrinsics; `std.algorithm.vectorize` backend asks the compiler to
  autovectorize `map`-style loops; `SimdLength`/`_RegisterPackType` for
  register packing; GPU `DevicePassable` types.
- **A**: no vector type. `vector[T,N]`/`simd[T,N]` and the scalar-emulated
  `std:simd` shim were removed — they type-checked but never reached codegen.
  Real perf comes from hand-written C kernels (`linalg_*` / `kernel_ops`
  builtins in `src/astra/runtime/`, one shared core in `kernel_core.c`). The
  MLIR emitter emits **only i64 `aval` words** and routes every operation
  through `a_*` runtime calls — there is **no `llvm.vector`, no vector
  arithmetic, no autovectorization possible**; `clang -O` can only clean up
  allocas.
- **Implementation path (P1, a fresh design)**: reintroduce a vector type in
  `types.hpp` + parser *with* its codegen in the same change — unboxed
  `<N x ty>` values in `mlir_emit_ad.cpp`, element-wise ops lowered to
  native vector IR so LLVM's loop vectorizer/SLP can fire, and the aval ABI
  kept for boxing at boundaries.
  Autovectorization of `for` loops needs real LLVM arithmetic instead of
  `a_add` calls — i.e. the `*_fast` runtime helpers + unboxed i64/f64 fast
  paths in `llvm_emit.cpp`.

### 2.4 Async / parallelism

- **Mojo**: `async def` stackless coroutines exist internally but are
  **unstable/draft** (`proposals/async-design.md`); `parallelize`/task
  runtime lives in `max.runtime`; `std.algorithm` CPU/GPU backends.
- **A**: no async syntax. Has **implicit parallelism**: runtime thread pool
  (`src/astra/runtime/rt_pool.c`) auto-parallelizes `sum`/`map`/`filter`
  over large lists and `linalg_*` kernels; `A_PAR=0`/`A_PAR_THREADS=N` knobs.
- **Priority: P2** — Mojo itself hasn't shipped stable async; A is arguably at
  parity for user-facing features.

### 2.5 Ownership / memory model

- **Mojo**: deterministic value semantics — argument conventions
  (`owned`/`borrowed`/`inout`/`read`), `deinit`, `__moveinit__`, `Copyable`/
  `Moveable` traits, `Origin` provenance on `Pointer`, `MaybeUninit`, no GC.
- **A**: flow-sensitive `move`/`borrow`/`borrow_mut` + slice-view tracking
  (`frontend/ownership/`) — good borrow-checker parity — but memory is
  reclaimed by a **conservative mark-sweep GC** (`runtime/gc.c`, `A_GC=0` to
  disable). `Pointer<T>` + `unsafe` exist. No `deinit`, no provenance.
- **Priority: P1** — path: `deinit`/drop elaboration in `ownership/` (insert
  destructor calls at scope exit), keep GC as cycle fallback.

### 2.6 Python interop

- **Mojo**: `PythonObject`, `ConvertibleToPython`/`FromPython`, export Mojo
  modules as Python extension modules.
- **A**: `python:` imports, `py` native module, `py.buffer` zero-copy buffer
  protocol; works on all emitters. **Gap**: one-directional; no
  "export A module to Python" packaging.
- **Priority: P0-ish** — parity is mostly there; gap is `a build
  --python-ext` producing a `.so` (small effort reusing the py bridge).

### 2.7 C FFI / native interop

- **Mojo**: `external_call`, `stdlib/std/ffi`, shared-library loading,
  `@export`.
- **A**: no general FFI — native modules are hardcoded tables in
  `name-resolution/native_modules.hpp` + runtime C modules.
- **Priority: P1** — path: `extern "C" fn` declarations lowered in
  `llvm_emit.cpp` to plain LLVM `declare`+call (trivial there); runtime
  `ffi_call`/`dlopen` helpers for completeness.

### 2.8 Package manager / build tooling

- **Mojo**: `mojo build/run/test/doc/format/repl`, `.mojopkg` format, Jupyter.
- **A**: `apm/` package manager (registry/resolver/installer/lockfile),
  `a run/build/check/test/fmt/doc/repl`, self-hosted REPL, LSP + VS Code.
  **Gap**: no Jupyter kernel; no compiled-package format.
- **Priority: P2** — `apm` arguably exceeds Mojo's package UX already.

### 2.9 Compile times / architecture

- **Mojo**: MLIR pipeline, parallel elaboration, fast incremental compile.
- **A**: single-pass C++ frontend; `Sema::analyzeParallel`; LLVM backend via
  opt→llc→clang; a per-module object cache is not implemented. No
  incremental compilation.
- **Priority: P2** — finish object cache.

### 2.10 Errors / exceptions

- **Mojo**: `raises`, `Error` union, typed/variant errors, `try`/`except`,
  context managers.
- **A**: `Result<T,E>` + `expr?` propagation, `defer`, `panic`. **Gap**: no
  `try`/`except` catch, no error variants, no context managers.
- **Priority: P1** — path: parser+sema sugar lowering to Result discriminant
  checks.

### 2.11 Other smaller gaps

- **Variadics**: Mojo full variadic support; A has `*args`→list — partial.
- **Pattern matching**: both have `match`; Mojo's richer (guards, nesting).
- **Reflection**: Mojo `reflect[T]`; A has runtime-only `struct_name`/
  `struct_methods`/`fn_signature` helpers — no comptime reflection (needs 2.2).
- **GPU**: Mojo CUDA/HIP/Metal plugins — A has nothing (P3).
- **Property-based testing**: Mojo `testing.prop`; A has `a test` — P2.

## 3. Prioritized roadmap

### P0 — correctness/interop foundations
1. **Comptime specialization** (2.2): AST-clone specialization in
   `pipeline.cpp` before sema; `comptime if/for` via a parse-time evaluator.
2. **`try`/`except` on `Result`** (2.10): parser + sema + emitters.
3. **LLVM-emit typed arithmetic fast path** (2.3 prerequisite): emit real
   LLVM `add`/`fadd`/`load`/`store` for provably-unboxed `i64`/`f64` locals
   — prerequisite for vector IR and autovectorization.
4. **Python-module export** (2.6): `a build --python-ext`.

### P1 — performance / systems parity
5. **`vector[T,N]` SIMD type** in LLVM backend (`<N x ty>` IR,
   `llvm.vector` intrinsics); port `stdlib/std/simd` to it.
6. **Deterministic `deinit`/drop** in `ownership/`; demote GC to cycle-fallback.
7. **C FFI**: `extern` declarations → LLVM `declare`; runtime `ffi_call`.
8. **Witness/constraint elaboration** for `where` (Mojo `arcana` parity).

### P2 — ecosystem
9. Finish **per-module object cache**.
10. **Jupyter kernel**; richer `match` patterns; property-testing
    stdlib module.

### P3 — explicitly out of near-term scope
- GPU/CUDA/HIP/Metal backends — needs a device abstraction A doesn't have.
- Stable `async`/`await` — Mojo hasn't shipped it either.

## 4. Bottom line

A already matches or exceeds Mojo on: Python-syntax ergonomics, module
system, package manager (`apm`), LSP/tooling, runtime breadth, Python
interop direction, and has a *working* borrow checker plus a native LLVM
backend.
A is decisively behind on: **comptime metaprogramming** (parsed but dead —
highest-leverage fix), **typed SIMD/vector IR**, **deterministic memory
management** (GC vs ownership), **general C FFI**, and **structured error
handling**. Items 1-4 of P0 are prerequisites for most of P1.

## 5. Progress log

### Generic classes and enums (accuracy, §2.1)

`class C<T>` / `enum E<T>` parsed their type-parameter list through
`Parser::parseTypeParamNames`, which consumes the `<` itself — but both call
sites peeked with `match(Tok::Lt)` first. The `<` was eaten twice, the name
loop saw `>` immediately, and every struct/enum type parameter was dropped,
so `test[i]: T` fields, `fn get(self) -> T` methods and generic enum
payloads all failed with "Unknown type 'T'". The call sites now use
`check(Tok::Lt)`. Covered by `tests/integration/cases/generic_class_enum.astra`
(generic class + `[T]` fields + generic method + two type parameters +
payload/nullary generic enum + match).

### `kernel_ops` native kernels (performance, §2.3)

`std:kernel_ops` was advertised (`native_modules.hpp`,
`builtin_docs_kernels.hpp`, sema arity/type rules) but had no C
implementation and no runtime ids, so any call died at emission with
"unbound name 'kernel_ops'". `src/astra/runtime/kernels.c` now implements all
72 documented entries with fused single-pass `fma` loops, bit-identical to the
`linalg_*`/`math_ew_*` kernels they sit beside:

- elementwise `fused_*` family, activations (`relu`/`sigmoid`/`tanh`/`gelu`/
  `silu`/`elu`/`leaky_relu`/`softplus`/`mish`/`bias_relu`/`normalize`),
- reductions (`dot`, `reduce_*`, `argmax`/`argmin`, `reduce_norm(xs, ord)`),
- matrices (`matvec`, `matmul`, `transpose`, `outer`, `eye`, `zeros`, `ones`,
  `full`, `reshape`, `trace`, `diag`, `colsum`, `linear`, `matmul_nt`,
  `matmul_tn`),
- `softmax`/`softmax_rows`/`log_softmax`, `rms_norm`, `layer_norm(_rows)`,
- `attention_scores`, `attention`, `conv1d`, `max_pool1d`/`avg_pool1d`,
- int8 `quantize_int8`/`dequantize_int8`, and the f64/f32/bf16/f16 dtype
  codecs `dt_round(_arr)`/`dt_bits(_arr)`/`dt_from_bits(_arr)`/`dt_name`/
  `dt_itemsize` (round-to-nearest-even, low-precision buffers stay
  `[f64]`-backed).

Measured on a 262144-element vector: `kernel_ops.layer_norm` 3 ms vs the
pure-A `std.math.layernorm` 70 ms (~23x, identical results).
`tests/integration/cases/stdlib/kernel_ops.astra` exercises every entry.

### `a fmt` no longer drops pattern/enum structure (accuracy)

`Formatter::patternText` only rendered literals, ranges and `_`, so variant
(`Shape.Circle(r)`), tuple, binding and `|` patterns were rewritten to `_`
(data loss), and `emitEnum` dropped `<T>` parameter lists and payload fields.
Both are fixed and idempotent on the repo's enum examples and the two
regression cases above.

### `std:math` package-root reachability + NumPy 2.x spellings (parity, §2.3)

A ~78% NumPy API-parity audit found the gap was mostly *wiring*, not implementation: `decomp.astra` (11
functions), `fft.astra` (12) and `signal.astra` (5) existed and were tested,
but `numpy.astra` never imported them, so `math.svd(x)` / `math.rfft(x)` died
with "Module '__init__' has no function '…'". The package root now re-exports
all three (469 → 474 names) and the three modules are covered by runnable
cases: `tests/integration/cases/stdlib/math_{fft,decomp,signal}.astra`.

Closed in the same pass:

- `slogdet` → `(sign, log|det|)` accumulated in log space from the LU
  diagonal, so huge/tiny determinants neither overflow nor underflow;
  singular input returns `(0.0, -inf)` like NumPy (`linalg.astra`).
- `broadcast_arrays` (via `broadcast_shapes_list` + `broadcast_to`),
  `stack(arrays, axis=0)`, `vstack`, `hstack` (`shape_ops.astra`).
- NumPy 2.0 name drift: `trapezoid`/`trapezoid_axis` aliases while `trapz`
  stays for 1.x compatibility, and `around`. `around` deliberately does *not*
  forward to `round`: the scalar `round` is half-away-from-zero (existing,
  documented deviation) while NumPy is half-to-even, so `around` applies
  `_nround_even` on scalars and `rint` on arrays — `np.around(2.5)` = 2.0,
  `math.round(2.5)` = 3.0.
- `convolve`/`correlate`/`convolve2d`/`correlate2d` now default `mode` the
  NumPy way (`full`, except `correlate` = `valid`).

Still open from that audit, in priority order: `array`/`asarray` (A needs
`array_from_list`/`ndarray`), `*_like` constructors, `pad`/`put`/`resize`,
`unique`/`where`/`searchsorted`/`nanmedian`, dtype storage other than f64, and
the `trapz`/`in1d`/`row_stack` deprecation path.

### Two silent-wrong-result codegen bugs (accuracy)

Both produced *valid* programs with *wrong* numbers and no diagnostic, so they
are the worst class of bug for an ML/Numerics language. Both are fixed in the
MLIR emitters (`mlir_emit_ad.cpp` typed `a`-dialect path and `mlir_emit.cpp`
boxed llvm-dialect path) and covered by runnable cases.

1. **Parameters and locals did not shadow imports.** `evalCall`'s
   ident-callee path consulted `aModuleFnAliases_` / `pyMemberAliases_` /
   `builtinAliases_` *before* `bindingValue`, and `aModuleFnAliases_` is never
   cleared per module, so any `from … import f` anywhere in the program leaked
   the name globally. With `import std:math` loaded, randomgen's
   Fisher-Snedecor `f` captured every call to a local/param named `f`:

   ```a
   fn f(x: f64) -> f64: return x + 100.0
   fn g(f: fn(f64) -> f64, v: f64) -> f64: return f(v)
   g(sq, 3.0)   # was 103.0, now 9.0
   ```

   The local/global check now runs first (matching `Sema::inferCall`, which
   already resolved locals first — only codegen disagreed).
   `tests/integration/cases/shadowing.astra`.

2. **Destructuring to existing variables was dropped inside loops.**
   `StmtKind::Destructure` always called `bindLocal`, which allocates a fresh
   slot in the *innermost* scope. Inside a `while` body that slot lived in the
   loop scope, so the enclosing variables never changed:

   ```a
   a = 0.0; b = 0.0
   i = 0
   while i < 3:
       (a, b) = pair(5.0)   # silently a no-op for the outer a/b
       i = i + 1
   # was (0.0, 0.0), now (10.0, 15.0)
   ```

   An already-visible name is now assigned (`storeBinding`, which keeps typed
   f64 slots typed) and only a genuinely new name is bound.
   `tests/integration/cases/destructure_rebind.astra`.

### NumPy parity tranche 2: 316/317 of the curated surface (parity, §2.3)

Additive stdlib work, all reachable from `import std:math` alone (438 → 524
package-root exports) and cross-checked against NumPy/scipy:

- **creation**: `array`/`array_flat`/`array_nested3`, `asarray`, `asanyarray`,
  `asarray_chkfinite(_flat/_list)`, `asfortranarray`, `zeros_like`,
  `ones_like`, `empty_like`, `full_like`, `logspace`, `geomspace`, `diagflat`,
  `tri`, `vander`, `fromiter`, `fromfunction` (flat C-order index callback —
  NumPy passes index arrays; documented deviation).
- **manipulation**: `stack`, `vstack`, `hstack`, `block`, `pad`, `pad_axis`,
  `resize` (np.resize cyclic-repeat semantics), `put`, `putmask`,
  `broadcast_arrays`, `broadcast_shapes`, `size`, `shape`.
- **elementwise**: `true_divide` (+ scalar/rscalar) and `fabs`
  (dual-dispatched: ufuncs.astra's own helpers call the scalar `fabs`, so the
  NumPy name has to accept both f64 and NDArray).
- **stats**: `unique` (sorted, flattened), `searchsorted` (binary search,
  side=left/right), `nanmedian`, `nanargmin`, `nanargmax`.
- **FFT**: `fftn`/`ifftn` (separable, stride-based axis transforms so it works
  for any rank), `rfftn`/`irfftn` (Hermitian-symmetry expansion, `n` for the
  reconstructed last extent) and the 2-D spellings `rfft2`/`irfft2`.
- **IO**: `savez`, `savez_compressed` (same bytes — the container is text),
  `loadz`, `loadz_names`.

Remaining, by design: `where` (a keyword — `where_` is the spelling) and the
documented deviations (`[f64]`-only storage, 1-D/2-D `pad`, dominant-pair
`eig` for n>2, normal-equations `svd`, full-FFT `rfft`).

Verified: `A_NO_CACHE=1 tests/integration/run_tests.sh build/a` → 164/164
passed (uncached); ctest 6/6; every `stdlib/std/math/_check_*.astra` and
`selftest.astra` pass.

### Actionable diagnostics for the two NumPy-porting traps (usability)

The static-typing deviations are cheap to *hit* but were not cheap to
*diagnose*: `math.array([1.0, 2.0, 3.0])` and `math.sum([1.0, 2.0, 3.0], 0)`
failed with the bare `Expected a [[float]], found a [a float type] …`. Both
are now followed by a concrete fix, from `Sema::listCoercionHint`
(a compile-error `= help:` line, so it costs nothing at run time):

- 1-D list where a 2-D one is wanted (and vice versa): "Wrap each row in its
  own list, e.g. [[1.0, 2.0], [3.0, 4.0]]; for a 1-D array use the *_flat
  helper (array_flat/asarray_flat)."
- list where an `NDArray` is wanted: "Lists are not NDArrays; convert first
  with the module's constructor, e.g. array(...), array_flat(...),
  asarray_list(...) or asarray_flat(...)."

The hint classifies by the rendered type name, so unresolved element types
("[a float type]") behave like concrete ones ("[float]"). Existing `.err`
goldens still pass (the runner checks expected lines are present, so the added
help line is invisible to them).
