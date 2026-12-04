#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Pack and reconstruct real .m8 and MOE1 artifacts.

This is the M1b host adapter for the confidential model execution track. It
reads the actual container formats, maps every byte to a package region, and
uses the version 2 package format in ``docs/MODEL-PACKAGE-FORMAT.md``.

To make a matching `.m8` and `MOE1` pair without the research weights:

    host/make_test_model.py /tmp/model.m8 /tmp/model.moe \\
        --moe-version 3 --moe-experts 2 --moe-pattern 1
    tools/model_artifact.py pack --model /tmp/model.m8 --moe /tmp/model.moe \\
        --out build/pkg --test-keys
    tools/model_artifact.py verify --package build/pkg \\
        --publisher-pub build/pkg/publisher_pub.pem \\
        --device-key build/pkg/device_key.pem \\
        --model /tmp/model.m8 --moe /tmp/model.moe
    tools/model_artifact.py verify --package build/pkg \\
        --publisher-pub build/pkg/publisher_pub.pem \\
        --device-key build/pkg/device_key.pem --expert 0

The committed `models/synthetic48-q8.m8` is a real `.m8` artifact and can be
packed on its own with `--model models/synthetic48-q8.m8`.

The packer does not dequantise, requantise or reorder tensor data. The q8
bytes, fp32 scales, fp32 norms, strides, offsets, headers and alignment
padding are copied verbatim. The verifier reconstructs each source artifact
and compares it byte for byte with the input.

The tool needs the ``cryptography`` package, through ``tools/model_package.py``.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from dataclasses import dataclass

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import model_package as mp  # noqa: E402

M8_MAGIC = b"M8B1"
M8_HEADER_BYTES = 4096
M8_VERSION = 1
M8_MAX_TENSORS = 16
M8_TENSOR_ENTRY_BYTES = 36
M8_OFF_TENSORS = 256
M8_F_Q8 = 1
M8_F_F32 = 2
M8_NO_SCALE = 0xFFFFFFFF

MOE_MAGIC = b"MOE1"
MOE_HEADER_BYTES = 4096
MOE_VERSIONS = (1, 2, 3)

MOE_REGION_IDS = (1, 2, 3, 4, 5, 6)
MOE_REGION_FIELDS = {
    1: (88, 92, "int8", "w1q"),
    2: (96, 100, "fp32", "w1s"),
    3: (104, 108, "int8", "w2q"),
    4: (112, 116, "fp32", "w2s"),
    5: (120, 124, "int8", "w3q"),
    6: (128, 132, "fp32", "w3s"),
}


class FormatError(Exception):
    """A source artifact or package is malformed or inconsistent."""


def u16(blob: bytes, offset: int) -> int:
    return struct.unpack_from("<H", blob, offset)[0]


def u32(blob: bytes, offset: int) -> int:
    return struct.unpack_from("<I", blob, offset)[0]


def cstr(blob: bytes, offset: int, size: int) -> str:
    raw = blob[offset:offset + size]
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def align(n: int, a: int) -> int:
    return (n + a - 1) // a * a


def row_stride(cols: int, align_bytes: int = 16) -> int:
    return align(cols, align_bytes)


@dataclass
class Region:
    kind: int
    quant: int
    layer: int
    tensor_id: int
    expert_id: int
    artifact_id: int
    rows: int
    cols: int
    stride: int
    source_offset: int
    data: bytes

    def entry(self, tile_size: int) -> mp.Entry:
        if self.rows <= 0 or self.stride <= 0:
            raise FormatError("region geometry is not positive")
        if len(self.data) != self.rows * self.stride:
            raise FormatError(
                f"region {self.tensor_id}: {len(self.data)} bytes does not "
                f"match {self.rows} x {self.stride}")
        return mp.Entry(
            kind=self.kind,
            quant=self.quant,
            layer=self.layer,
            tensor_id=self.tensor_id,
            expert_id=self.expert_id,
            artifact_id=self.artifact_id,
            rows=self.rows,
            cols=self.cols,
            row_stride=self.stride,
            tile_count=mp.tile_count(self.rows, self.stride, tile_size),
            tile_bytes=tile_size,
            plaintext_bytes=len(self.data),
        )


