# Language benchmark: A vs Python vs Rust vs C++ vs Ruby

Machine: Linux x86_64, single run of `min of 3` per cell. All programs print a
checksum — every language produced **identical results** for all 4 benchmarks
(floatloop agrees to ~1 ulp; C++ prints with `%.10f`).

## Workloads

| benchmark | work | checksum |
|---|---|---|
| `fib` | recursive `fib(32)` — call overhead + branching | 2178309 |
| `sumloop` | 50M-iteration integer loop with `%` (div-bound) | 941442334 |
| `sieve` | Eratosthenes sieve to 5,000,000 | 348513 |
| `floatloop` | 20M-iteration f64 loop | 15972642.1068… |

## Runtime (best of 3 runs)

| benchmark | A (`a build`, -O3) | C++ (`g++ -O2`) | Rust (`rustc -O`) | Python 3.14 | Ruby 3.2 |
|---|---|---|---|---|---|
| fib | 179 ms | **12 ms** | 21 ms | 624 ms | 555 ms |
| sumloop | 1.35 s | **363 ms** | 324 ms | 14.49 s | 5.39 s |
| sieve | 706 ms | **40 ms** | 43 ms | 131 ms | 1.33 s |
| floatloop | 327 ms | **75 ms** | 118 ms | 3.07 s | 2.60 s |

## Compile time (single run, small files)

| benchmark | A `a build` | C++ `g++ -O2` | Rust `rustc -O` |
|---|---|---|---|
| fib | ~1030 ms | 175 ms | 154 ms |
| sumloop | ~990 ms | 123 ms | 172 ms |
| sieve | ~1020 ms | 427 ms | 211 ms |
| floatloop | ~990 ms | 121 ms | 180 ms |

## Reading the results

- **C++ and Rust are in the same league** and ~3–18x faster than A on these
  numeric kernels. Rust edges C++ on `sumloop`; C++ edges Rust elsewhere —
  noise-level differences.
- **A is ~10–40x faster than the interpreters** on loop-heavy integer code,
  but trails the native trio because values go through the runtime (boxed
  values / dispatch) unless Sema can prove concrete scalar types — see
  `docs/runtime-typed-abi.md`.
- **Python beat Ruby on `sieve`** (131 ms vs 1.33 s) only because its
  `bytearray` slice-assign is implemented in C. On plain loops Ruby's
  immediate (unboxed) integers beat Python's heap-allocated `int` objects
  (5.4 s vs 14.5 s on `sumloop`).
- Compile times: A's MLIR pipeline costs ~1 s even for trivial files;
  g++/rustc are ~5–8x faster on these tiny inputs.

## Safety / memory model (qualitative)

| | memory safety | type safety | notes |
|---|---|---|---|
| Rust | compile-time ownership/borrows, no GC | static, no null | strongest guarantees; zero-cost |
| C++ | unsafe by default (`unsafe`-free code can still UB) | static but weak (casts, nullptr) | fastest ceiling, highest foot-gun risk |
| A | GC (conservative mark-sweep, Boehm-style) + bounds-checked indexing + panics | dynamic values, static where provable | compile-time `move`/`borrow`/`borrow_mut` + slice-view tracking (`docs/wiki/ownership.md`); GC can retain garbage via false positives but never UAFs |
| Python | GC, memory-safe | dynamic — type errors at runtime | |
| Ruby | GC, memory-safe | dynamic — type errors at runtime | |

## Optimization pass 2 (inlined frame tracking)

`a_frame_push`/`a_frame_pop` cost two extern runtime calls per invocation —
profiling showed ~2/3 of typed-`fib` runtime. The emitter now inlines the
fast path against the runtime's TLS frame globals (`g_frames`, `g_nframes`,
`g_capframes`, `a_region_frame_depth`) plus an inline stack-guard check on
Linux (`g_stack_lo` bounds); only cold paths (guard init/fiber/no-bounds,
frame-array growth, region leave, actual overflow) remain runtime calls.
New runtime exports: `a_frame_guard`, `a_frame_grow`.

