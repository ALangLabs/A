# A → C FFI: design and step 1

Status: step 1 implemented (`extern fn` with a flat scalar ABI). Pointers,
strings, and aggregates are **not** implemented — they need one language
decision (an `unsafe` pointer type) that this document scopes but does not
take.

## Why the boundary is hard here

Every A value is a boxed, NaN-tagged 64-bit word (`aval`). Memory is
managed by a conservative mark-sweep collector (`src/astra/runtime/gc.c`)
that scans the C stack and callee-saved registers for anything that looks
like a pointer into a registered block. Three properties of that model
decide what a C call can safely see:

1. **Values are boxed and typed at runtime.** A C function cannot receive an
   `aval` and read it without the runtime's tagging rules, so the boundary
   must convert: unbox on the way in, box on the way out.
2. **The collector does not move objects.** mark-sweep marks and sweeps, it
   never compacts, so a pointer into an A object's payload stays valid for
   as long as the object stays *live* — stability is free, liveness is not.
3. **Interior pointers are not roots.** The collector recognises block
   starts (16-byte aligned); a pointer into the middle of a string's bytes
   is not a root and will not keep its owner alive.

Consequence: any pointer handed to C must be backed by an A-side reference
that outlives the call. In step 1 we sidestep the question entirely by
never handing out a pointer.

## Step 1: the flat scalar ABI (shipped)

```a
extern fn cabi_add(a: int, b: int) -> int = "cabi_add"
extern fn cabi_scale(x: float) -> float = "cabi_scale"
extern fn cabi_is_positive(x: int) -> bool = "cabi_is_positive"
extern fn cabi_bump(by: int) -> void = "cabi_bump"
```

* `extern fn` is a **declaration**: no body, no `impl`, never instantiated
  for generics (rejected), never given default arguments (rejected), never
  variadic (rejected).
* The optional `= "symbol"` clause names the C symbol. Without it the A
  name is used, which is the common case for a `snake_case` C library.
* Supported parameter and return types are exactly `int`/`i64`, `float`/`f64`,
  `bool`, and `void` as a return type. Anything else — `str`, arrays,
  structs, optionals, function values — is a *diagnostic at check time*, not
  a backend failure, so `a check` tells the truth about what will link.
* Lowering: the emitter writes one `llvm.func @symbol(...) -> ret` per
  declaration (in every module unit, next to the runtime decls), and each
  call becomes a direct `llvm.call` with explicit conversion around it:
  `a_unboxint_fast` / `num_to_double` / `a_truthy_raw_fast` on the way in,
  `a_boxint_fast` / `bitcast f64→i64` / `llvm.select` to the tagged boolean
  words on the way out. Integer results are boxed as `int`, float results as
  `float`, `bool` as `true`/`false`, and a `void` call evaluates to `None`.
* Because `int` is `i64` on the C side, an A `int` never needs truncation,
  and a `bool` crossing the boundary is a single `i1` (no `_Bool` subtlety
  because the ABI is the same in practice for the targets we emit for).

The ABI is the platform's C ABI for these scalar types; there is no ABI
suffix or versioning yet. A C companion is linked by adding its object to
the runtime archive `a` links against (`tests/integration/c_abi/` does this
with a copy of the staged `libaruntime.a` and `A_RUNTIME_C`); a first-class
`a build --link` surface is a separate change.

### What this deliberately cannot do

* No `str`, no `bytes`, no arrays, no structs, and no callbacks — nothing
  whose representation is a pointer with a length or a layout contract.
* No calling a C function that can call back into A. The A-side frame
  bookkeeping assumes a single A stack, so a re-entrant call would corrupt
  tracebacks; a C function that never calls back is safe because its frame
  contains only unboxed scalars.
* No link-time checking that the symbol exists with the declared signature.
  A mismatch is a C-level bug (wrong results or a crash at the boundary),
  not a diagnostic. Step 2 should consider emitting the prototype into a
  generated header so the C side can `#include` the declaration the A side
  believes in.

Safety of step 1 rests on one argument: **no A-owned address escapes**. The
call frame holds only `i64`/`f64`/`i1`, so a collection during the call (or
after it) cannot invalidate anything C saw, and C cannot retain a reference
to an A object because it never receives one.

## Step 2: pointers and lengths (designed, not implemented)

This is the language decision that needs the owner's sign-off: A has no
pointer type today, and adding one is not a backend detail.

Proposed surface:

```a
unsafe:
    p = ptr_of(bytes)                 # ptr[u8], borrowed
    n = cabi_compress(p, bytes.len)   # fn cabi_compress(p: ptr[u8], n: i64) -> i64
```

* **A new `ptr[T]` type**, constructible only inside `unsafe:` (or from a
  builtin that is itself marked unsafe), non-nullable, not storable in a
  struct or a collection, not returnable from an `unsafe:` block. It exists
  to be passed and `ptr_add`-ed, nothing more.
* **`unsafe:` as a block scope**, not a function attribute — the smallest
  region in which the type system stops guaranteeing safety, matching the
  ownership checker's existing per-scope borrow tracking.
* **Borrowed for the call only.** A pointer argument is a borrow with the
  lifetime of the call expression. The callee's `lifetime` parameter could
  later express "returned pointer aliases parameter 1"; until then a
  `ptr[T]` return is rejected.
* **Lengths are explicit `i64` parameters** in the ABI (ptr+len, not a
  fat pointer), because that is what C libraries accept and it keeps the
  lowering a plain `llvm.inttoptr` + `llvm.call`. `str`/`bytes` get a
  `(ptr, len)` conversion pair; the conversion is a `borrow`, not a copy.
* **Ownership: C never frees A memory.** The borrowed pointer is valid for
  the duration of the call and no longer; a C function that stores it is
  the caller's bug, exactly like `&x` escaping into a longer-lived struct
  in C. Functions that *allocate* (`malloc`-style) return `ptr[u8]` with an
  explicit "caller frees" contract, or are wrapped by an A stdlib function
  that copies into a `bytes` immediately — no ownership transfer through
  the FFI boundary in the first version.
* **GC interaction.** Because the collector is non-moving, a payload
  pointer stays valid while live; the safety rule is therefore liveness
  only, and there are two ways to get it: (a) the argument expression's
  source variable must be live across the call — which the ownership
  checker already knows, and (b) the call is synchronous and cannot
  re-enter A, so no A code runs while C holds the pointer. Passing a
  *temporary* (a freshly built string) must therefore keep the temporary in
  a spill slot the collector can see; the emitter already does this for
  call arguments, and step 2 must add a golden case that forces a
  collection during a call to prove it.
* **Regions** are a separate, stricter question: a value in a region block
  may be dropped at the region's end, so a pointer taken inside a region
  must not outlive the block. The rule is the same borrow rule the region
  checker already enforces; the FFI must not become a hole in it.

## Out of scope for both steps

* Shared-library loading (`dlopen`), function pointers / callbacks into A,
  variadic C functions, struct-by-value arguments, SIMD/vector types.
* Automatic header generation and symbol-existence checking at build time.
* Threads crossing the boundary: the collector's roots are per-thread, so a
  C thread calling an A function is not supported (same restriction as
  `parfor` workers today).

## Test coverage

`tests/integration/c_abi/run_cabi_test.sh` (ctest name `c-abi`) compiles
`companion.c` with the same C compiler the driver links with, folds the
object into a copy of the staged runtime archive, and runs
`extern_c.astra` — which calls integer, float, mixed, bool, and `void`
externs, feeds a C `bool` into an A `if`, and reads back C state mutated by
a `void` extern. The expected output is checked in as `extern_c.out`.