def parse_m8(path: pathlib.Path) -> dict:
    blob = path.read_bytes()
    if len(blob) < M8_HEADER_BYTES:
        raise FormatError(f"{path}: shorter than the 4096-byte header")
    header = blob[:M8_HEADER_BYTES]
    if header[:4] != M8_MAGIC:
        raise FormatError(f"{path}: bad magic {header[:4]!r}")
    version, header_bytes = struct.unpack_from("<HH", header, 4)
    if version != M8_VERSION or header_bytes != M8_HEADER_BYTES:
        raise FormatError(f"{path}: unsupported version/header "
                          f"{version}/{header_bytes}")
    file_bytes, payload_bytes = struct.unpack_from("<II", header, 8)
    if file_bytes != len(blob) or file_bytes != M8_HEADER_BYTES + payload_bytes:
        raise FormatError(f"{path}: size mismatch")
    stored_crc = u32(header, 20)
    zeroed = bytearray(header)
    struct.pack_into("<I", zeroed, 20, 0)
    if crc32(bytes(zeroed)) != stored_crc:
        raise FormatError(f"{path}: header CRC mismatch")
    payload = blob[M8_HEADER_BYTES:]
    if hashlib.sha256(payload).digest() != header[24:56]:
        raise FormatError(f"{path}: payload SHA-256 mismatch")
    count = u16(header, 74)
    if count > M8_MAX_TENSORS:
        raise FormatError(f"{path}: {count} tensors exceeds the format cap")
    tensors = []
    for index in range(count):
        base = M8_OFF_TENSORS + index * M8_TENSOR_ENTRY_BYTES
        tid, flags, rows, cols, stride, doff, dbytes, soff = \
            struct.unpack_from("<HHIIIIII", header, base)
        sbytes = u32(header, base + 28)
        if flags & M8_F_Q8:
            if stride % 16 or stride < cols:
                raise FormatError(f"{path}: tensor {tid}: bad stride")
            if dbytes != rows * stride:
                raise FormatError(f"{path}: tensor {tid}: bad data bytes")
            if soff != M8_NO_SCALE and sbytes != rows * 4:
                raise FormatError(f"{path}: tensor {tid}: bad scale bytes")
            if doff % 16:
                raise FormatError(f"{path}: tensor {tid}: data not aligned")
            if soff != M8_NO_SCALE and soff % 4:
                raise FormatError(f"{path}: tensor {tid}: scales not aligned")
        elif flags & M8_F_F32:
            if dbytes != rows * cols * 4:
                raise FormatError(f"{path}: tensor {tid}: bad f32 bytes")
            if doff % 4:
                raise FormatError(f"{path}: tensor {tid}: f32 not aligned")
        else:
            raise FormatError(f"{path}: tensor {tid}: unknown flags")
        if doff + dbytes > payload_bytes:
            raise FormatError(f"{path}: tensor {tid}: data out of range")
        if soff != M8_NO_SCALE and soff + sbytes > payload_bytes:
            raise FormatError(f"{path}: tensor {tid}: scales out of range")
        tensors.append(dict(tid=tid, flags=flags, rows=rows, cols=cols,
                            stride=stride, data_offset=doff,
                            data_bytes=dbytes, scale_offset=soff,
                            scale_bytes=sbytes))
    tok_off = u32(header, 88)
    tok_bytes = u32(header, 92)
    if tok_off % 4 or tok_off + tok_bytes > payload_bytes:
        raise FormatError(f"{path}: tokenizer range is invalid")
    return dict(path=path, blob=blob, header=header, payload=payload,
                file_bytes=file_bytes, payload_bytes=payload_bytes,
                tensors=tensors, tok_off=tok_off, tok_bytes=tok_bytes,
                name=cstr(header, 140, 32),
                dim=u16(header, 56), hidden=u16(header, 58),
                layers=u16(header, 60))


def m8_regions(m8: dict) -> list[Region]:
    payload = m8["payload"]
    regions = [Region(mp.KIND_RAW, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_HEADER,
                      mp.NO_EXPERT, mp.ARTIFACT_M8, 1, M8_HEADER_BYTES,
                      M8_HEADER_BYTES, 0, m8["header"])]
    for tensor in m8["tensors"]:
        tid = tensor["tid"]
        if tensor["flags"] & M8_F_Q8:
            start = tensor["data_offset"]
            data = payload[start:start + tensor["data_bytes"]]
            regions.append(Region(
                mp.KIND_TENSOR, mp.QUANT_INT8, mp.NO_LAYER, tid,
                mp.NO_EXPERT, mp.ARTIFACT_M8, tensor["rows"],
                tensor["cols"], tensor["stride"],
                M8_HEADER_BYTES + start, data))
            soff = tensor["scale_offset"]
            if soff != M8_NO_SCALE:
                scales = payload[soff:soff + tensor["scale_bytes"]]
                regions.append(Region(
                    mp.KIND_TENSOR, mp.QUANT_FP32, mp.NO_LAYER, tid,
                    mp.NO_EXPERT, mp.ARTIFACT_M8, tensor["rows"], 1, 4,
                    M8_HEADER_BYTES + soff, scales))
        else:
            start = tensor["data_offset"]
            data = payload[start:start + tensor["data_bytes"]]
            regions.append(Region(
                mp.KIND_TENSOR, mp.QUANT_FP32, mp.NO_LAYER, tid,
                mp.NO_EXPERT, mp.ARTIFACT_M8, tensor["rows"],
                tensor["cols"], tensor["cols"] * 4,
                M8_HEADER_BYTES + start, data))
    if m8["tok_bytes"]:
        tok = payload[m8["tok_off"]:m8["tok_off"] + m8["tok_bytes"]]
        regions.append(Region(
            mp.KIND_RAW, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_TOKENIZER,
            mp.NO_EXPERT, mp.ARTIFACT_M8, 1, m8["tok_bytes"],
            m8["tok_bytes"], M8_HEADER_BYTES + m8["tok_off"], tok))
    return regions


