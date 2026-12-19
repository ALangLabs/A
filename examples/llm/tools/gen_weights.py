#!/usr/bin/env python3
"""Generate the tiny decoder checkpoint and the NumPy reference for examples/llm.

Everything here is generated from a fixed seed and a corpus authored in this
file, so the example ships no third-party weights: the vocabulary is learned
from the corpus below and the parameters are random. `numpy` is the only
dependency (`pip install numpy`).

Outputs, all under examples/llm/weights/:

  merges.txt             byte-pair merges, one "<a> <b>" token-id pair per line
  tiny_gpt.npz           f32 parameters (the shape a real checkpoint ships in)
  reference_logits.npy   float64 logits of the last prompt position
  reference.txt          prompt token ids and the greedy continuation the A side
                         must reproduce

The reference forward pass below is the specification: `model.astra` is the
same arithmetic in A, and `main.astra --check` asserts the logits agree to
1e-4 (they agree far closer, because both sides upcast the *same* f32 weights
and compute in float64).
"""

from __future__ import annotations

import hashlib
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / "weights"

SEED = 20241219
N_MERGES = 128
VOCAB = 256 + N_MERGES
D_MODEL = 64
N_HEADS = 4
D_FF = 128
N_LAYERS = 2
SEQ = 32
PROMPT = "the quick brown fox jumps over the lazy dog, and then the dog sleeps"
N_GREEDY = 8

# Authored for this example so the tokenizer learns a real vocabulary without
# pulling in a corpus with its own licence. Deliberately repetitive: byte-pair
# merges need frequency, and a 1 KB text has plenty of structure to merge.
CORPUS = """
the quick brown fox jumps over the lazy dog. the lazy dog sleeps in the sun.
a quick brown fox is not a lazy dog, and the dog knows it. the fox runs over
the hill and the dog runs after the fox. in the morning the fox is quick and
the dog is lazy; in the evening the dog is quick and the fox sleeps.
small models are made of layers. each layer attends to the tokens before it,
mixes them with a feed forward network, and passes the result to the next
layer. the last layer scores every token in the vocabulary, and the model
picks the highest score. that is all a language model does, one token at a
time: read the tokens so far, score the next one, append it, and repeat.
attention is a weighted sum. the weights come from the dot product of a query
with every key, scaled by the square root of the head size, and normalized so
they add up to one. every head looks at the tokens from its own angle, and the
projection after the heads mixes what they found. layer normalization keeps
the scale of each token vector steady, and the residual connections keep the
signal from the input flowing to the output. a token that appears often is
easy to predict; a token that has never been seen in this context is not. the
quick brown fox appears often in this text, the lazy dog appears often too,
and the sun, the hill and the evening appear only once. that is enough for a
small model to learn something about the shape of the sentence, even with two
layers and a vocabulary of a few hundred tokens.
""".strip()


def learn_bpe(text: str, n_merges: int) -> list[tuple[int, int]]:
    """Byte-level BPE: start from UTF-8 bytes as token ids 0-255, repeatedly
    merge the most frequent adjacent pair (ties broken by the pair value, so
    the result is deterministic and independent of dict ordering)."""
    ids = list(text.encode("utf-8"))
    merged: dict[int, bytes] = {i: bytes([i]) for i in range(256)}
    merges: list[tuple[int, int]] = []
    for _ in range(n_merges):
        counts: dict[tuple[int, int], int] = {}
        for a, b in zip(ids, ids[1:]):
            counts[(a, b)] = counts.get((a, b), 0) + 1
        if not counts:
            break
        best = min(counts.items(), key=lambda kv: (-kv[1], kv[0]))[0]
        new_id = len(merged)
        merged[new_id] = merged[best[0]] + merged[best[1]]
        merges.append(best)
        out: list[int] = []
        i = 0
        while i < len(ids):
            if i + 1 < len(ids) and (ids[i], ids[i + 1]) == best:
                out.append(new_id)
                i += 2
            else:
                out.append(ids[i])
                i += 1
        ids = out
    return merges


def encode(text: str, merges: list[tuple[int, int]]) -> list[int]:
    ids = list(text.encode("utf-8"))
    rank = {pair: i for i, pair in enumerate(merges)}
    while True:
        best_rank = None
        best_at = -1
        for i in range(len(ids) - 1):
            r = rank.get((ids[i], ids[i + 1]))
            if r is not None and (best_rank is None or r < best_rank):
                best_rank = r
                best_at = i
        if best_rank is None:
            return ids
        new_id = 256 + best_rank
        ids = ids[:best_at] + [new_id] + ids[best_at + 2 :]


def layer_norm(x: np.ndarray, g: np.ndarray, b: np.ndarray, eps: float = 1e-5) -> np.ndarray:
    mu = x.mean(axis=-1, keepdims=True)
    var = ((x - mu) ** 2).mean(axis=-1, keepdims=True)
    return (x - mu) / np.sqrt(var + eps) * g + b


def lin(x: np.ndarray, w: np.ndarray, b: np.ndarray) -> np.ndarray:
    """y = x @ w.T + b. Weights are stored PyTorch-style as [out_features,
    in_features] — the layout std.nn.linear consumes — so the transpose lives
    here and in model.astra, not in the checkpoint."""
    return x @ w.T + b


def gelu(x: np.ndarray) -> np.ndarray:
    # tanh form, identical to std.nn's gelu_scalar
    k = 0.7978845608028654
    return 0.5 * x * (1.0 + np.tanh(k * (x + 0.044715 * x**3)))


def softmax(x: np.ndarray) -> np.ndarray:
    z = x - x.max(axis=-1, keepdims=True)
    e = np.exp(z)
    return e / e.sum(axis=-1, keepdims=True)