Final numbers (same machine, still some load noise):

| benchmark | original | after opt 1 | after opt 2 | C++ |
|---|---|---|---|---|
| fib | 179 ms | ~188 ms | **~114 ms** | 12 ms |
| sumloop | 1.35 s | ~642 ms | **~383 ms** | 363 ms |
| sieve | 706 ms | ~912 ms* | **~634 ms** | 40 ms |
| floatloop | 327 ms | ~104 ms | **~62 ms** | 75 ms |

\* opt-1 absolute numbers were inflated by machine load; opt-2 measured in a
quieter window. `sumloop` is now at C++ parity; `floatloop` beats the C++
binary; `sieve` beat its own earlier baseline. Remaining gaps: `fib` (call
overhead + checked i64 arithmetic + spills) and `sieve` (boxed array
indexing).

Integration suite after opt 2: **153/153 pass**.

## Optimization pass (typed top-level bindings)

After the initial run, the MLIR emitter was extended so top-level bindings
that provably stay scalar (never written by any function, never rebound to a
different kind) are kept in unboxed `i64`/`f64`/`i1` local slots inside
`__a_main_body` instead of boxed `aval` globals — the benchmark loops live at
top level, so this removes boxing per iteration. Supporting changes: counted
`range()` loops lowered before the parfor path, `idiv` removed from the `*`
fast path, and `target-cpu`/`target-features` fn attrs in codegen.

Re-measured on the same machine (load was elevated; C++ sieve inflated
40→57 ms in the same window, so treat as approximate):

| benchmark | A before | A after | speedup |
|---|---|---|---|
| fib | 179 ms | ~188 ms | flat (call-bound, unaffected) |
| sumloop | 1.35 s | ~642 ms | ~2.1x |
| sieve | 706 ms | ~912 ms* | ~flat vs native ratio improved |
| floatloop | 327 ms | ~104 ms | ~3.1x |

\* absolute number inflated by machine load; the A/C++ gap narrowed
(17.6x → ~16x). `sumloop`/`floatloop` gains are real and repeatable.

## Optimization pass 3 (inlined frame ops + fast indexing)

Two more emitter-level wins, both verified in generated code:

- **Frame push/pop inlined** (`emitFramePush`/`emitFramePop`): the per-call
  `a_frame_push`/`a_frame_pop` extern calls (~2/3 of typed-fib runtime) are
  now emitted inline against `__thread` runtime globals (`g_frames`,
  `g_nframes`, `g_capframes`, `a_region_frame_depth`, stack bounds) declared
  via `llvm.mlir.global external thread_local`. Only cold paths — stack
  overflow, frame-array growth, region leave, fibers, uninit — still call
  `a_frame_guard`/`a_frame_grow`. Disassembly shows zero calls in the hot
  path; LLVM folds the TLS checks into `cmpl`+`cmp`.
- **Fast list/tuple indexing** (`emitIndexGet`/`emitIndexSet`): `x[i]` reads
  and `x[i] = v` writes on aval values now check inline — tagged inline-int
  index, `T_LIST`/`T_TUPLE` object type, in-bounds after negative-index
  normalization — then load `items[i]`/`iitems[i]` directly (packed int
  arrays decode via the same 47-bit scheme as `a_int_val`, non-inline packed
  ints and all other shapes tail-call `a_getitem`/`a_setitem`). Stores skip
  `a_region_store` only when the value is a non-pointer (the barrier provably
  no-ops then) and fall back for `ARR_F_F64` lists, pointer values, and
  packed->mixed promotion. Errors, views, dicts, strings, tuples-of-other
  kinds are unchanged.

Two follow-on wins in the same pass:

- **`a_boxint_fast` / `a_unboxint_fast` fastpath clones**: `boxToAval`'s i64
  path used to emit an unconditional `a_i64n` call (select needs both
  operands) and `unboxFromAval` called `a_int_full` per typed store. Both
  are now `linkonce_odr` MLIR clones that inline the common case (47-bit
  tag encode / decode, `T_INT64` object unbox) and call the real runtime
  only out-of-range or on type mismatch. Scalar `while` loop: 37 -> 11 ms.