def parse_moe(path: pathlib.Path) -> dict:
    blob = path.read_bytes()
    if len(blob) < MOE_HEADER_BYTES:
        raise FormatError(f"{path}: shorter than the 4096-byte header")
    header = blob[:MOE_HEADER_BYTES]
    if header[:4] != MOE_MAGIC:
        raise FormatError(f"{path}: bad magic {header[:4]!r}")
    version, header_bytes = struct.unpack_from("<HH", header, 4)
    if version not in MOE_VERSIONS or header_bytes != MOE_HEADER_BYTES:
        raise FormatError(f"{path}: unsupported version/header "
                          f"{version}/{header_bytes}")
    file_bytes, payload_bytes = struct.unpack_from("<II", header, 8)
    if file_bytes != len(blob) or file_bytes != MOE_HEADER_BYTES + payload_bytes:
        raise FormatError(f"{path}: size mismatch")
    stored_crc = u32(header, 20)
    zeroed = bytearray(header)
    struct.pack_into("<I", zeroed, 20, 0)
    if crc32(bytes(zeroed)) != stored_crc:
        raise FormatError(f"{path}: header CRC mismatch")
    payload = blob[MOE_HEADER_BYTES:]
    if hashlib.sha256(payload).digest() != header[24:56]:
        raise FormatError(f"{path}: payload SHA-256 mismatch")
    dim, hidden, layers, experts = struct.unpack_from("<HHHH", header, 56)
    if experts < 1 or experts > 8:
        raise FormatError(f"{path}: experts {experts} outside 1..8")
    router_off = u32(header, 72)
    router_bytes = u32(header, 76)
    expert_bytes = u32(header, 80)
    expert_off = u32(header, 84)
    if router_off + router_bytes > payload_bytes:
        raise FormatError(f"{path}: router out of range")
    if expert_off + experts * expert_bytes > payload_bytes:
        raise FormatError(f"{path}: expert blocks out of range")
    if router_bytes != layers * experts * dim * 4:
        raise FormatError(f"{path}: router size disagrees with geometry")
    if version >= 2:
        layer_mask = u32(header, 256)
        if layer_mask >> layers:
            raise FormatError(f"{path}: layer_mask has bits above layer "
                              f"{layers - 1}")
    else:
        layer_mask = (1 << layers) - 1
    if version >= 3:
        for expert in range(experts):
            base = expert_off + expert * expert_bytes
            block = payload[base:base + expert_bytes]
            if len(block) != expert_bytes:
                raise FormatError(f"{path}: expert {expert} is truncated")
            if crc32(block) != u32(header, 260 + expert * 4):
                raise FormatError(f"{path}: expert {expert} CRC mismatch")
    return dict(path=path, blob=blob, header=header, payload=payload,
                file_bytes=file_bytes, payload_bytes=payload_bytes,
                version=version, dim=dim, hidden=hidden, layers=layers,
                experts=experts, router_off=router_off,
                router_bytes=router_bytes, expert_bytes=expert_bytes,
                expert_off=expert_off, layer_mask=layer_mask,
                name=cstr(header, 136, 32))


def moe_region_geometry(region_id: int, layers: int, hidden: int,
                        dim: int) -> tuple[int, int, int]:
    if region_id in (1, 5):
        return layers * hidden, dim, row_stride(dim)
    if region_id in (2, 6):
        return layers * hidden, 1, 4
    if region_id == 3:
        return layers * dim, hidden, row_stride(hidden)
    if region_id == 4:
        return layers * dim, 1, 4
    raise FormatError(f"unknown MOE1 region {region_id}")


