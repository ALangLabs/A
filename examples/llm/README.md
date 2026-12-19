# examples/llm — a tiny decoder that proves itself against NumPy

A 2-layer decoder-only transformer in plain A: byte-level BPE tokenizer,
embedding lookup, layernorm, causal multi-head attention, GELU MLP, tied
output head and greedy sampling. It loads its parameters from a real `.npz`
checkpoint (`f32`, the format small models ship) and **checks its own
arithmetic**: the logits must match a NumPy reference computed from the same
weights, and the greedy continuation must match token for token.

It is a numerical-fidelity test with a model in it, not a demo of intelligence
— the weights are random, so the text is nonsense by construction.

```
$ ./build/a run examples/llm/main.astra
tiny decoder — 2 layers, d_model 64, 4 heads, ff 128, seq 32
loaded 128 merges, vocab 384
prompt tokens  20  [116, 257, 381, 32, 106, 117, 109, 112, 295, 349, 260, 355, 281, 258, 110, 352, 268, 108, 329, 115]
matches reference prompt ids: true
round trip: true
logits         384  max|A - numpy| = 6.661338147750939e-16
agrees within 0.0001: true
greedy         [79, 305, 82, 86, 56, 82, 374, 82]
matches reference greedy ids: true
continuation:  "O appRV8R kR"

forward pass   25 ms for 20 tokens
  stages ms    {"embed": 0, "attn0": 7, "mlp0": 5, "attn1": 7, "mlp1": 5, "head": 1}
tokenize       1 ms
generate       240 ms for 8 tokens (30.0 ms/token, 33.3 tokens/s)
```

Those numbers are from the compiled binary (`./build/a build examples/llm/main.astra -o /tmp/llm`),
a loaded 8-core laptop; **peak RSS 77 MB** for the whole process
measured with `/usr/bin/time -f '%M'`. Running it through `a run` adds the
compiler's own time and memory.

## Run it

```
./build/a run examples/llm/main.astra          # tokenize, forward, compare, sample
A_LLM_DIR=/somewhere/else ./build/a run examples/llm/main.astra
```

`main.astra` prints three checks and exits non-zero only if a check panics:

1. **tokenizer** — the prompt's token ids must equal the reference ids, and
   `decode(encode(x)) == x` for the prompt (including a UTF-8 round trip).
2. **logits** — max `|logit_A - logit_numpy|` over the whole 384-entry
   vocabulary must be under `1e-4`. It is ~1e-16: both sides upcast the same
   `f32` weights and compute in `float64`, so the only difference is summation
   order.
3. **greedy ids** — 8 sampled ids must match the reference exactly. Logits
   that agree to 1e-16 make argmax agreement a real check rather than luck.

## Regenerate the checkpoint and the reference

```
python3 -m pip install numpy
python3 examples/llm/tools/gen_weights.py
```

The generator is the specification:

- **tokenizer** — 128 byte-pair merges learned from a corpus authored inside
  the script (no external data, so no licence question), starting from the
  256 UTF-8 bytes; written to `weights/merges.txt` as `"<a> <b>"` rank lines.
- **weights** — `numpy.random.default_rng(20241219)`, `f32`, saved to
  `weights/tiny_gpt.npz` (376 KB, committed so the example runs without a
  generator step).
- **reference** — the same forward pass in NumPy: `weights/reference_logits.npy`
  (the last position's logits) and `weights/reference.txt` (prompt ids and the
  greedy continuation).

Nothing here is a third-party checkpoint. The same example would load a real
one: the layout is PyTorch-style `[out_features, in_features]` rows, which is
what `std.nn.linear` consumes, and `load_weights` checks the shapes and the
config against each other so a mismatched checkpoint fails at load.

## Files

| file | what it is |
|---|---|
| `main.astra` | the run: tokenizer, forward, the three checks, timings |
| `lib/bpe.astra` | byte-level BPE: `encode`, `decode`, `roundtrip` |
| `lib/model.astra` | checkpoint loading (`.npz` via `std:math.io`) and the forward pass |
| `tools/gen_weights.py` | weight/tokenizer/reference generator (numpy) |
| `weights/` | the committed checkpoint, merges and reference outputs |

## What is slow, and what is not the language's fault

Attention dominates, and it is written the naive way: every step of the greedy
loop re-runs the whole prefix (no KV cache), and each head's scores are built
as an allocated `[float]` per query. A KV cache and head-major buffers are the
obvious next steps; neither needs a language change, and both are deliberately
left out so the measured agreement stays the thing being tested.

Two things the language did make awkward, recorded here because they are
roadmap input:

- **A program cannot read its own argv.** `main` is emitted with
  `(argc, argv0)`, but nothing in the language reaches them, so this example
  takes its weight directory from `A_LLM_DIR` with a default instead of a
  proper flag. A `--check` mode would have been the natural CLI.
- **`read_file` on a zero-size virtual file hangs.** Reading `/proc/self/status`
  for a peak-RSS report never returned, so RSS is measured with
  `/usr/bin/time` from outside instead of printed by the program.
