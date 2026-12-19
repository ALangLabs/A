# Standard library

`stdlib/` is a tree of `.astra` modules — ordinary A code using the same import
system as user code (verified against `stdlib/std/` layout).

## Entry points

- `import std:prelude` — helpers incl. `Ok`, `Err`, `is_ok`, `unwrap`,
  `unwrap_or`, `err_value`, `prelude_version()`.
- `import std:<pkg>` first checks the native modules (`math`, `io`, `fs`,
  `net`, `env`, … — see [builtins](builtins.md)); names with no native
  module resolve to a package under `stdlib/std/` (so `std:net` and
  `std:env` are the native modules, not A files).

## Packages (`stdlib/std/`)

| Package | Contents |
| --- | --- |
| `collections` | `map_list`, `filter_list`, `reduce_list`, `sum_list`, `list_reverse`, `dict_get`, plus `list`, `dict`, `deque`, `counter`, `defaultdict`, `chainmap`, `ordereddict`, `namedtuple`, `userlist`, `userdict` |
| `math` | `std:math` is the **native** scalar-math module (`sqrt`, `sin`, `pow`, `PI`, `E`, …). The A files in `stdlib/std/math/` are the NumPy-compatible array library — see next row. (`special.astra` keeps scalar `erf`/`erfc` for `std:statistics`.) |
| `math` (numpy) | The `stdlib/std/math/` directory is a NumPy-compatible n-d array library with fp64 and fp32 element storage (`a.dtype()` reports which one an array actually has, `a.astype("f32")` narrows a copy; two fp32 arrays multiply through the binary32 `linalg_matmul` kernel, so a model held at single precision stays at 4 bytes per element end to end): `import std:math.numpy` → `numpy.zeros/ones/arange/linspace/eye`, `NDArray{data,shape}` with C-order flat storage, broadcasting elementwise ufuncs (`add`…`arctan2`, `sin`…`sinc`, `where_`, `clip`, `nan_to_num`), comparisons/logical ops (`greater`, `logical_and`, `isclose`, `all`, `any`), reductions (`sum`/`mean`/`std`/`argmin`/`cumsum`/`trace`/`average` + axis variants), linear algebra (`dot`/`matmul`/`matvec`/`norm`/`det`/`inv`/`solve`/`lstsq`/`lu`/`slogdet`/`matrix_power`/`einsum` — 2-D cores and N-D `matmul` batch dims route through the native `linalg_*` kernels; `einsum` covers 2-operand subscripts with fast paths for the `"hd,htd->ht"`/`"ht,htd->hd"` attention patterns), shape ops (`broadcast_to`/`broadcast_arrays`/`stack`/`vstack`/`hstack`/`concatenate`/`split`/`tile`/`repeat`/`roll`/`flip`/`rot90`/`tril`/`triu`), indexing (`take`/`put`/`diagonal`/`argwhere`/`nonzero`/`slice_nd`/`select`), plus NumPy-style bracket indexing on `NDArray` values — `x[i, j, ...]` all-integer indices yield the f64 element, mixed int/slice specs (`x[:, k]`, `x[1..5, :]`, `x[::-1]`) yield an NDArray **copy** (no aliasing), `x[i]` keeps trailing axes, `x[a..b]`/`x[a:b]` slices axis 0, negative indices wrap, and `x[i, j] = v` assigns (full integer index only; slice assignment panics), `np.random`-style seeded PRNG + ~30 distributions (`seed`, `random_sample`, `randint`, `normal`, `choice`, `shuffle`…), stats (`histogram`/`bincount`/`percentile`/`median`/`cov`/`corrcoef`/`interp`/`gradient`/`trapz`/`trapezoid`/`meshgrid`/windows), NN helpers (`softmax`/`layernorm`/`gelu`/`gelu_tanh` — torch-style names, last-axis/leading-dims semantics) + `argsort`/`sort`, polynomial (`polyval`/`polyfit`/`polyroots`/`polymul`…), set ops (`isin`/`intersect1d`/`union1d`…), IO (`savetxt`/`loadtxt`/`genfromtxt`/`save`/`load`). Aggregator: `numpy.astra` (also re-exported by `__init__.astra`); individual modules importable as `std:math.<module>` (e.g. `std:math.linalg`). NumPy-parity surface (316/317 of the curated `np.` namespace; the only
unexpressible name is `where`, which is a keyword in A — use `where_`):
creation (`array`/`array_flat`/`array_nested3`, `asarray`, `asanyarray`,
`asarray_chkfinite*`, `asfortranarray`, `zeros_like`/`ones_like`/
`empty_like`/`full_like`, `logspace`, `geomspace`, `diagflat`, `tri`,
`vander`, `fromiter`, `fromfunction`), manipulation (`stack`, `vstack`,
`hstack`, `block`, `pad`/`pad_axis`, `resize`, `put`/`putmask`,
`broadcast_arrays`/`broadcast_shapes`, `size`/`shape`), elementwise
(`true_divide`, `fabs`), nan-reductions (`unique`, `searchsorted`,
`nanmedian`, `nanargmin`, `nanargmax`), N-D transforms (`fftn`,
`ifftn`, `rfftn`, `irfftn`, `rfft2`, `irfft2`) and multi-array IO
(`savez`, `savez_compressed`, `loadz`, `loadz_names`).
Every submodule is reachable from the package root: `import std:math` alone exposes the decomposition set (`svd`/`pinv`/`qr`/`cholesky`/`eig`/`eigh`/`eigvals`/`eigvalsh`/`eig_power`/`matrix_rank`/`cond`, from `decomp.astra`), the Fourier set (`fft`/`ifft`/`fft2`/`ifft2`/`rfft`/`irfft`/`fftfreq`/`rfftfreq`/`fftshift`/`ifftshift`/`next_pow2`/`fft_auto`, from `fft.astra` — 1-D/2-D only, radix-2-ish accuracy ≈1 ulp) and the signal set (`convolve`/`correlate`/`convolve2d`/`correlate2d`/`sliding_window_view`, from `signal.astra`, whose `mode` now defaults the NumPy way: `full` except `correlate` = `valid`). NumPy 2.x spellings are exported alongside the legacy names: `trapezoid`/`trapezoid_axis` (alias of `trapz`, which stays as the deprecated 1.x name) and `around` (alias of `round`; unlike the scalar `round`, which rounds half away from zero, `around` applies NumPy's half-to-even tie rule for arrays and scalars alike). `special.astra` keeps `erf`/`erfc` for `std:statistics`. Boolean arrays are 0.0/1.0 floats; `where` is a keyword → `where_`. Binary NumPy containers: `std:math.npy` reads and writes real `.npy` files (format 1.0/2.0/3.0 headers; `<f2` `<f4` `<f8` `|i1` `<i2` `<i4` `<i8` `|u1` `<u2` `<u4`, all decoded losslessly into the f64 array; big-endian, `fortran_order: True`, structured and `u8` dtypes are refused with an explicit error rather than misread) and `std:math.npz` reads and writes the zip-of-`.npy` `.npz` format (deflate members inflate through the runtime's zlib; A writes stored members because it has no deflate compressor). `save`/`load` and `savez`/`loadz` write those same containers (`np.save`/`np.savez` semantics; the readers still accept the legacy '# A-ndarray-text-v1' text files), `savez_compressed` writes a stored archive because A has no deflate compressor, and `examples/stdlib/model_io.astra` loads the same f32 weights from safetensors and from `.npy` and runs one matmul over both. `_check_*.astra` per-module suites + `selftest.astra` cover everything. |
| `autograd` | Reverse-mode automatic differentiation over `std:math` NDArray: `import std:autograd` → `autograd.new_tape()`, `t.leaf(a)`/`t.param(a)` → node ids, forward ops `t.add`/`multiply`/`divide`/`power`/`matmul`/`sum`/`mean`/`reshape`/`transpose`/`tanh`, `t.backward(loss)`, `t.grad(id)` → NDArray (None when the loss never touched the node), `t.value`/`value_scalar`/`size`/`saved_bytes`/`zero_grad`/`reset`. Intermediates are `i64` node handles into a struct-of-arrays tape (a node costs a slot, not an object: a class instance measures 3.5–5.5 µs against 2 ns per list slot), the reverse walk is index order because ids are issued in forward order, and fan-out accumulates through a per-node gradient dict. Saved forward values are copies, so mutating an input after the forward pass cannot change a gradient; gradients are f64 and `matmul` is 2-D in v1. `stdlib/std/autograd/selftest.astra` is a finite-difference suite (1e-6 relative) covering every rule, broadcast, fan-out and a two-layer MLP |
| `simd` | `vec_new`, `dot_lists`, `add_lists`, `scale_list`, `hadamard` (scalar-emulated fixed-width lanes; for real float kernels prefer the native `dot`/`matmul`/`softmax`/`attention` builtins, see [builtins](builtins.md)) |