def moe_regions(moe: dict) -> list[Region]:
    payload = moe["payload"]
    regions = [Region(mp.KIND_RAW, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_HEADER,
                      mp.NO_EXPERT, mp.ARTIFACT_MOE, 1, MOE_HEADER_BYTES,
                      MOE_HEADER_BYTES, 0, moe["header"])]
    if moe["router_bytes"]:
        router = payload[moe["router_off"]:
                         moe["router_off"] + moe["router_bytes"]]
        regions.append(Region(
            mp.KIND_ROUTER, mp.QUANT_FP32, mp.NO_LAYER, mp.TID_ROUTER,
            mp.NO_EXPERT, mp.ARTIFACT_MOE,
            moe["layers"] * moe["experts"], moe["dim"], moe["dim"] * 4,
            MOE_HEADER_BYTES + moe["router_off"], router))
    for expert in range(moe["experts"]):
        block_base = moe["expert_off"] + expert * moe["expert_bytes"]
        for region_id, (off_field, bytes_field, quant_name, _name) in \
                MOE_REGION_FIELDS.items():
            offset = u32(moe["header"], off_field)
            nbytes = u32(moe["header"], bytes_field)
            if offset + nbytes > moe["expert_bytes"]:
                raise FormatError(f"expert {expert}: region {region_id} "
                                  "overruns the block")
            rows, cols, stride = moe_region_geometry(
                region_id, moe["layers"], moe["hidden"], moe["dim"])
            if nbytes != rows * stride:
                raise FormatError(f"expert {expert}: region {region_id} has "
                                  f"{nbytes} bytes, expected {rows * stride}")
            start = block_base + offset
            data = payload[start:start + nbytes]
            if len(data) != nbytes:
                raise FormatError(f"expert {expert}: region {region_id} is "
                                  "truncated")
            quant = mp.QUANT_INT8 if quant_name == "int8" else mp.QUANT_FP32
            regions.append(Region(
                mp.KIND_EXPERT, quant, mp.NO_LAYER, region_id, expert,
                mp.ARTIFACT_MOE, rows, cols, stride,
                MOE_HEADER_BYTES + start, data))
    return regions


def add_padding(regions: list[Region], blob: bytes, artifact_id: int
                ) -> list[Region]:
    """Sort regions by source offset and fill every gap with a raw entry."""
    regions = sorted(regions, key=lambda region: region.source_offset)
    out: list[Region] = []
    cursor = 0
    for region in regions:
        if region.source_offset < cursor:
            raise FormatError(
                f"artifact {artifact_id}: region at {region.source_offset} "
                f"overlaps the previous region ending at {cursor}")
        if region.source_offset > cursor:
            gap = region.source_offset - cursor
            out.append(Region(
                mp.KIND_RAW, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_PADDING,
                mp.NO_EXPERT, artifact_id, 1, gap, gap, cursor,
                blob[cursor:region.source_offset]))
        out.append(region)
        cursor = region.source_offset + len(region.data)
    if cursor < len(blob):
        gap = len(blob) - cursor
        out.append(Region(
            mp.KIND_RAW, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_PADDING,
            mp.NO_EXPERT, artifact_id, 1, gap, gap, cursor, blob[cursor:]))
    elif cursor > len(blob):
        raise FormatError(f"artifact {artifact_id}: regions overrun the file")
    return out


def artifact_regions(m8: dict | None, moe: dict | None) -> list[Region]:
    regions: list[Region] = []
    if m8 is not None:
        regions.extend(add_padding(m8_regions(m8), m8["blob"],
                                   mp.ARTIFACT_M8))
    if moe is not None:
        regions.extend(add_padding(moe_regions(moe), moe["blob"],
                                   mp.ARTIFACT_MOE))
    return regions


def choose_model_id(m8: dict | None, moe: dict | None) -> str:
    for source in (m8, moe):
        if source is not None:
            name = source.get("name", "").strip()
            if name:
                return name[:32]
    if m8 is not None:
        return m8["path"].stem[:32]
    if moe is not None:
        return moe["path"].stem[:32]
    raise FormatError("no source artifact")


def split_raw_regions(regions: list[Region], tile_size: int) -> list[Region]:
    """Split raw regions so no raw entry has a row larger than one tile."""
    out: list[Region] = []
    for region in regions:
        if region.kind != mp.KIND_RAW or len(region.data) <= tile_size:
            out.append(region)
            continue
        for start in range(0, len(region.data), tile_size):
            chunk = region.data[start:start + tile_size]
            out.append(Region(
                region.kind, region.quant, region.layer, region.tensor_id,
                region.expert_id, region.artifact_id, 1, len(chunk),
                len(chunk), region.source_offset + start, chunk))
    return out