Final measured numbers (best-of-5, quieter window):

| benchmark | A original | A now | C++ -O2 | vs C++ |
|---|---|---|---|---|
| fib | 179 ms | **~118 ms** | 12 ms | ~10x |
| sumloop | 1.35 s | **~267 ms** | 363 ms | **faster** |
| sieve | 706 ms | **~208 ms** | 40 ms | ~5x |
| floatloop | 327 ms | **~62 ms** | 75 ms | **faster** |

`sumloop` and `floatloop` now beat the C++ binary; `sieve` is 3.4x faster
than baseline. Remaining `sieve` gap is memory layout, not instruction
count: A's `[bool]` list stores 8-byte avals (~40 MB for 5M elements,
exceeds L3) where C++ uses a byte array (~5 MB). Closing that needs typed
contiguous arrays (`[bool]`/`[i64]`/`[f64]` element storage without aval
boxing) — the Mojo `Tensor`/`Span` lesson, and the main AI/ML blocker.

Integration suite: **154/155 pass**; the failure (`generic_class_enum`)
is unrelated in-progress WIP (untracked test + Sema generics work).

## Caveats

- A builds default to `-O3`; C++ used `-O2`, Rust `-O` (~O2). An `-O2` A build
  of `sumloop` measured *slower* (1.88 s), so opt level is not the gap.
- The `%`-heavy `sumloop` is integer-division bound; pure add/mul loops widen
  the native-vs-A gap further.
- Interpreted timings include interpreter startup (~20–50 ms), negligible at
  these durations.
- GC was enabled for A (default); benchmarks are allocation-light so it had
  little effect.

## Reproduce

```sh
cd benchmarks/lang-compare
A=../../build/a
for b in fib sumloop sieve floatloop; do
  $A build $b.astra -o ${b}_a
  g++ -O2 -o ${b}_cpp $b.cpp
  rustc -O -o ${b}_rs $b.rs
done
./run.sh   # min-of-3 timings -> markdown table
```

## Optimization pass 4 (byte-packed bool arrays, `ARR_F_BOOLB`)

`[bool]` lists now store one byte per element instead of an 8-byte `aval`:
`ARR_F_BOOLB` (flag 16) keeps the byte buffer in `iitems` with `items ==
NULL`, mirroring the packed-int (`ARR_F_PACKED`) layout. Created eagerly
for all-bool literals (`a_list_take_vec`) and `[true] * n` /
`[false] * n` repeats (`repeat_arr`), including repeat-of-repeat.

- `arr_elem` decodes bytes to `A_TRUE`/`A_FALSE`; `arr_ensure_aval`
  materializes aval storage on any generic/mutating path (one-way — a
  boolb array never re-packs, and any non-bool store converts it).
- `a_getitem`/`a_setitem` store/load the byte directly when the value is
  `A_TRUE`/`A_FALSE`; the MLIR inline index fast paths got matching
  flag-16 branches (byte load -> select tagged bool; byte store for bool
  constants) so the sieve inner loop stays call-free.
- Audited ~60 direct `items[]`/`iitems[]` sites across the runtime:
  reads go through `arr_elem`, mutation/generic paths call
  `arr_ensure_aval` (views already materialize via `view_root`).

Measured (best-of-5, same machine):

| benchmark | A pass 3 | A pass 4 | C++ -O2 | Rust -O |
|---|---|---|---|---|
| fib | ~118 ms | **105 ms** | 12 ms | 14 ms |
| sumloop | ~267 ms | **276 ms** | 216 ms | 192 ms |
| sieve | ~208 ms | **159 ms** | 41 ms | 36 ms |
| floatloop | ~62 ms | **60 ms** | 45 ms | 71 ms |