| `http` | Synchronous HTTP/1.1 client (requests-style), pure A over `std:net` (no `http_*` native builtins): module `get`, `post`, `put`, `patch`, `delete`, `head`, `options`, `request`, `session()`/`Session`, `codes`/`status_codes`, `http_connection`/`https_connection`, `urlsplit`/`urlunsplit`/`quote`/`urlencode`. `Response`: `.status`/`.status_code()`, `.reason`, `.headers`, `.url`, `.encoding`, `.is_ok`/`.ok()`, `.body`/`.text()`, `.body_bytes`/`.content()`, `.json()`, `.raise_for_status()` (returns self, panics on 4xx/5xx), `.is_redirect()`/`.is_permanent_redirect()`/`.is_client_error()`/`.is_server_error()`, `.cookies()`, `.iter_lines()`/`.iter_content(n)`, `.links()`. Follows redirects, skips 1xx interim responses, handles Content-Length/chunked/close-delimited bodies, decodes `gzip`/`deflate` when zlib is present, verifies TLS (`verify=false` accepts self-signed; `A_TLS_CA_FILE` adds a private CA), honours `http_proxy`/`https_proxy`/`no_proxy` (HTTPS CONNECT), keeps connections alive (idle pool; `_pool_close_all()` empties it). **A differences vs `requests`:** no keyword args (positional optionals), methods/properties that are Python properties are methods in A (e.g. `.content()`, `.status_code()`, `.ok()`), errors panic instead of raising exception types, and streaming/history/advanced auth/hooks/cert files/multipart are limited. HEAD/204/304 carry no body. |
| `bytes` | Byte utilities: `utf8_encode`/`utf8_decode`, `s2b`/`b2s`, `chr`/`ord`, varint codec — pair with `fs.read_bytes`/`write_bytes` for binary IO. The first-class `Bytes` type (`Bytes()`, `Bytes(n)`, `Bytes("s")`, `Bytes([i64])`) is a growable `char *` buffer with O(1) `len`, index get/set, slicing, iteration and `+`; use it instead of `[i64]` for payloads (8x less memory, ~6x faster socket reads). (`binary` is a native module — `binary_encode`/`binary_decode` — not a package; see [builtins](builtins.md).) |
| `re` | Pure-A regex engine: `compile` → `Pattern` (`.search`, `.match_at`, `.fullmatch`, `.findall`, `.finditer`, `.count`, `.sub`, `.split`), module `search`/`match_at`/`fullmatch`/`findall`/`finditer`/`count`/`sub`/`split`/`escape`, `Match` (`.group`/`.groups`/`.start`/`.end`/`.span`). ASCII-only; supports zero-width lookaheads `(?=...)`/`(?!...)` (captures inside are discarded); no flags, backreferences, or lazy quantifiers. Powerful enough for the GPT-2 BPE pre-tokenizer pattern — see `stdlib/std/re/_check_gpt2.astra`. |
| `random` | Seedable Park-Miller PRNG: `Random` (`seed`, `random`, `randint`, `randrange`, `choice`, `choices`, `sample`, `shuffle`, `shuffled`, `uniform`, `triangular`, `getrandbits`, `randbytes`) plus module-level API sharing a global stream; works under `a test`. |
| `path` | posixpath subset: `join`, `split`, `dirname`, `basename`, `splitext`, `splitdrive`, `normpath`, `abspath`, `relpath`, `commonpath`, `commonprefix`, `isabs`, `expanduser`, `exists`, `getsize` + constants; POSIX-only. |
| `os` | Python-compatible `os` package split into focused modules (`constants`, `environment`, `process`, `stat`, `dirs`, `files`, `pathns`, `randbytes`, `termsize`, `syscalls`). Constants (`name`, `sep`, `pathsep`, `linesep`, `curdir`, `pardir`, `extsep`, `devnull`, `F_OK`/`R_OK`/`W_OK`/`X_OK`, `SEEK_*`, `SIG*` signal numbers); environment (`getenv` (None for unset), `getenv_default`, `environ_get`, `environ_all`, `putenv`/`unsetenv`, `environ` mapping facade); process (`getcwd`, `chdir`, `getpid`/`getppid`, `getuid`/`geteuid`/`getgid`/`getegid`, `getlogin`, `cpu_count`, `uname` → `Uname`, `system` (exit code), `getloadavg`, `gethostname`, `umask`, `getpagesize`, `kill`, `_exit`); stat (`StatResult` with `st_mode`/`st_ino`/`st_dev`/`st_nlink`/`st_uid`/`st_gid`/`st_size`/`st_atime`/`st_mtime`/`st_ctime`/`is_file`/`is_dir`/`is_symlink`, `stat`/`lstat`/`try_stat`/`try_lstat`, `exists`/`lexists`/`isfile`/`isdir`/`islink`/`getsize`/`access`/`chmod`/`chown`/`utime`/`samefile`/`samestat`/`ismount`/`disk_usage`); dirs (`listdir`, `scandir` → `DirEntry`, `mkdir`/`makedirs`/`rmdir`/`removedirs`, `walk`/`fwalk`); files (`remove`/`unlink`/`rename`/`replace`/`renames`/`truncate`/`link`/`symlink`/`readlink`); `path` namespace object (`PathNamespace`: `join`/`join2`/`split`/`dirname`/`basename`/`splitext`/`normpath`/`abspath`/`relpath`/`commonpath`/`commonprefix`/`isabs`/`exists`/`getsize`); `urandom`/`getrandom` (→ `[i64]` byte values); `popen` (shell stdout capture); `get_terminal_size`. POSIX paths are UTF-8 strings; there is no file-descriptor API, and `fwalk` raises. |
| `datetime` | UTC `DateTime` (y/m/d/h/m/s/ms): `isoformat`, `strftime`, `timestamp`, `weekday`/`isoweekday`, `date_parts`/`time_parts`, `strptime`, `from_timestamp`/`utcfromtimestamp`/`now`, `add_seconds`/`add_ms`/`diff_ms`/`combine`, `is_leap_year`, `days_in_month`. |
| `iter`, `functools`, `operator`, `pprint`, `textwrap`, `shlex`, `keyword`, `statistics`, `fractions`, `heapq`, `copy`, `comptime`, `format` (csv/table), `getopt`, `json`, `string`, `bytes`, `collections`, `repl`, `enum`, `debug`, `prelude`; `iter` adds `chain`, `product`, `permutations`, `combinations`, `combinations_with_replacement`, `groupby`/`groupby_key`, `accumulate`, `takewhile`, `dropwhile`, `pairwise`, `batched`, `islice`; `io` adds `StringIO`/`BytesIO`/`read_line` (via `from "std/io/__init__.astra" import …` — bare `io` is the native module); `queue` adds `Queue`/`LifoQueue`/`PriorityQueue`; `bisect` adds `bisect_left`/`bisect_right`/`insort*`/`bisort`; `swiftcli` provides argparse-style CLI parsing (`ArgumentParser`/`add_argument`/`parse_args`/`parse_known_args`/subparsers, actions like `store_true`/`store_false`/`store_const`/`append`/`append_const`/`count`, `nargs`, `choices`, `required`, `dest`, `set_defaults`, `allow_abbrev`) plus the original declarative helpers (`new`/`Parser`, `Option`/`Positional`/`Sub`/`ParseResult`, `args_from_env`/`split_args`) |