def pack_artifact(out: pathlib.Path, m8_path: pathlib.Path | None,
                  moe_path: pathlib.Path | None, dek: bytes,
                  package_nonce: bytes, publisher,
                  device_public, model_version: int, created_unix: int,
                  ledger: pathlib.Path | None,
                  tile_size: int = mp.DEFAULT_TILE) -> mp.Manifest:
    m8 = parse_m8(m8_path) if m8_path is not None else None
    moe = parse_moe(moe_path) if moe_path is not None else None
    if m8 is None and moe is None:
        raise FormatError("at least one of --model or --moe is required")
    if m8 is not None and moe is not None:
        for key in ("dim", "hidden", "layers"):
            if m8[key] != moe[key]:
                raise FormatError(f"sidecar {key}={moe[key]} does not match "
                                  f"model {key}={m8[key]}")
    regions = artifact_regions(m8, moe)
    if not regions:
        raise FormatError("no regions were produced")
    typed = [region.stride for region in regions
             if region.kind != mp.KIND_RAW]
    largest = max(typed) if typed else 0
    tile_size = max(tile_size, largest)
    if tile_size % 16:
        tile_size = align(tile_size, 16)
    regions = split_raw_regions(regions, tile_size)
    entries_data: list[tuple[mp.Entry, bytes]] = []
    if m8 is not None:
        source = hashlib.sha256(m8["blob"]).digest()
        entries_data.append((mp.Entry(
            mp.KIND_SOURCE, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_SOURCE,
            mp.NO_EXPERT, mp.ARTIFACT_M8, 1, 32, 32, 1, tile_size, 32),
            source))
    if moe is not None:
        source = hashlib.sha256(moe["blob"]).digest()
        entries_data.append((mp.Entry(
            mp.KIND_SOURCE, mp.QUANT_RAW, mp.NO_LAYER, mp.TID_SOURCE,
            mp.NO_EXPERT, mp.ARTIFACT_MOE, 1, 32, 32, 1, tile_size, 32),
            source))
    for region in regions:
        entries_data.append((region.entry(tile_size), region.data))
    manifest = mp.Manifest(
        format_version=mp.FORMAT_VERSION,
        flags=0,
        model_version=model_version,
        tile_size=tile_size,
        package_nonce=package_nonce,
        model_id=mp.encode_model_id(choose_model_id(m8, moe)),
        created_unix=created_unix,
        payload_bytes=0,
        package_root=b"\0" * 32,
        entries=[entry for entry, _ in entries_data],
    )
    return mp.pack_manifest(out, manifest, entries_data, dek, publisher,
                            device_public, ledger)


def reconstruct(package_dir: pathlib.Path, publisher_public,
                device_private, select_expert: int | None = None
                ) -> tuple[mp.Manifest, dict[int, bytes], dict[int, bytes]]:
    manifest, plaintexts = mp.verify_package_bytes(
        package_dir, publisher_public, device_private, select_expert)
    streams: dict[int, bytearray] = {}
    sources: dict[int, bytes] = {}
    for index, entry in enumerate(manifest.entries):
        if index not in plaintexts:
            continue
        plaintext = plaintexts[index]
        if entry.kind == mp.KIND_SOURCE:
            sources[entry.artifact_id] = plaintext
        else:
            streams.setdefault(entry.artifact_id, bytearray()).extend(plaintext)
    return manifest, {key: bytes(value) for key, value in streams.items()}, \
        sources


def verify_artifact(package_dir: pathlib.Path, publisher_public,
                    device_private, m8_path: pathlib.Path | None = None,
                    moe_path: pathlib.Path | None = None,
                    select_expert: int | None = None
                    ) -> tuple[mp.Manifest, dict[int, bytes]]:
    manifest, streams, sources = reconstruct(
        package_dir, publisher_public, device_private, select_expert)
    if select_expert is not None:
        expected = set(MOE_REGION_IDS)
        for index, entry in enumerate(manifest.entries):
            if entry.kind == mp.KIND_EXPERT and entry.expert_id == select_expert:
                expected.discard(entry.tensor_id)
        if expected:
            raise FormatError(f"expert {select_expert} is missing regions "
                              f"{sorted(expected)}")
        return manifest, streams
    for artifact_id, stream in streams.items():
        digest = hashlib.sha256(stream).digest()
        if artifact_id not in sources:
            raise FormatError(f"artifact {artifact_id} has no source hash")
        if digest != sources[artifact_id]:
            raise FormatError(f"artifact {artifact_id} hash mismatch")
        if artifact_id == mp.ARTIFACT_M8 and m8_path is not None:
            if stream != m8_path.read_bytes():
                raise FormatError(f"{m8_path}: reconstructed bytes differ")
        if artifact_id == mp.ARTIFACT_MOE and moe_path is not None:
            if stream != moe_path.read_bytes():
                raise FormatError(f"{moe_path}: reconstructed bytes differ")
    return manifest, streams


