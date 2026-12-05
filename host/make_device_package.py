#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a real RSA-3072 package for the ESP32-S3 acceptance app.

Unlike host/make_secure_fixture.py, this uses the production crypto path:
AES-256-CTR, HMAC-SHA256, HKDF-SHA256, RSA-3072 PKCS#1 v1.5 publisher
signature and RSA-3072 OAEP-SHA256 device envelope. The device verifies and
unwraps it with mbedTLS.

Usage:
    host/make_device_package.py MODEL.m8 OUT_DIR [--moe MOE1]
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "tools"))
import model_artifact as ma  # noqa: E402
import model_package as mp  # noqa: E402

from cryptography.hazmat.primitives import serialization  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import rsa  # noqa: E402


def write_keypair(out: pathlib.Path, stem: str):
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    pub = key.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo)
    priv = key.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption())
    (out / f"{stem}_pub.pem").write_bytes(pub)
    (out / f"{stem}_key.pem").write_bytes(priv)
    return key, key.public_key()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("model", type=pathlib.Path)
    ap.add_argument("out", type=pathlib.Path)
    ap.add_argument("--moe", type=pathlib.Path)
    ap.add_argument("--model-version", type=int, default=1)
    ap.add_argument("--tile-size", type=int, default=mp.DEFAULT_TILE,
                    help="ciphertext tile size in bytes (multiple of 16)")
    args = ap.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    publisher, _ = write_keypair(args.out, "publisher")
    _, device_pub = write_keypair(args.out, "device")
    dek = os.urandom(mp.DEK_BYTES)
    nonce = os.urandom(mp.NONCE_BYTES)
    manifest = ma.pack_artifact(
        args.out, args.model, args.moe, dek, nonce, publisher, device_pub,
        args.model_version, int(time.time()), None, tile_size=args.tile_size)
    (args.out / "original.m8").write_bytes(args.model.read_bytes())
    if args.moe:
        (args.out / "original.moe").write_bytes(args.moe.read_bytes())
    print(f"wrote {args.out}: {len(manifest.entries)} entries, "
          f"{manifest.payload_bytes} payload bytes, tile {manifest.tile_size}")
    print(f"package root {manifest.package_root.hex()}")
    print(f"model sha256 {hashlib.sha256(args.model.read_bytes()).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
