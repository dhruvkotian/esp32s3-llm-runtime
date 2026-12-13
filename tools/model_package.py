#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Pack, verify and rewrap an authenticated encrypted model package.

This is the M1 host-side skeleton for the confidential model execution track.
It implements the binary layout in ``docs/MODEL-PACKAGE-FORMAT.md`` and the
threat model in ``docs/SECURITY-THREAT-MODEL.md``. The device loader is not
implemented yet.

    tools/model_package.py pack --out build/pkg --test-keys
    tools/model_package.py verify --package build/pkg \\
        --publisher-pub build/pkg/publisher_pub.pem
    tools/model_package.py verify --package build/pkg \\
        --publisher-pub build/pkg/publisher_pub.pem \\
        --device-key build/pkg/device_key.pem
    tools/model_package.py rewrap --package build/pkg --out build/pkg2 \\
        --old-device-key build/pkg/device_key.pem \\
        --new-device-pub other_pub.pem \\
        --publisher-key build/pkg/publisher_key.pem
    tools/model_package.py vectors --out build/vectors.json
    tools/model_package.py self-test

The tool needs the ``cryptography`` package for AES-CTR and RSA. HKDF and HMAC
use the standard library so the vectors are easy to reproduce.

Skeleton limits: the payload is deterministic synthetic bytes, not a parsed
``.m8`` or ``MOE1`` yet, and ``--test-keys`` generates RSA-2048 test keys, not
the production RSA-3072 profile. The package is ``manifest.bin`` plus
``payload.bin``. The manifest is the signed object; the payload is the
concatenation of tile records. Each tile is AES-256-CTR ciphertext followed by
a 32-byte HMAC-SHA256 tag over the canonical AAD and the ciphertext. The tag is
verified before decryption.
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import os
import pathlib
import struct
import sys
import tempfile
import time
from dataclasses import dataclass
from typing import Iterable

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

MAGIC = b"MPK1"
FORMAT_VERSION = 2
SUPPORTED_FORMAT_VERSIONS = (2,)
HEADER_BYTES = 144
ENTRY_BYTES = 128
TAG_BYTES = 32
DEK_BYTES = 32
NONCE_BYTES = 16
MODEL_ID_BYTES = 32
DEFAULT_TILE = 8192
LABEL_ENC = b"esp32s3-llm/model-encryption/v1"
LABEL_MAC = b"esp32s3-llm/model-authentication/v1"

HEADER = struct.Struct("<4sHHIIII16s32sQQ32sIIIIQ")
ENTRY = struct.Struct("<BBHHHHIIIIIIQQ32s46s")
AAD = struct.Struct("<H32sII16sBBHHHHQQIIIII")

KIND_TENSOR = 0
KIND_EXPERT = 1
KIND_RAW = 2
KIND_SOURCE = 3
KIND_ROUTER = 4
KIND_NAMES = {
    KIND_TENSOR: "tensor",
    KIND_EXPERT: "expert",
    KIND_RAW: "raw",
    KIND_SOURCE: "source",
    KIND_ROUTER: "router",
}

QUANT_INT8 = 0
QUANT_FP32 = 1
QUANT_RAW = 2
QUANT_NAMES = {
    QUANT_INT8: "int8",
    QUANT_FP32: "fp32",
    QUANT_RAW: "raw",
}

ARTIFACT_M8 = 0
ARTIFACT_MOE = 1
ARTIFACT_META = 0xFFFF

TID_HEADER = 0xFFF0
TID_TOKENIZER = 0xFFF1
TID_PADDING = 0xFFF2
TID_SOURCE = 0xFFF3
TID_ROUTER = 0xFFF4
NO_LAYER = 0xFFFF
NO_EXPERT = 0xFFFF


class PackageError(Exception):
    """A package is malformed, tampered with or inconsistent."""


@dataclass
class Entry:
    kind: int
    quant: int
    layer: int
    tensor_id: int
    expert_id: int
    artifact_id: int
    rows: int
    cols: int
    row_stride: int
    tile_count: int
    tile_bytes: int
    plaintext_bytes: int
    offset: int = 0
    length: int = 0
    root: bytes = b"\0" * 32

    def label(self) -> str:
        return (f"{KIND_NAMES.get(self.kind, self.kind)}"
                f"/A{self.artifact_id}/L{self.layer}"
                f"/T{self.tensor_id}/E{self.expert_id}")


@dataclass
class Manifest:
    format_version: int
    flags: int
    model_version: int
    tile_size: int
    package_nonce: bytes
    model_id: bytes
    created_unix: int
    payload_bytes: int
    package_root: bytes
    entries: list[Entry]
    envelope: bytes = b""
    signature: bytes = b""

    def model_id_text(self) -> str:
        return self.model_id.rstrip(b"\0").decode("utf-8", "replace")


def encode_model_id(text: str) -> bytes:
    raw = text.encode("utf-8")
    if not raw or len(raw) > MODEL_ID_BYTES:
        raise PackageError(f"model_id must be 1..{MODEL_ID_BYTES} bytes")
    return raw.ljust(MODEL_ID_BYTES, b"\0")


def hkdf_sha256(ikm: bytes, salt: bytes, info: bytes, length: int = 32) -> bytes:
    """RFC 5869 HKDF with SHA-256."""
    prk = hmac.new(salt, ikm, hashlib.sha256).digest()
    okm = b""
    block = b""
    counter = 1
    while len(okm) < length:
        block = hmac.new(prk, block + info + bytes([counter]),
                         hashlib.sha256).digest()
        okm += block
        counter += 1
    return okm[:length]


def key_info(label: bytes, manifest: Manifest) -> bytes:
    return (label + manifest.model_id
            + struct.pack(">IH", manifest.model_version,
                          manifest.format_version))


