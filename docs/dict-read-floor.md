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

### A. Emit the probe inline for a proven map receiver (preferred)

The emitter already emits an inlined fast path for list indexing, and the
`a`-dialect fast-path mirror exists for exactly this shape of problem. For a
receiver whose map type Sema proved and whose escape analysis passes (the same
licence #35 uses for `a_dict_at_i64`), emit: load `d->scap`, `d->slots`,
`d->pairs` **once before the loop**, then per get the hash, the slot load, the
tag compare, the key compare and the value load, with a cold branch to
`a_dict_at` for the miss/guard case.

* Buys: the whole ~8 ns call boundary plus the hash (~5), leaving ~2 of probe
  and the emitted statement — i.e. 20.5 → ~8–10.
* Costs: a golden the size of the existing index fast path; the licence is the
  hard part, and it must be enumerated mechanically (every emitted site, its
  mask/flag test in a table) per the crew's rule.
* Risk: the fast path may change cost, never results — the miss must still
  reach `dict_panic_missing`, and the escape licence must be re-proved for a
  loop-hoisted base pointer (a `d[k] = v` in the loop body would invalidate a
  hoisted `pairs`, so the hoist needs the loop proven write-free to that map).

### B. Remove the slot→pair indirection (layout change)

Store the pair index *and* the value in the slot table (or store
`(key, value)` slots directly), so a get costs one load instead of two
dependent ones. Buys ~5.5 ns (the measured slot-indirection share) for every
caller including C, and keeps the API. Costs: insert/remove/rehash rewrite,
bigger slot table (load factor memory cost), and it changes deletion/iteration
order guarantees if the pair array stops being the order source. This is the
option to take only if A is judged too invasive.

### C. A batched read entry

`a_dict_at_many(d, keys, n, out)` — the runtime walks many keys in one call,
so the fields are loaded once and the loop pipelines internally. Cheapest to
verify (no emitter work, no licence) and it would show whether the call
boundary is the whole story, but it only helps loops the emitter recognises as
a batch, and it changes the miss contract (one panic for the batch, or an
index returned). Worth prototyping *before* A, as an experiment that costs one
function instead of one pass.

## Recommendation

Prototype C first (a day, no licence needed) to confirm the call-boundary
share; if it holds, A is the real fix and needs its own unit with the
mechanical enumeration of the licence. B is a fallback if A's licence turns
out to be unprovable.

Do not re-measure the entry's internals again: variant 2 above already
established that the body is 12–13 ns and the A-level statement does not care.