def self_test() -> None:
    repo = HERE.parent
    host_make = repo / "host" / "make_test_model.py"
    if not host_make.exists():
        raise FormatError(f"self-test needs {host_make}")
    with tempfile.TemporaryDirectory(prefix="model-artifact-") as tmp:
        tmp_path = pathlib.Path(tmp)
        fixtures = tmp_path / "fixtures"
        fixtures.mkdir()
        m8_path = fixtures / "synthetic.m8"
        moe_path = fixtures / "synthetic.moe"
        subprocess.run(
            [sys.executable, str(host_make), str(m8_path), str(moe_path),
             "--moe-version", "3", "--moe-experts", "2",
             "--moe-pattern", "1"],
            check=True, capture_output=True)
        keys = mp.write_keys(tmp_path / "keys")
        publisher = mp.load_private_key(keys[0])
        publisher_pub = mp.load_public_key(keys[1])
        device = mp.load_private_key(keys[2])
        device_pub = mp.load_public_key(keys[3])
        dek = bytes(range(32))
        nonce = bytes(range(16))
        ledger = tmp_path / "ledger.json"
        pkg = tmp_path / "pkg"
        pack_artifact(pkg, m8_path, moe_path, dek, nonce, publisher,
                      device_pub, 1, 0, ledger, tile_size=4096)
        manifest, streams = verify_artifact(
            pkg, publisher_pub, device, m8_path, moe_path)
        assert streams[mp.ARTIFACT_M8] == m8_path.read_bytes()
        assert streams[mp.ARTIFACT_MOE] == moe_path.read_bytes()
        print(f"PASS  real .m8 and MOE1 round trip "
              f"({len(manifest.entries)} entries, "
              f"{manifest.payload_bytes} payload bytes)")

        # A real .m8 alone must also round trip.
        pkg_m8 = tmp_path / "pkg-m8"
        pack_artifact(pkg_m8, m8_path, None, bytes(range(32)),
                      bytes(range(16)), publisher, device_pub, 1, 0, None,
                      tile_size=4096)
        _, streams = verify_artifact(pkg_m8, publisher_pub, device, m8_path)
        assert streams[mp.ARTIFACT_M8] == m8_path.read_bytes()
        print("PASS  real .m8 alone round trip")

        # The committed artifact is not generated by the self-test, so it also
        # exercises the parser against a file that was checked into the tree.
        committed = repo / "models" / "synthetic48-q8.m8"
        if committed.exists():
            pkg_committed = tmp_path / "pkg-committed"
            pack_artifact(pkg_committed, committed, None, bytes(range(32)),
                          bytes(range(16)), publisher, device_pub, 1, 0, None,
                          tile_size=4096)
            _, streams = verify_artifact(pkg_committed, publisher_pub, device,
                                         committed)
            assert streams[mp.ARTIFACT_M8] == committed.read_bytes()
            print("PASS  committed .m8 round trip")

        # MOE1 versions 1, 2 and 3 all have to round trip.
        for version in (1, 2, 3):
            moe_version_path = fixtures / f"synthetic-v{version}.moe"
            subprocess.run(
                [sys.executable, str(host_make), str(m8_path),
                 str(moe_version_path), "--moe-version", str(version),
                 "--moe-experts", "2", "--moe-pattern", str(version)],
                check=True, capture_output=True)
            pkg_version = tmp_path / f"pkg-moe-v{version}"
            pack_artifact(pkg_version, m8_path, moe_version_path,
                          bytes([version]) * 32, bytes([version]) * 16,
                          publisher, device_pub, 1, 0, None, tile_size=4096)
            _, streams = verify_artifact(pkg_version, publisher_pub, device,
                                         m8_path, moe_version_path)
            assert streams[mp.ARTIFACT_M8] == m8_path.read_bytes()
            assert streams[mp.ARTIFACT_MOE] == moe_version_path.read_bytes()
        print("PASS  MOE1 versions 1, 2 and 3 round trip")

        # Every expert must verify independently.
        for expert in range(2):
            verify_artifact(pkg, publisher_pub, device,
                            select_expert=expert)
        print("PASS  every MOE1 expert verifies independently")

        # Every region type must be authenticated.
        manifest = mp.parse_manifest((pkg / "manifest.bin").read_bytes())
        base_payload = (pkg / "payload.bin").read_bytes()
        manifest_bytes = (pkg / "manifest.bin").read_bytes()

        def tampered_copy(name: str, data: bytes) -> pathlib.Path:
            path = tmp_path / name
            path.mkdir()
            (path / "manifest.bin").write_bytes(manifest_bytes)
            (path / "payload.bin").write_bytes(bytes(data))
            return path

        samples = [
            ("source", next(e for e in manifest.entries
                            if e.kind == mp.KIND_SOURCE)),
            ("header", next(e for e in manifest.entries
                            if e.kind == mp.KIND_RAW
                            and e.tensor_id == mp.TID_HEADER)),
            ("tokenizer", next(e for e in manifest.entries
                               if e.kind == mp.KIND_RAW
                               and e.tensor_id == mp.TID_TOKENIZER)),
            ("padding", next(e for e in manifest.entries
                             if e.kind == mp.KIND_RAW
                             and e.tensor_id == mp.TID_PADDING)),
            ("q8", next(e for e in manifest.entries
                        if e.kind == mp.KIND_TENSOR
                        and e.quant == mp.QUANT_INT8)),
            ("scale", next(e for e in manifest.entries
                           if e.kind == mp.KIND_TENSOR
                           and e.quant == mp.QUANT_FP32 and e.cols == 1)),
            ("norm", next(e for e in manifest.entries
                          if e.kind == mp.KIND_TENSOR
                          and e.quant == mp.QUANT_FP32 and e.cols > 1)),
            ("router", next(e for e in manifest.entries
                            if e.kind == mp.KIND_ROUTER)),
            ("expert", next(e for e in manifest.entries
                            if e.kind == mp.KIND_EXPERT)),
        ]
        for name, entry in samples:
            data = bytearray(base_payload)
            data[entry.offset] ^= 0x01
            path = tampered_copy("tamper-" + name, data)
            try:
                verify_artifact(path, publisher_pub, device)
            except mp.PackageError:
                pass
            else:
                raise AssertionError(f"tampered {name} region was accepted")
        print("PASS  every region type is authenticated")

        # Expert substitution: copy expert 1's w1q record over expert 0's.
        def expert_region(expert: int, tensor_id: int) -> mp.Entry:
            return next(e for e in manifest.entries
                        if e.kind == mp.KIND_EXPERT
                        and e.expert_id == expert
                        and e.tensor_id == tensor_id)

        e0 = expert_region(0, 1)
        e1 = expert_region(1, 1)
        if e0.length != e1.length:
            raise AssertionError("expert region lengths differ")
        data = bytearray(base_payload)
        data[e0.offset:e0.offset + e0.length] = \
            base_payload[e1.offset:e1.offset + e1.length]
        substituted = tampered_copy("substituted", data)
        try:
            verify_artifact(substituted, publisher_pub, device,
                            select_expert=0)
        except mp.PackageError:
            pass
        else:
            raise AssertionError("substituted expert was accepted")
        verify_artifact(substituted, publisher_pub, device, select_expert=1)
        print("PASS  expert substitution rejected without touching another "
              "expert")

        # A truncated payload must be rejected.
        truncated = tmp_path / "truncated"
        truncated.mkdir()
        (truncated / "manifest.bin").write_bytes(manifest_bytes)
        (truncated / "payload.bin").write_bytes(base_payload[:-1])
        try:
            verify_artifact(truncated, publisher_pub, device)
        except mp.PackageError:
            pass
        else:
            raise AssertionError("truncated payload was accepted")
        print("PASS  truncated payload rejected")

        # The frozen production profile must work with RSA-3072.
        prod_keys = tmp_path / "prod-keys"
        prod_keys.mkdir()
        prod_publisher = mp.rsa.generate_private_key(
            public_exponent=65537, key_size=3072)
        prod_device = mp.rsa.generate_private_key(
            public_exponent=65537, key_size=3072)
        prod_pub_path = prod_keys / "publisher_pub.pem"
        prod_pub_path.write_bytes(prod_publisher.public_key().public_bytes(
            mp.serialization.Encoding.PEM,
            mp.serialization.PublicFormat.SubjectPublicKeyInfo))
        prod_pub = mp.load_public_key(prod_pub_path)
        prod_pkg = tmp_path / "prod-pkg"
        pack_artifact(prod_pkg, m8_path, None, bytes(range(32)),
                      bytes(range(16)), prod_publisher,
                      prod_device.public_key(), 1, 0, None, tile_size=4096)
        prod_device_path = prod_keys / "device_key.pem"
        prod_device_path.write_bytes(prod_device.private_bytes(
            mp.serialization.Encoding.PEM,
            mp.serialization.PrivateFormat.PKCS8,
            mp.serialization.NoEncryption()))
        verify_artifact(prod_pkg, prod_pub, prod_device, m8_path)
        print("PASS  RSA-3072 production profile round trip")


