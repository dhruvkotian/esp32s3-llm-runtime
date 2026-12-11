#!/usr/bin/env python3
"""Run the pinned Espressif DS parameter function against the fixtures.

The host gate `check_m4_ds_params.sh` proves the C converter matches the
committed vector header. This script closes the loop the other way: it fetches
the exact reference source at the pinned commit, executes its own
`calculate_rsa_ds_params` and `number_as_bytes`, and checks that the 1584-byte
plaintext parameter block matches the fixture.

Only three things are substituted, because the reference is a host tool:

  - the RSA key object, because the fixture stores n and d without p and q.
    The shim exposes key_size, private_numbers().d and public_key().
  - `load_private_key`, to return that shim.
  - the AES cipher, with an identity encryptor, so the function returns the
    plaintext block `p` instead of encrypting it. The arithmetic, ordering and
    padding are the reference code, unchanged.

The IV is deterministic. It only feeds the message digest inside p, which is
not part of the operand digest the fixtures pin.

The reference is pinned to a commit. This script needs network access, so it is
a separate target, `make check-m4-ds-params-reference`, and is not part of the
offline gate.

  python3 tools/m4_ds_params_reference_run.py
  python3 tools/m4_ds_params_reference_run.py --record
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
FIXTURE_DIR = REPO / "logs/m4/gate3-readiness/ds-params"
RECORD = FIXTURE_DIR / "reference-run.json"
FIXTURES = ["rsa3072", "boundary4096"]

REFERENCE = {
    "repo": "espressif/esp_secure_cert_mgr",
    "commit": "59cb5cce6c63424735393fbbe867b978a69d8cad",
    "path": "tools/esp_secure_cert/configure_ds.py",
    "function": "calculate_rsa_ds_params",
}
URL = ("https://raw.githubusercontent.com/"
       f"{REFERENCE['repo']}/{REFERENCE['commit']}/{REFERENCE['path']}")

MANIFEST = {"esp32s3": [1024, 2048, 3072, 4096]}
MAX_BYTES = 512
IV = bytes((i * 7) & 0xFF for i in range(16))


def fetch_reference() -> str:
    try:
        with urllib.request.urlopen(URL, timeout=30) as response:
            return response.read().decode("utf-8")
    except Exception as exc:  # noqa: BLE001 - report the URL and the reason
        raise SystemExit(f"FAIL  could not fetch {URL}: {exc}")


def extract(text: str, name: str) -> str:
    lines = text.split("\n")
    start = next((i for i, line in enumerate(lines)
                  if line.startswith(f"def {name}")), None)
    if start is None:
        raise SystemExit(f"FAIL  the reference does not define {name}")
    end = next((i for i in range(start + 1, len(lines))
                if lines[i].startswith("def ")), len(lines))
    return "\n".join(lines[start:end])


def build_namespace(text: str):
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.utils import int_to_bytes
    import hmac

    class PublicNumbers:
        def __init__(self, n):
            self.n = n
            self.e = 65537

    class PublicKey:
        def __init__(self, n):
            self._numbers = PublicNumbers(n)

        def public_numbers(self):
            return self._numbers

    class PrivateNumbers:
        def __init__(self, d):
            self.d = d

    class ShimKey:
        def __init__(self, n, d):
            self._n = n
            self._d = d

        @property
        def key_size(self):
            return self._n.bit_length()

        def private_numbers(self):
            return PrivateNumbers(self._d)

        def public_key(self):
            return PublicKey(self._n)

    class IdentityEncryptor:
        def update(self, data):
            return data

        def finalize(self):
            return b""

    class IdentityCipher:
        def __init__(self, *args, **kwargs):
            pass

        def encryptor(self):
            return IdentityEncryptor()

    namespace = {
        "rsa": type("RsaModule", (), {"RSAPrivateKey": ShimKey}),
        "os": os,
        "sys": sys,
        "hashlib": hashlib,
        "hmac": hmac,
        "struct": struct,
        "int_to_bytes": int_to_bytes,
        "Cipher": IdentityCipher,
        "algorithms": algorithms,
        "modes": modes,
        "supported_key_size_rsa": MANIFEST,
        "load_private_key": lambda key, password: {"key_instance": key},
    }
    source = (extract(text, "number_as_bytes") + "\n\n" +
              extract(text, "calculate_rsa_ds_params"))
    exec(source, namespace)  # noqa: S102 - executing the pinned reference
    return namespace, ShimKey


def check_fixture(namespace, shim_key, name: str) -> dict:
    path = FIXTURE_DIR / f"{name}.json"
    data = json.loads(path.read_text())
    n = int(data["n_hex"], 16)
    d = int(data["d_hex"], 16)
    key_size = n.bit_length()

    real_urandom = os.urandom
    os.urandom = lambda count: IV[:count]
    try:
        block, iv, returned_size = namespace["calculate_rsa_ds_params"](
            shim_key(n, d), None, b"\x11" * 32, "esp32s3")
    finally:
        os.urandom = real_urandom

    expected = data["expected"]
    if returned_size != key_size:
        raise SystemExit(f"FAIL  {name}: reference returned size {returned_size}")
    if iv != IV:
        raise SystemExit(f"FAIL  {name}: reference did not use the test IV")
    if len(block) != 1584:
        raise SystemExit(f"FAIL  {name}: block is {len(block)} bytes, not 1584")

    y, m, rb = block[:512], block[512:1024], block[1024:1536]
    md, tail, pad = block[1536:1568], block[1568:1576], block[1576:1584]
    m_prime, length = struct.unpack("<II", tail)
    if len(y) != 512 or len(m) != 512 or len(rb) != 512:
        raise SystemExit(f"FAIL  {name}: operand storage is not 512 bytes")
    operation_words = length + 1
    if operation_words * 32 != key_size:
        raise SystemExit(f"FAIL  {name}: length does not encode the key width")
    if operation_words > 128:
        raise SystemExit(f"FAIL  {name}: operation length exceeds the storage")
    if hashlib.sha256(y).hexdigest() != expected["y_le_sha256"]:
        raise SystemExit(f"FAIL  {name}: Y differs from the fixture")
    if hashlib.sha256(m).hexdigest() != expected["m_le_sha256"]:
        raise SystemExit(f"FAIL  {name}: M differs from the fixture")
    if hashlib.sha256(rb).hexdigest() != expected["rb_le_sha256"]:
        raise SystemExit(f"FAIL  {name}: Rb differs from the fixture")
    if m_prime != expected["m_prime"] or length != expected["length"]:
        raise SystemExit(f"FAIL  {name}: M_prime or length differs")
    if hashlib.sha256(y + m + rb + tail).hexdigest() != \
            expected["operand_sha256"]:
        raise SystemExit(f"FAIL  {name}: operand digest differs")
    if pad != b"\x08" * 8:
        raise SystemExit(f"FAIL  {name}: padding is not 0x08 * 8")
    if md != hashlib.sha256(y + m + rb + tail + IV).digest():
        raise SystemExit(f"FAIL  {name}: the internal digest is inconsistent")

    return {
        "fixture": f"{name}.json",
        "key_bits": key_size,
        "storage_bits": 4096,
        "storage_bytes": 512,
        "operation_bits": key_size,
        "operation_words": length + 1,
        "length": length,
        "padding_words": 128 - (length + 1),
        "m_prime": f"0x{m_prime:08x}",
        "block_bytes": len(block),
        "block_sha256": hashlib.sha256(block).hexdigest(),
        "operand_sha256": hashlib.sha256(y + m + rb + tail).hexdigest(),
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--record", action="store_true",
                        help="write reference-run.json under the fixture dir")
    args = parser.parse_args()

    text = fetch_reference()
    reference_sha = hashlib.sha256(text.encode("utf-8")).hexdigest()
    namespace, shim_key = build_namespace(text)

    rows = [check_fixture(namespace, shim_key, name) for name in FIXTURES]
    for row in rows:
        print(f"PASS  {row['fixture']}: {row['key_bits']}-bit operation in "
              f"{row['storage_bits']}-bit storage, {row['block_bytes']} bytes, "
              f"length {row['length']}, {row['padding_words']} padding words, "
              f"M_prime {row['m_prime']}")

    print(f"PASS  the exact pinned {REFERENCE['repo']}@"
          f"{REFERENCE['commit']} function reproduces every fixture")

    if args.record:
        record = {
            "schema": "m4-gate3-ds-params-reference-run/v1",
            "test_only": True,
            "reference": REFERENCE,
            "url": URL,
            "reference_source_sha256": reference_sha,
            "substitutions": [
                "RSA key object exposes key_size, private_numbers().d and "
                "public_key().public_numbers().n",
                "load_private_key returns that object",
                "AES cipher is an identity transform so the function returns "
                "the plaintext block it built",
            ],
            "deterministic_iv_hex": IV.hex(),
            "vectors": rows,
        }
        RECORD.write_text(json.dumps(record, indent=2) + "\n")
        print(f"PASS  wrote {RECORD}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
