#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Write a tiny but structurally valid .m8 container for parser tests.

This is not a useful model: every weight is zero. The tokenizer is a minimal
but real 259-token byte-fallback vocabulary, so the container can also be
loaded and committed by the atomicity test, not only inspected. It exists so
the manifest, inspect, load and envelope paths can be tested without the
stories260K weights, which are not redistributed from this repository. The
header, tensor table, byte totals and payload hash are all real, so
model_probe_file() accepts it.

Shape overrides let the envelope test build a container that is structurally
valid but outside the runtime's supported shape. The defaults reproduce the
committed fuzz seed byte for byte.

    host/make_test_model.py /tmp/model.m8
    host/make_test_model.py /tmp/too-deep.m8 --layers 33
"""

import argparse
import hashlib
import pathlib
import struct
import sys
import zlib

HEADER_BYTES = 4096
Q8, F32 = 1, 2

# The tokenizer always carries the 259 mandatory tokens, so `vocab` is fixed.
# Everything else can be overridden for a test container.
DEFAULTS = {
    "dim": 8,
    "hidden": 16,
    "layers": 1,
    "heads": 2,
    "kv_heads": 1,
    "seq": 64,
    "ctx": 64,
}
VOCAB = 3 + 256
CFG = dict(DEFAULTS)


def align(n, a):
    return (n + a - 1) // a * a


def tokenizer_blob():
    """A 259-token vocabulary: <unk>, <s>, </s>, then the 256 byte tokens."""
    entries = [b"<unk>", b"<s>", b"</s>"]
    entries += [("<0x%02X>" % i).encode() for i in range(256)]
    out = bytearray(struct.pack("<i", 6))
    for text in entries:
        out += struct.pack("<fi", 0.0, len(text))
        out += text
    return bytes(out)


def tensors():
    dim = CFG["dim"]
    hidden = CFG["hidden"]
    layers = CFG["layers"]
    kv = dim * CFG["kv_heads"] // CFG["heads"]
    # id, kind, rows, cols
    spec = [
        (1, Q8, VOCAB, dim),
        (2, Q8, layers * dim, dim),
        (3, Q8, layers * kv, dim),
        (4, Q8, layers * kv, dim),
        (5, Q8, layers * dim, dim),
        (6, Q8, layers * hidden, dim),
        (7, Q8, layers * dim, hidden),
        (8, Q8, layers * hidden, dim),
        (9, F32, layers, dim),
        (10, F32, layers, dim),
        (11, F32, 1, dim),
    ]
    return spec


def build(pattern=0):
    off = 0
    q_bytes = scale_bytes = norm_bytes = 0
    entries = []
    for tid, kind, rows, cols in tensors():
        if kind == Q8:
            stride = align(cols, 16)
            data_bytes = rows * stride
            off = align(off, 16)
            data_off = off
            off += data_bytes
            off = align(off, 4)
            scale_off = off
            scale_bytes_t = rows * 4
            off += scale_bytes_t
            q_bytes += data_bytes
            scale_bytes += scale_bytes_t
            entries.append((tid, kind, rows, cols, stride, data_off,
                            data_bytes, scale_off, scale_bytes_t))
        else:
            data_bytes = rows * cols * 4
            off = align(off, 4)
            data_off = off
            off += data_bytes
            norm_bytes += data_bytes
            entries.append((tid, kind, rows, cols, cols, data_off,
                            data_bytes, 0xFFFFFFFF, 0))

    tok_off = align(off, 4)
    tok = tokenizer_blob()
    payload_len = tok_off + len(tok)
    payload = bytearray(payload_len)
    payload[tok_off:tok_off + len(tok)] = tok

    if pattern:
        # A nonzero seed writes finite backbone weights. The default all-zero
        # model is enough for parser tests but makes every expert contribution
        # vanish, so the streamed-cache equality test needs real numbers.
        for tid, kind, rows, cols, stride, doff, dbytes, soff, sbytes in entries:
            if kind == Q8:
                for i in range(dbytes):
                    payload[doff + i] = (pattern * 11 + tid * 17 + i * 7) & 0xFF
                for i in range(sbytes // 4):
                    struct.pack_into("<f", payload, soff + i * 4,
                                     0.01 * (1 + ((tid + pattern) % 3)))
            else:
                for i in range(dbytes // 4):
                    struct.pack_into("<f", payload, doff + i * 4,
                                     1.0 + 0.01 * ((i + pattern) % 5))

    h = bytearray(HEADER_BYTES)
    h[0:4] = b"M8B1"
    struct.pack_into("<HH", h, 4, 1, HEADER_BYTES)
    struct.pack_into("<II", h, 8, HEADER_BYTES + payload_len, payload_len)
    struct.pack_into("<I", h, 16, 1)  # tokenizer embedded
    h[24:56] = hashlib.sha256(payload).digest()
    struct.pack_into("<HHHHHHHH", h, 56, CFG["dim"], CFG["hidden"],
                     CFG["layers"], CFG["heads"], CFG["kv_heads"], VOCAB,
                     CFG["seq"], CFG["ctx"])
    h[72] = 8
    h[73] = 16
    struct.pack_into("<H", h, 74, len(entries))
    struct.pack_into("<III", h, 76, q_bytes, scale_bytes, norm_bytes)
    struct.pack_into("<II", h, 88, tok_off, len(tok))
    h[96] = 0
    h[97] = 0
    struct.pack_into("<I", h, 100, 0)
    h[140:172] = b"test-model".ljust(32, b"\0")
    h[172:204] = b"test-build".ljust(32, b"\0")

    for i, e in enumerate(entries):
        base = 256 + i * 36
        tid, kind, rows, cols, stride, doff, dbytes, soff, sbytes = e
        struct.pack_into("<HH", h, base, tid, kind)
        struct.pack_into("<IIIIII", h, base + 4, rows, cols, stride,
                         doff, dbytes, soff)
        struct.pack_into("<I", h, base + 28, sbytes)
        h[base + 32] = 2  # tier: any (advisory)

    crc = zlib.crc32(h) & 0xFFFFFFFF
    struct.pack_into("<I", h, 20, crc)
    return bytes(h) + bytes(payload)


def build_moe(version=1, experts=2, layer_mask=None, pattern=0):
    """A structurally valid sidecar with zero router and zero expert weights.

    Zero weights keep the fixture small and make the router a pure tie: every
    expert scores 0, so the deterministic order is expert id ascending. That is
    exactly what the host routing test wants to observe.

    `pattern` is a nonzero seed that writes finite, expert-dependent weights
    and router logits. A resident and a streamed read of the same file must
    then produce bit-identical logits, and a block swapped by the cache would
    not. Different seeds give different weights at the same geometry.

    Version 3 adds a per-expert CRC-32 table at offset 260. The header CRC at
    offset 20 is computed last and covers the table.
    """
    dim = CFG["dim"]
    hidden = CFG["hidden"]
    layers = CFG["layers"]
    if version not in (1, 2, 3):
        raise ValueError("moe version must be 1, 2 or 3")
    if not 1 <= experts <= 8:
        raise ValueError("experts must be 1..8")
    if layer_mask is None:
        layer_mask = (1 << layers) - 1
    if layer_mask >> layers:
        raise ValueError("layer_mask has bits above the layer count")

    s1 = align(dim, 16)
    s2 = align(hidden, 16)
    w1q_bytes = layers * hidden * s1
    w1s_bytes = layers * hidden * 4
    w2q_bytes = layers * dim * s2
    w2s_bytes = layers * dim * 4
    w3q_bytes = w1q_bytes
    w3s_bytes = w1s_bytes

    w1q_off = 0
    w1s_off = align(w1q_off + w1q_bytes, 4)
    w2q_off = align(w1s_off + w1s_bytes, 16)
    w2s_off = align(w2q_off + w2q_bytes, 4)
    w3q_off = align(w2s_off + w2s_bytes, 16)
    w3s_off = align(w3q_off + w3q_bytes, 4)
    expert_bytes = align(w3s_off + w3s_bytes, 16)

    router_off = 0
    router_bytes = layers * experts * dim * 4
    expert_off = align(router_off + router_bytes, 16)
    payload_len = expert_off + experts * expert_bytes
    payload = bytearray(payload_len)  # zero router and zero expert weights

    if pattern:
        # Router: a small finite score per (layer, expert, dim). It makes the
        # learned top-k selection differ by layer without a trained model.
        for l in range(layers):
            for e in range(experts):
                base = l * experts * dim * 4 + e * dim * 4
                for d in range(dim):
                    v = ((l * 7 + e * 3 + d + pattern * 5) % 11 - 5) * 0.125
                    struct.pack_into("<f", payload, base + d * 4, v)
        # Experts: deterministic int8 weights and finite scales per expert.
        for e in range(experts):
            base = expert_off + e * expert_bytes
            for off, n in ((w1q_off, w1q_bytes), (w2q_off, w2q_bytes),
                           (w3q_off, w3q_bytes)):
                for i in range(n):
                    payload[base + off + i] = \
                        (e * 31 + i * 7 + pattern * 13) & 0xFF
            for off, n in ((w1s_off, w1s_bytes), (w2s_off, w2s_bytes),
                           (w3s_off, w3s_bytes)):
                for i in range(n // 4):
                    struct.pack_into("<f", payload, base + off + i * 4,
                                     0.01 * (1 + ((e + pattern) % 3)))

    h = bytearray(HEADER_BYTES)
    h[0:4] = b"MOE1"
    struct.pack_into("<HH", h, 4, version, HEADER_BYTES)
    struct.pack_into("<II", h, 8, HEADER_BYTES + payload_len, payload_len)
    struct.pack_into("<I", h, 16, 1)  # router is float32
    h[24:56] = hashlib.sha256(bytes(payload)).digest()
    struct.pack_into("<HHHH", h, 56, dim, hidden, layers, experts)
    h[64] = 16
    struct.pack_into("<I", h, 68, 0)
    struct.pack_into("<II", h, 72, router_off, router_bytes)
    struct.pack_into("<II", h, 80, expert_bytes, expert_off)
    struct.pack_into("<II", h, 88, w1q_off, w1q_bytes)
    struct.pack_into("<II", h, 96, w1s_off, w1s_bytes)
    struct.pack_into("<II", h, 104, w2q_off, w2q_bytes)
    struct.pack_into("<II", h, 112, w2s_off, w2s_bytes)
    struct.pack_into("<II", h, 120, w3q_off, w3q_bytes)
    struct.pack_into("<II", h, 128, w3s_off, w3s_bytes)
    if version >= 2:
        struct.pack_into("<I", h, 256, layer_mask)
    if version >= 3:
        for e in range(experts):
            base = expert_off + e * expert_bytes
            crc = zlib.crc32(payload[base:base + expert_bytes]) & 0xFFFFFFFF
            struct.pack_into("<I", h, 260 + e * 4, crc)
    h[136:168] = b"test-moe".ljust(32, b"\0")
    h[168:200] = b"test-build".ljust(32, b"\0")
    struct.pack_into("<I", h, 20, zlib.crc32(h) & 0xFFFFFFFF)
    return bytes(h) + bytes(payload)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out", nargs="?", default="test.m8")
    ap.add_argument("moe", nargs="?",
                    help="also write a matching synthetic MOE1 sidecar")
    ap.add_argument("--moe-version", type=int, default=1, choices=(1, 2, 3),
                    help="sidecar version (2 adds the mask, 3 adds CRCs)")
    ap.add_argument("--moe-experts", type=int, default=2,
                    help="expert count, 1..8")
    ap.add_argument("--moe-layer-mask", type=lambda v: int(v, 0),
                    help="version 2+ layer mask (default: every layer)")
    ap.add_argument("--moe-pattern", type=int, default=0,
                    help="nonzero seed: finite per-expert weights, not zeros")
    ap.add_argument("--pattern", type=int, default=0,
                    help="nonzero seed: finite backbone weights, not zeros")
    for key, value in DEFAULTS.items():
        ap.add_argument("--" + key.replace("_", "-"), type=int, default=value,
                        dest=key)
    args = ap.parse_args()
    for key in DEFAULTS:
        CFG[key] = getattr(args, key)

    out = pathlib.Path(args.out)
    out.write_bytes(build(args.pattern))
    print(out)
    if args.moe:
        if args.moe_version == 1 and args.moe_layer_mask is not None:
            ap.error("--moe-layer-mask requires --moe-version 2 or 3")
        moe = pathlib.Path(args.moe)
        moe.write_bytes(build_moe(args.moe_version, args.moe_experts,
                                  args.moe_layer_mask, args.moe_pattern))
        print(moe)


if __name__ == "__main__":
    main()
