#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare a geometry probe logits dump with the independent fp32 reference.

The probe writes the int8 runtime's logits for every prompt position. This
script dequantises the same .m8 container and runs tools/ref_check.py's plain
float32 numpy forward pass. It reports the established agreement criteria:
top-1 equality and the runtime token inside the reference top-3. Absolute and
relative logit differences are reported for evidence, not used as a pass
threshold.

    tools/geometry_check.py --model build/geometry/hs8-kv2.m8 \
        --dump build/geometry/hs8-kv2.logits --prompt 7,8,31,...

The prompt must be the same token id sequence the probe ran.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path
from types import SimpleNamespace

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pack_m8  # noqa: E402
import ref_check  # noqa: E402

DUMP_MAGIC = 0x31444741


def load_m8(path: Path) -> SimpleNamespace:
    blob = path.read_bytes()
    hdr = pack_m8.parse_header(blob)
    payload = blob[pack_m8.HEADER_BYTES:]
    dim, hidden, layers, heads, kv_heads, vocab, seq = struct.unpack_from(
        "<7H", blob, pack_m8.OFF_DIM)
    kv_dim = dim * kv_heads // heads
    head_size = dim // heads
    if dim % heads or heads % kv_heads:
        raise ValueError("invalid head geometry")

    tensors: dict[int, np.ndarray] = {}
    for t in hdr["tensors"]:
        if t["flags"] & pack_m8.F_Q8:
            q = np.frombuffer(payload, dtype=np.uint8,
                              count=t["data_bytes"],
                              offset=t["data_offset"]).view(np.int8)
            q = q.reshape(t["rows"], t["stride"])[:, :t["cols"]]
            scale = np.frombuffer(payload, dtype="<f4", count=t["rows"],
                                  offset=t["scale_offset"])
            a = q.astype(np.float32) * scale[:, None]
        else:
            a = np.frombuffer(payload, dtype="<f4",
                              count=t["rows"] * t["cols"],
                              offset=t["data_offset"]).reshape(t["rows"],
                                                               t["cols"])
        tensors[t["tid"]] = a.astype(np.float32)

    return SimpleNamespace(
        dim=dim, hidden=hidden, layers=layers, heads=heads,
        kv_heads=kv_heads, vocab=vocab, seq=seq, kv_dim=kv_dim,
        head_size=head_size,
        tok=tensors[pack_m8.TID_TOK_EMB].reshape(vocab, dim),
        rms_att=tensors[pack_m8.TID_RMS_ATT].reshape(layers, dim),
        wq=tensors[pack_m8.TID_WQ].reshape(layers, dim, dim),
        wk=tensors[pack_m8.TID_WK].reshape(layers, kv_dim, dim),
        wv=tensors[pack_m8.TID_WV].reshape(layers, kv_dim, dim),
        wo=tensors[pack_m8.TID_WO].reshape(layers, dim, dim),
        rms_ffn=tensors[pack_m8.TID_RMS_FFN].reshape(layers, dim),
        w1=tensors[pack_m8.TID_W1].reshape(layers, hidden, dim),
        w2=tensors[pack_m8.TID_W2].reshape(layers, dim, hidden),
        w3=tensors[pack_m8.TID_W3].reshape(layers, hidden, dim),
        rms_final=tensors[pack_m8.TID_RMS_FINAL].reshape(dim),
    )


def load_dump(path: Path) -> tuple[int, np.ndarray]:
    raw = path.read_bytes()
    if len(raw) < 12:
        raise ValueError("dump shorter than its header")
    magic, vocab, n = struct.unpack_from("<iii", raw, 0)
    if magic != DUMP_MAGIC:
        raise ValueError("bad dump magic")
    want = 12 + vocab * n * 4
    if len(raw) != want:
        raise ValueError(f"dump is {len(raw)} bytes, expected {want}")
    logits = np.frombuffer(raw, dtype="<f4", count=vocab * n,
                           offset=12).reshape(n, vocab)
    return vocab, logits.astype(np.float64)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", required=True)
    ap.add_argument("--dump", required=True)
    ap.add_argument("--prompt", required=True,
                    help="comma-separated token ids the probe ran")
    ap.add_argument("--target", type=int, default=None,
                    help="token the fixture is built to predict at every position")
    args = ap.parse_args()

    prompt = [int(v) for v in args.prompt.split(",") if v]
    cp = load_m8(Path(args.model))
    vocab, got = load_dump(Path(args.dump))
    if vocab != cp.vocab:
        print(f"FAIL  dump vocab {vocab} != model vocab {cp.vocab}")
        return 1
    if got.shape[0] != len(prompt):
        print(f"FAIL  dump has {got.shape[0]} positions, prompt has "
              f"{len(prompt)}")
        return 1

    ref = ref_check.Reference(cp)
    top1 = 0
    top3 = 0
    first_top1 = None
    first_top3 = None
    maxabs = 0.0
    rms = 0.0
    min_corr = 1.0
    min_margin = float("inf")
    ref_target = 0
    for pos, token in enumerate(prompt):
        want = ref.forward(token, pos).astype(np.float64)
        have = got[pos]
        order = np.argsort(-want)
        if args.target is not None and order[0] == args.target:
            ref_target += 1
        rank = int(np.where(order == int(np.argmax(have)))[0][0])
        if order[0] == np.argmax(have):
            top1 += 1
        elif first_top1 is None:
            first_top1 = (pos, int(order[0]), int(np.argmax(have)))
        if rank < 3:
            top3 += 1
        elif first_top3 is None:
            first_top3 = (pos, int(np.argmax(have)))
        diff = have - want
        maxabs = max(maxabs, float(np.abs(diff).max()))
        rms = max(rms, float(np.sqrt(np.mean(diff * diff))))
        corr = float(np.corrcoef(have, want)[0, 1])
        min_corr = min(min_corr, corr)
        min_margin = min(min_margin, float(want[order[0]] - want[order[1]]))

    print(f"reference hs={cp.head_size} kv={cp.kv_heads} "
          f"positions={len(prompt)} top1={top1}/{len(prompt)} "
          f"top3={top3}/{len(prompt)} maxabs={maxabs:.4f} "
          f"rms={rms:.4f} mincorr={min_corr:.6f} "
          f"minmargin={min_margin:.4f}")
    if args.target is not None:
        print(f"      reference target {args.target}: {ref_target}/"
              f"{len(prompt)} positions")
    if first_top1 is not None:
        print(f"      first top-1 difference at position {first_top1[0]}: "
              f"ref {first_top1[1]} runtime {first_top1[2]}")
    if first_top3 is not None:
        print(f"      runtime token outside the reference top-3 at "
              f"position {first_top3[0]}: {first_top3[1]}")
    target_ok = args.target is None or ref_target == len(prompt)
    return 0 if top1 == len(prompt) and top3 == len(prompt) and target_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
