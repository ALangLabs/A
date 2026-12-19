# The map-read floor: where a dict get's 20 ns goes

Status: **measurement + proposal**. Nothing in this document has been
implemented beyond the guard/lookup inlining that already landed
(ALangLabs/A#43).

The target this documents: `m[k]` from A costs 19–21 ns per statement. The
same open-addressing lookup written inline in C costs 6–7 ns. This is the
measurement of that gap and the three ways out of it.

## How the numbers were taken

Laptop: Ryzen 5 7520U, 8 cores, shared with four sibling builds during a
sweep. Every number below is a **min of 7–9 rounds**, and comparisons that
matter are **interleaved in one process** or **A/B pairs of two runtime
archives around one binary**, never two separate runs of different builds.

Absolute numbers move with machine load, so each figure is quoted with the C
control measured beside it: under quiet conditions (load ~4) the C reference
below is 5.7 ns/get, under load ~21 the same harness reports 13.8 and the
entry reports 32–37. Read the ratios, not the absolutes, and re-run the
harness rather than trusting a number copied from this page.

Three harnesses, all reproducible from the repo:

| harness | what it measures |
| --- | --- |
| `tests/integration/…` shapes loop (see CAPY-12 report) | the whole A statement, marginal method (one shape statement vs two in the same loop) |
| `benchmarks/collections/dict_read_floor.c` | the runtime entry `a_dict_at` called from C, int- and str-keyed |
| a temporary in-TU variant harness (below) | the lookup body with the call boundary removed, plus ablations |

The third one is the interesting one and it is *not* in the tree: it put the
read loop inside `core_dict.c` so the compiler could inline
`dict_key_hash`/`dict_find_h`, and exported six variants of the same walk that
differ only in what the per-get work does. It needs the runtime's static
helpers, so it cannot be a normal benchmark; the numbers it produced are
reproduced here with its method so anyone can rebuild it in ten minutes.

## The decomposition

All int-keyed, 1025 keys, cache-resident, 4.1M gets per round.

| variant (same loop, only the per-get work differs) | ns/get |
| --- | --- |
| value load only — nothing depends on the key (the loop folds) | 0.0 |
| index straight from the key, no slot-table load (no hash either) | 2.1 |
| real slot probe, hash replaced by the raw key | 7.2 – 8.1 |
| `a_mix64` on the raw key (no int→double conversion) + real probe | 9.3 – 10.0 |
| one multiply instead of `a_mix64` + real probe | 6.0 – 8.4 |
| int→double conversion only, no mix + real probe | 7.0 – 9.0 |
| **the real path** (`dict_key_hash` + `dict_find_h`) | **12.2 – 13.0** |

Reading the differences:

| component | ns | how it is isolated |
| --- | --- | --- |
| slot-table load and the pair fetch it points at | ~5.5 | real probe minus direct index (7.2–8.1 − 2.1) |
| `a_mix64` over the canonical double bits | ~2.5 | real path minus "mix64 without the conversion" (12.2–13.0 − 9.3–10.0) |
| the int→double conversion the hash contract needs | ~2.5 | real path minus "raw key as hash" (12.2–13.0 − 7.2–8.1), minus the mix share |
| the value load and the accumulate | ~2 | direct-index case (2.1) minus the folded case |

And the two things outside the lookup body:

| component | ns | how it is isolated |
| --- | --- | --- |
| **the call boundary** | **~8** | `a_dict_at` called from C (20.8–21.8) minus the same lookup inlined in the same TU (12.2–13.0) |
| the emitted statement around it | ~1.5 | from the earlier per-shape study |

The call boundary is the surprise, and it is not call/ret cost. A per-get
opaque call forces the compiler to reload the receiver's fields on every get —
`d->scap`, `d->slots`, `d->pairs` — which are three dependent loads *in front
of* the two loads the probe already needs. In the inlined-in-one-TU version
those three are hoisted into registers outside the loop, which is exactly the
12.2 → 20.8 difference. It also blocks the software pipelining that the C
reference gets for free.

**Refined later.** That 12.2 was the body with the receiver *reloaded* once
per iteration; with `d->slots`, `d->pairs` and `d->scap` loaded into locals
before the loop it is **8.2 ns/get** (int keys), and the difference between
the two is the whole of the boundary above — the cost is the reloads, not
call/ret. And inlining alone, without the hoist, measures exactly today's
16.0: nothing in this file's advice depends on the entry being inlined.

**Corrected floor.** An earlier report of this gap used "4.0 ns for the
identical lookup inlined in C". That reference was compiled as one function
where LLVM overlaps successive lookups; compiled at `-O1` (no pipelining) the
same C is 7.5 ns, and at `-O2`/`-O3` it is 5.9/5.7 ns. So the honest serial
floor is **6–7 ns**, not 4, and the remaining distance from 20.8 is ~14 ns:
~8 of call boundary, ~5 of hash, ~2 of probe+pairs, ~1.5 of emitted
statement.

## What was tried and how it measured

1. **Inline the receiver guard and the hashed probe** (landed as #43):
   `dict_at` no longer calls `dict_of` (another TU) and then `dict_find`. A-level
   effect: dict get 22.2–24.4 → 19.0–21.0 ns (**−9…−14%**), the one real win so
   far.
2. **Split `dict_key_eq` so the string/`values_equal` half is out of line, and
   `always_inline` the hash and the probe.** This does what it says: the
   in-TU lookup drops **17.5 → 12.2–13.0 ns**, and the asm shows the per-get
   chain going from two calls (`dict_key_hash`, `dict_find_h`) to none. At the
   **A level** it is worth **−4.5% on a read-only loop and −1% on read+add**,
   i.e. inside the noise band. Not shipped: the entry's body is not what an A
   caller pays for.
3. **A cheaper numeric hash.** The contract (a numeric key hashes by its
   canonical double value, so `1 == 1.0` hashes equally) forces the
   int→double conversion; only the finalizer is free to change, and it is
   worth ~2.5 ns. Not enough on its own, and it would have to be re-measured
   against str-keyed maps, `dict_str` and json before anyone believes it.
4. **Dropping the emitted `type == T_DICT` guard** for a Sema-proven map
   receiver: 1–2 ns, and it needs the invalidation enumeration for "a
   Map-typed binding whose runtime value is not a dict" before the check may
   go. Not worth it at that size.

## The three ways to close the remaining ~14 ns

Ordered by what they would buy per unit of risk.

### A. Emit the probe inline for a proven map receiver (shipped)

For a loop that can reach its binding only through `m[k]` reads, the emitter
now hoists the receiver guard and `d->scap`, `d->slots`, `d->pairs` into the
loop's pre-header and probes inline, calling the runtime for the hash
(`a_dict_hash`), the key compare (`a_dict_key_eq`) and the value contract
(`a_dict_val_i64`) so none of those semantics is duplicated in MLIR.

* **Measured at the A level**: a typed helper summing a 1025-entry int map
  29.78 → 20.09 ns/get (**−32.5%**, old and new compilers from the same commit,
  interleaved, load ~8); the boxed local-map loop −13.7%; str keys −8.5% (that
  shape is dominated by building the key strings, not the read). Inside the
  runtime TU the same change is 16.7 → 8.5 ns/get, so the emitted statement and
  the value contract keep most of the difference.
* **The licence is the loop, not the statement.** `dictHoistStmt` disqualifies
  any unproven loop body: a `Call` anywhere (a callee may hold an alias — that
  covers `f(m)`, method calls, an iterator, `print`), a lambda or nested `fn`,
  any use of `m` outside the receiver position of an `m[...]` read, an
  `m[k] = v` store, a rebinding of `m`, a `defer`, and a `for` (a user
  iterable's `__next__` can write the map). Everything else keeps today's
  per-get call — including a receiver reached through `any`, which the
  pre-header's guard sends down the unchanged slow path.
* **Two paths the naive probe gets wrong**, both now structural: the dialect's
  parser takes a single successor operand, so the hoisted values ride allocas
  that mem2reg promotes rather than block arguments; and a map below
  `DICT_HASH_MIN` pairs keeps **no slot table** (`scap == 0`), so the pre-header
  requires a hashed layout and small maps keep the call.
* **`for` loops take the same licence** when the iterable cannot run A code: a
  `a..b` range, a list literal, or the `range` builtin. Measured at the A level
  on a `for j in 0..n` read loop: 41.73 → 28.38 ns/get (**−32%**, load ~25, old
  and new compilers interleaved). A `for` over a variable, a user iterable, or
  a call keeps the per-get call — the `__next__` of a user iterable can write
  the map, and that is its own proof.
* The inventory of every map-read site and the licence it rides is
  `tooling/check/dict_read_sites.py`; the invalidation paths are pinned by
  `tests/integration/cases/dict_hoist_*.astra` (alias write, two names for one
  map, a callee that grows it, an `any` receiver, str keys, and a map that
  crosses the hashing threshold).

### B. Remove the slot→pair indirection (layout change)

Store the pair index *and* the value in the slot table (or store
`(key, value)` slots directly), so a get costs one load instead of two
dependent ones. Buys ~5.5 ns (the measured slot-indirection share) for every
caller including C, and keeps the API. Costs: insert/remove/rehash rewrite,
bigger slot table (load factor memory cost), and it changes deletion/iteration
order guarantees if the pair array stops being the order source.

**Measured, and it does not hold up.** A shadow table with the same hash and
the same probe order, reached through a real receiver, one opaque get per
lookup, 1025 int keys / 1025 str keys:

| layout | int keys | str keys |
| --- | --- | --- |
| today (slots → pairs) | 16.0 | 30.5 |
| tagged 24 B slots (tag, key, value) | 13.6 | 36.4 |
| untagged 16 B slots (key, value) | 17.0 | 101.8 |

It wins for int keys and **loses 18% for str keys**, and the untagged variant
loses for both: without a tag every probe becomes a `dict_key_eq`, which for a
string key is a length compare plus a `memcmp`. The cause is the layout: 1025
entries put today's 16 KiB slot table and 16 KiB pair table at 32 KiB, exactly
this machine's L1d; a tagged slot table is 48 KiB and falls out of it.
Removing the indirection buys a cache line and pays for it in misses, so this
is not the fallback it looked like. An idle-box round (load ~5) reproduced the
rows within 5%: 16.7 / 14.0 / 18.0 int keys, 28.9 / 35.1 / 96.1 str.

### C. A batched read entry

`a_dict_at_many(d, keys, n, out)` — the runtime walks many keys in one call,
so the fields are loaded once and the loop pipelines internally. No emitter
work and no licence for the reads themselves, and it does remove the call
boundary: measured in one process against a real 1025-entry dict, one batched
entry is **9.1 ns/get int / 24.7 str** against 16.0 / 30.5 for the per-get
call (−43% / −21%).

**Measured at the A level, and it is a regression, so it was not shipped.**
A version of it (`m.get_many(keys)` returning a list of the values) was
implemented, correct to its goldens (order, empty, repeats, typed/untyped/`any`
receivers, str and nested values, miss panicking with `m[k]`'s text and exit
code) and then reverted. Two things sink it, and neither is the lookup:

```
shape                                        ns/get
for v in m.values(): s = s + v                 19.2   <- no lookups at all
s = s + vals0[i] (prebuilt list, indexed)      20.6
s = s + m[j]                                   22.4   <- today
vs = m.values(); s = s + vs[i]                 25.7
m.get_many(keys) then for v in vals            29.3   (same session: loop 17.9)
m.get_many(keys) then s = s + vals[i]          35.0
s = s + sum(m.get_many(keys))                  57.3
```

The first four are separate programs measured on an idle box (load ~5); the
`get_many` rows are the implemented API on a load-23 box, where the same plain
loop measured 17.9.

- **A list hands back more cheaply than it can be produced.** Iterating
  `m.values()` costs 19.2 ns/element and never hashes; that is the floor for
  any "here is a list of the values" API. A batch that must *look up* each key
  cannot inherit that floor — the in-TU cost of the lookup alone is 9.2 ns int
  / 22.9 ns str — so `get_many` + `for` lands at ~28-29 against 17.9-22.4 for
  the plain loop, worse by 1.3-1.6x in every session measured.
- **Reading a list element is not free either.** Indexed consumption of a
  prebuilt list is 20.6, and copying with `m.values()` first is 25.7, so the
  two cheapest consumers are all an API could ever get, and neither leaves room
  for the hashing the batch has to add.

`m.values()` + `for` beating the plain loop on an idle box (19.2 vs 22.4) is
worth knowing on its own: for a map read *every* value of, copying beats
hashing, and that is a shape a program can already write today.

The in-TU number for the batch entry (9.2 / 22.9) measures only the half of the
work the API removes — the same error as quoting an inlined C reference as a
floor. A batch entry would pay only if the consumer also lived inside the
runtime (e.g. "sum the values for these keys"), which is a narrower API than a
map read and a design question rather than a measurement.

## Recommendation

**A is the only route that survives an A-level check, and it needs its own
unit with the mechanical enumeration of the licence.** The measured ceiling
with the receiver and `d->slots`/`d->pairs`/`d->scap` hoisted is 8.2 ns/get
int and 24.5 str against 16.0 / 30.5 today (**−49% / −21%**), and the whole
gain is the hoist: the same entry inlined into the loop with per-iteration
loads measures 16.0, identical to the opaque call (an idle-box round puts the
ceiling at 8.5 int / 22.6 str against 16.7 / 28.9). That projection puts the A
level at ~10.2–11.7 under moderate load and ~12.8 under a load-24 machine —
i.e. at the 12 ns gate rather than clearly under it, because the emitted
statement's own ~2–3 ns does not go away.

B is out (str keys regress) and C is out (the consumer loses more than the
batch saves). Do not re-measure the entry's internals: variant 2 above
established that the body is 16 ns with per-get reloads and 8.2 with them
hoisted, and that the A-level statement does not respond to either.
