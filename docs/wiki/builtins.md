# Builtins and native modules

Core builtin functions are available without imports (verified against
`src/astra/frontend/ast/builtins.hpp` and the runtime `A_BI_*` table).

## Core builtins

| Category | Functions |
| --- | --- |
| I/O | `print(...)`, `eprint(...)` (stderr), `input()`, `flush()`; `input()` reads one line (optional prompt arg) and **panics on EOF** — for EOF-tolerant line input use `read_line()` from the `std/io` package (`from "std/io/__init__.astra" import read_line`), which returns `""` at end-of-file |
| Values | `len(x)`, `str(x)`, `int(x)`, `float(x)`, `bool(x)`, `repr(x)`, `type(x)`, `isinstance(x, T)` — `T` is a runtime type-name string (`isinstance(xs, "list")`) or a bare type name (`isinstance(xs, list)`, `isinstance(x, int)`, or a `class` name); sized values (str, list, tuple, set, map) also accept the method form `x.len()` |

Boolean literals are the lowercase keywords `true` and `false` (not Python's
`True`/`False`). `bool(x)` converts a value to a boolean. Conditions in `if`,
`elif`, `while`, and `do`/`while` are expressions (see
[syntax and types](syntax-and-types.md) and
[statements and expressions](statements-and-expressions.md)).
| Math | `abs`, `min`, `max`, `sum`, `pow`, `divmod` (returns `(quotient, remainder)` with floor-division semantics), `sqrt`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `exp`, `log`, `log2`, `log10`, `floor`, `ceil`, `round`, `trunc`, `random`, `random_int`. Internal kernels backing `std.math` ufuncs/reductions: `math.ew_un(opi, data)`, `math.ew_bin(opi, a, b)`, `math.ew_bin_scalar(opi, data, scalar, scalar_left)`, `math.ew_reduce(opi, data, skip_nan)` (builtins `math_ew_*`) |
<<<<<<< HEAD
| Linear algebra | `dot(a, b)`, `matvec(x, w, bias, nin, nout)`, `matvec_t(x, w, bias, nout, nin)`; canonical names `linalg_dot`, `linalg_matvec`, `linalg_matvec_t` also work. ML kernels: `matmul(a, b, m, k, n)` (blocked/tiled dense matmul), `softmax(x)` (stable), `attention(q, k, v, nk, dk, dv)` (fused); canonical names `linalg_matmul`, `linalg_softmax`, `linalg_attention` also work. Batched kernels backing `std.math` `matmul`/`einsum`: `linalg_bmm(a, b, nbatch, m, k, n)` (equal-batch matmul) and `linalg_einsum2(opi, a, b, nbatch, d1, d2)` (batched vec×mat for the `"hd,htd->ht"`/`"ht,htd->hd"` attention patterns). All are native `a_builtin` kernels with fused multiply-add hot loops. `linalg_matmul` and `linalg_softmax` take an optional trailing dtype tag (`32` = binary32 element storage in and out, `64` = fp64, omitted = follow the operands' storage), so an fp32 model runs through them at half the memory traffic with no f64 staging buffer. `f32s(data, byte_offset, count)` bulk-decodes `count` little-endian binary32 values from a `String`/`Bytes` buffer into `[f64]` — the fast path for binary weight files (safetensors); `f32list(seq)` copies a sequence into a list whose element storage is binary32, and `array_dtype(xs)` reports the storage an array actually has (`"f32"`/`"f64"`/`"i64"`/`"bool"`/`"object"`). `arr_shares_memory(a, b)` reports whether two arrays still sit on one copy-on-write element store — the primitive behind `numpy.shares_memory`/`may_share_memory`, which answer that one question honestly (plain list slices are `T_VIEW` aliases, a different mechanism, and report `False`) |
| Collections | `map`, `filter`, `reduce`, `any`, `all`, `some`, `join`, `sorted`, `reversed`, `enumerate`, `zip`, `set`, `tuple`, `list`, `dict`, `bytes` (alias of `Bytes`), `range(n)`/`range(a, b[, step])`, plus `a..b` range literals. `map`/`filter` accept both `(fn, xs)` and `(xs, fn)`; `any(xs)`/`all(xs)` check truthiness with one arg or take a predicate as a second arg. Maps also take `d.reserve(n)`, which pre-sizes the table for `n` entries so a known-size build pays no growth steps or rehashes (advisory — a wrong hint only costs capacity) |
||||||| parent of 2df8fc4 (feat(runtime): strided views and a transposed matmul operand)
| Linear algebra | `dot(a, b)`, `matvec(x, w, bias, nin, nout)`, `matvec_t(x, w, bias, nout, nin)`; canonical names `linalg_dot`, `linalg_matvec`, `linalg_matvec_t` also work. ML kernels: `matmul(a, b, m, k, n)` (blocked/tiled dense matmul), `softmax(x)` (stable), `attention(q, k, v, nk, dk, dv)` (fused); canonical names `linalg_matmul`, `linalg_softmax`, `linalg_attention` also work. Batched kernels backing `std.math` `matmul`/`einsum`: `linalg_bmm(a, b, nbatch, m, k, n)` (equal-batch matmul) and `linalg_einsum2(opi, a, b, nbatch, d1, d2)` (batched vec×mat for the `"hd,htd->ht"`/`"ht,htd->hd"` attention patterns). All are native `a_builtin` kernels with fused multiply-add hot loops. `linalg_matmul` and `linalg_softmax` take an optional trailing dtype tag (`32` = binary32 element storage in and out, `64` = fp64, omitted = follow the operands' storage), so an fp32 model runs through them at half the memory traffic with no f64 staging buffer. `f32s(data, byte_offset, count)` bulk-decodes `count` little-endian binary32 values from a `String`/`Bytes` buffer into `[f64]` — the fast path for binary weight files (safetensors); `f32list(seq)` copies a sequence into a list whose element storage is binary32, and `array_dtype(xs)` reports the storage an array actually has (`"f32"`/`"f64"`/`"i64"`/`"bool"`/`"object"`) |
| Collections | `map`, `filter`, `reduce`, `any`, `all`, `some`, `join`, `sorted`, `reversed`, `enumerate`, `zip`, `set`, `tuple`, `list`, `dict`, `bytes` (alias of `Bytes`), `range(n)`/`range(a, b[, step])`, plus `a..b` range literals. `map`/`filter` accept both `(fn, xs)` and `(xs, fn)`; `any(xs)`/`all(xs)` check truthiness with one arg or take a predicate as a second arg |
=======
| Linear algebra | `dot(a, b)`, `matvec(x, w, bias, nin, nout)`, `matvec_t(x, w, bias, nout, nin)`; canonical names `linalg_dot`, `linalg_matvec`, `linalg_matvec_t` also work. ML kernels: `matmul(a, b, m, k, n)` (blocked/tiled dense matmul), `softmax(x)` (stable), `attention(q, k, v, nk, dk, dv)` (fused); canonical names `linalg_matmul`, `linalg_softmax`, `linalg_attention` also work. Batched kernels backing `std.math` `matmul`/`einsum`: `linalg_bmm(a, b, nbatch, m, k, n)` (equal-batch matmul) and `linalg_einsum2(opi, a, b, nbatch, d1, d2)` (batched vec×mat for the `"hd,htd->ht"`/`"ht,htd->hd"` attention patterns). All are native `a_builtin` kernels with fused multiply-add hot loops. `linalg_matmul` and `linalg_softmax` take an optional trailing dtype tag (`32` = binary32 element storage in and out, `64` = fp64, omitted = follow the operands' storage), so an fp32 model runs through them at half the memory traffic with no f64 staging buffer. `linalg_matmul` additionally takes an optional layout tag after the dtype tag: `0` (default) reads `b` as `[k][n]` row-major, `1` reads it as `[n][k]` row-major and computes `a @ b^T` — the layout a transposed view already has, so `Q @ K^T` is one multiply instead of a transpose plus a multiply (`std.math.matmul_t` exposes it). `f32s(data, byte_offset, count)` bulk-decodes `count` little-endian binary32 values from a `String`/`Bytes` buffer into `[f64]` — the fast path for binary weight files (safetensors); `f32list(seq)` copies a sequence into a list whose element storage is binary32, and `array_dtype(xs)` reports the storage an array actually has (`"f32"`/`"f64"`/`"i64"`/`"bool"`/`"object"`) |
| Collections | `map`, `filter`, `reduce`, `any`, `all`, `some`, `join`, `sorted`, `reversed`, `enumerate`, `zip`, `set`, `tuple`, `list`, `dict`, `bytes` (alias of `Bytes`), `range(n)`/`range(a, b[, step])`, plus `a..b` range literals. `map`/`filter` accept both `(fn, xs)` and `(xs, fn)`; `any(xs)`/`all(xs)` check truthiness with one arg or take a predicate as a second arg |
>>>>>>> 2df8fc4 (feat(runtime): strided views and a transposed matmul operand)
| Option/Result | `Some(v)`, `Ok(v)`, `Err(e)` constructors; `None` literal |
| Assertions | `assert(cond)`, `assert_eq(a, b)`, `panic(msg)` |
| Debug | `ic(*values)` (prelude), `repr`, `__repr__`, `__debug_repr__`, `__ic_format__` |
| Files | `read_file`, `write_file`, `append_file`, `read_bytes`, `write_bytes`, `file_exists`, `file_size`, `list_dir`, `remove_file`, `create_dir`, `remove_dir`, `rename`, `current_dir` |
| Conversions | `i8 i16 i32 i64 u8 u16 u32 f32 f64` (there is no `u64` builtin) |
| Intrinsics | `ctz clz popcount bswap rotl rotr fma fabs copysign smin smax umin umax` + `sadd_overflow ssub_overflow smul_overflow uadd_overflow usub_overflow umul_overflow` and `expect`/`likely`/`unlikely` |

Note: `range` *is* a builtin — `range(5)` iterates `0` through `4`
(exclusive end), and `range(a, b[, step])` also works; `0..5` range
literals are the lower-level equivalent.

### Implicit parallelism

The runtime parallelizes eligible work automatically (no async syntax):
`sum()` over large all-integer lists, `map()`/`filter()` over large lists
when the callable is a whitelisted pure builtin, and the `linalg_*` kernels
(`matmul`, `matvec_t`, `attention` score phase, `softmax` exp fill) above
~1M multiply-adds. Arbitrary closures stay serial because generated code is
not thread-safe. All parallel paths produce bit-identical results to the
serial loops. `a test` runs test functions in concurrent forked batches.
Tuning/kill-switches: `A_PAR=0` disables the thread pool, `A_PAR_THREADS=N`
sizes it, `A_TEST_JOBS=N` sizes the test batch (1 = serial). Parallelism
requires the POSIX system-C runtime build; the Windows
runtime always takes the serial path.

## Native modules

`import <name>` binds a namespace of builtins (table in
`src/astra/frontend/name-resolution/native_modules.hpp`):

`math` (sqrt/abs/min/max/pow/trig/log/floor/ceil/round/trunc/random + `PI`,`E`),
`io` (print/eprint/input/flush), `fs` (file ops + POSIX primitives: `read_file`,
`write_file`, `append_file`, `file_exists`, `file_size`, `list_dir`,
`remove_file`, `create_dir`, `remove_dir`, `rename`, `current_dir`,
`read_bytes`, `write_bytes`, `chdir`, `getpid`/`getppid`, `getuid`/`geteuid`,
`getgid`/`getegid`, `getlogin`, `cpu_count`, `uname` (5-tuple), `stat`/`lstat`
(13-tuple: mode, ino, dev, nlink, uid, gid, size, atime, mtime, ctime,
is_file, is_dir, is_symlink), `access`, `chmod`, `symlink`/`link`/`readlink`,
`utime`, `mkdir`/`rmdir`, `truncate`, `environ` (Map(String,String)),
`getenv` (None when unset), `setenv`, `unsetenv`, `system` (exit code,
not raw wait status), `urandom` (`[i64]` byte values),
`getloadavg` (3-tuple of floats), `gethostname`, `umask`, `getpagesize`,
`chown`, `ismount`, `disk_usage` (total/used/free), `popen`, `kill`,
`exit`), `strings`, `collections`,
`core` (panic/assert/assert_eq/struct_name/struct_methods/fn_signature/
fn_doc/bytes_utf8_decode/bytes_utf8_encode/bytes_new/bytes_append/
bytes_to_str), `time` (now/sleep), `json`, `binary`,
`testing`, `log`, `metrics`, `trace`, `net` (resolve/tcp_listen/tcp_connect/accept/
send/recv/recv_status/close/set_timeout/set_nonblocking/poll/local_port/
udp_socket/udp_bind/udp_send/udp_recv/tls_connect/tls_wrap/tls_available/
send_bytes/recv_bytes/recv_buf/recv_buf_all/recv_body/recv_body_all/recv_exact/
inflate_bytes/inflate_available), `terminal`,
`env` (`get`, `getenv`/`all`/`set`/`unset`), `repl` (eval/quiet), `py` (Python bridge), `unsafe`,
`arena`, `kernel_ops`.

`env.get(name) -> String` returns the environment variable's value, or the
empty string when it is unset — it is *not* an `Optional`. Use
`fs.getenv(name) -> String?` (or `std:os`'s `getenv`) when unset and empty
must be distinguished.

### `kernel_ops` — native ML kernels

`kernel_ops` is the fused dense-array layer that `std:math` is built on
(`src/astra/runtime/kernels.c`; signatures also in
`frontend/name-resolution/builtin_docs_kernels.hpp`). 1-D kernels take and
return flat `[number]` lists; 2-D kernels take nested `[[number]]` lists and
return `[[f64]]` (a flat argument is read as a single row). Binary fused ops
require equal lengths — broadcasting is `std:math`'s job. Reductions over an
all-int list return an int; everything else returns `f64`.

- Elementwise: `fused_add`, `fused_sub`, `fused_mul`, `fused_div`,
  `fused_mul_add` (single-rounding `fma`), `fused_scale`, `fused_clamp`,
  `fused_pow`, `fused_min`, `fused_max`, `fused_sqrt`, `fused_exp`,
  `fused_log`, `fused_reciprocal`.
- Activations: `relu`, `leaky_relu`, `elu`, `sigmoid`, `tanh`, `gelu`,
  `silu`, `softplus`, `mish`, `bias_relu`, `normalize` (L2).
- Reductions: `dot`, `reduce_sum`, `reduce_prod`, `reduce_min`,
  `reduce_max`, `reduce_mean`, `reduce_var`, `reduce_std`,
  `reduce_norm(xs, ord)`, `argmax`, `argmin`.
- Matrices: `matvec`, `matmul`, `transpose`, `outer`, `eye`, `zeros`,
  `ones`, `full`, `reshape`, `trace`, `diag`, `colsum` (column sums),
  `linear(x, w, b)` (fused `x @ w^T + b`, torch `F.linear` layout),
  `matmul_nt` (`a @ b^T`), `matmul_tn` (`a^T @ b`).
- Normalizations: `softmax`, `softmax_rows`, `log_softmax`, `rms_norm`,
  `layer_norm`, `layer_norm_rows`.
- Attention: `attention_scores(q, k)`, `attention(q, k, v)` (single-query
  scaled dot-product, softmax and value mix fused in one pass).
- Signal: `conv1d(input, kernel, stride)`, `max_pool1d(input, size, stride)`,
  `avg_pool1d(input, size, stride)`.
- Quantization: `quantize_int8(xs, scale)` (`round(clamp(x/scale, -127, 127))`),
  `dequantize_int8(xs, scale)`.
- Low-precision dtypes (`0=f64`, `1=f32`, `2=bf16`, `3=f16`, or the dtype
  name as a string): `dt_round`, `dt_round_arr`, `dt_bits`, `dt_bits_arr`,
  `dt_from_bits`, `dt_from_bits_arr`, `dt_name`, `dt_itemsize`.
  Rounding is round-to-nearest-even, and `dt_bits`/`dt_from_bits` expose the
  packed bit pattern (f64: 64, f32: 32, bf16/f16: 16 bits) so buffers can be
  stored at low precision while staying `[f64]`-backed.

```python
import std:kernel_ops

w = [[1.0, 0.0], [0.0, 1.0]]
print(kernel_ops.linear([[1.0, 2.0]], w, [10.0, 20.0]))   # [[11.0, 22.0]]
print(kernel_ops.log_softmax([1.0, 2.0]))                # [-1.313…, -0.313…]
print(kernel_ops.dt_round(0.1, 1))                       # 0.10000000149011612
```

`core.bytes_utf8_decode(bytes) -> String?` and `core.bytes_utf8_encode(s) ->
[i64]` are the single-pass native conversions behind `std:bytes`
`utf8_decode`/`utf8_encode`; they exist so a multi-megabyte body decodes in
microseconds instead of allocating one string per byte. Both also accept a
`Bytes` value.

## Bytes

`Bytes` is the first-class byte buffer — a growable `char *` with an O(1)
length, not an `[i64]` array (which costs 8 bytes per payload byte plus an
expansion pass). Construct it with `Bytes()` (empty), `Bytes(n)` (n zero
bytes), `Bytes("text")` (UTF-8 of a string), `Bytes([1, 2, 3])` (one byte per
element) or `Bytes(other)` (copy). Lowercase `bytes(...)` is an alias for
the same constructor (Python-style spelling).

```
b: Bytes = Bytes("hey")
len(b)            # 3, O(1)
b[0]              # 104 (i64 0..255)
b[0] = 72         # store (panics outside 0..255)
b[0..2]           # Bytes slice (copy)
for c in b        # iterates byte values
b == other        # byte-wise equality; b + b concatenates
str(b)            # UTF-8 text when valid, else the escaped b"..." form
```

`core.bytes_append(dst, src)` grows `dst` in place and accepts a `Bytes`, a
`String`, an `[i64]` byte array, or a single integer; `core.bytes_to_str(b)`
returns `String?` (`None` when the payload is not valid UTF-8). `net.recv_buf`
/ `net.recv_buf_all` read a socket straight into a `Bytes` (one allocation, one
kernel copy: ~500 MB/s on loopback vs ~83 MB/s for the packed `[i64]` form),
and `net.recv_body` returns the binary half of an HTTP body as `Bytes`.

`bulk_decode(data, byte_offset, count, dtype) -> [f64]` turns a byte buffer
into a native `[f64]` in one pass: it reads `count` little-endian elements of
`dtype` starting at `byte_offset` and widens each into the result. `dtype` is
one of `f8 f4 f2 i8 i4 i2 i1 u4 u2 u1` (or its index in that order), so it
covers the whole `.npy` numeric set. The range is bounds-checked against the
buffer, so a truncated payload panics instead of reading past the end. It is
the generic form of `f32s` and is what `std:math.npy` uses to load arrays.

Prefer `import std:<pkg>` for the ergonomic stdlib wrappers — see
[stdlib](stdlib.md).

## `async` module (auto-async fibers)

The runtime runs `entry main` inside a cooperative fiber; blocking
builtins yield to a `poll(2)` event loop (plus a worker pool for
non-pollable calls) instead of blocking the OS thread. No syntax changes
are needed — ordinary synchronous code gets async behavior underneath.

- `async.spawn(fn, *args) -> handle` — run `fn` on a new fiber; returns an
  opaque integer handle immediately.
- `async.join(handle) -> result` — wait for the task and return its value.
  Inside a fiber this is a cooperative wait; may only be called once per
  handle.
- `async.done(handle) -> bool` — non-blocking completion check.
- `async.cancel(handle) -> handle` — currently a no-op (fibers are
  cooperative; there is no preemption).
- `async.sleep(ms)` — alias of `time.sleep` that yields inside fibers.

Environment knobs: `A_ASYNC=0|off|no|false` disables fibers entirely
(everything runs synchronously; `spawn` executes inline and returns -1),
`A_FIB_STACK=<bytes>` sets the per-fiber stack (default 512 KiB),
`A_BLOCK_THREADS=<n>` sizes the blocking-op pool (default 8).

## Auto-parfor (automatic loop parallelization)

Inside a function, `for i in range(...)` loops whose bodies provably only
write disjoint state and that can *block* are automatically executed across
fibers — no syntax changes. Fibers are cooperative coroutines sharing one
OS thread, so overlapping waiting is the only thing a parfor can win: a body
qualifies when it calls `sleep`/`yield`, directly or through a user
function. Compute-bound loops keep the serial counted loop (measured 6-9%
slower in fibers, and never faster). Eligibility is otherwise conservative:
no break/continue/return/nested loops; writes only to body-local variables
or `container[i] =` slots (indexed by the loop variable); no calls to
order-sensitive builtins (print, input, fs/os mutation helpers, socket
send/recv methods, etc.). User function calls are assumed free of hidden
shared writes — the same contract as manual `async.spawn`.

Each worker gets one contiguous block of the range as plain `start`, `stop`
and `step` integers, so the loop index is never materialized as a boxed
value in the parent and a parfor costs about what the serial loop costs.
`A_PARFOR=0` disables auto-parfor (the loop is emitted exactly as the serial
counted loop); `A_PARFOR_THREADS=<n>` caps the worker count.