def derive_keys(dek: bytes, manifest: Manifest) -> tuple[bytes, bytes]:
    k_enc = hkdf_sha256(dek, manifest.package_nonce,
                        key_info(LABEL_ENC, manifest))
    k_mac = hkdf_sha256(dek, manifest.package_nonce,
                        key_info(LABEL_MAC, manifest))
    return k_enc, k_mac


def counter_block(tile_index: int, block_index: int) -> bytes:
    if not 0 <= tile_index < 1 << 64:
        raise PackageError("tile_index out of range")
    if not 0 <= block_index < 1 << 64:
        raise PackageError("block_index out of range")
    return struct.pack(">QQ", tile_index, block_index)


def rows_per_tile(row_stride: int, tile_size: int) -> int:
    if row_stride <= 0:
        raise PackageError("row_stride must be positive")
    return max(1, tile_size // row_stride)


def tile_count(rows: int, row_stride: int, tile_size: int) -> int:
    if rows <= 0:
        raise PackageError("rows must be positive")
    per = rows_per_tile(row_stride, tile_size)
    return (rows + per - 1) // per


def tile_meta(entry: Entry, tile_index: int) -> tuple[int, int, int]:
    if not 0 <= tile_index < entry.tile_count:
        raise PackageError(f"{entry.label()}: tile {tile_index} out of range")
    per = rows_per_tile(entry.row_stride, entry.tile_bytes)
    row_start = tile_index * per
    row_count = min(per, entry.rows - row_start)
    plaintext_len = row_count * entry.row_stride
    return row_start, row_count, plaintext_len


def aad_bytes(manifest: Manifest, entry: Entry, tile_index: int) -> bytes:
    row_start, row_count, plaintext_len = tile_meta(entry, tile_index)
    return AAD.pack(
        manifest.format_version,
        manifest.model_id,
        manifest.model_version,
        manifest.tile_size,
        manifest.package_nonce,
        entry.kind,
        entry.quant,
        entry.layer,
        entry.tensor_id,
        entry.expert_id,
        entry.artifact_id,
        tile_index,
        plaintext_len,
        row_start,
        row_count,
        entry.rows,
        entry.cols,
        entry.row_stride,
    )


def encrypt_tile(k_enc: bytes, k_mac: bytes, aad: bytes, tile_index: int,
                 plaintext: bytes) -> tuple[bytes, bytes]:
    encryptor = Cipher(algorithms.AES(k_enc),
                       modes.CTR(counter_block(tile_index, 0))).encryptor()
    ciphertext = encryptor.update(plaintext) + encryptor.finalize()
    tag = hmac.new(k_mac, aad + ciphertext, hashlib.sha256).digest()
    return ciphertext, tag


def decrypt_tile(k_enc: bytes, k_mac: bytes, aad: bytes, tile_index: int,
                 ciphertext: bytes, tag: bytes) -> bytes:
    expected = hmac.new(k_mac, aad + ciphertext, hashlib.sha256).digest()
    if not hmac.compare_digest(expected, tag):
        raise PackageError("tile authentication failed")
    decryptor = Cipher(algorithms.AES(k_enc),
                       modes.CTR(counter_block(tile_index, 0))).decryptor()
    return decryptor.update(ciphertext) + decryptor.finalize()


def entry_root(tags: Iterable[bytes]) -> bytes:
    digest = hashlib.sha256()
    for tag in tags:
        digest.update(tag)
    return digest.digest()


def package_root(roots: Iterable[bytes]) -> bytes:
    digest = hashlib.sha256()
    for root in roots:
        digest.update(root)
    return digest.digest()


def synthetic_plaintext(manifest: Manifest, entry: Entry) -> bytes:
    seed = (f"{manifest.model_id_text()}:{entry.kind}:{entry.layer}:"
            f"{entry.tensor_id}:{entry.expert_id}").encode("utf-8")
    return hashlib.shake_256(seed).digest(entry.plaintext_bytes)


def build_entries(spec: dict, tile_size: int) -> list[Entry]:
    entries = []
    for item in spec["entries"]:
        kind_name = item.get("kind", "tensor")
        if kind_name not in ("tensor", "expert"):
            raise PackageError(f"unknown entry kind: {kind_name}")
        kind = KIND_TENSOR if kind_name == "tensor" else KIND_EXPERT
        rows = int(item["rows"])
        cols = int(item["cols"])
        row_stride = int(item.get("row_stride", cols))
        quant = int(item.get("quant", 0))
        layer = int(item.get("layer", 0))
        tensor_id = int(item.get("tensor_id", 0))
        expert_id = int(item.get("expert_id", 0))
        artifact_id = int(item.get("artifact_id", 0))
        if not 1 <= rows <= 0xFFFFFFFF:
            raise PackageError(f"{kind_name}: rows out of range")
        if not 1 <= cols <= 0xFFFFFFFF:
            raise PackageError(f"{kind_name}: cols out of range")
        if not cols <= row_stride <= 0xFFFFFFFF:
            raise PackageError(f"{kind_name}: row_stride out of range")
        if row_stride > tile_size:
            raise PackageError(f"{kind_name}: row_stride exceeds tile_size")
        if rows * row_stride > 0xFFFFFFFF:
            raise PackageError(f"{kind_name}: plaintext_bytes exceeds u32")
        for name, value, limit in (("quant", quant, 0xFF),
                                   ("layer", layer, 0xFFFF),
                                   ("tensor_id", tensor_id, 0xFFFF),
                                   ("expert_id", expert_id, 0xFFFF),
                                   ("artifact_id", artifact_id, 0xFFFF)):
            if not 0 <= value <= limit:
                raise PackageError(f"{kind_name}: {name} out of range")
        entry = Entry(
            kind=kind,
            quant=quant,
            layer=layer,
            tensor_id=tensor_id,
            expert_id=expert_id,
            artifact_id=artifact_id,
            rows=rows,
            cols=cols,
            row_stride=row_stride,
            tile_count=tile_count(rows, row_stride, tile_size),
            tile_bytes=tile_size,
            plaintext_bytes=rows * row_stride,
        )
        entries.append(entry)
    if not entries:
        raise PackageError("spec has no entries")
    return entries


def serialize_manifest(manifest: Manifest, signature_len: int) -> bytes:
    entry_count = len(manifest.entries)
    envelope_offset = HEADER_BYTES + entry_count * ENTRY_BYTES
    signature_offset = envelope_offset + len(manifest.envelope)
    header = HEADER.pack(
        MAGIC,
        manifest.format_version,
        HEADER_BYTES,
        manifest.flags,
        entry_count,
        manifest.model_version,
        manifest.tile_size,
        manifest.package_nonce,
        manifest.model_id,
        manifest.created_unix,
        manifest.payload_bytes,
        manifest.package_root,
        envelope_offset,
        len(manifest.envelope),
        signature_offset,
        signature_len,
        0,
    )
    out = bytearray(header)
    for entry in manifest.entries:
        out += ENTRY.pack(
            entry.kind,
            entry.quant,
            entry.layer,
            entry.tensor_id,
            entry.expert_id,
            entry.artifact_id,
            entry.rows,
            entry.cols,
            entry.row_stride,
            entry.tile_count,
            entry.tile_bytes,
            entry.plaintext_bytes,
            entry.offset,
            entry.length,
            entry.root,
            b"\0" * 46,
        )
    out += manifest.envelope
    return bytes(out)


def parse_manifest(data: bytes) -> Manifest:
    if len(data) < HEADER_BYTES:
        raise PackageError("manifest is shorter than the header")
    (magic, format_version, header_bytes, flags, entry_count, model_version,
     tile_size, nonce, model_id, created, payload_bytes, root,
     envelope_offset, envelope_len, signature_offset, signature_len,
     _reserved) = HEADER.unpack_from(data, 0)
    if magic != MAGIC:
        raise PackageError("bad manifest magic")
    if format_version not in SUPPORTED_FORMAT_VERSIONS:
        raise PackageError(f"unsupported format_version {format_version}")
    if header_bytes != HEADER_BYTES:
        raise PackageError(f"unexpected header_bytes {header_bytes}")
    if entry_count == 0:
        raise PackageError("manifest has no entries")
    if tile_size == 0 or tile_size % 16:
        raise PackageError("tile_size must be a positive multiple of 16")
    expected = HEADER_BYTES + entry_count * ENTRY_BYTES
    if envelope_offset != expected:
        raise PackageError("envelope_offset does not follow the entry table")
    if envelope_offset + envelope_len != signature_offset:
        raise PackageError("envelope does not end at signature_offset")
    if signature_offset + signature_len != len(data):
        raise PackageError("signature does not end at the manifest end")
    entries = []
    for index in range(entry_count):
        base = HEADER_BYTES + index * ENTRY_BYTES
        (kind, quant, layer, tensor_id, expert_id, artifact_id, rows, cols,
         row_stride, count, tbytes, plaintext_bytes, offset, length,
         entry_hash, _r1) = ENTRY.unpack_from(data, base)
        if kind not in KIND_NAMES:
            raise PackageError(f"entry {index}: unknown kind {kind}")
        if quant not in QUANT_NAMES:
            raise PackageError(f"entry {index}: unknown quant {quant}")
        if kind in (KIND_RAW, KIND_SOURCE) and quant != QUANT_RAW:
            raise PackageError(f"entry {index}: raw/source kind needs raw "
                               "quant")
        if kind == KIND_ROUTER and quant != QUANT_FP32:
            raise PackageError(f"entry {index}: router kind needs fp32 quant")
        if kind in (KIND_TENSOR, KIND_EXPERT) and quant == QUANT_RAW:
            raise PackageError(f"entry {index}: typed kind cannot use raw "
                               "quant")
        if rows == 0 or cols == 0 or row_stride < cols:
            raise PackageError(f"entry {index}: bad geometry")
        if tbytes != tile_size:
            raise PackageError(f"entry {index}: tile_bytes disagrees")
        if count != tile_count(rows, row_stride, tile_size):
            raise PackageError(f"entry {index}: tile_count disagrees")
        if plaintext_bytes != rows * row_stride:
            raise PackageError(f"entry {index}: plaintext_bytes disagrees")
        if kind == KIND_SOURCE and (rows != 1 or cols != 32
                                    or row_stride != 32):
            raise PackageError(f"entry {index}: bad source geometry")
        entries.append(Entry(kind, quant, layer, tensor_id, expert_id,
                             artifact_id, rows, cols, row_stride, count,
                             tbytes, plaintext_bytes, offset, length,
                             entry_hash))
    cursor = 0
    for index, entry in enumerate(entries):
        if entry.offset != cursor:
            raise PackageError(f"entry {index}: offset is not contiguous")
        expected = sum(tile_meta(entry, i)[2] + TAG_BYTES
                       for i in range(entry.tile_count))
        if entry.length != expected:
            raise PackageError(f"entry {index}: length disagrees with tiles")
        cursor += entry.length
    if cursor != payload_bytes:
        raise PackageError("entry ranges do not cover the payload")
    manifest = Manifest(
        format_version=format_version,
        flags=flags,
        model_version=model_version,
        tile_size=tile_size,
        package_nonce=nonce,
        model_id=model_id,
        created_unix=created,
        payload_bytes=payload_bytes,
        package_root=root,
        entries=entries,
        envelope=data[envelope_offset:envelope_offset + envelope_len],
        signature=data[signature_offset:signature_offset + signature_len],
    )
    return manifest


def load_private_key(path: pathlib.Path) -> rsa.RSAPrivateKey:
    try:
        key = serialization.load_pem_private_key(path.read_bytes(),
                                                 password=None)
    except Exception as exc:
        raise PackageError(f"{path}: cannot read a private key") from exc
    if not isinstance(key, rsa.RSAPrivateKey):
        raise PackageError(f"{path}: not an RSA private key")
    return key


def load_public_key(path: pathlib.Path) -> rsa.RSAPublicKey:
    try:
        key = serialization.load_pem_public_key(path.read_bytes())
    except Exception as exc:
        raise PackageError(f"{path}: cannot read a public key") from exc
    if not isinstance(key, rsa.RSAPublicKey):
        raise PackageError(f"{path}: not an RSA public key")
    return key


def wrap_dek(device_public: rsa.RSAPublicKey, dek: bytes) -> bytes:
    return device_public.encrypt(
        dek,
        padding.OAEP(mgf=padding.MGF1(algorithm=hashes.SHA256()),
                     algorithm=hashes.SHA256(), label=None),
    )


def unwrap_dek(device_private: rsa.RSAPrivateKey, envelope: bytes) -> bytes:
    try:
        return device_private.decrypt(
            envelope,
            padding.OAEP(mgf=padding.MGF1(algorithm=hashes.SHA256()),
                         algorithm=hashes.SHA256(), label=None),
        )
    except ValueError as exc:
        raise PackageError("envelope does not unwrap with this device key") \
            from exc


def sign_manifest(manifest: Manifest, publisher: rsa.RSAPrivateKey) -> bytes:
    signature_len = publisher.key_size // 8
    body = serialize_manifest(manifest, signature_len)
    signature = publisher.sign(body, padding.PKCS1v15(), hashes.SHA256())
    if len(signature) != signature_len:
        raise PackageError("unexpected signature length")
    return body + signature


def verify_signature(manifest_bytes: bytes, manifest: Manifest,
                     publisher: rsa.RSAPublicKey) -> None:
    body = manifest_bytes[:len(manifest_bytes) - len(manifest.signature)]
    try:
        publisher.verify(manifest.signature, body, padding.PKCS1v15(),
                         hashes.SHA256())
    except Exception as exc:
        raise PackageError("publisher signature is not valid") from exc


def ledger_load(path: pathlib.Path | None) -> list[dict]:
    if path is None or not path.exists():
        return []
    try:
        return json.loads(path.read_text())
    except json.JSONDecodeError as exc:
        raise PackageError(f"{path}: ledger is not valid JSON") from exc


def ledger_check(path: pathlib.Path | None, manifest: Manifest,
                 dek: bytes) -> None:
    if path is None:
        return
    dek_hash = hashlib.sha256(dek).hexdigest()
    for record in ledger_load(path):
        if (record.get("dek_sha256") == dek_hash
                and record.get("package_nonce")
                == manifest.package_nonce.hex()):
            raise PackageError("ledger already has this DEK and package nonce")


def ledger_record(path: pathlib.Path | None, manifest: Manifest,
                  dek: bytes) -> None:
    if path is None:
        return
    records = ledger_load(path)
    records.append({
        "model_id": manifest.model_id_text(),
        "model_version": manifest.model_version,
        "package_nonce": manifest.package_nonce.hex(),
        "dek_sha256": hashlib.sha256(dek).hexdigest(),
        "created_unix": manifest.created_unix,
    })
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(records, indent=2) + "\n")


