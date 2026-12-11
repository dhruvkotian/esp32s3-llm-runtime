#!/usr/bin/env python3
"""Reference generator and checker for the ESP32-S3 DS parameter vectors.

The DS parameter conversion has no public ESP-IDF helper. The formulas used
here are taken from Espressif's own host provisioning tool:

  repo     espressif/esp_secure_cert_mgr
  commit   59cb5cce6c63424735393fbbe867b978a69d8cad
  path     tools/esp_secure_cert/configure_ds.py
  function calculate_rsa_ds_params

and match ESP-IDF's test generator,
components/esp_security/test_apps/crypto_drivers/main/gen_digital_signature_tests.py.

The conversion is:

  Y       = d
  M       = n
  Rb      = 2^(2 * key_bits) mod n
  M_prime = (-n^-1) mod 2^32
  length  = key_bits / 32 - 1

Operands are little-endian and zero padded to the target's maximum operand
width. On the ESP32-S3 that width is 4096 bits, so a 3072-bit key still uses
512 bytes per operand. This is checked byte-for-byte against the C converter.

Two vectors are emitted:

  rsa3072.json      a fixed, test-only RSA-3072 key. It exercises the normal
                    width-padding case. It is not a production key.
  boundary4096.json a synthetic 4096-bit odd modulus with d = 3. It is not an
                    RSA key; it exists to force the full-width carry branch of
                    the modular doubling.

  python3 tools/m4_ds_params_ref.py --write
  python3 tools/m4_ds_params_ref.py --check
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
FIXTURE_DIR = REPO / "logs/m4/gate3-readiness/ds-params"
VECTOR = REPO / "host/m4_ds_params_vector.h"

REFERENCE = {
    "repo": "espressif/esp_secure_cert_mgr",
    "commit": "59cb5cce6c63424735393fbbe867b978a69d8cad",
    "path": "tools/esp_secure_cert/configure_ds.py",
    "function": "calculate_rsa_ds_params",
}

FIXTURES = [
    ("rsa3072", FIXTURE_DIR / "rsa3072.json"),
    ("boundary4096", FIXTURE_DIR / "boundary4096.json"),
]


def load_fixture(path: Path) -> dict:
    data = json.loads(path.read_text())
    if data.get("schema") != "m4-gate3-ds-params-fixture/v1":
        raise SystemExit(f"{path.name}: wrong schema")
    if data.get("test_only") is not True or data.get("production_key") is not False:
        raise SystemExit(f"{path.name}: not marked test-only")
    ref = data.get("reference") or {}
    for key, value in REFERENCE.items():
        if ref.get(key) != value:
            raise SystemExit(f"{path.name}: reference {key} is not the pinned value")
    return data


def derive(data: dict) -> dict:
    n = int(data["n_hex"], 16)
    d = int(data["d_hex"], 16)
    key_bits = int(data["key_bits"])
    max_bits = int(data["max_bits"])
    max_bytes = max_bits // 8

    if key_bits % 32 or key_bits not in (1024, 2048, 3072, 4096):
        raise SystemExit("unsupported key size")
    if max_bits < key_bits or max_bits % 32 or max_bits > 4096:
        raise SystemExit("key does not fit the target width")
    if n.bit_length() != key_bits:
        raise SystemExit("modulus bit length does not match the fixture")
    if n % 2 == 0:
        raise SystemExit("modulus is even")
    if not 0 < d < n:
        raise SystemExit("private exponent is out of range")

    rb = pow(2, 2 * key_bits, n)
    m_prime = (-pow(n, -1, 1 << 32)) & 0xFFFFFFFF
    length = key_bits // 32 - 1

    y_le = d.to_bytes(max_bytes, "little")
    m_le = n.to_bytes(max_bytes, "little")
    rb_le = rb.to_bytes(max_bytes, "little")
    tail = struct.pack("<II", m_prime, length)

    expected = data["expected"]
    if m_prime != expected["m_prime"] or length != expected["length"]:
        raise SystemExit("derived scalars do not match the fixture")
    if rb != int(expected["rb_hex"], 16):
        raise SystemExit("derived Rb does not match the fixture")
    operand_sha = hashlib.sha256(y_le + m_le + rb_le + tail).hexdigest()
    if operand_sha != expected["operand_sha256"]:
        raise SystemExit("derived operand hash does not match the fixture")

    return {
        "n_be": n.to_bytes((n.bit_length() + 7) // 8, "big"),
        "d_be": d.to_bytes((d.bit_length() + 7) // 8, "big"),
        "e": int(data["e"]),
        "key_bits": key_bits,
        "max_bits": max_bits,
        "max_bytes": max_bytes,
        "y_le": y_le,
        "m_le": m_le,
        "rb_le": rb_le,
        "m_prime": m_prime,
        "length": length,
        "operand_sha256": bytes.fromhex(operand_sha),
    }


def c_array(name: str, data: bytes, comment: str) -> str:
    lines = [f"// {comment}"]
    lines.append(f"static const unsigned char {name}[{len(data)}] = {{")
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def render_one(prefix: str, values: dict) -> str:
    return "\n".join([
        f"// {prefix}: {values['key_bits']}-bit key, "
        f"{values['max_bits']}-bit operand width",
        f"#define M4_DS_{prefix.upper()}_KEY_BITS {values['key_bits']}u",
        f"#define M4_DS_{prefix.upper()}_MAX_BITS {values['max_bits']}u",
        f"#define M4_DS_{prefix.upper()}_MAX_BYTES {values['max_bytes']}u",
        f"#define M4_DS_{prefix.upper()}_LENGTH {values['length']}u",
        f"#define M4_DS_{prefix.upper()}_MPRIME 0x{values['m_prime']:08x}u",
        "",
        c_array(f"m4_ds_{prefix}_n_be", values["n_be"], "Modulus n, big-endian"),
        "",
        c_array(f"m4_ds_{prefix}_d_be", values["d_be"], "Private exponent d, big-endian"),
        "",
        c_array(f"m4_ds_{prefix}_y_le", values["y_le"], "Expected Y = d, little-endian, padded"),
        "",
        c_array(f"m4_ds_{prefix}_m_le", values["m_le"], "Expected M = n, little-endian, padded"),
        "",
        c_array(f"m4_ds_{prefix}_rb_le", values["rb_le"],
                "Expected Rb = 2^(2*key_bits) mod n, little-endian, padded"),
        "",
        c_array(f"m4_ds_{prefix}_operand_sha256", values["operand_sha256"],
                "SHA-256 of Y || M || Rb || M_prime || length"),
        "",
    ])


def render(values: list) -> str:
    parts = [
        "// SPDX-License-Identifier: GPL-3.0-only",
        "// Generated by tools/m4_ds_params_ref.py. Do not edit by hand.",
        "//",
        "// Reference: espressif/esp_secure_cert_mgr@"
        + REFERENCE["commit"],
        "// " + REFERENCE["path"] + " : " + REFERENCE["function"],
        "// All keys below are fixed test vectors. None is a production key.",
        "",
        "#ifndef M4_DS_PARAMS_VECTOR_H",
        "#define M4_DS_PARAMS_VECTOR_H",
        "",
    ]
    for prefix, item in values:
        parts.append(render_one(prefix, item))
    parts.append("#endif")
    parts.append("")
    return "\n".join(parts)


def main() -> int:
    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--write", action="store_true")
    group.add_argument("--check", action="store_true")
    args = parser.parse_args()

    values = [(prefix, derive(load_fixture(path))) for prefix, path in FIXTURES]
    text = render(values)

    if args.write:
        VECTOR.write_text(text)
        print(f"wrote {VECTOR} ({len(text)} bytes)")
        return 0

    if not VECTOR.is_file():
        print(f"FAIL  {VECTOR} is missing; run --write")
        return 1
    if VECTOR.read_text() != text:
        print("FAIL  the committed vector does not match the pinned reference")
        return 1
    summary = ", ".join(f"{prefix}:{item['key_bits']}-bit" for prefix, item in values)
    print("PASS  the committed vector matches the pinned reference "
          f"({summary})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
