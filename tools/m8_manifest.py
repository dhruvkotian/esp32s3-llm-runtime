#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate or check a model manifest from an existing .m8 / MOE1 pair.

The manifest is the compatibility contract described in docs/MANIFEST.md.
Everything in it that can be derived from the container is derived here, so a
hand-edited manifest cannot drift from the bytes it describes.

    tools/m8_manifest.py --model models/default.m8 --moe models/moe.bin \\
        --id stories260k-q8 --name "stories260K q8" \\
        --license-weights "see model/LICENSE" \\
        --license-tokenizer "see model/LICENSE"

    # Re-derive and compare with the manifest on disk; exit 1 on drift.
    tools/m8_manifest.py --model models/default.m8 --check
"""

import argparse
import hashlib
import json
import pathlib
import re
import struct
import sys
import zlib

M8_MAGIC = b"M8B1"
M8_HEADER_BYTES = 4096
M8_VERSION = 1
M8_MAX_TENSORS = 16

MOE_MAGIC = b"MOE1"
MOE_HEADER_BYTES = 4096
MOE_VERSION = 1


class FormatError(Exception):
    pass


def u16(b, off):
    return struct.unpack_from("<H", b, off)[0]


def u32(b, off):
    return struct.unpack_from("<I", b, off)[0]


def cstr(b, off, n):
    raw = b[off:off + n]
    return raw.split(b"\0", 1)[0].decode("ascii", "replace")


def header_crc(header):
    # The CRC field itself is treated as zero. rt_crc32(0, ...) is the
    # standard reflected CRC-32, i.e. zlib.crc32.
    zeroed = header[:20] + b"\0\0\0\0" + header[24:]
    return zlib.crc32(zeroed) & 0xFFFFFFFF


def parse_m8(path, do_hash=True):
    blob = path.read_bytes()
    if len(blob) < M8_HEADER_BYTES:
        raise FormatError(f"{path}: shorter than a header")
    h = blob[:M8_HEADER_BYTES]
    if h[:4] != M8_MAGIC:
        raise FormatError(f"{path}: bad magic {h[:4]!r}")
    if u16(h, 4) != M8_VERSION or u16(h, 6) != M8_HEADER_BYTES:
        raise FormatError(f"{path}: unsupported version/header")
    if u32(h, 8) != len(blob):
        raise FormatError(f"{path}: header size {u32(h, 8)} != {len(blob)}")
    if u32(h, 20) != header_crc(h):
        raise FormatError(f"{path}: header CRC mismatch")

    m = {
        "version": u16(h, 4),
        "file_bytes": len(blob),
        "payload_bytes": u32(h, 12),
        "payload_sha256": h[24:56].hex(),
        "dim": u16(h, 56),
        "hidden": u16(h, 58),
        "layers": u16(h, 60),
        "heads": u16(h, 62),
        "kv_heads": u16(h, 64),
        "vocab": u16(h, 66),
        "seq": u16(h, 68),
        "ctx": u16(h, 70),
        "quant_bits": h[72],
        "row_align": h[73],
        "tensor_count": u16(h, 74),
        "q_bytes": u32(h, 76),
        "scale_bytes": u32(h, 80),
        "norm_bytes": u32(h, 84),
        "tok_off": u32(h, 88),
        "tok_bytes": u32(h, 92),
        "sanity_len": h[96],
        "sanity_topk": h[97],
        "sanity_crc": u32(h, 100),
        "name": cstr(h, 140, 32),
        "build_id": cstr(h, 172, 32),
    }
    if m["quant_bits"] != 8:
        raise FormatError(f"{path}: only int8 is supported")
    payload = blob[M8_HEADER_BYTES:]
    tok = payload[m["tok_off"]:m["tok_off"] + m["tok_bytes"]]
    m["tokenizer_crc"] = zlib.crc32(tok) & 0xFFFFFFFF
    m["weights_bytes"] = m["q_bytes"] + m["scale_bytes"] + m["norm_bytes"]
    kv_dim = m["dim"] * m["kv_heads"] // m["heads"]
    m["kv_bytes"] = (
        2 * m["layers"] * m["ctx"] * kv_dim
        + 2 * m["layers"] * m["ctx"] * m["kv_heads"] * 4
    )
    m["sha256"] = hashlib.sha256(blob).hexdigest() if do_hash else None
    return m


def parse_moe(path, do_hash=True):
    blob = path.read_bytes()
    if len(blob) < MOE_HEADER_BYTES:
        raise FormatError(f"{path}: shorter than a header")
    h = blob[:MOE_HEADER_BYTES]
    if h[:4] != MOE_MAGIC:
        raise FormatError(f"{path}: bad magic {h[:4]!r}")
    if u16(h, 4) not in (1, 2, 3) or u16(h, 6) != MOE_HEADER_BYTES:
        raise FormatError(f"{path}: unsupported version/header")
    if u32(h, 8) != len(blob):
        raise FormatError(f"{path}: header size {u32(h, 8)} != {len(blob)}")
    if u32(h, 20) != header_crc(h):
        raise FormatError(f"{path}: header CRC mismatch")
    version = u16(h, 4)
    layers = u16(h, 60)
    if version >= 3:
        experts = u16(h, 62)
        expert_off = u32(h, 84)
        expert_bytes = u32(h, 80)
        payload = blob[MOE_HEADER_BYTES:]
        for e in range(experts):
            base = expert_off + e * expert_bytes
            block = payload[base:base + expert_bytes]
            if len(block) != expert_bytes:
                raise FormatError(f"{path}: expert {e} outside the payload")
            want = u32(h, 260 + e * 4)
            if zlib.crc32(block) & 0xFFFFFFFF != want:
                raise FormatError(f"{path}: expert {e} CRC mismatch")
    if version >= 2:
        layer_mask = u32(h, 256)
        if layer_mask >> layers:
            raise FormatError(f"{path}: layer_mask 0x{layer_mask:08x} has "
                              f"bits above layer {layers - 1}")
    else:
        layer_mask = (1 << layers) - 1
    return {
        "version": version,
        "file_bytes": len(blob),
        "dim": u16(h, 56),
        "hidden": u16(h, 58),
        "layers": layers,
        "experts": u16(h, 62),
        "layer_mask": layer_mask,
        "name": cstr(h, 136, 32),
        "build": cstr(h, 168, 32),
        "sha256": hashlib.sha256(blob).hexdigest() if do_hash else None,
    }


def slug(text):
    s = re.sub(r"[^a-z0-9._-]+", "-", text.lower()).strip("-")
    return s or "model"


def build_manifest(args):
    model_path = pathlib.Path(args.model)
    m8 = parse_m8(model_path)
    moe = parse_moe(pathlib.Path(args.moe)) if args.moe else None

    if moe:
        for key in ("dim", "layers"):
            if moe[key] != m8[key]:
                raise FormatError(
                    f"sidecar {key}={moe[key]} does not match model {key}={m8[key]}"
                )

    model_id = args.id or slug(m8["name"] or model_path.stem)
    name = args.name or m8["name"] or model_id

    features = ["top1"]
    if moe:
        features.append("moe")
        if moe["experts"] >= 2:
            features.append("top2")
    if args.features:
        features = [f for f in args.features.split(",") if f]

    manifest = {
        "manifest_version": 1,
        "id": model_id,
        "name": name,
        "container": {
            "format": "m8",
            "version": m8["version"],
            "bytes": m8["file_bytes"],
            "sha256": m8["sha256"],
        },
        "config": {
            "dim": m8["dim"],
            "hidden": m8["hidden"],
            "layers": m8["layers"],
            "heads": m8["heads"],
            "kv_heads": m8["kv_heads"],
            "vocab": m8["vocab"],
            "seq": m8["seq"],
            "ctx": m8["ctx"],
            "weights": "int8",
            "kv": "int8",
        },
        "tokenizer": {
            "source": "embedded",
            "crc32": f"0x{m8['tokenizer_crc']:08x}",
        },
        "memory": {
            "weights_bytes": m8["weights_bytes"],
            "kv_bytes": m8["kv_bytes"],
        },
        "features": features,
        "integrity": {"algorithm": "sha256", "signature": "none"},
        "licenses": {
            "runtime": args.license_runtime,
            "weights": args.license_weights,
            "tokenizer": args.license_tokenizer,
        },
    }
    if args.runtime_min:
        manifest["runtime_min"] = args.runtime_min
    if moe:
        manifest["moe"] = {
            "format": "moe1",
            "version": moe["version"],
            "file": pathlib.Path(args.moe).name,
            "bytes": moe["file_bytes"],
            "sha256": moe["sha256"],
            "experts": moe["experts"],
            "top_k": [1, moe["experts"]],
        }
    return manifest


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--model", required=True, help="path to the .m8 container")
    ap.add_argument("--moe", help="path to the MOE1 sidecar, if any")
    ap.add_argument("--id", help="manifest id (default: slug of the model name)")
    ap.add_argument("--name", help="human-readable name")
    ap.add_argument("--runtime-min", default="0.1.0",
                    help="oldest runtime API version that can load this model")
    ap.add_argument("--license-runtime", default="GPL-3.0-only")
    ap.add_argument("--license-weights",
                    help="licence of the weights, recorded per model")
    ap.add_argument("--license-tokenizer",
                    help="licence of the tokenizer assets")
    ap.add_argument("--features", help="override the derived feature list")
    ap.add_argument("--out", help="output path (default: <model>.manifest.json)")
    ap.add_argument("--check", action="store_true",
                    help="compare with the manifest on disk instead of writing")
    args = ap.parse_args()
    if not args.check and (not args.license_weights or
                           not args.license_tokenizer):
        ap.error("--license-weights and --license-tokenizer are required "
                 "unless --check")

    try:
        manifest = build_manifest(args)
    except FormatError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    out = pathlib.Path(args.out) if args.out else \
        pathlib.Path(args.model).with_suffix(".manifest.json")

    if args.check:
        if not out.exists():
            print(f"error: {out} does not exist", file=sys.stderr)
            return 1
        on_disk = json.loads(out.read_text())
        # Only derived facts must match. id, name, runtime_min and the licence
        # strings are editorial and are allowed to differ from the defaults.
        derived_keys = ("container", "config", "tokenizer", "memory",
                        "features", "moe")
        drift = [k for k in derived_keys
                 if on_disk.get(k) != manifest.get(k)]
        if drift:
            print(f"error: {out} does not match the container", file=sys.stderr)
            for key in drift:
                print(f"  {key}: disk={on_disk.get(key)!r} "
                      f"derived={manifest.get(key)!r}", file=sys.stderr)
            return 1
        print(f"{out}: matches {args.model}")
        return 0

    out.write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