def package_view(manifest: Manifest) -> dict:
    return {
        "format_version": manifest.format_version,
        "model_id": manifest.model_id_text(),
        "model_version": manifest.model_version,
        "tile_size": manifest.tile_size,
        "package_nonce": manifest.package_nonce.hex(),
        "payload_bytes": manifest.payload_bytes,
        "package_root": manifest.package_root.hex(),
        "entries": [
            {
                "kind": KIND_NAMES.get(entry.kind, entry.kind),
                "quant": QUANT_NAMES.get(entry.quant, entry.quant),
                "artifact_id": entry.artifact_id,
                "layer": entry.layer,
                "tensor_id": entry.tensor_id,
                "expert_id": entry.expert_id,
                "rows": entry.rows,
                "cols": entry.cols,
                "row_stride": entry.row_stride,
                "tile_count": entry.tile_count,
                "tile_bytes": entry.tile_bytes,
                "plaintext_bytes": entry.plaintext_bytes,
                "offset": entry.offset,
                "length": entry.length,
                "root": entry.root.hex(),
            }
            for entry in manifest.entries
        ],
    }


def write_keys(out: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path,
                                           pathlib.Path, pathlib.Path]:
    out.mkdir(parents=True, exist_ok=True)
    publisher = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    device = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    pub_pem = publisher.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo)
    priv_pem = publisher.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption())
    dev_pub = device.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo)
    dev_priv = device.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption())
    paths = (out / "publisher_key.pem", out / "publisher_pub.pem",
             out / "device_key.pem", out / "device_pub.pem")
    paths[0].write_bytes(priv_pem)
    paths[1].write_bytes(pub_pem)
    paths[2].write_bytes(dev_priv)
    paths[3].write_bytes(dev_pub)
    return paths


