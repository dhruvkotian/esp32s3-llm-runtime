#!/usr/bin/env python3
"""Write a tiny but structurally valid .m8 container for parser tests.

This is not a usable model: every weight is zero and the tokenizer blob is
arbitrary bytes. It exists so the manifest and inspect paths can be tested
without the stories260K weights, which are not redistributed from this
repository. The header, tensor table, byte totals and payload hash are all
real, so model_probe_file() accepts it.

    host/make_test_model.py /tmp/model.m8
"""

import hashlib
import pathlib
import struct
import sys
import zlib

DIM = 8
HIDDEN = 16
LAYERS = 1
HEADS = 2
KV_HEADS = 1
VOCAB = 16
SEQ = 8
CTX = 8

HEADER_BYTES = 4096
TOKENIZER_BYTES = 64
Q8, F32 = 1, 2


def align(n, a):
    return (n + a - 1) // a * a


def tensors():
    kv = DIM * KV_HEADS // HEADS
    # id, kind, rows, cols
    spec = [
        (1, Q8, VOCAB, DIM),
        (2, Q8, LAYERS * DIM, DIM),
        (3, Q8, LAYERS * kv, DIM),
        (4, Q8, LAYERS * kv, DIM),
        (5, Q8, LAYERS * DIM, DIM),
        (6, Q8, LAYERS * HIDDEN, DIM),
        (7, Q8, LAYERS * DIM, HIDDEN),
        (8, Q8, LAYERS * HIDDEN, DIM),
        (9, F32, LAYERS, DIM),
        (10, F32, LAYERS, DIM),
        (11, F32, 1, DIM),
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
    payload_len = tok_off + TOKENIZER_BYTES
    payload = bytearray(payload_len)
    payload[tok_off:tok_off + TOKENIZER_BYTES] = b"TOK0" + bytes(TOKENIZER_BYTES - 4)

    h = bytearray(HEADER_BYTES)
    h[0:4] = b"M8B1"
    struct.pack_into("<HH", h, 4, 1, HEADER_BYTES)
    struct.pack_into("<II", h, 8, HEADER_BYTES + payload_len, payload_len)
    struct.pack_into("<I", h, 16, 1)  # tokenizer embedded
    h[24:56] = hashlib.sha256(payload).digest()
    struct.pack_into("<HHHHHHHH", h, 56, DIM, HIDDEN, LAYERS, HEADS,
                     KV_HEADS, VOCAB, SEQ, CTX)
    h[72] = 8
    h[73] = 16
    struct.pack_into("<H", h, 74, len(entries))
    struct.pack_into("<III", h, 76, q_bytes, scale_bytes, norm_bytes)
    struct.pack_into("<II", h, 88, tok_off, TOKENIZER_BYTES)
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
    struct.pack_into("<HHH", h, 56, DIM, HIDDEN, LAYERS)
    struct.pack_into("<H", h, 62, 2)  # experts
    h[64] = 16
    struct.pack_into("<I", h, 68, 0)
    h[136:168] = b"test-moe".ljust(32, b"\0")
    h[168:200] = b"test-build".ljust(32, b"\0")
    struct.pack_into("<I", h, 20, zlib.crc32(h) & 0xFFFFFFFF)
    return bytes(h) + bytes(payload_len)


def main():
    out = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "test.m8")
    out.write_bytes(build())
    print(out)
    if len(sys.argv) > 2:
        moe = pathlib.Path(sys.argv[2])
        moe.write_bytes(build_moe())
        print(moe)


if __name__ == "__main__":
    main()