Note: several names exist both as native modules and as A packages under
`stdlib/std/` — `math`, `io`, `collections`, `json`, `repl`. For those,
`import std:<name>` binds the **native** module (see
[builtins](builtins.md)); reach the A package with a quoted path like
`import "std/collections/__init__.astra"`. Names with no native module
(`bytes`, `re`, `http`, `os`, `path`, `random`, `datetime`, …) resolve
to the package directly.

Many packages are thin A wrappers over the native modules in
[builtins](builtins.md); others are pure A.

## Self-hosted REPL

`stdlib/std/repl/main.astra` implements the IPython-style shell that `a repl`
launches on a TTY (line editing, history, highlighting, completion via
`repl` module builtins).

## `std:async` / `async`

Cooperative task API backed by the runtime fiber scheduler (see
`builtins.md` → `async` module). `spawn`/`join`/`done`/`cancel`/`sleep`.
Requires the native backend on POSIX (ucontext); degrades to inline
synchronous execution when `A_ASYNC=0` or on unsupported platforms.ard library

`stdlib/` is a tree of `.astra` modules — ordinary A code using the same import
system as user code (verified against `stdlib/std/` layout).

## Entry points

- `import std:prelude` — helpers incl. `Ok`, `Err`, `is_ok`, `unwrap`,
  `unwrap_or`, `err_value`, `prelude_version()`.