def pack_manifest(out: pathlib.Path, manifest: Manifest,
                  entry_plaintexts: list[tuple[Entry, bytes]], dek: bytes,
                  publisher: rsa.RSAPrivateKey,
                  device_public: rsa.RSAPublicKey,
                  ledger: pathlib.Path | None) -> Manifest:
    """Encrypt, tag and sign one manifest plus its entry plaintexts.

    ``manifest.entries`` must be the same objects, in the same order, as the
    entries in ``entry_plaintexts``. Each plaintext must be exactly
    ``entry.plaintext_bytes`` long. The function fills offsets, lengths, roots,
    ``payload_bytes``, the envelope and the signature, then writes the package.
    """
    if len(dek) != DEK_BYTES:
        raise PackageError(f"DEK must be {DEK_BYTES} bytes")
    if len(entry_plaintexts) != len(manifest.entries):
        raise PackageError("entry plaintext count disagrees with the manifest")
    for position, (entry, plaintext) in enumerate(entry_plaintexts):
        if entry is not manifest.entries[position]:
            raise PackageError("entry plaintext order disagrees with the "
                               "manifest")
        if entry.row_stride > manifest.tile_size:
            raise PackageError(f"{entry.label()}: row_stride exceeds tile_size")
        if len(plaintext) != entry.plaintext_bytes:
            raise PackageError(f"{entry.label()}: plaintext length disagrees")
    ledger_check(ledger, manifest, dek)
    k_enc, k_mac = derive_keys(dek, manifest)
    out.mkdir(parents=True, exist_ok=True)
    payload = bytearray()
    roots = []
    for entry, plaintext in entry_plaintexts:
        entry.offset = len(payload)
        tags = []
        for index in range(entry.tile_count):
            row_start, _, plaintext_len = tile_meta(entry, index)
            start = row_start * entry.row_stride
            chunk = plaintext[start:start + plaintext_len]
            if len(chunk) != plaintext_len:
                raise PackageError(f"{entry.label()}: short tile {index}")
            aad = aad_bytes(manifest, entry, index)
            ciphertext, tag = encrypt_tile(k_enc, k_mac, aad, index, chunk)
            payload += ciphertext
            payload += tag
            tags.append(tag)
        entry.length = len(payload) - entry.offset
        entry.root = entry_root(tags)
        roots.append(entry.root)
    manifest.payload_bytes = len(payload)
    manifest.package_root = package_root(roots)
    manifest.envelope = wrap_dek(device_public, dek)
    manifest_bytes = sign_manifest(manifest, publisher)
    (out / "payload.bin").write_bytes(bytes(payload))
    (out / "manifest.bin").write_bytes(manifest_bytes)
    (out / "package.json").write_text(
        json.dumps(package_view(manifest), indent=2) + "\n")
    ledger_record(ledger, manifest, dek)
    return manifest


