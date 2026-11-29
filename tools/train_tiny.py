#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Train a small dense Llama-2 checkpoint from a token stream.

This exists to produce the second fixture model: a checkpoint whose geometry
differs from the reference (dim, hidden, layers, heads, kv_heads, seq) but
which runs on the same engine. The architecture mirrors llama2.c exactly, so
the packed blob needs no special case in the runtime:

  RMSNorm (eps 1e-5), adjacent-pair RoPE, GQA via repeat_interleave,
  SwiGLU FFN, weight-tied output projection, causal attention with
  scale 1/sqrt(head_size).

The corpus is synthetic and CC0 (tools/gen_corpus.py); the tokenizer is the
MIT-licensed tinyllamas one, so both halves of the fixture are redistributable.

Usage:
    tools/train_tiny.py --ids runs/fixture.u16 --out runs/fixture48.bin \\
        --dim 48 --hidden 128 --layers 4 --heads 4 --kv-heads 2 --seq 256 \\
        --steps 2500
"""
from __future__ import annotations

import argparse
import math
import struct
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

EPS = 1e-5


class Config:
    def __init__(self, dim: int, hidden: int, layers: int, heads: int,
                 kv_heads: int, vocab: int, seq: int):
        if dim % heads or heads % kv_heads or dim % 2:
            raise ValueError("invalid head geometry")
        if (dim // heads) % 2:
            raise ValueError("head_size must be even for adjacent-pair RoPE")
        self.dim = dim
        self.hidden = hidden
        self.layers = layers
        self.heads = heads
        self.kv_heads = kv_heads
        self.vocab = vocab
        self.seq = seq
        self.kv_dim = dim * kv_heads // heads
        self.head_size = dim // heads

    def __repr__(self) -> str:
        return (f"Config(dim={self.dim}, hidden={self.hidden}, "
                f"layers={self.layers}, heads={self.heads}, "
                f"kv_heads={self.kv_heads}, vocab={self.vocab}, "
                f"seq={self.seq}, kv_dim={self.kv_dim}, "
                f"head_size={self.head_size})")


class RMSNorm(nn.Module):
    def __init__(self, dim: int):
        super().__init__()
        self.weight = nn.Parameter(torch.ones(dim))

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        ss = x.pow(2).mean(-1, keepdim=True)
        return self.weight * (x * torch.rsqrt(ss + EPS))


def rope_tables(cfg: Config) -> tuple[torch.Tensor, torch.Tensor]:
    half = cfg.head_size // 2
    pos = torch.arange(cfg.seq, dtype=torch.float32)
    freq = 1.0 / (10000.0 ** (torch.arange(half, dtype=torch.float32)
                             * 2.0 / cfg.head_size))
    ang = pos[:, None] * freq[None, :]
    return ang.cos(), ang.sin()


def apply_rope(x: torch.Tensor, cos: torch.Tensor,
               sin: torch.Tensor) -> torch.Tensor:
    """Adjacent pairs (0,1), (2,3), ... exactly as the runtime rotates q/k."""
    t = x.shape[1]
    half = x.shape[-1] // 2
    c = cos[:t].view(1, t, 1, half)
    s = sin[:t].view(1, t, 1, half)
    even = x[..., 0::2] * c - x[..., 1::2] * s
    odd = x[..., 0::2] * s + x[..., 1::2] * c
    return torch.stack([even, odd], dim=-1).flatten(-2)


class Attention(nn.Module):
    def __init__(self, cfg: Config):
        super().__init__()
        self.cfg = cfg
        self.wq = nn.Linear(cfg.dim, cfg.dim, bias=False)
        self.wk = nn.Linear(cfg.dim, cfg.kv_dim, bias=False)
        self.wv = nn.Linear(cfg.dim, cfg.kv_dim, bias=False)
        self.wo = nn.Linear(cfg.dim, cfg.dim, bias=False)

    def forward(self, x, cos, sin):
        c = self.cfg
        b, t, _ = x.shape
        q = self.wq(x).view(b, t, c.heads, c.head_size)
        k = self.wk(x).view(b, t, c.kv_heads, c.head_size)
        v = self.wv(x).view(b, t, c.kv_heads, c.head_size)
        q = apply_rope(q, cos, sin).transpose(1, 2)
        k = apply_rope(k, cos, sin).transpose(1, 2)
        v = v.transpose(1, 2)
        rep = c.heads // c.kv_heads
        k = k.repeat_interleave(rep, dim=1)
        v = v.repeat_interleave(rep, dim=1)
        y = F.scaled_dot_product_attention(q, k, v, is_causal=True)
        return self.wo(y.transpose(1, 2).reshape(b, t, c.dim))


class FFN(nn.Module):
    def __init__(self, cfg: Config):
        super().__init__()
        self.w1 = nn.Linear(cfg.dim, cfg.hidden, bias=False)
        self.w2 = nn.Linear(cfg.hidden, cfg.dim, bias=False)
        self.w3 = nn.Linear(cfg.dim, cfg.hidden, bias=False)

    def forward(self, x):
        return self.w2(F.silu(self.w1(x)) * self.w3(x))


class Block(nn.Module):
    def __init__(self, cfg: Config):
        super().__init__()
        self.rms_att = RMSNorm(cfg.dim)
        self.attn = Attention(cfg)
        self.rms_ffn = RMSNorm(cfg.dim)
        self.ffn = FFN(cfg)

    def forward(self, x, cos, sin):
        x = x + self.attn(self.rms_att(x), cos, sin)
        return x + self.ffn(self.rms_ffn(x))


class DenseLlama(nn.Module):
    def __init__(self, cfg: Config):
        super().__init__()
        self.cfg = cfg
        self.tok_emb = nn.Embedding(cfg.vocab, cfg.dim)
        self.blocks = nn.ModuleList([Block(cfg) for _ in range(cfg.layers)])
        self.rms_final = RMSNorm(cfg.dim)
        cos, sin = rope_tables(cfg)
        self.register_buffer("cos", cos, persistent=False)
        self.register_buffer("sin", sin, persistent=False)
        self.apply(self._init)

    @staticmethod
    def _init(m: nn.Module) -> None:
        if isinstance(m, nn.Linear):
            nn.init.normal_(m.weight, mean=0.0, std=0.02)
        elif isinstance(m, nn.Embedding):
            nn.init.normal_(m.weight, mean=0.0, std=0.02)

    def forward(self, idx: torch.Tensor) -> torch.Tensor:
        x = self.tok_emb(idx)
        for blk in self.blocks:
            x = blk(x, self.cos, self.sin)
        x = self.rms_final(x)
        return F.linear(x, self.tok_emb.weight)


def get_batch(data: np.ndarray, bs: int, seq: int, gen: torch.Generator):
    ix = torch.randint(0, len(data) - seq - 1, (bs,), generator=gen)
    x = torch.stack([torch.from_numpy(data[i:i + seq]) for i in ix])
    y = torch.stack([torch.from_numpy(data[i + 1:i + 1 + seq]) for i in ix])
    return x.long(), y.long()


def evaluate(model, data, bs, seq, iters, gen) -> float:
    model.eval()
    total = 0.0
    with torch.no_grad():
        for _ in range(iters):
            x, y = get_batch(data, bs, seq, gen)
            logits = model(x)
            total += float(F.cross_entropy(logits.reshape(-1, logits.shape[-1]),
                                           y.reshape(-1)))
    model.train()
    return total / iters


def export_v0(model: DenseLlama, path: Path) -> None:
    """Write the llama2.c v0 checkpoint the packer consumes."""
    c = model.cfg
    sd = {k: v.detach().cpu().numpy().astype(np.float32)
          for k, v in model.state_dict().items()}

    def stack(key: str) -> np.ndarray:
        return np.stack([sd[f"blocks.{l}.{key}"] for l in range(c.layers)])

    tok = sd["tok_emb.weight"]
    rms_att = stack("rms_att.weight")
    wq = stack("attn.wq.weight")
    wk = stack("attn.wk.weight")
    wv = stack("attn.wv.weight")
    wo = stack("attn.wo.weight")
    rms_ffn = stack("rms_ffn.weight")
    w1 = stack("ffn.w1.weight")
    w2 = stack("ffn.w2.weight")
    w3 = stack("ffn.w3.weight")
    rms_final = sd["rms_final.weight"]

    half = c.head_size // 2
    pos = np.arange(c.seq, dtype=np.float32)
    freq = 1.0 / (10000.0 ** (np.arange(half, dtype=np.float32) * 2.0
                             / c.head_size))
    ang = pos[:, None] * freq[None, :]
    freqs_cos = np.cos(ang).reshape(-1).astype(np.float32)
    freqs_sin = np.sin(ang).reshape(-1).astype(np.float32)

    parts = [
        ("tok_embeddings", tok.reshape(-1)),
        ("rms_att", rms_att.reshape(-1)),
        ("wq", wq.reshape(-1)),
        ("wk", wk.reshape(-1)),
        ("wv", wv.reshape(-1)),
        ("wo", wo.reshape(-1)),
        ("rms_ffn", rms_ffn.reshape(-1)),
        ("w1", w1.reshape(-1)),
        ("w2", w2.reshape(-1)),
        ("w3", w3.reshape(-1)),
        ("rms_final", rms_final.reshape(-1)),
        ("freqs_cos", freqs_cos),
        ("freqs_sin", freqs_sin),
    ]
    header = np.array([c.dim, c.hidden, c.layers, c.heads, c.kv_heads,
                       c.vocab, c.seq], dtype="<i4")
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as fh:
        fh.write(header.tobytes())
        for name, arr in parts:
            fh.write(arr.astype("<f4").tobytes())
            print(f"  {name:16s} {arr.size:>8d} floats")
    print(f"wrote {path} ({path.stat().st_size} B)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ids", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--dim", type=int, default=48)
    ap.add_argument("--hidden", type=int, default=128)
    ap.add_argument("--layers", type=int, default=4)
    ap.add_argument("--heads", type=int, default=4)
    ap.add_argument("--kv-heads", type=int, default=2)
    ap.add_argument("--vocab", type=int, default=512)
    ap.add_argument("--seq", type=int, default=256)
    ap.add_argument("--batch", type=int, default=32)
    ap.add_argument("--steps", type=int, default=2500)
    ap.add_argument("--lr", type=float, default=2e-3)
    ap.add_argument("--warmup", type=int, default=100)
    ap.add_argument("--eval-every", type=int, default=250)
    ap.add_argument("--eval-iters", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1234)
    ap.add_argument("--threads", type=int, default=8)
    args = ap.parse_args()

    torch.set_num_threads(args.threads)
    torch.manual_seed(args.seed)
    gen = torch.Generator().manual_seed(args.seed)

    raw = np.fromfile(args.ids, dtype="<u2").astype(np.int64)
    if raw.size < args.seq * 10:
        raise SystemExit(f"{args.ids}: only {raw.size} tokens")
    if raw.max() >= args.vocab or raw.min() < 0:
        raise SystemExit("token id outside the vocabulary")
    split = int(len(raw) * 0.95)
    train, val = raw[:split], raw[split:]
    print(f"tokens train={len(train)} val={len(val)}")

    cfg = Config(args.dim, args.hidden, args.layers, args.heads,
                 args.kv_heads, args.vocab, args.seq)
    print(cfg)
    model = DenseLlama(cfg)
    nparams = sum(p.numel() for p in model.parameters())
    print(f"parameters {nparams}")

    decay, no_decay = [], []
    for name, p in model.named_parameters():
        (decay if p.ndim >= 2 else no_decay).append(p)
    opt = torch.optim.AdamW([
        {"params": decay, "weight_decay": 0.1},
        {"params": no_decay, "weight_decay": 0.0},
    ], lr=args.lr, betas=(0.9, 0.95))

    def lr_at(step: int) -> float:
        if step < args.warmup:
            return args.lr * (step + 1) / args.warmup
        t = (step - args.warmup) / max(1, args.steps - args.warmup)
        return args.lr * (0.1 + 0.9 * 0.5 * (1.0 + math.cos(math.pi * t)))

    best = float("inf")
    t0 = time.time()
    for step in range(args.steps):
        lr = lr_at(step)
        for g in opt.param_groups:
            g["lr"] = lr
        x, y = get_batch(train, args.batch, args.seq, gen)
        logits = model(x)
        loss = F.cross_entropy(logits.reshape(-1, logits.shape[-1]),
                               y.reshape(-1))
        opt.zero_grad(set_to_none=True)
        loss.backward()
        torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
        opt.step()

        if (step + 1) % 50 == 0 or step == 0:
            print(f"step {step + 1:5d}/{args.steps}  loss {float(loss):.4f}  "
                  f"lr {lr:.2e}  {time.time() - t0:.1f}s", flush=True)
        if (step + 1) % args.eval_every == 0:
            vl = evaluate(model, val, args.batch, args.seq, args.eval_iters,
                          gen)
            print(f"  eval step {step + 1}: val loss {vl:.4f}", flush=True)
            if vl < best:
                best = vl
                export_v0(model, Path(args.out))
                print(f"  best so far, exported", flush=True)

    export_v0(model, Path(args.out))
    print(f"done in {time.time() - t0:.1f}s, best val {best:.4f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
