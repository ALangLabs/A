# Declarations

Top-level and member declarations, verified against
`src/astra/frontend/parser/parser_decl.cpp`, `ast/stmts.hpp`, and
`examples/`.

## Functions

```python
fn add(a, b):
    return a + b

fn greet(name: String) -> String:
    return "Hello, {name}"
```

- Optional parameter/return type annotations; types may be omitted.
  Unannotated parameters and returns are inferred automatically from the body
  and call arguments: the body pins a parameter when it uses it in a
  type-specific way (`a + 1` makes `a` numeric), and a return the body leaves
  unpinned stays flexible instead of demanding an annotation. Values still
  flow through `any`, `T?`, `??`, `?.`, `!`, and `?` without casts.
- Default values on trailing params: `fn f(x = 1)`; variadic `*args` collects
  extras into a list.
- Generic type params: `fn id<T>(x: T) -> T`; generic bounds use
  `<T: Trait>`. `comptime` params:
  `fn f(comptime N: int)`; constraints via `where`:
  `fn same(a: Point, b: Point) -> bool where Equatable:`.
- Lambdas: `double = fn(n) => n * 2`; `(fn(x, y) => x + y)(20, 22)`.

### C functions (`extern fn`)

An `extern fn` declares a C function and calls it directly; there is no body.

```python
extern fn cabi_add(a: int, b: int) -> int = "cabi_add"
extern fn cabi_scale(x: float) -> float = "cabi_scale"
extern fn cabi_bump(by: int) -> void = "cabi_bump"
```

- The optional `= "symbol"` clause names the C symbol; without it the A name
  is used.
- Only a **flat scalar** signature is supported: `int`/`i64` (→ C `i64`),
  `float`/`f64` (→ C `double`), `bool` (→ C `i1`/`_Bool`), and `void` as the
  return type. Strings, lists, structs, function values, generics, default
  arguments, and variadics are rejected at `a check` time with guidance —
  they need the pointer type, which is designed but not implemented.
- No pointer ever crosses the boundary, so the call cannot expose or pin A
  memory: a value handed to C is unboxed, and the result is boxed back
  (`int`, `float`, `bool`, or `None` for `void`).
- A `void` call evaluates to `None`, and an extern call is an ordinary
  expression — it composes with A control flow and locals.
- The object file has to be linked into the program; `a build` links only
  the A runtime, so a C companion is added by folding its object into the
  runtime archive (see `tests/integration/c_abi/run_cabi_test.sh`).

Design and planned pointer/ownership rules: [docs/c-abi-design.md](../../c-abi-design.md).

## Classes

```python
class Point:
    x: i64
    y: i64

    fn length(self) -> float:
        ...

p = Point(3, 4)          # positional or named: Point(x=1, y=2)
```

- Fields are bare names or `name: Type`; methods take `self`.
- Inheritance: `class Dog(Animal):`; metaclass: `class C(metaclass=M):`
  (also `class C(Base, metaclass=M)`).
- Docstrings: a `"""..."""` string-literal statement documents a declaration —
  the first statement inside a body, or directly above the declaration
  (triple-quoted, raw — no escapes or interpolation). `#`/`##` are plain
  comments, not documentation.

## Enums

```python
enum Color:
    Red
    Green = 5      # explicit values allowed; later variants auto-increment
    Blue
```

Access: `Color.Red`. Algebraic variants carry fields (payload enums); `match`
handles them.

## Traits and impls

```python
trait Equatable:
    fn eq(self, other) -> bool

class Point: ...
impl Equatable for Point:
    pass
```

Traits support inheritance (`trait Hashable(Equatable)`) and `where` lists.
`impl` verifies the type provides every signature.

## Inlining control (Mojo-style)

A contextual keyword before `fn` requests an LLVM inlining attribute:
`always_inline fn ...` (`alwaysinline`), `noinline fn ...` (`noinline`),
`inline fn ...` (`inlinehint`). Works on functions, methods, `impl` methods.
The keyword is only special immediately before `fn`. See
`docs/ai-ml-readiness.md`.

## Type aliases and comptime

```python
type UserId = i64
id: UserId = 7
```

`comptime` params (`fn f(comptime N: int, x: int)`) are specialized at each
call site: `f(4, x)` clones the function, removes the comptime parameter from
the signature, and substitutes `N` with the literal `4` throughout the body
before type checking, so every specialization is zero-cost ordinary code. The
argument must be a compile-time constant (literals, constant arithmetic,
`len`/`range`/`str`/`int`/`float`/`bool`/`abs` on constants). Comptime params
may sit anywhere in the parameter list; all call arguments must be
positional. Inside a body, `comptime if COND:` / `comptime for i in xs:` are
evaluated at compile time — only the taken branch is kept and `comptime for`
unrolls — when the condition/iterable is a compile-time constant (including
substituted comptime params); otherwise they degrade to ordinary runtime
`if`/`for`. Comptime params on methods, comptime types, and `reflect` are not
implemented yet. Constraints via `where` do work (see above).