def pack_package(out: pathlib.Path, spec: dict, dek: bytes,
                 package_nonce: bytes, publisher: rsa.RSAPrivateKey,
                 device_public: rsa.RSAPublicKey, created_unix: int,
                 ledger: pathlib.Path | None) -> Manifest:
    if len(dek) != DEK_BYTES:
        raise PackageError(f"DEK must be {DEK_BYTES} bytes")
    if len(package_nonce) != NONCE_BYTES:
        raise PackageError(f"package nonce must be {NONCE_BYTES} bytes")
    tile_size = int(spec.get("tile_size", DEFAULT_TILE))
    if tile_size <= 0 or tile_size % 16 or tile_size > 0xFFFFFFFF:
        raise PackageError("tile_size must be a positive multiple of 16")
    model_version = int(spec.get("model_version", 1))
    if not 0 <= model_version <= 0xFFFFFFFF:
        raise PackageError("model_version out of range")
    if not 0 <= created_unix <= 0xFFFFFFFFFFFFFFFF:
        raise PackageError("created_unix out of range")
    manifest = Manifest(
        format_version=FORMAT_VERSION,
        flags=0,
        model_version=model_version,
        tile_size=tile_size,
        package_nonce=package_nonce,
        model_id=encode_model_id(spec["model_id"]),
        created_unix=created_unix,
        payload_bytes=0,
        package_root=b"\0" * 32,
        entries=build_entries(spec, tile_size),
    )
    entry_plaintexts = [
        (entry, synthetic_plaintext(manifest, entry))
        for entry in manifest.entries
    ]
    return pack_manifest(out, manifest, entry_plaintexts, dek, publisher,
                         device_public, ledger)


def verify_package_bytes(package_dir: pathlib.Path,
                         publisher_public: rsa.RSAPublicKey,
                         device_private: rsa.RSAPrivateKey | None = None,
                         select_expert: int | None = None
                         ) -> tuple[Manifest, dict[int, bytes]]:
    """Verify a package and return the decrypted plaintext of each entry.

    The manifest and payload structure are always checked. Tile tags and
    plaintexts are checked only when a device private key is supplied. The
    returned map is keyed by the entry's index in the manifest.
    """
    manifest_bytes = (package_dir / "manifest.bin").read_bytes()
    payload = (package_dir / "payload.bin").read_bytes()
    manifest = parse_manifest(manifest_bytes)
    verify_signature(manifest_bytes, manifest, publisher_public)
    if manifest.payload_bytes != len(payload):
        raise PackageError("payload length disagrees with the manifest")
    if select_expert is not None:
        selected = {index for index, entry in enumerate(manifest.entries)
                    if entry.kind == KIND_EXPERT
                    and entry.expert_id == select_expert}
        if not selected:
            raise PackageError(f"expert {select_expert} is not in the package")
    else:
        selected = set(range(len(manifest.entries)))
    k_enc = k_mac = None
    if device_private is not None:
        dek = unwrap_dek(device_private, manifest.envelope)
        if len(dek) != DEK_BYTES:
            raise PackageError("unwrapped DEK has the wrong length")
        k_enc, k_mac = derive_keys(dek, manifest)
    plaintexts: dict[int, bytes] = {}
    roots = []
    for entry_index, entry in enumerate(manifest.entries):
        if entry_index not in selected:
            roots.append(entry.root)
            continue
        cursor = entry.offset
        tags = []
        entry_plaintext = bytearray()
        for index in range(entry.tile_count):
            row_start, _, plaintext_len = tile_meta(entry, index)
            record_len = plaintext_len + TAG_BYTES
            if cursor + record_len > len(payload):
                raise PackageError(f"{entry.label()}: tile {index} overruns "
                                   "the payload")
            ciphertext = payload[cursor:cursor + plaintext_len]
            tag = payload[cursor + plaintext_len:cursor + record_len]
            aad = aad_bytes(manifest, entry, index)
            if k_mac is not None:
                expected = hmac.new(k_mac, aad + ciphertext,
                                    hashlib.sha256).digest()
                if not hmac.compare_digest(expected, tag):
                    raise PackageError(f"{entry.label()}: tile {index} "
                                       "authentication failed")
                entry_plaintext += decrypt_tile(k_enc, k_mac, aad, index,
                                                ciphertext, tag)
            tags.append(tag)
            cursor += record_len
        if cursor != entry.offset + entry.length:
            raise PackageError(f"{entry.label()}: length disagrees")
        computed = entry_root(tags)
        if computed != entry.root:
            raise PackageError(f"{entry.label()}: entry root mismatch")
        roots.append(computed)
        if k_mac is not None:
            if len(entry_plaintext) != entry.plaintext_bytes:
                raise PackageError(f"{entry.label()}: plaintext length "
                                   "disagrees")
            plaintexts[entry_index] = bytes(entry_plaintext)
    if select_expert is None:
        if package_root(roots) != manifest.package_root:
            raise PackageError("package root mismatch")
    return manifest, plaintexts


