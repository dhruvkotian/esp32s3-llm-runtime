#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a revision 2 package with a deterministic test-only crypto scheme.

This exists so the C loader's parsing, AAD construction, tile ordering, root
checks, reconstruction and fail-closed behaviour can be tested on the host
with no board and no mbedTLS. It is NOT the package format's crypto:

    KDF     SHA-256(salt || ikm || info || "hkdf")
    MAC     SHA-256(key || aad || ciphertext)
    CTR     SHA-256(key || counter || u32be(block)) XOR plaintext
    sign    SHA-256("SIG" || body) padded to 384 bytes
    wrap    (dek XOR 0x5a) padded to 384 bytes

The device path uses AES-256-CTR, HMAC-SHA256, HKDF-SHA256 and RSA in
rt_sec_crypto_mbedtls.c. Only the host harness implements this toy scheme,
which is why the host gate proves loader logic and not production crypto.

Usage:
    host/make_secure_fixture.py MODEL.m8 OUT_DIR [--moe MOE1]
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import struct
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "tools"))
import model_artifact as ma  # noqa: E402
import model_package as mp  # noqa: E402

SIG_BYTES = 384
ENV_BYTES = 384
DEK = bytes(range(32))
NONCE = bytes(range(16, 32))


def toy_hkdf(ikm: bytes, salt: bytes, info: bytes) -> bytes:
    return hashlib.sha256(salt + ikm + info + b"hkdf").digest()


def toy_hmac(key: bytes, a: bytes, b: bytes) -> bytes:
    return hashlib.sha256(key + a + b).digest()


def toy_ctr(key: bytes, counter: bytes, data: bytes) -> bytes:
    out = bytearray(data)
    for base in range(0, len(data), 32):
        block = hashlib.sha256(
            key + counter + struct.pack(">I", base // 32)).digest()
        for i in range(min(32, len(data) - base)):
            out[base + i] ^= block[i]
    return bytes(out)


def toy_derive(dek: bytes, manifest: mp.Manifest) -> tuple[bytes, bytes]:
    def info(label: bytes) -> bytes:
        return (label + manifest.model_id
                + struct.pack(">IH", manifest.model_version,
                              manifest.format_version))

    return (toy_hkdf(dek, manifest.package_nonce, info(mp.LABEL_ENC)),
            toy_hkdf(dek, manifest.package_nonce, info(mp.LABEL_MAC)))


def toy_encrypt(k_enc, k_mac, aad, tile_index, plaintext):
    counter = struct.pack(">QQ", tile_index, 0)
    ciphertext = toy_ctr(k_enc, counter, plaintext)
    return ciphertext, toy_hmac(k_mac, aad, ciphertext)


def toy_wrap(_device_public, dek: bytes) -> bytes:
    out = bytearray(ENV_BYTES)
    for i, b in enumerate(dek):
        out[i] = b ^ 0x5A
    return bytes(out)


def toy_sign(manifest, _publisher) -> bytes:
    body = mp.serialize_manifest(manifest, SIG_BYTES)
    sig = hashlib.sha256(b"SIG" + body).digest()
    return body + sig + b"\0" * (SIG_BYTES - len(sig))


def install() -> None:
    mp.derive_keys = toy_derive
    mp.encrypt_tile = toy_encrypt
    mp.wrap_dek = toy_wrap
    mp.sign_manifest = toy_sign


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("model", type=pathlib.Path)
    ap.add_argument("out", type=pathlib.Path)
    ap.add_argument("--moe", type=pathlib.Path)
    ap.add_argument("--model-version", type=int, default=1)
    ap.add_argument("--tile-size", type=int, default=mp.DEFAULT_TILE,
                    help="ciphertext tile size in bytes (multiple of 16)")
    args = ap.parse_args()

    install()
    args.out.mkdir(parents=True, exist_ok=True)
    manifest = ma.pack_artifact(
        args.out, args.model, args.moe, DEK, NONCE, None, None,
        args.model_version, 0, None, tile_size=args.tile_size)
    (args.out / "publisher_pub.pem").write_text("TESTPUB\n")
    (args.out / "device_key.pem").write_text("TESTPRIV\n")
    (args.out / "original.m8").write_bytes(args.model.read_bytes())
    if args.moe:
        (args.out / "original.moe").write_bytes(args.moe.read_bytes())
    print(f"wrote {args.out} entries={len(manifest.entries)} "
          f"payload={manifest.payload_bytes}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