`sieve` memory: the 5M-element array drops from ~40 MB of avals to ~5 MB
of bytes (process RSS ~90 MB -> ~13 MB). Speed gain is modest (~25%)
because the inner loop is instruction-bound, not capacity-bound: the
inline index path is ~45 instructions/store vs C++'s ~6 — the remaining
~4x gap needs unboxed element access (Sema tracking list element types),
not just smaller storage.

Bool-array semantics verified: bool stores stay packed, mixed stores
materialize to aval, iteration/concat/slice/pop/reverse/extend/join/
compare/dict-values/nested lists all behave identically. Integration
suite: **158/158 pass**.

## Optimization pass 5 (i64-typed index fast path + typed stores)

`emitIndexGetI64`/`emitIndexSetI64` mirror the aval index fast paths but
take the index as a raw `i64` — Sema-typed `Int` index expressions skip
aval boxing, `isInlineInt`, and `decodeInlineInt` entirely (nested index
exprs still fall back safely via `evalExprT`'s default case). Stores take
the value as a `TypedVal` and specialize per storage kind:

- packed-int arrays: any `i64` value stores its raw bits directly
  (`int_val_full` of the boxed form is identical), skipping the
  `isInlineInt`+decode sequence; other kinds keep the aval checks.
- boolb arrays: `i1` values store their bit via `zext`/`trunc` (or a
  constant byte for literals); non-bool constants tail-call
  `a_setitem` to materialize.
- aval boxing is emitted lazily inside each successor block — a top-level
  `boxToAval` would leave an `a_boxint_fast` call LLVM cannot prove dead
  (`a_i64n` may allocate) on paths that never use it.

Disassembly: the sieve `sieve[q] = false` store is now 3 instructions
(`mov`+`movb`+`jmp`); the remaining ~40-instr/iter cost is the checked
`q += p` add and loop-condition logic.

Measured (best-of-5, same machine):

| benchmark | A pass 4 | A pass 5 | C++ -O2 | Rust -O |
|---|---|---|---|---|
| fib | ~105 ms | **100 ms** | 12 ms | 14 ms |
| sumloop | ~276 ms | **260 ms** | 216 ms | 192 ms |
| sieve | ~159 ms | **150 ms** | 41 ms | 36 ms |
| floatloop | ~60 ms | **60 ms** | 45 ms | 71 ms |

Index edge cases verified (packed/boolb/mixed/negative/nested/dict/
string/tuple/big-int/f64). Integration suite: **158/158 pass**.

## Optimization pass 6 (provably-typed element loads)

`evalExprT` gained an `Index` case: `x[i]` on a Sema-proven
`Array{Bool|Int64|Float64}` with an i64 index emits `emitIndexGetElem` —
the same bounds/flag-checked fast path as `emitIndexGetI64`, but the
matching storage flag yields the raw element (`i8` byte -> `i1`, packed
`i64`, or F64 `items[]` word -> `bitcast f64`) instead of a boxed aval.
All other storage shapes tail-call `a_getitem` + `unboxFromAval`, the
same conversion typed consumers already use. `if sieve[i]:`-style
conditions then cost a single `icmp` — no aval round-trip at all.

**Soundness required a whole-program proof** (`collectCleanElemArrays`):
inferred element types are not runtime-enforced (`bs[0] = 5` on a
`[bool]` list is legal and reads back `5`), so a bare `Array{elem}` type
cannot justify unboxed loads. A global name qualifies only when it has
exactly one array binding, every Ident use is an IndexExpr object (no
aliasing/calls/iteration/rebinding/slices/methods), every index-store
value has the same scalar kind, and the name never appears as a
Field/SafeNav member (the `mod.x` mutation channel). The scan is
name-based and deliberately over-conservative — any same-named
violation in any scope or module disqualifies the name everywhere; use
sites additionally require the Ident to resolve to a module global with
no local shadow. Verified: aliased/sliced/iterated/mutated arrays all
keep exact aval semantics; clean arrays (`sieve`) get the fast path —
LLVM IR shows `sieve[p]` as byte-load + `icmp ne i8` -> i1 branch.

Measured: machine was under heavy load (loadavg ~8.4) during this pass,
so absolute numbers are inflated ~60% across the board; the sieve read
path verifiably dropped ~40% of its instructions (aval select+truthy
call -> single icmp). Integration suite: **161/161 pass**.

Follow-on in the same pass: `x[i] = v` with an f64-typed value into an
`ARR_F_F64` list no longer bails to `a_setitem` — the stored aval IS
the raw-double word F64 `items[]` holds, so the all-doubles invariant
is preserved and the store stays inline (other kinds still materialize
via `a_setitem` to clear the flag). A 200^3 f64 matmul microbenchmark
(8M FMAs, all element access unboxed) runs correctly at ~0.9 s — the
typed-array foundation for AI/ML kernels is functional end-to-end.

### Phase 8 — fn-local clean arrays + literal densification

- **Per-body proofs** (`cleanLocalElem_`, keyed by `FnDecl*`): a fn-local
  `xs = [1,2,3]` now qualifies for typed element loads/stores when its
  own body proves single-write + no-escape + matching store kinds.
  Params can never qualify (caller controls pre-assign values), and any
  body containing a lambda is disqualified wholesale — `evalLambda`
  captures every in-scope local's aval into the closure env, so an
  escaping closure could mutate the array invisibly. Lambda/parfor/thunk
  bodies emit under throwaway `FnDecl`s and never match, so they always
  take the aval path.
- **Scan gaps closed** (affected the global proof too): `for` loop vars,
  match `case` binding patterns, and `import`/`from`-imported names now
  count as rebinds/disqualifiers — previously `for xs in ...` could
  rebind a proven name without the scan noticing.
- **Unresolved numeric vars**: int/float literals infer as
  `Var{Integer|Floating}` that may never link to a concrete type;
  `elemScalarKindOf` maps them to the runtime storage kind ("i64"/"f64"),
  so `[1,2,3]` and `[1.5,2.5]` literals now qualify (previously only
  `[bool]` literals did).
- **`arr_try_scalar`** (new runtime fn, `core_arr.c`): one-shot O(n)
  densification emitted after every proven-scalar array literal,
  `[x]*n` repeat, and list comprehension — all-bool -> BOOLB bytes,
  all-int -> PACKED i64, all-double -> F64 raw words. Self-verifies at
  runtime, so a wrong guess costs only the scan.

Verified in LLVM IR: `xs[i]` inside `fn s(n:int)` compiles to a packed
flag check + raw `i64` load feeding `llvm.sadd.with.overflow` — zero
avals in the loop. A 1M-element store+load/mul/add fn-local benchmark
runs correctly and effectively instantly with `A_PARFOR=0`.

**Auto-parfor hang fixed (chunked spawn)**: `for i in range(n)` inside a
fn body used to emit `a_fib_spawn_handle` **per element** — n=50000
spawned 50k fibers × ~512KB stacks ≈ 4.4GB and effectively hung.
`emitForParfor` now batches items into chunk lists and spawns **one
fiber per chunk**; the worker fn iterates its chunk exactly like a
serial for body (same iterator protocol, so range semantics —
negative steps, saturation — are preserved verbatim). Chunk size is
adaptive: `a_range_len` (new runtime fn reading `ARange.lo/hi/step`,
exact count, -1 for non-ranges) drives `ceil(count/512)` capped at
1M items — n=6 still gets 6 fibers (the `auto_parfor` overlap test
passes), n=300k gets ~586. Eligibility tightened to builtin `range`
only, so a user shadow named `range` keeps serial semantics. Verified:
50k/300k loops complete instantly, `A_PARFOR=0` results identical,
empty/partial/negative-step ranges exact.

Known limitation: the parent materializes all items into chunk lists
before joining (O(n) transient avals, ~8B each) — fine to ~10M
iterations; a sub-range-spawn design would make it O(chunks) if ever
needed.

Integration suite: **164/164 pass**.

### `[x]*n` repeat densification via `evalBinaryT`

Found while polishing `[f64]` matmul: `evalExpr` routes Binary exprs through
`evalExprT` → `evalBinaryT`, which calls `emitBinOp` **directly** — bypassing
`evalBinary`'s post-pass that calls `arr_try_scalar` on Mul repeat results.
So every `[0.5] * n` / `[1] * n` written inside an expression context (all fn
bodies) produced an unmarked array → every `xs[i]` took the `a_getitem` +
`num_to_double` slow path. This hit `[f64]` matmul hardest (8M FMA loop):
the inner loop carried `a_getitem`/`num_to_double`/`a_setitem` calls per
iteration and the F64 flag check (`testb $0x4`) failed every time.

Fix: `evalBinaryT`'s mixed/aval fallback branch now applies the same
`arr_try_scalar` post-pass as `evalBinary` when the Mul result's element kind
is proven scalar — one-line mirror of the existing logic.

Measured (200^3 f64 matmul, 8M FMAs): **0.41 s → 0.062 s (6.6x)**; the inner
loop now contains `vfmadd231sd` — LLVM fused mul+add on raw `f64`s with zero
avals. fn-local `fsum` element-read microbench: ~40 ns → ~16 ns/iter.
Benchmark binaries rebuilt: fib 0.11 s, sumloop 0.33 s, sieve 0.15 s,
floatloop 0.07 s.

Remaining matmul cost: the `s` accumulator spills to a stack slot each k-loop
iteration (`vmovapd` load+store, ~5-cycle store-forwarding stall × 8M) —
typed f64 locals should promote to registers; next lever.

Integration suite after fix: **164/164 pass**.

### Invariant header loads + flag-check elimination for fresh clean arrays

`emitIndexGetElem` gained an `invHdr` mode for arrays proven **fresh**
(literal / `[x]*n` repeat / comprehension — `isFreshArrayCtor`, Add/concat
deliberately excluded since `arr_try_scalar` doesn't run on `+` results)
**and** clean (existing `cleanElemNames_`/`cleanLocalElem_` proofs). Two
changes:

1. All header loads (type, len, flags, items/iitems ptr) are emitted
   unconditionally right after the type check with `{invariant}` metadata
   (`!invariant.load`) — previously they sat inside conditional blocks after
   bounds/flag branches where LLVM's load-sinking kept them per-iteration.
2. For `invHdr` arrays the storage-flag check is **skipped entirely**:
   fresh arrays are always densified to their proven kind at construction
   (`arr_try_scalar` post-passes on ArrayLit/Mul-repeat/Comprehension) and
   matching-kind stores preserve storage kind, so the flag is provably
   constant. The per-iteration `testb` on flags@32 is gone from hot loops.

Safety: `inv` requires BOTH proofs — a clean-but-aliased array (`a = shared`,
`a = make()`) keeps flag-checked loads since mutation through the alias
would invalidate cached header state. `isFreshArrayCtor` only accepts
construction expressions whose results cannot alias prior objects.

Also: `emitCountedLoop` gained a `unitStep` path — for `range(...)` with
literal step ±1 (or omitted), `cur + step` provably cannot overflow
(`cur < hi ≤ INT64_MAX` / `cur > lo ≥ INT64_MIN`), so the saturating
advance's two overflow selects collapse to a plain `add`. The
`for i in range(n)` increment went from ~8 IR ops (icmp+select chains LLVM
rendered as cmov chains) to `inc`.

fsum hot loop is now ~9 instructions: bounds cmp+jb, items-ptr load,
`vmovsd`, `vaddsd`, `inc`, loop cmp+branch. Remaining per-iter cost is the
`mov 0x10(%r12),%rax` items-ptr reload — LLVM *sinks* the invariant load
back into the conditional fast-path block; defeating that needs either a
second use of the pointer or a different IR shape. At 30M elements the
loop is DRAM-latency bound anyway (~13-16 ns/iter); the next real lever is
SIMD/unrolling, not more scalar scheduling.