def cmd_pack(args: argparse.Namespace) -> int:
    out = pathlib.Path(args.out)
    if args.test_keys:
        keys = mp.write_keys(out)
        publisher = mp.load_private_key(keys[0])
        device_pub = mp.load_public_key(keys[3])
        print(f"wrote test keys under {out}")
    else:
        if not args.publisher_key or not args.device_pub:
            print("error: --publisher-key and --device-pub are required "
                  "unless --test-keys is set", file=sys.stderr)
            return 2
        publisher = mp.load_private_key(pathlib.Path(args.publisher_key))
        device_pub = mp.load_public_key(pathlib.Path(args.device_pub))
    try:
        dek = (bytes.fromhex(args.dek_hex) if args.dek_hex
               else mp.os.urandom(mp.DEK_BYTES))
        nonce = (bytes.fromhex(args.nonce_hex) if args.nonce_hex
                 else mp.os.urandom(mp.NONCE_BYTES))
    except ValueError as exc:
        raise FormatError("DEK and nonce must be hexadecimal") from exc
    ledger = None if args.no_ledger else pathlib.Path(args.ledger)
    manifest = pack_artifact(
        out,
        pathlib.Path(args.model) if args.model else None,
        pathlib.Path(args.moe) if args.moe else None,
        dek, nonce, publisher, device_pub, args.model_version,
        args.created, ledger, args.tile_size)
    print(f"packed {manifest.model_id_text()} with "
          f"{len(manifest.entries)} entries, "
          f"{manifest.payload_bytes} payload bytes, "
          f"tile {manifest.tile_size} B")
    print(f"package root {manifest.package_root.hex()}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    publisher_pub = mp.load_public_key(pathlib.Path(args.publisher_pub))
    device = mp.load_private_key(pathlib.Path(args.device_key))
    manifest, streams = verify_artifact(
        pathlib.Path(args.package), publisher_pub, device,
        pathlib.Path(args.model) if args.model else None,
        pathlib.Path(args.moe) if args.moe else None,
        select_expert=args.expert)
    if args.expert is not None:
        print(f"PASS  expert {args.expert} authenticated in "
              f"{manifest.model_id_text()}")
    else:
        print(f"PASS  reconstructed {len(streams)} artifact(s) from "
              f"{manifest.model_id_text()}")
    print(f"PASS  package root {manifest.package_root.hex()}")
    return 0


def cmd_self_test(_args: argparse.Namespace) -> int:
    self_test()
    print("all model artifact checks passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    pack = sub.add_parser("pack", help="pack a .m8 and optional MOE1")
    pack.add_argument("--model", help="path to the .m8 container")
    pack.add_argument("--moe", help="path to the MOE1 sidecar")
    pack.add_argument("--out", required=True)
    pack.add_argument("--publisher-key", help="publisher RSA private key PEM")
    pack.add_argument("--device-pub", help="device RSA public key PEM")
    pack.add_argument("--test-keys", action="store_true",
                      help="generate test keys under --out")
    pack.add_argument("--dek-hex", help="fixed DEK for test vectors")
    pack.add_argument("--nonce-hex", help="fixed package nonce for test vectors")
    pack.add_argument("--model-version", type=int, default=1)
    pack.add_argument("--created", type=int, default=int(time.time()))
    pack.add_argument("--tile-size", type=int, default=mp.DEFAULT_TILE)
    pack.add_argument("--ledger", default="dist/package-ledger.json")
    pack.add_argument("--no-ledger", action="store_true")
    pack.set_defaults(func=cmd_pack)

    verify = sub.add_parser("verify", help="verify and reconstruct")
    verify.add_argument("--package", required=True)
    verify.add_argument("--publisher-pub", required=True)
    verify.add_argument("--device-key", required=True)
    verify.add_argument("--model", help="expected .m8 file")
    verify.add_argument("--moe", help="expected MOE1 file")
    verify.add_argument("--expert", type=int,
                        help="verify only one MOE1 expert")
    verify.set_defaults(func=cmd_verify)

    test = sub.add_parser("self-test", help="run the artifact self-test")
    test.set_defaults(func=cmd_self_test)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (FormatError, mp.PackageError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
