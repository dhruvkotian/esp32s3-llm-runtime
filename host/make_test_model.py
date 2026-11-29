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


def build():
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


def build_moe():
    h = bytearray(HEADER_BYTES)
    payload_len = 16
    h[0:4] = b"MOE1"
    struct.pack_into("<HH", h, 4, 1, HEADER_BYTES)
    struct.pack_into("<II", h, 8, HEADER_BYTES + payload_len, payload_len)
    struct.pack_into("<I", h, 16, 0)
    h[24:56] = hashlib.sha256(bytes(payload_len)).digest()
    struct.pack_into("<HHH", h, 56, CFG["dim"], CFG["hidden"], CFG["layers"])
    struct.pack_into("<H", h, 62, 2)  # experts
    h[64] = 16
    struct.pack_into("<I", h, 68, 0)
    h[136:168] = b"test-moe".ljust(32, b"\0")
    h[168:200] = b"test-build".ljust(32, b"\0")
    struct.pack_into("<I", h, 20, zlib.crc32(h) & 0xFFFFFFFF)
    return bytes(h) + bytes(payload_len)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out", nargs="?", default="test.m8")
    ap.add_argument("moe", nargs="?",
                    help="also write a matching synthetic MOE1 sidecar")
    for key, value in DEFAULTS.items():
        ap.add_argument("--" + key.replace("_", "-"), type=int, default=value,
                        dest=key)
    args = ap.parse_args()
    for key in DEFAULTS:
        CFG[key] = getattr(args, key)

    out = pathlib.Path(args.out)
    out.write_bytes(build())
    print(out)
    if args.moe:
        moe = pathlib.Path(args.moe)
        moe.write_bytes(build_moe())
        print(moe)


if __name__ == "__main__":
    main()