- `import std:<pkg>` first checks the native modules (`math`, `io`, `fs`,
  `net`, `env`, … — see [builtins](builtins.md)); names with no native
  module resolve to a package under `stdlib/std/` (so `std:net` and
  `std:env` are the native modules, not A files).

## Packages (`stdlib/std/`)

| Package | Contents |
| --- | --- |
| `collections` | `map_list`, `filter_list`, `reduce_list`, `sum_list`, `list_reverse`, `dict_get`, plus `list`, `dict`, `deque`, `counter`, `defaultdict`, `chainmap`, `ordereddict`, `namedtuple`, `userlist`, `userdict` |
| `math` | `std:math` is the **native** scalar-math module (`sqrt`, `sin`, `pow`, `PI`, `E`, …). The A files in `stdlib/std/math/` are the NumPy-compatible array library — see next row. (`special.astra` keeps scalar `erf`/`erfc` for `std:statistics`.) |
| `math` (numpy) | The `stdlib/std/math/` directory is a NumPy-compatible n-d array library (f64 dtype): `import std:math.numpy` → `numpy.zeros/ones/arange/linspace/eye`, `NDArray{data,shape}` with C-order flat storage, broadcasting elementwise ufuncs (`add`…`arctan2`, `sin`…`sinc`, `where_`, `clip`, `nan_to_num`), comparisons/logical ops (`greater`, `logical_and`, `isclose`, `all`, `any`), reductions (`sum`/`mean`/`std`/`argmin`/`cumsum`/`trace`/`average` + axis variants), linear algebra (`dot`/`matmul`/`matvec`/`norm`/`det`/`inv`/`solve`/`lstsq`/`lu`/`slogdet`/`matrix_power`/`einsum` — 2-D cores and N-D `matmul` batch dims route through the native `linalg_*` kernels; `einsum` covers 2-operand subscripts with fast paths for the `"hd,htd->ht"`/`"ht,htd->hd"` attention patterns), shape ops (`broadcast_to`/`broadcast_arrays`/`stack`/`vstack`/`hstack`/`concatenate`/`split`/`tile`/`repeat`/`roll`/`flip`/`rot90`/`tril`/`triu`), indexing (`take`/`put`/`diagonal`/`argwhere`/`nonzero`/`slice_nd`/`select`), plus NumPy-style bracket indexing on `NDArray` values — `x[i, j, ...]` all-integer indices yield the f64 element, mixed int/slice specs (`x[:, k]`, `x[1..5, :]`, `x[::-1]`) yield an NDArray **copy** (no aliasing), `x[i]` keeps trailing axes, `x[a..b]`/`x[a:b]` slices axis 0, negative indices wrap, and `x[i, j] = v` assigns (full integer index only; slice assignment panics), `np.random`-style seeded PRNG + ~30 distributions (`seed`, `random_sample`, `randint`, `normal`, `choice`, `shuffle`…), stats (`histogram`/`bincount`/`percentile`/`median`/`cov`/`corrcoef`/`interp`/`gradient`/`trapz`/`trapezoid`/`meshgrid`/windows), NN helpers (`softmax`/`layernorm`/`gelu`/`gelu_tanh` — torch-style names, last-axis/leading-dims semantics) + `argsort`/`sort`, polynomial (`polyval`/`polyfit`/`polyroots`/`polymul`…), set ops (`isin`/`intersect1d`/`union1d`…), IO (`savetxt`/`loadtxt`/`genfromtxt`/`save`/`load`). Aggregator: `numpy.astra` (also re-exported by `__init__.astra`); individual modules importable as `std:math.<module>` (e.g. `std:math.linalg`). NumPy-parity surface (316/317 of the curated `np.` namespace; the only
unexpressible name is `where`, which is a keyword in A — use `where_`):
creation (`array`/`array_flat`/`array_nested3`, `asarray`, `asanyarray`,
`asarray_chkfinite*`, `asfortranarray`, `zeros_like`/`ones_like`/
`empty_like`/`full_like`, `logspace`, `geomspace`, `diagflat`, `tri`,
`vander`, `fromiter`, `fromfunction`), manipulation (`stack`, `vstack`,
`hstack`, `block`, `pad`/`pad_axis`, `resize`, `put`/`putmask`,
`broadcast_arrays`/`broadcast_shapes`, `size`/`shape`), elementwise
(`true_divide`, `fabs`), nan-reductions (`unique`, `searchsorted`,
`nanmedian`, `nanargmin`, `nanargmax`), N-D transforms (`fftn`,
`ifftn`, `rfftn`, `irfftn`, `rfft2`, `irfft2`) and multi-array IO
(`savez`, `savez_compressed`, `loadz`, `loadz_names`).
Every submodule is reachable from the package root: `import std:math` alone exposes the decomposition set (`svd`/`pinv`/`qr`/`cholesky`/`eig`/`eigh`/`eigvals`/`eigvalsh`/`eig_power`/`matrix_rank`/`cond`, from `decomp.astra`), the Fourier set (`fft`/`ifft`/`fft2`/`ifft2`/`rfft`/`irfft`/`fftfreq`/`rfftfreq`/`fftshift`/`ifftshift`/`next_pow2`/`fft_auto`, from `fft.astra` — 1-D/2-D only, radix-2-ish accuracy ≈1 ulp) and the signal set (`convolve`/`correlate`/`convolve2d`/`correlate2d`/`sliding_window_view`, from `signal.astra`, whose `mode` now defaults the NumPy way: `full` except `correlate` = `valid`). NumPy 2.x spellings are exported alongside the legacy names: `trapezoid`/`trapezoid_axis` (alias of `trapz`, which stays as the deprecated 1.x name) and `around` (alias of `round`; unlike the scalar `round`, which rounds half away from zero, `around` applies NumPy's half-to-even tie rule for arrays and scalars alike). `special.astra` keeps `erf`/`erfc` for `std:statistics`. Boolean arrays are 0.0/1.0 floats; `.npy` binary unsupported (text container); `where` is a keyword → `where_`. `_check_*.astra` per-module suites + `selftest.astra` cover everything. |
origin/main

| `http` | Synchronous HTTP/1.1 client (requests-style), pure A over `std:net` (no `http_*` native builtins): module `get`, `post`, `put`, `patch`, `delete`, `head`, `options`, `request`, `session()`/`Session`, `codes`/`status_codes`, `http_connection`/`https_connection`, `urlsplit`/`urlunsplit`/`quote`/`urlencode`. `Response`: `.status`/`.status_code()`, `.reason`, `.headers`, `.url`, `.encoding`, `.is_ok`/`.ok()`, `.body`/`.text()`, `.body_bytes`/`.content()`, `.json()`, `.raise_for_status()` (returns self, panics on 4xx/5xx), `.is_redirect()`/`.is_permanent_redirect()`/`.is_client_error()`/`.is_server_error()`, `.cookies()`, `.iter_lines()`/`.iter_content(n)`, `.links()`. Follows redirects, skips 1xx interim responses, handles Content-Length/chunked/close-delimited bodies, decodes `gzip`/`deflate` when zlib is present, verifies TLS (`verify=false` accepts self-signed; `A_TLS_CA_FILE` adds a private CA), honours `http_proxy`/`https_proxy`/`no_proxy` (HTTPS CONNECT), keeps connections alive (idle pool; `_pool_close_all()` empties it). **A differences vs `requests`:** no keyword args (positional optionals), methods/properties that are Python properties are methods in A (e.g. `.content()`, `.status_code()`, `.ok()`), errors panic instead of raising exception types, and streaming/history/advanced auth/hooks/cert files/multipart are limited. HEAD/204/304 carry no body. |
| `bytes` | Byte utilities: `utf8_encode`/`utf8_decode`, `s2b`/`b2s`, `chr`/`ord`, varint codec — pair with `fs.read_bytes`/`write_bytes` for binary IO. The first-class `Bytes` type (`Bytes()`, `Bytes(n)`, `Bytes("s")`, `Bytes([i64])`) is a growable `char *` buffer with O(1) `len`, index get/set, slicing, iteration and `+`; use it instead of `[i64]` for payloads (8x less memory, ~6x faster socket reads). (`binary` is a native module — `binary_encode`/`binary_decode` — not a package; see [builtins](builtins.md).) |
| `re` | Pure-A regex engine: `compile` → `Pattern` (`.search`, `.match_at`, `.fullmatch`, `.findall`, `.finditer`, `.count`, `.sub`, `.split`), module `search`/`match_at`/`fullmatch`/`findall`/`finditer`/`count`/`sub`/`split`/`escape`, `Match` (`.group`/`.groups`/`.start`/`.end`/`.span`). ASCII-only; supports zero-width lookaheads `(?=...)`/`(?!...)` (captures inside are discarded); no flags, backreferences, or lazy quantifiers. Powerful enough for the GPT-2 BPE pre-tokenizer pattern — see `stdlib/std/re/_check_gpt2.astra`. |
| `random` | Seedable Park-Miller PRNG: `Random` (`seed`, `random`, `randint`, `randrange`, `choice`, `choices`, `sample`, `shuffle`, `shuffled`, `uniform`, `triangular`, `getrandbits`, `randbytes`) plus module-level API sharing a global stream; works under `a test`. |
| `path` | posixpath subset: `join`, `split`, `dirname`, `basename`, `splitext`, `splitdrive`, `normpath`, `abspath`, `relpath`, `commonpath`, `commonprefix`, `isabs`, `expanduser`, `exists`, `getsize` + constants; POSIX-only. |
| `os` | Python-compatible `os` package split into focused modules (`constants`, `environment`, `process`, `stat`, `dirs`, `files`, `pathns`, `randbytes`, `termsize`, `syscalls`). Constants (`name`, `sep`, `pathsep`, `linesep`, `curdir`, `pardir`, `extsep`, `devnull`, `F_OK`/`R_OK`/`W_OK`/`X_OK`, `SEEK_*`, `SIG*` signal numbers); environment (`getenv` (None for unset), `getenv_default`, `environ_get`, `environ_all`, `putenv`/`unsetenv`, `environ` mapping facade); process (`getcwd`, `chdir`, `getpid`/`getppid`, `getuid`/`geteuid`/`getgid`/`getegid`, `getlogin`, `cpu_count`, `uname` → `Uname`, `system` (exit code), `getloadavg`, `gethostname`, `umask`, `getpagesize`, `kill`, `_exit`); stat (`StatResult` with `st_mode`/`st_ino`/`st_dev`/`st_nlink`/`st_uid`/`st_gid`/`st_size`/`st_atime`/`st_mtime`/`st_ctime`/`is_file`/`is_dir`/`is_symlink`, `stat`/`lstat`/`try_stat`/`try_lstat`, `exists`/`lexists`/`isfile`/`isdir`/`islink`/`getsize`/`access`/`chmod`/`chown`/`utime`/`samefile`/`samestat`/`ismount`/`disk_usage`); dirs (`listdir`, `scandir` → `DirEntry`, `mkdir`/`makedirs`/`rmdir`/`removedirs`, `walk`/`fwalk`); files (`remove`/`unlink`/`rename`/`replace`/`renames`/`truncate`/`link`/`symlink`/`readlink`); `path` namespace object (`PathNamespace`: `join`/`join2`/`split`/`dirname`/`basename`/`splitext`/`normpath`/`abspath`/`relpath`/`commonpath`/`commonprefix`/`isabs`/`exists`/`getsize`); `urandom`/`getrandom` (→ `[i64]` byte values); `popen` (shell stdout capture); `get_terminal_size`. POSIX paths are UTF-8 strings; there is no file-descriptor API, and `fwalk` raises. |
| `datetime` | UTC `DateTime` (y/m/d/h/m/s/ms): `isoformat`, `strftime`, `timestamp`, `weekday`/`isoweekday`, `date_parts`/`time_parts`, `strptime`, `from_timestamp`/`utcfromtimestamp`/`now`, `add_seconds`/`add_ms`/`diff_ms`/`combine`, `is_leap_year`, `days_in_month`. |
| `iter`, `functools`, `operator`, `pprint`, `textwrap`, `shlex`, `keyword`, `statistics`, `fractions`, `heapq`, `copy`, `comptime`, `format` (csv/table), `getopt`, `json`, `string`, `bytes`, `collections`, `repl`, `enum`, `debug`, `prelude`; `iter` adds `chain`, `product`, `permutations`, `combinations`, `combinations_with_replacement`, `groupby`/`groupby_key`, `accumulate`, `takewhile`, `dropwhile`, `pairwise`, `batched`, `islice`; `io` adds `StringIO`/`BytesIO`/`read_line` (via `from "std/io/__init__.astra" import …` — bare `io` is the native module); `queue` adds `Queue`/`LifoQueue`/`PriorityQueue`; `bisect` adds `bisect_left`/`bisect_right`/`insort*`/`bisort`; `swiftcli` provides argparse-style CLI parsing (`ArgumentParser`/`add_argument`/`parse_args`/`parse_known_args`/subparsers, actions like `store_true`/`store_false`/`store_const`/`append`/`append_const`/`count`, `nargs`, `choices`, `required`, `dest`, `set_defaults`, `allow_abbrev`) plus the original declarative helpers (`new`/`Parser`, `Option`/`Positional`/`Sub`/`ParseResult`, `args_from_env`/`split_args`) |

Note: several names exist both as native modules and as A packages under
`stdlib/std/` — `math`, `io`, `collections`, `json`, `repl`. For those,
`import std:<name>` binds the **native** module (see
[builtins](builtins.md)); reach the A package with a quoted path like
`import "std/collections/__init__.astra"`. Names with no native module
(`bytes`, `re`, `http`, `os`, `path`, `random`, `datetime`, …) resolve
to the package directly.

Many packages are thin A wrappers over the native modules in
[builtins](builtins.md); others are pure A.

## Self-hosted REPL

`stdlib/std/repl/main.astra` implements the IPython-style shell that `a repl`
launches on a TTY (line editing, history, highlighting, completion via
`repl` module builtins).

## `std:async` / `async`

Cooperative task API backed by the runtime fiber scheduler (see
`builtins.md` → `async` module). `spawn`/`join`/`done`/`cancel`/`sleep`.
Requires the native backend on POSIX (ucontext); degrades to inline
synchronous execution when `A_ASYNC=0` or on unsupported platforms.