def verify_package(package_dir: pathlib.Path,
                   publisher_public: rsa.RSAPublicKey,
                   device_private: rsa.RSAPrivateKey | None = None,
                   select_expert: int | None = None,
                   verify_plaintext: bool = False) -> Manifest:
    if verify_plaintext and device_private is None:
        raise PackageError("plaintext verification needs a device key")
    manifest, plaintexts = verify_package_bytes(
        package_dir, publisher_public, device_private, select_expert)
    if verify_plaintext:
        for entry_index, plaintext in plaintexts.items():
            entry = manifest.entries[entry_index]
            source = synthetic_plaintext(manifest, entry)
            if plaintext != source:
                raise PackageError(f"{entry.label()}: plaintext mismatch")
    return manifest


def rewrap_package(package_dir: pathlib.Path, out: pathlib.Path,
                   old_device: rsa.RSAPrivateKey,
                   new_device: rsa.RSAPublicKey,
                   publisher: rsa.RSAPrivateKey) -> Manifest:
    manifest_bytes = (package_dir / "manifest.bin").read_bytes()
    payload = (package_dir / "payload.bin").read_bytes()
    manifest = parse_manifest(manifest_bytes)
    verify_signature(manifest_bytes, manifest, publisher.public_key())
    if manifest.payload_bytes != len(payload):
        raise PackageError("payload length disagrees with the manifest")
    dek = unwrap_dek(old_device, manifest.envelope)
    manifest.envelope = wrap_dek(new_device, dek)
    manifest.signature = b""
    new_bytes = sign_manifest(manifest, publisher)
    out.mkdir(parents=True, exist_ok=True)
    (out / "payload.bin").write_bytes(payload)
    (out / "manifest.bin").write_bytes(new_bytes)
    (out / "package.json").write_text(
        json.dumps(package_view(manifest), indent=2) + "\n")
    return manifest


def default_spec() -> dict:
    return {
        "model_id": "synthetic-package",
        "model_version": 1,
        "tile_size": 1024,
        "entries": [
            {"kind": "tensor", "layer": 0, "tensor_id": 0,
             "rows": 64, "cols": 64},
            {"kind": "expert", "layer": 0, "expert_id": 0,
             "rows": 64, "cols": 64},
            {"kind": "expert", "layer": 0, "expert_id": 1,
             "rows": 64, "cols": 64},
        ],
    }


def vector_manifest() -> Manifest:
    spec = {
        "model_id": "vector-model",
        "model_version": 1,
        "tile_size": 64,
        "entries": [
            {"kind": "tensor", "layer": 0, "tensor_id": 0,
             "rows": 8, "cols": 8},
        ],
    }
    return Manifest(
        format_version=FORMAT_VERSION,
        flags=0,
        model_version=1,
        tile_size=64,
        package_nonce=bytes(range(16)),
        model_id=encode_model_id("vector-model"),
        created_unix=0,
        payload_bytes=0,
        package_root=b"\0" * 32,
        entries=build_entries(spec, 64),
    )


def vectors() -> dict:
    manifest = vector_manifest()
    dek = bytes(range(32))
    k_enc, k_mac = derive_keys(dek, manifest)
    entry = manifest.entries[0]
    plaintext = bytes(range(64))
    aad = aad_bytes(manifest, entry, 0)
    ciphertext, tag = encrypt_tile(k_enc, k_mac, aad, 0, plaintext)
    manifest.package_root = package_root([entry_root([tag])])
    entry.root = entry_root([tag])
    entry.offset = 0
    entry.length = len(ciphertext) + len(tag)
    manifest.payload_bytes = entry.length
    body = serialize_manifest(manifest, 0)
    return {
        "format_version": FORMAT_VERSION,
        "dek": dek.hex(),
        "package_nonce": manifest.package_nonce.hex(),
        "model_id": manifest.model_id_text(),
        "model_version": manifest.model_version,
        "tile_size": manifest.tile_size,
        "k_enc_package": k_enc.hex(),
        "k_mac_package": k_mac.hex(),
        "counter_tile0_block0": counter_block(0, 0).hex(),
        "counter_tile3_block2": counter_block(3, 2).hex(),
        "aad_sha256": hashlib.sha256(aad).hexdigest(),
        "aad": aad.hex(),
        "plaintext": plaintext.hex(),
        "ciphertext": ciphertext.hex(),
        "tag": tag.hex(),
        "manifest_sha256": hashlib.sha256(body).hexdigest(),
        "manifest": body.hex(),
    }


