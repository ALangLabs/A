# examples/llm — a tiny decoder that proves itself against NumPy

A 2-layer decoder-only transformer in plain A: byte-level BPE tokenizer,
embedding lookup, layernorm, causal multi-head attention, GELU MLP, tied
output head and greedy sampling. It loads its parameters from a real `.npz`
checkpoint (`f32`, the format small models ship) and **checks its own
arithmetic**: the logits must match a NumPy reference computed from the same
weights, and the greedy continuation must match token for token. Decoding runs
from a KV cache, and the cached logits are checked bit for bit against a
whole-prefix recompute.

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
cache vs recompute max|diff| = 0.0  identical: true
continuation:  "O appRV8R kR"
forward pass   27 ms for 20 tokens
  stages ms    {"embed": 0, "attn0": 7, "mlp0": 6, "attn1": 7, "mlp1": 6, "head": 1}
tokenize       1 ms
generate       19 ms for 8 tokens (2.375 ms/token, 421.05263157894734 tokens/s)

per-step ms by prefix length (cached decode, 8 steps each):
  prefix 1  2.5 ms/token  400.0 tokens/s
  prefix 8  2.625 ms/token  380.95238095238096 tokens/s
  prefix 20  2.375 ms/token  421.05263157894734 tokens/s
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
4. **cache vs recompute** — the last steered token's logits, computed from the
   KV cache, must equal a fresh whole-prefix pass **bit for bit**
   (`max|diff| = 0.0`). The cache shares every inner loop with the batch path
   so this can hold exactly; a difference of any size means the two paths
   drifted.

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
| `main.astra` | the run: tokenizer, forward, the four checks, timings |
| `lib/bpe.astra` | byte-level BPE: `encode`, `decode`, `roundtrip` |
| `lib/model.astra` | checkpoint loading (`.npz` via `std:math.io`), the whole-prefix forward pass, and the KV-cached step |
| `tools/gen_weights.py` | weight/tokenizer/reference generator (numpy) |
| `weights/` | the committed checkpoint, merges and reference outputs |

## The KV cache

Decoding one token at a time used to re-run the whole prefix through both
layers for every token, so per-token cost grew with the prefix. `lib/model.astra`
now keeps each layer's projected keys and values (`cache[l] = [keys, values]`)
and `step` projects only the new position and attends over the stored rows, with
the causal mask expressed as "attend to 0 .. pos" — no mask tensor, and no
change to the model's arithmetic.

The whole-prefix pass and the step pass share `_project` and `_attend_row`
rather than keeping two copies of the same loops, which is what makes the
bit-for-bit check above meaningful.

The sample output above is one quiet run of the compiled binary. The table
below is two rounds of five interleaved before/after pairs from the same build
on a shared machine (this laptop drifts ±20% between runs and other work was
running, which is why the absolute numbers are larger — the speedup and the
flatness are the claims, not the milliseconds):

| | before | after |
|---|---|---|
| greedy decode | 55–117 ms/token | **4.1–8.4 ms/token** |
| speedup | — | **13.4× / 18.6×** on min, 10.7× / 16.7× on median, per round |
| prefill, 20 tokens | 45 / 49 ms | 47 / 59 ms — a few percent slower, and a per-prompt constant rather than per token |
| per-step at prefix 1 / 8 / 20 | grows with the prefix | 2.5 / 2.6 / 2.4 ms — **flat** |
| peak RSS | 77 MB | 77 MB |

The small prefill cost is the price of sharing the loops: the whole-prefix pass
now reaches `_attend_row` through a call with four arguments instead of running
the same code inline. It buys the bit-for-bit check, and one token's worth of
decode (2.4 ms) is smaller than the prefill difference, so the trade is worth
taking for a decoder.

The cache costs one tuple per layer per token and adds nothing to the
checkpoint. What is still naive, and is not the language's fault: each head's
scores are built as an allocated `[float]` per query, and `std:nn.linear` is a
row-at-a-time loop rather than a packed matmul. Head-major buffers and a packed
GEMM are the next steps.

Two things the language did make awkward, recorded here because they are
roadmap input:

- **A program cannot read its own argv.** `main` is emitted with
  `(argc, argv0)`, but nothing in the language reaches them, so this example
  takes its weight directory from `A_LLM_DIR` with a default instead of a
  proper flag. A `--check` mode would have been the natural CLI.
- **`read_file` on a zero-size virtual file hangs.** Reading `/proc/self/status`
  for a peak-RSS report never returned, so RSS is measured with
  `/usr/bin/time` from outside instead of printed by the program.