def forward(w: dict[str, np.ndarray], ids: list[int]) -> np.ndarray:
    """Logits for every position of `ids` (float64, no masking outside the
    sequence: positions are truncated at SEQ, which the caller guarantees)."""
    n = len(ids)
    dh = D_MODEL // N_HEADS
    h = w["tok_emb"][ids] + w["pos_emb"][:n]
    for l in range(N_LAYERS):
        p = f"l{l}."
        x = layer_norm(h, w[p + "ln1_g"], w[p + "ln1_b"])
        q = lin(x, w[p + "wq"], w[p + "bq"])
        k = lin(x, w[p + "wk"], w[p + "bk"])
        v = lin(x, w[p + "wv"], w[p + "bv"])
        # split heads: [n, d_model] -> [n, n_heads, dh]
        q = q.reshape(n, N_HEADS, dh).transpose(1, 0, 2)
        k = k.reshape(n, N_HEADS, dh).transpose(1, 0, 2)
        v = v.reshape(n, N_HEADS, dh).transpose(1, 0, 2)
        scores = q @ k.transpose(0, 2, 1) / np.sqrt(dh)
        # causal mask: position i attends to positions <= i
        mask = np.triu(np.ones((n, n), dtype=bool), k=1)
        scores = np.where(mask, -np.inf, scores)
        att = softmax(scores) @ v
        att = att.transpose(1, 0, 2).reshape(n, D_MODEL)
        h = h + lin(att, w[p + "wo"], w[p + "bo"])
        x = layer_norm(h, w[p + "ln2_g"], w[p + "ln2_b"])
        f1 = gelu(lin(x, w[p + "w1"], w[p + "b1"]))
        h = h + lin(f1, w[p + "w2"], w[p + "b2"])
    h = layer_norm(h, w["lnf_g"], w["lnf_b"])
    # tied head: the output projection is the embedding matrix
    return h @ w["tok_emb"].T


def make_weights(rng: np.random.Generator) -> dict[str, np.ndarray]:
    def mat(*shape: int, scale: float) -> np.ndarray:
        return (rng.standard_normal(shape) * scale).astype(np.float32)

    d, f = D_MODEL, D_FF
    w = {
        "tok_emb": mat(VOCAB, d, scale=0.02),
        "pos_emb": mat(SEQ, d, scale=0.01),
        "lnf_g": np.ones(d, dtype=np.float32),
        "lnf_b": np.zeros(d, dtype=np.float32),
    }
    for l in range(N_LAYERS):
        p = f"l{l}."
        w[p + "ln1_g"] = np.ones(d, dtype=np.float32)
        w[p + "ln1_b"] = np.zeros(d, dtype=np.float32)
        w[p + "ln2_g"] = np.ones(d, dtype=np.float32)
        w[p + "ln2_b"] = np.zeros(d, dtype=np.float32)
        for name in ("wq", "wk", "wv", "wo"):
            w[p + name] = mat(d, d, scale=1.0 / np.sqrt(d))
            w[p + "b" + name[1:]] = np.zeros(d, dtype=np.float32)
        w[p + "w1"] = mat(f, d, scale=1.0 / np.sqrt(d))
        w[p + "b1"] = np.zeros(f, dtype=np.float32)
        w[p + "w2"] = mat(d, f, scale=1.0 / np.sqrt(f))
        w[p + "b2"] = np.zeros(d, dtype=np.float32)
    return w


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    merges = learn_bpe(CORPUS, N_MERGES)
    ids = encode(PROMPT, merges)
    if len(ids) > SEQ:
        print(f"prompt is {len(ids)} tokens, longer than SEQ={SEQ}", file=sys.stderr)
        return 1

    w32 = make_weights(np.random.default_rng(SEED))
    np.savez(OUT / "tiny_gpt.npz", **w32)

    # The reference runs in float64 on the f32 parameters, which is exactly what
    # the A side does after loading them: agreement is then a test of the
    # arithmetic, not of a rounding mode.
    w64 = {k: v.astype(np.float64) for k, v in w32.items()}
    logits = forward(w64, ids)
    last = logits[-1]

    # Greedy continuation, recomputing the whole prefix each step (the A side
    # does the same; a KV cache is the obvious next optimisation and is called
    # out in the README).
    seq = list(ids)
    for _ in range(N_GREEDY):
        nxt = int(np.argmax(forward(w64, seq)[-1]))
        seq.append(nxt)

    np.save(OUT / "reference_logits.npy", last)

    with (OUT / "merges.txt").open("w", encoding="ascii") as fh:
        for a, b in merges:
            fh.write(f"{a} {b}\n")

    with (OUT / "reference.txt").open("w", encoding="ascii") as fh:
        fh.write("# prompt token ids, then the greedy continuation ids\n")
        fh.write("prompt " + " ".join(str(t) for t in ids) + "\n")
        fh.write("greedy " + " ".join(str(t) for t in seq[len(ids):]) + "\n")

    digest = hashlib.sha256((OUT / "tiny_gpt.npz").read_bytes()).hexdigest()
    print(f"vocab {VOCAB}  model {D_MODEL}x{N_LAYERS} layers, {N_HEADS} heads, ff {D_FF}, seq {SEQ}")
    print(f"merges {len(merges)}  prompt tokens {len(ids)}  greedy {N_GREEDY}")
    print(f"logits[0:4] {np.array2string(last[:4], precision=6)}  max|logit| {np.abs(last).max():.4f}")
    print(f"tiny_gpt.npz sha256 {digest}")
    print(f"wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
