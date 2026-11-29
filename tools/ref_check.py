#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Independent fp32 reference for a llama2.c v0 checkpoint.

The runtime is int8, uses a SiLU lookup table and an Xtensa PIE dot product.
This script is none of those things: it is a plain float32 numpy forward pass
with the same architecture (RMSNorm, adjacent-pair RoPE, GQA, SwiGLU, tied
output projection). Agreement on the greedy ids is evidence that the runtime's
shapes and attention layout are right, independent of its quantisation.

Validate the reference itself against the published frozen ids:

    tools/ref_check.py --checkpoint ../esp32s3-int8-transformer/model/stories260K.bin \
        --prompt-ids 1,403,407,261,378 --tokens 24 \
        --compare 378,432,383,286,261,376,298,315,421,395,317,263,377,267,337,426,338,394,261,370,268,315,418,322

Usage:
    tools/ref_check.py --checkpoint runs/fixture48.bin --prompt-ids ... \
        --tokens 16 [--compare id,id,...]
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path

import numpy as np

EPS = 1e-5


class Checkpoint:
    def __init__(self, path: Path):
        raw = path.read_bytes()
        if len(raw) < 28:
            raise ValueError("checkpoint shorter than 28 bytes")
        (self.dim, self.hidden, self.layers, self.heads, self.kv_heads,
         self.vocab, self.seq) = struct.unpack_from("<7i", raw, 0)
        if self.dim % self.heads or self.heads % self.kv_heads:
            raise ValueError("invalid head geometry")
        self.kv_dim = self.dim * self.kv_heads // self.heads
        self.head_size = self.dim // self.heads
        off = 28

        def take(count: int) -> np.ndarray:
            nonlocal off
            end = off + 4 * count
            if end > len(raw):
                raise ValueError("checkpoint truncated")
            a = np.frombuffer(raw, dtype="<f4", count=count, offset=off)
            off = end
            return a.astype(np.float32)

        nl, dim, hid, kv, vocab = (self.layers, self.dim, self.hidden,
                                   self.kv_dim, self.vocab)
        self.tok = take(vocab * dim).reshape(vocab, dim)
        self.rms_att = take(nl * dim).reshape(nl, dim)
        self.wq = take(nl * dim * dim).reshape(nl, dim, dim)
        self.wk = take(nl * kv * dim).reshape(nl, kv, dim)
        self.wv = take(nl * kv * dim).reshape(nl, kv, dim)
        self.wo = take(nl * dim * dim).reshape(nl, dim, dim)
        self.rms_ffn = take(nl * dim).reshape(nl, dim)
        self.w1 = take(nl * hid * dim).reshape(nl, hid, dim)
        self.w2 = take(nl * dim * hid).reshape(nl, dim, hid)
        self.w3 = take(nl * hid * dim).reshape(nl, hid, dim)
        self.rms_final = take(dim)
        # The RoPE tables are present in the v0 layout; the reference computes
        # the rotation from the formula, exactly as the firmware does.
        take(2 * self.seq * (self.head_size // 2))
        if off != len(raw):
            raise ValueError(f"layout mismatch: consumed {off} of {len(raw)}")


def rmsnorm(x: np.ndarray, w: np.ndarray) -> np.ndarray:
    ss = np.float32(np.mean(x * x, dtype=np.float32))
    scale = np.float32(1.0) / np.sqrt(ss + np.float32(EPS))
    return (w * (x * scale)).astype(np.float32)


def silu(x: np.ndarray) -> np.ndarray:
    return (x / (np.float32(1.0) + np.exp(-x))).astype(np.float32)


def rope(x: np.ndarray, pos: int, head_size: int) -> np.ndarray:
    """Rotate each head's adjacent pairs, as llm.c does."""
    y = x.copy()
    for i in range(0, head_size, 2):
        freq = np.float32(1.0) / np.float32(10000.0 ** (i / head_size))
        ang = np.float32(pos) * freq
        c = np.float32(np.cos(ang))
        s = np.float32(np.sin(ang))
        v0 = x[..., i].copy()
        v1 = x[..., i + 1].copy()
        y[..., i] = v0 * c - v1 * s
        y[..., i + 1] = v0 * s + v1 * c
    return y


class Reference:
    def __init__(self, cp: Checkpoint):
        self.cp = cp
        self.k = np.zeros((cp.layers, cp.seq, cp.kv_heads, cp.head_size),
                          dtype=np.float32)
        self.v = np.zeros_like(self.k)

    def forward(self, token: int, pos: int) -> np.ndarray:
        cp = self.cp
        x = cp.tok[token].copy()
        for l in range(cp.layers):
            xb = rmsnorm(x, cp.rms_att[l])
            q = (cp.wq[l] @ xb).reshape(cp.heads, cp.head_size)
            k = (cp.wk[l] @ xb).reshape(cp.kv_heads, cp.head_size)
            v = (cp.wv[l] @ xb).reshape(cp.kv_heads, cp.head_size)
            q = rope(q, pos, cp.head_size)
            k = rope(k, pos, cp.head_size)
            self.k[l, pos] = k
            self.v[l, pos] = v

            rep = cp.heads // cp.kv_heads
            scale = np.float32(1.0) / np.sqrt(np.float32(cp.head_size))
            att = np.zeros(cp.dim, dtype=np.float32)
            for h in range(cp.heads):
                g = h // rep
                keys = self.k[l, :pos + 1, g]
                scores = (keys @ q[h]).astype(np.float32) * scale
                scores -= scores.max()
                e = np.exp(scores).astype(np.float32)
                probs = (e / e.sum()).astype(np.float32)
                vals = self.v[l, :pos + 1, g]
                att[h * cp.head_size:(h + 1) * cp.head_size] = probs @ vals
            x = x + (cp.wo[l] @ att)

            xb = rmsnorm(x, cp.rms_ffn[l])
            hb = (cp.w1[l] @ xb).astype(np.float32)
            hb2 = (cp.w3[l] @ xb).astype(np.float32)
            hb = (silu(hb) * hb2).astype(np.float32)
            x = x + (cp.w2[l] @ hb)

        x = rmsnorm(x, cp.rms_final)
        return (cp.tok @ x).astype(np.float32)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--checkpoint", required=True)
    ap.add_argument("--prompt-ids", required=True,
                    help="comma-separated token ids, as the runtime encodes them")
    ap.add_argument("--tokens", type=int, default=16)
    ap.add_argument("--compare", default="",
                    help="comma-separated runtime ids to compare against")
    ap.add_argument("--topk", type=int, default=0,
                    help="print the top-N logits after the prompt")
    args = ap.parse_args()

    cp = Checkpoint(Path(args.checkpoint))
    prompt = [int(v) for v in args.prompt_ids.split(",") if v]
    ref = Reference(cp)
    logits = None
    for pos, tok in enumerate(prompt):
        logits = ref.forward(tok, pos)

    if args.topk:
        order = np.argsort(-logits)[:args.topk]
        for rank, idx in enumerate(order):
            print(f"top{rank}={int(idx)}:{float(logits[idx]):.6f}")

    ids = []
    want = [int(v) for v in args.compare.split(",") if v]
    pos = len(prompt)
    agree = 0
    in_top3 = 0
    max_deficit = 0.0
    first_div = -1
    for step in range(args.tokens):
        order = np.argsort(-logits)
        ref_tok = int(order[0])
        ids.append(ref_tok)
        if step < len(want):
            rt = want[step]
            rank = int(np.where(order == rt)[0][0])
            deficit = float(logits[order[0]] - logits[rt])
            if rank == 0:
                agree += 1
            elif first_div < 0:
                first_div = step
            if rank < 3:
                in_top3 += 1
            max_deficit = max(max_deficit, deficit)
            # Follow the runtime's trajectory so each comparison sees the
            # same context the runtime saw.
            logits = ref.forward(rt, pos)
        else:
            logits = ref.forward(ref_tok, pos)
        pos += 1

    print("config "
          f"dim={cp.dim} hidden={cp.hidden} layers={cp.layers} "
          f"heads={cp.heads} kv_heads={cp.kv_heads} vocab={cp.vocab} "
          f"seq={cp.seq}")
    print("ref ids=" + ",".join(str(i) for i in ids))
    if want:
        n = min(len(ids), len(want))
        print("runtime ids=" + ",".join(str(i) for i in want[:n]))
        print(f"top1 agreement {agree}/{n}")
        print(f"runtime id in reference top-3 {in_top3}/{n}")
        print(f"max score deficit {max_deficit:.4f}")
        if first_div >= 0:
            print(f"first divergence at {first_div}: ref {ids[first_div]} "
                  f"runtime {want[first_div]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
