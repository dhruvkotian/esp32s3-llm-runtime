#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a deterministic .m8 fixture for the attention geometry gate.

The fixture is not a language model. It is a hand-built one or two layer
transformer whose attention has a single, intentionally large answer, so the
full inference path can be compared with an independent fp32 reference without
near-ties or chaotic amplification.

Construction
------------
Token 7 is the key. Its embedding carries one signal per KV head: a large
value at the second-to-last dimension of that KV slice. Every other token has
zero at those dimensions, so the key is the only position any KV head can
score.

For query head ``h`` in group ``g = h / (heads / kv_heads)`` the query
projection copies dimension 0, which is the same positive constant for every
token, into the head's signal dimension. The key projection copies the same
signal dimension. Consequently the score for the key is large and positive,
and every other position scores zero. Softmax therefore selects the key
position for every query head.

The value projection is the leading ``kv_dim`` identity, so each group's value
is the key token's embedding slice. The output projection reads the signal
column of one representative head per group and writes it to a distinct output
dimension, scaled by a per-group factor. A separate target token, id 258,
carries the matching large value at those output dimensions, so the tied
embedding scores the target above every other token. The key and target are
different tokens, and the target never appears in the prompt, so the observed
prediction is a consequence of attention rather than a copy of the current
token.

Using a different factor per group matters: a query head mapped to the wrong
KV head would read a different slice and produce a different logit, not the
same logit under a symmetric permutation.

The fixture is quantised by the normal packer, so the reference dequantises
exactly the bytes the runtime reads. The signal dimensions sit in the last
rotary pair of each head, where the position angle is smallest, which keeps the
key score positive for every tested position.

    host/make_geometry_model.py /tmp/hs8-kv2.m8 --head-size 8 --kv-heads 2
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))
import pack_m8  # noqa: E402
import make_test_model  # noqa: E402

VOCAB = 259
HEADS = 8
SEQ = 128
HIDDEN = 16
KEY = 7
TARGET = 258

# Fixed construction constants. They are part of the fixture identity: the
# published host ids and the board ids are derived from these values.
EMBED_COMMON = 1.0
EMBED_NOISE = 0.5
KEY_SIGNAL0 = 10.0
KEY_SIGNAL_STEP = 1.0
KEY_OUTPUT0 = 12.0
KEY_OUTPUT_STEP = 2.0
QUERY_GAIN = 16.0
KEY_GAIN = 16.0
OUTPUT_GAIN0 = 6.0
OUTPUT_GAIN_STEP = 1.0


def build(head_size: int, kv_heads: int, layers: int, seed: int,
          target: int = TARGET) -> pack_m8.Checkpoint:
    dim = HEADS * head_size
    kv_dim = dim * kv_heads // HEADS
    rep = HEADS // kv_heads
    if head_size < 4:
        raise ValueError("head size must leave a rotary pair to carry the signal")
    if HEADS % kv_heads:
        raise ValueError("query heads must divide evenly into KV groups")
    if target == KEY or not 0 <= target < VOCAB:
        raise ValueError("target token must be a different in-vocabulary id")

    rng = np.random.default_rng(seed)
    p = [g * head_size + head_size - 2 for g in range(kv_heads)]
    o = [g * head_size + head_size - 1 for g in range(kv_heads)]

    emb = (rng.standard_normal((VOCAB, dim)) * EMBED_NOISE).astype(np.float32)
    emb[:, 0] = EMBED_COMMON
    for g in range(kv_heads):
        emb[:, p[g]] = 0.0
        emb[:, o[g]] = 0.0
    for g in range(kv_heads):
        emb[KEY, p[g]] = KEY_SIGNAL0 + KEY_SIGNAL_STEP * g
        emb[target, o[g]] = KEY_OUTPUT0 + KEY_OUTPUT_STEP * g

    rms_att = np.ones((layers, dim), dtype=np.float32)
    rms_ffn = np.ones((layers, dim), dtype=np.float32)
    rms_final = np.ones(dim, dtype=np.float32)

    wq = np.zeros((layers, dim, dim), dtype=np.float32)
    wk = np.zeros((layers, kv_dim, dim), dtype=np.float32)
    wv = np.zeros((layers, kv_dim, dim), dtype=np.float32)
    wo = np.zeros((layers, dim, dim), dtype=np.float32)
    w1 = np.zeros((layers, HIDDEN, dim), dtype=np.float32)
    w2 = np.zeros((layers, dim, HIDDEN), dtype=np.float32)
    w3 = np.zeros((layers, HIDDEN, dim), dtype=np.float32)

    for l in range(layers):
        for h in range(HEADS):
            g = h // rep
            wq[l, h * head_size + head_size - 2, 0] = QUERY_GAIN
        for g in range(kv_heads):
            wk[l, p[g], p[g]] = KEY_GAIN
        for i in range(kv_dim):
            wv[l, i, i] = 1.0
        for g in range(kv_heads):
            h = g * rep
            wo[l, o[g], h * head_size + head_size - 2] = (
                OUTPUT_GAIN0 + OUTPUT_GAIN_STEP * g)

    cp = pack_m8.Checkpoint(dim=dim, hidden=HIDDEN, layers=layers,
                            heads=HEADS, kv_heads=kv_heads, vocab=VOCAB,
                            seq=SEQ, kv_dim=kv_dim, head_size=head_size)
    cp.tensors = {
        "tok_embeddings": emb,
        "rms_att": rms_att,
        "wq": wq.reshape(layers * dim, dim),
        "wk": wk.reshape(layers * kv_dim, dim),
        "wv": wv.reshape(layers * kv_dim, dim),
        "wo": wo.reshape(layers * dim, dim),
        "rms_ffn": rms_ffn,
        "w1": w1.reshape(layers * HIDDEN, dim),
        "w2": w2.reshape(layers * dim, HIDDEN),
        "w3": w3.reshape(layers * HIDDEN, dim),
        "rms_final": rms_final,
    }
    return cp


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out")
    ap.add_argument("--head-size", type=int, required=True)
    ap.add_argument("--kv-heads", type=int, required=True)
    ap.add_argument("--layers", type=int, default=0,
                    help="default: 2, or 1 when head size 32 is needed to fit")
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--target", type=int, default=TARGET,
                    help="token the fixture predicts; must not be in the prompt")
    ap.add_argument("--name", default="geometry")
    args = ap.parse_args()

    layers = args.layers
    if layers <= 0:
        layers = 1 if args.head_size >= 32 else 2
    cp = build(args.head_size, args.kv_heads, layers, args.seed, args.target)
    blob = pack_m8.pack(cp, make_test_model.tokenizer_blob(),
                        args.name, "geometry-fixture", None)
    out = Path(args.out)
    out.write_bytes(blob)
    print(f"{out} {len(blob)} B")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
