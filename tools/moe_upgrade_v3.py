#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Upgrade a version 1 or 2 MOE1 sidecar to version 3.

Version 3 adds a per-expert CRC-32 table at header offset 260. The payload is
copied byte for byte, so the experts, router and payload SHA-256 are unchanged.
The version field, the layer mask (version 1 only) and the header CRC are
rewritten.

    tools/moe_upgrade_v3.py models/moe.bin models/moe_v3.bin

The output is the form a STREAMED bind requires. Version 1 and 2 sidecars stay
resident-only, so this is the supported way to measure the streamed source on an
existing model without regenerating the experts.
"""

import argparse
import pathlib
import struct
import sys
import zlib

MOE_MAGIC = b"MOE1"
MOE_HEADER_BYTES = 4096
MOE_OFF_LAYER_MASK = 256
MOE_OFF_EXPERT_CRC = 260


class FormatError(Exception):
    pass


def u16(b, off):
    return struct.unpack_from("<H", b, off)[0]


def u32(b, off):
    return struct.unpack_from("<I", b, off)[0]


def header_crc(header):
    zeroed = header[:20] + b"\0\0\0\0" + header[24:]
    return zlib.crc32(zeroed) & 0xFFFFFFFF


def upgrade(src: pathlib.Path, dst: pathlib.Path) -> None:
    blob = bytearray(src.read_bytes())
    if len(blob) < MOE_HEADER_BYTES:
        raise FormatError(f"{src}: shorter than a header")
    header = blob[:MOE_HEADER_BYTES]
    if header[:4] != MOE_MAGIC:
        raise FormatError(f"{src}: bad magic {header[:4]!r}")
    version = u16(header, 4)
    if version not in (1, 2):
        raise FormatError(f"{src}: version {version} needs no upgrade")
    if u16(header, 6) != MOE_HEADER_BYTES:
        raise FormatError(f"{src}: unsupported header size")
    if u32(header, 8) != len(blob):
        raise FormatError(f"{src}: header size {u32(header, 8)} != {len(blob)}")
    if u32(header, 20) != header_crc(header):
        raise FormatError(f"{src}: header CRC mismatch")

    layers = u16(header, 60)
    experts = u16(header, 62)
    expert_off = u32(header, 84)
    expert_bytes = u32(header, 80)
    if experts == 0 or experts > 8:
        raise FormatError(f"{src}: expert count {experts} outside 1..8")
    if expert_bytes == 0:
        raise FormatError(f"{src}: zero expert block")
    payload = blob[MOE_HEADER_BYTES:]
    if expert_off + experts * expert_bytes > len(payload):
        raise FormatError(f"{src}: expert table outside the payload")
    if MOE_OFF_EXPERT_CRC + experts * 4 > MOE_HEADER_BYTES:
        raise FormatError(f"{src}: CRC table does not fit the header")

    if version == 1:
        # Version 1 means every layer uses MoE. Make that explicit, because
        # version 3 reads the mask.
        struct.pack_into("<I", blob, MOE_OFF_LAYER_MASK, (1 << layers) - 1)

    struct.pack_into("<H", blob, 4, 3)
    for e in range(experts):
        base = expert_off + e * expert_bytes
        crc = zlib.crc32(payload[base:base + expert_bytes]) & 0xFFFFFFFF
        struct.pack_into("<I", blob, MOE_OFF_EXPERT_CRC + e * 4, crc)

    # The header CRC is computed last, over the updated version, mask and table.
    struct.pack_into("<I", blob, 20, 0)
    struct.pack_into("<I", blob, 20, header_crc(blob[:MOE_HEADER_BYTES]))

    dst.write_bytes(blob)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("src", type=pathlib.Path)
    ap.add_argument("dst", type=pathlib.Path)
    args = ap.parse_args()
    try:
        upgrade(args.src, args.dst)
    except (OSError, FormatError) as exc:
        print(exc, file=sys.stderr)
        return 1
    print(f"wrote {args.dst} ({args.dst.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