def self_test() -> None:
    with tempfile.TemporaryDirectory(prefix="model-package-") as tmp:
        tmp_path = pathlib.Path(tmp)
        keys = write_keys(tmp_path / "keys")
        publisher = load_private_key(keys[0])
        publisher_pub = load_public_key(keys[1])
        device = load_private_key(keys[2])
        device_pub = load_public_key(keys[3])
        other = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        spec = default_spec()
        dek = bytes(range(32))
        nonce = bytes(range(16))
        ledger = tmp_path / "ledger.json"
        pkg = tmp_path / "pkg"
        pack_package(pkg, spec, dek, nonce, publisher, device_pub, 0, ledger)
        verify_package(pkg, publisher_pub)
        verify_package(pkg, publisher_pub, device, verify_plaintext=True)
        verify_package(pkg, publisher_pub, device, select_expert=1,
                       verify_plaintext=True)
        print("PASS  pack and full verify")

        # A tampered ciphertext must fail before decryption.
        payload = bytearray((pkg / "payload.bin").read_bytes())
        payload[0] ^= 0x01
        bad = tmp_path / "bad-payload"
        bad.mkdir()
        (bad / "manifest.bin").write_bytes((pkg / "manifest.bin").read_bytes())
        (bad / "payload.bin").write_bytes(bytes(payload))
        try:
            verify_package(bad, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("tampered ciphertext was accepted")
        print("PASS  tampered ciphertext rejected")

        # Selective verification must not read an untouched expert.
        manifest = parse_manifest((pkg / "manifest.bin").read_bytes())
        expert0 = next(entry for entry in manifest.entries
                       if entry.kind == KIND_EXPERT and entry.expert_id == 0)
        payload = bytearray((pkg / "payload.bin").read_bytes())
        payload[expert0.offset] ^= 0x01
        bad_select = tmp_path / "bad-select"
        bad_select.mkdir()
        (bad_select / "manifest.bin").write_bytes(
            (pkg / "manifest.bin").read_bytes())
        (bad_select / "payload.bin").write_bytes(bytes(payload))
        try:
            verify_package(bad_select, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("full verify accepted a tampered expert")
        verify_package(bad_select, publisher_pub, device, select_expert=1)
        print("PASS  selective expert verify skips an untouched expert")

        # A modified manifest field must fail the publisher signature.
        manifest_bytes = bytearray((pkg / "manifest.bin").read_bytes())
        manifest_bytes[16] ^= 0x01
        bad2 = tmp_path / "bad-manifest"
        bad2.mkdir()
        (bad2 / "manifest.bin").write_bytes(bytes(manifest_bytes))
        (bad2 / "payload.bin").write_bytes((pkg / "payload.bin").read_bytes())
        try:
            verify_package(bad2, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("tampered manifest was accepted")
        print("PASS  tampered manifest rejected")

        # A truncated payload must fail the range check.
        bad3 = tmp_path / "bad-truncated"
        bad3.mkdir()
        (bad3 / "manifest.bin").write_bytes((pkg / "manifest.bin").read_bytes())
        (bad3 / "payload.bin").write_bytes(
            (pkg / "payload.bin").read_bytes()[:-1])
        try:
            verify_package(bad3, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("truncated payload was accepted")
        print("PASS  truncated payload rejected")

        # A substituted payload range must fail, even when the replacement is
        # a complete, authenticated range copied from another entry.
        manifest = parse_manifest((pkg / "manifest.bin").read_bytes())
        expert0 = next(entry for entry in manifest.entries
                       if entry.kind == KIND_EXPERT and entry.expert_id == 0)
        expert1 = next(entry for entry in manifest.entries
                       if entry.kind == KIND_EXPERT and entry.expert_id == 1)
        if expert0.length != expert1.length:
            raise AssertionError("substitution fixture needs equal entries")
        payload = bytearray((pkg / "payload.bin").read_bytes())
        first = bytes(payload[expert0.offset:expert0.offset + expert0.length])
        second = bytes(payload[expert1.offset:expert1.offset + expert1.length])
        payload[expert0.offset:expert0.offset + expert0.length] = second
        payload[expert1.offset:expert1.offset + expert1.length] = first
        bad_sub = tmp_path / "bad-substituted"
        bad_sub.mkdir()
        (bad_sub / "manifest.bin").write_bytes(
            (pkg / "manifest.bin").read_bytes())
        (bad_sub / "payload.bin").write_bytes(bytes(payload))
        try:
            verify_package(bad_sub, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("substituted payload was accepted")
        print("PASS  substituted payload rejected")

        # Re-wrap must reuse the DEK and payload, and only the new key works.
        rewrapped = tmp_path / "rewrapped"
        rewrap_package(pkg, rewrapped, device, other.public_key(), publisher)
        verify_package(rewrapped, publisher_pub, other, verify_plaintext=True)
        try:
            verify_package(rewrapped, publisher_pub, device)
        except PackageError:
            pass
        else:
            raise AssertionError("old device key opened the rewrapped package")
        print("PASS  rewrap keeps the DEK and rebinds the envelope")

        # The ledger must reject a reused DEK and nonce.
        try:
            pack_package(tmp_path / "dup", spec, dek, nonce, publisher,
                         device_pub, 0, ledger)
        except PackageError:
            pass
        else:
            raise AssertionError("ledger accepted a duplicate DEK and nonce")
        print("PASS  ledger rejects a duplicate DEK and nonce")

        vec = vectors()
        assert vec["k_enc_package"] != vec["k_mac_package"]
        assert len(bytes.fromhex(vec["ciphertext"])) == 64
        assert len(bytes.fromhex(vec["tag"])) == 32
        print("PASS  known-answer vectors are internally consistent")


def cmd_pack(args: argparse.Namespace) -> int:
    out = pathlib.Path(args.out)
    if args.test_keys:
        keys = write_keys(out)
        publisher = load_private_key(keys[0])
        device_pub = load_public_key(keys[3])
        print(f"wrote test keys under {out}")
    else:
        if not args.publisher_key or not args.device_pub:
            print("error: --publisher-key and --device-pub are required "
                  "unless --test-keys is set", file=sys.stderr)
            return 2
        publisher = load_private_key(pathlib.Path(args.publisher_key))
        device_pub = load_public_key(pathlib.Path(args.device_pub))
    spec = default_spec()
    if args.spec:
        try:
            spec = json.loads(pathlib.Path(args.spec).read_text())
        except (OSError, json.JSONDecodeError) as exc:
            raise PackageError(f"{args.spec}: cannot read the spec") from exc
    try:
        dek = (bytes.fromhex(args.dek_hex) if args.dek_hex
               else os.urandom(DEK_BYTES))
        nonce = (bytes.fromhex(args.nonce_hex) if args.nonce_hex
                 else os.urandom(NONCE_BYTES))
    except ValueError as exc:
        raise PackageError("DEK and nonce must be hexadecimal") from exc
    ledger = None if args.no_ledger else pathlib.Path(args.ledger)
    manifest = pack_package(out, spec, dek, nonce, publisher, device_pub,
                            int(args.created), ledger)
    print(f"packed {manifest.model_id_text()} with "
          f"{len(manifest.entries)} entries, "
          f"{manifest.payload_bytes} payload bytes")
    print(f"package root {manifest.package_root.hex()}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    if args.verify_plaintext and not args.device_key:
        print("error: --verify-plaintext needs --device-key", file=sys.stderr)
        return 2
    publisher_pub = load_public_key(pathlib.Path(args.publisher_pub))
    device = (load_private_key(pathlib.Path(args.device_key))
              if args.device_key else None)
    manifest = verify_package(
        pathlib.Path(args.package), publisher_pub, device,
        select_expert=args.select_expert,
        verify_plaintext=args.verify_plaintext)
    scope = (f"expert {args.select_expert}" if args.select_expert is not None
             else f"{len(manifest.entries)} entries")
    if device is None:
        print(f"PASS  manifest and structure: {manifest.model_id_text()} "
              f"version {manifest.model_version}, {scope}")
    else:
        print(f"PASS  manifest, tiles and plaintext: "
              f"{manifest.model_id_text()} version "
              f"{manifest.model_version}, {scope}")
    print(f"PASS  package root {manifest.package_root.hex()}")
    if device is None:
        print("note  structure only: pass --device-key to authenticate tiles")
    return 0


def cmd_rewrap(args: argparse.Namespace) -> int:
    old_device = load_private_key(pathlib.Path(args.old_device_key))
    new_device = load_public_key(pathlib.Path(args.new_device_pub))
    publisher = load_private_key(pathlib.Path(args.publisher_key))
    manifest = rewrap_package(pathlib.Path(args.package),
                              pathlib.Path(args.out), old_device,
                              new_device, publisher)
    print(f"rewrapped {manifest.model_id_text()} for a new device key")
    return 0


def cmd_vectors(args: argparse.Namespace) -> int:
    data = vectors()
    text = json.dumps(data, indent=2) + "\n"
    if args.out:
        pathlib.Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        pathlib.Path(args.out).write_text(text)
        print(f"wrote {args.out}")
    else:
        sys.stdout.write(text)
    return 0


def cmd_self_test(_args: argparse.Namespace) -> int:
    self_test()
    print("all model package checks passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    pack = sub.add_parser("pack", help="build a package")
    pack.add_argument("--out", required=True)
    pack.add_argument("--spec", help="JSON entry specification")
    pack.add_argument("--publisher-key", help="publisher RSA private key PEM")
    pack.add_argument("--device-pub", help="device RSA public key PEM")
    pack.add_argument("--test-keys", action="store_true",
                      help="generate test keys under --out")
    pack.add_argument("--dek-hex", help="fixed DEK for test vectors")
    pack.add_argument("--nonce-hex", help="fixed package nonce for test vectors")
    pack.add_argument("--ledger", default="dist/package-ledger.json")
    pack.add_argument("--no-ledger", action="store_true")
    pack.add_argument("--created", type=int, default=int(time.time()),
                      help="created_unix for reproducible packages")
    pack.set_defaults(func=cmd_pack)

    verify = sub.add_parser("verify", help="verify a package")
    verify.add_argument("--package", required=True)
    verify.add_argument("--publisher-pub", required=True)
    verify.add_argument("--device-key", help="device RSA private key PEM")
    verify.add_argument("--select-expert", type=int,
                        help="verify only one expert entry")
    verify.add_argument("--verify-plaintext", action="store_true",
                        help="decrypt and compare against the synthetic source")
    verify.set_defaults(func=cmd_verify)

    rewrap = sub.add_parser("rewrap", help="re-wrap the DEK for another device")
    rewrap.add_argument("--package", required=True)
    rewrap.add_argument("--out", required=True)
    rewrap.add_argument("--old-device-key", required=True)
    rewrap.add_argument("--new-device-pub", required=True)
    rewrap.add_argument("--publisher-key", required=True)
    rewrap.set_defaults(func=cmd_rewrap)

    vec = sub.add_parser("vectors", help="emit known-answer vectors")
    vec.add_argument("--out")
    vec.set_defaults(func=cmd_vectors)

    test = sub.add_parser("self-test", help="run the package self-test")
    test.set_defaults(func=cmd_self_test)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except PackageError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
