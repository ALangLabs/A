# Faster, accurate, AI/ML-ready A

This page summarizes compiler + standard-library changes informed by a read
of the Mojo reference (`/tmp/opencode/mojo-reference`, `modular/modular`)
mapped onto A. It lists what landed and, honestly, what is still a gap.

## What landed

### 1. Mojo-style inlining control (speed) — compiler

Contextual keyword before `fn` (no `@decorator` syntax in A):

```python
always_inline fn square(x: int) -> int:      # LLVM `alwaysinline`
    return x * x

noinline fn heavy(x: int) -> int:            # LLVM `noinline`
    return square(x) + square(x + 1)

inline fn mid(x: int) -> int:                # LLVM `inlinehint`
    return x + 1
```

Works on top-level functions, `class` methods, and `impl` methods. The
contextual keyword is only special immediately before `fn`, so `inline`,
`noinline`, and `always_inline` remain ordinary identifiers everywhere else.

Mapping (`mlir_emit_ad.cpp` → MLIR `passthrough` → LLVM IR attribute):

| A modifier        | LLVM attribute  |
|-------------------|-----------------|
| `always_inline`   | `alwaysinline`  |
| `noinline`        | `noinline`      |
| `inline`          | `inlinehint`    |
| (none)            | optimizer default |

Mojo's `@inline(.always)` / `@no_inline` / `@always_inline("builtin")`;
A has no `@decorator`, so contextual keywords are used instead. Both the
raw-scalar typed core (`__a_tc_*`) and the boxed-ABI thunk are marked.

Implementation: `src/astra/frontend/ast/stmts.hpp` (`FnDecl::InlineHint`),
`src/astra/frontend/parser/parser_decl.cpp`, `parser_core.cpp`,
`src/astra/frontend/mlir/mlir_emit_ad.cpp`.
Test: `tests/integration/cases/always_inline.astra`.

### 2. `std.math.fast` (speed + accuracy) — stdlib

`import std:math.fast` — see `stdlib/std/math/fast.astra`.

Mojo `math.fast` + numeric-accuracy helpers:

- accuracy: `isclose`, `isclose_symmetric`, `ulp_distance`, `fma_`,
  `fsum` (Kahan compensated sum), `fdot` (4-way unrolled + FMA + Kahan tail).
- fast kernels: `recip`, `rsqrt`, `rsqrt_approx`, `sigmoid`, `sigmoid_fast`,
  `tanh_fast`, `exp_approx`.

`fma` itself is already a native builtin (`llvm.fma`, single rounding); A
already builds with `-mcpu=native`, `-fp-contract=fast`, and exposes
`-O0…-O3/-Ofast`, integer `*_overflow` intrinsics, and `checked` sized-int
conversion ranges. `std.math.fast` adds the Mojo-style names + reductions on
top. Test: `tests/integration/cases/math_fast.astra`.

### 3. `std.nn` (AI/ML ready) — stdlib

`import std:nn` — see `stdlib/std/nn.astra`. Pure-A `[float]`:

- activations (scalar + vector): `relu`, `leaky_relu`, `sigmoid`, `silu`,
  `swish`, `softplus`, `gelu`, `gelu_erf`, `elu`, `mish`, `hardtanh`, `relu6`.
- numerically stable `softmax`, `softmax_t`, `log_softmax`,
  `attention_scores` (1/√d + softmax).
- normalizers `layer_norm`, `rms_norm` (optional `gamma`/`beta`).
- `linear`, `matmul` (transposed-B, FMA inner loop), `transpose`, `conv1d`.
- Kahan-compensated reductions.

Native accelerated paths already exist (`kernel_ops` / `kernels_*` /
`src/astra/runtime/kernels.c`, `linalg_*`, `matmul`, `attention`, `softmax`,
`rms_norm`, `layer_norm`, quantize `int8`, dtype rounding `dt_*`; native ML
kernels in `src/astra/runtime/kernels.c`, `linalg.c`; `std.math` NumPy
surface `ndarray`, `linalg`, `fft`, `ufuncs`, `reductions`). `std.nn` is the
clean composable layer over those. GPU offload is *not* available: the removed
`kernel fn`/`device fn` path compiled device code but had no host launch path,
and `std.gpu` depended on a C FFI that was never implemented.
Test: `tests/integration/cases/nn.astra`.

## Faster — what already existed (kept, Mojo-aligned)

- **Unboxed typed scalars**: Sema-proven `int`→`i64`, `float`→`f64`,
  `bool`→`i1`, raw-scalar `__a_tc_*` typed-core ABI, `a-lower-typed`.
- **`fma`** native (`llvm.fma`); **`-fp-contract=fast`**; **`-mcpu=native`**;
  **`-O0…-O3/-Ofast`**; `std` already uses `fma` in hot loops.
- **No GC pauses on the fast path**; `always_inline` now lets users force it.
- **comptime** (`comptime`, `comptime if/for`, `runComptimePass`,
  `std.comptime`) — Mojo metaprogramming analog; `comptime N` params.
- `.ambc` precompiled packages; in-process MLIR→LLVM→object; run cache.

## Accurate — what already existed (kept)

- No silent narrowing: sized `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64`,
  explicit conversions, literal range checks; `u64`; `f32`.
- **Integer overflow intrinsics**: `sadd_overflow`, `ssub_overflow`,
  `smul_overflow`, `uadd_overflow`, `usub_overflow`, `umul_overflow`
  returning `(value, overflow)`; `smin/smax/umin/umax`.
- Native `fabs`, `copysign`, `fma`, `floor/ceil/round/trunc`, `fmod`,
  `remainder`, `hypot`, `isclose`, `fsum` (new), `fma` (new `fma_`).
- `std.math.fast.isclose` scalar + `ulp_distance`; `std.math` `finfo_f64`.
- **Checked arithmetic** can be built on `*_overflow`; `match` exhaustiveness;
  `Result`/`Option`; ownership/borrow checking; no `null`.

## AI / ML ready — what already existed (kept)

- `std.math` NumPy core (`NDArray`, broadcasting ufuncs, reductions,
  `linalg`, `fft`, `decomp`, `randomgen`, `statslib`, `polynomial`, `numpy`).
- Native **ML kernels** (`kernel_ops`, `kernels_*`, `linalg_*`: matmul,
  attention, softmax, layer/rms norm, conv, pooling, int8 quantize,
  `dt_*` dtype rounding; CPU only — there is no GPU offload path).
- `std.math.fast`, `std.nn` (new), `std.simd`, `std.random`, `std.statistics`,
  `std.fractions`, `std.complex`.
- `std.python` (NumPy/PyTorch interop, zero-copy buffer protocol), `f32s`
  (safetensors), `unsafe` raw memory.

## Known gaps (honest; Mojo has these, A doesn't yet)

These mirror `docs/mojo-gap-analysis.md`. They are **not** implemented here:

1. **Native SIMD codegen.** There is no vector type: `vector[T,N]`/
   `simd[T,N]` never reached codegen (the emitter had no vector type at all)
   and the type-check-only surface plus the scalar-emulated `std:simd`
   shim were removed. The flagship Mojo `SIMD[dtype,width]`→LLVM `<N x ty>`
   lowering is still an open "faster" item and is a **fresh design**: a
   vector type in `types.hpp`, unboxed `<N x ty>` values in the emitter and
   element-wise lowering (see `docs/mojo-gap-analysis.md` §2.3).
   `always_inline` + `fma` + `fp-contract` + `-mcpu=native` + `kernel_ops`
   cover much of it today.
2. **Per-op fast-math flags.** `-Ofast` exists; per-op `FastMathFlag`
   (`nnan/ninf/nsz/arcp/contract/afn/reassoc/fast`) is not yet exposed;
   `fp-contract=fast` is on. New `always_inline`/`noinline` are separate.
3. **More dtypes.** `f16`/`bf16`/`float8` are not sema types; `kernel_ops`
   `dt_*` does round-to-nearest-even `f16`/`bf16`/`f32` on `[f64]` storage
   only. Mojo `DType` matrix not fully mirrored.
4. **`autograd`.** Reverse-mode autodiff is not in stdlib (Mojo itself puts
   it in MAX, not Mojo stdlib); compose `std.nn` + native kernels manually.
5. **Value-semantics `Copyable`/`Movable` traits, `__deinit__`, origins.**
   A has `move`/`borrow`/`borrow_mut` + `drop` + GC; no Mojo trait lattice.
6. **`@always_inline("builtin")`.** Constant-foldable `comptime` uses A's
   `comptime`, not a separate `always_inline("builtin")` spelling.
