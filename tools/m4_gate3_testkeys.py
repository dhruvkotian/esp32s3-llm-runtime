#!/usr/bin/env python3
"""Generate and verify the Gate 3 test-only key set and its custody record.

This tool creates test material for sacrificial boards. It is not a production
key ceremony. It writes private material to a directory outside the repository
(default ~/.m4-gate3-testkeys) and writes a custody record that contains only
fingerprints and file hashes, never key bytes.

The DS HMAC key is not generated here. Under design revision 2, section 13.5,
the device generates it on the board and it never reaches the station.

  python3 tools/m4_gate3_testkeys.py generate
  python3 tools/m4_gate3_testkeys.py verify \
      --custody logs/m4/gate3-readiness/test-keys/custody.json \
      --dir ~/.m4-gate3-testkeys
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import secrets
import sys
import time
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa

REPO = Path(__file__).resolve().parent.parent
DEFAULT_DIR = Path.home() / ".m4-gate3-testkeys"
DEFAULT_CUSTODY = REPO / "logs/m4/gate3-readiness/test-keys/custody.json"

RAW_KEYS = [
    ("D_ROOT", "d_root.bin", 32, "HMAC root, burned into KEY2 as purpose 8"),
    ("FLASH_ENCRYPTION", "xts_key.bin", 32, "XTS flash-encryption key, burned into KEY1 as purpose 4"),
]
RSA_KEYS = [
    ("P_SB_ACTIVE", "P_SB_ACTIVE.pem", "Secure Boot digest, burned into KEY0 as purpose 9"),
    ("P_SB_STANDBY", "P_SB_STANDBY.pem", "Secure Boot digest, burned into KEY4 as purpose 10"),
    ("P_ROOT", "P_ROOT.pem", "publisher root that certifies P_REL"),
    ("P_REL", "P_REL.pem", "release station that signs manifests, release records and provisioning records"),
]
REQUIRED_ROLES = [role for role, *_ in RAW_KEYS] + [role for role, *_ in RSA_KEYS]


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def public_fingerprint(key: rsa.RSAPrivateKey) -> str:
    der = key.public_key().public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    return hashlib.sha256(der).hexdigest()


def portable_dir(directory: Path) -> str:
    home = Path.home()
    try:
        relative = directory.resolve().relative_to(home.resolve())
    except ValueError:
        return str(directory)
    return "~/" + str(relative)


def write_private(path: Path, data: bytes) -> None:
    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC
    fd = os.open(path, flags, 0o600)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
    finally:
        try:
            os.chmod(path, 0o600)
        except OSError:
            pass


def generate(args: argparse.Namespace) -> int:
    directory = Path(args.dir).expanduser()
    if directory.exists() and any(directory.iterdir()) and not args.force:
        print(
            f"FAIL  {directory} is not empty; refusing to overwrite test keys. "
            "Use --force only if you intend to discard the current set."
        )
        return 1

    umask = os.umask(0o077)
    try:
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        os.chmod(directory, 0o700)

        entries = []
        for role, name, size, use in RAW_KEYS:
            path = directory / name
            write_private(path, secrets.token_bytes(size))
            entries.append(
                {
                    "role": role,
                    "kind": "raw",
                    "bytes": size,
                    "file": name,
                    "sha256": sha256_file(path),
                    "public_fingerprint": None,
                    "use": use,
                }
            )

        for role, name, use in RSA_KEYS:
            path = directory / name
            key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
            pem = key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.PKCS8,
                serialization.NoEncryption(),
            )
            write_private(path, pem)
            entries.append(
                {
                    "role": role,
                    "kind": "rsa-3072-pkcs8",
                    "bytes": 3072,
                    "file": name,
                    "sha256": sha256_file(path),
                    "public_fingerprint": public_fingerprint(key),
                    "use": use,
                }
            )
    finally:
        os.umask(umask)

    custody = {
        "schema": "m4-gate3-test-key-custody/v1",
        "production_key": False,
        "created_unix": int(time.time()),
        "host": platform.node(),
        "tool": "tools/m4_gate3_testkeys.py",
        "key_dir": portable_dir(directory),
        "key_dir_mode": "0700",
        "file_mode": "0600",
        "keys": entries,
        "device_generated": [
            {
                "role": "DS_HMAC_KEY",
                "source": "M4-PROVISIONING.md section 13.5 step 6",
                "custody": "device only; never held by the station",
            }
        ],
        "notes": [
            "Test-only material for sacrificial boards. Never use for a shipped device.",
            "The DS HMAC key is device-generated and is not part of station custody.",
            "A private key file hash proves the file was not changed after the record was written; it does not make the key secret.",
        ],
    }

    custody_path = Path(args.custody).expanduser()
    custody_path.parent.mkdir(parents=True, exist_ok=True)
    custody_path.write_text(json.dumps(custody, indent=2) + "\n")

    print(f"Wrote {len(entries)} test keys under {directory} (mode 0700, files 0600)")
    print(f"Custody record: {custody_path}")
    print("No key material is stored in the repository.")
    return 0


def validate_record(custody: dict) -> list[str]:
    errors: list[str] = []
    if custody.get("schema") != "m4-gate3-test-key-custody/v1":
        errors.append("wrong schema")
    if custody.get("production_key") is not False:
        errors.append("production_key is not false")

    entries = custody.get("keys") or []
    roles = [entry.get("role") for entry in entries]
    for role in REQUIRED_ROLES:
        if role not in roles:
            errors.append(f"missing role: {role}")
    if roles.count("DS_HMAC_KEY"):
        errors.append("the DS HMAC key must not be in station custody")

    generated = custody.get("device_generated") or []
    if not any(item.get("role") == "DS_HMAC_KEY" for item in generated):
        errors.append("the DS HMAC key is not recorded as device-generated")
    return errors


def selftest(args: argparse.Namespace) -> int:
    custody_path = Path(args.custody).expanduser()
    if not custody_path.is_file():
        print(f"FAIL  custody record not found: {custody_path}")
        return 1
    base = json.loads(custody_path.read_text())
    cases: list[tuple[str, bool, bool]] = []

    def check(name: str, expect_ok: bool, record: dict) -> None:
        cases.append((name, not validate_record(record), expect_ok))

    check("the committed record is accepted", True, base)

    mutated = json.loads(json.dumps(base))
    mutated["production_key"] = True
    check("a production key is accepted", False, mutated)

    mutated = json.loads(json.dumps(base))
    mutated["keys"] = [k for k in mutated["keys"] if k["role"] != "D_ROOT"]
    check("a missing D_ROOT is accepted", False, mutated)

    mutated = json.loads(json.dumps(base))
    mutated["keys"].append({"role": "DS_HMAC_KEY", "file": "ds.bin"})
    check("a station-held DS HMAC key is accepted", False, mutated)

    mutated = json.loads(json.dumps(base))
    mutated["device_generated"] = []
    check("a missing device-generated marker is accepted", False, mutated)

    failures = [name for name, accepted, expect in cases if accepted != expect]
    for name, accepted, expect in cases:
        verdict = "ok " if accepted == expect else "BAD"
        print(f"  {verdict} {name}: {'accepted' if accepted else 'rejected'}")
    if failures:
        print(f"\nM4-I3 test key custody selftest FAIL ({len(failures)} case(s))")
        return 1
    print(f"\nM4-I3 test key custody selftest PASS ({len(cases)} cases)")
    return 0


def verify(args: argparse.Namespace) -> int:
    custody_path = Path(args.custody).expanduser()
    directory = Path(args.dir).expanduser()

    if not custody_path.is_file():
        print(f"FAIL  custody record not found: {custody_path}")
        return 1
    if not args.record_only and not directory.is_dir():
        print(f"FAIL  key directory not found: {directory}")
        return 1

    text = custody_path.read_text()
    errors: list[str] = []
    if "BEGIN PRIVATE KEY" in text or "PRIVATE KEY-----" in text:
        errors.append("the custody record contains private key material")

    try:
        custody = json.loads(text)
    except json.JSONDecodeError as error:
        print(f"FAIL  custody record is not valid JSON: {error}")
        return 1

    entries = custody.get("keys") or []
    errors.extend(validate_record(custody))

    if args.record_only:
        if errors:
            for error in errors:
                print(f"  {error}")
            print(f"\nM4-I3 test key custody FAIL ({len(errors)} problem(s))")
            return 1
        print(
            f"M4-I3 test key custody record PASS ({len(entries)} keys, "
            "test-only, no private material, DS HMAC key device-generated)"
        )
        return 0

    if directory.stat().st_mode & 0o077:
        errors.append("the key directory is group- or world-accessible")

    for entry in entries:
        name = entry.get("file")
        path = directory / str(name)
        if not path.is_file():
            errors.append(f"missing file: {name}")
            continue
        if path.stat().st_mode & 0o077:
            errors.append(f"{name} is group- or world-accessible")
        actual = sha256_file(path)
        if actual != entry.get("sha256"):
            errors.append(f"{name}: hash does not match the custody record")

    if errors:
        for error in errors:
            print(f"  {error}")
        print(f"\nM4-I3 test key custody FAIL ({len(errors)} problem(s))")
        return 1

    print(
        f"M4-I3 test key custody PASS ({len(entries)} keys, test-only, "
        "DS HMAC key device-generated)"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)

    gen = sub.add_parser("generate")
    gen.add_argument("--dir", default=str(DEFAULT_DIR))
    gen.add_argument("--custody", default=str(DEFAULT_CUSTODY))
    gen.add_argument("--force", action="store_true")
    gen.set_defaults(func=generate)

    ver = sub.add_parser("verify")
    ver.add_argument("--custody", default=str(DEFAULT_CUSTODY))
    ver.add_argument("--dir", default=str(DEFAULT_DIR))
    ver.add_argument(
        "--record-only",
        action="store_true",
        help="check the committed record without the offline key directory",
    )
    ver.set_defaults(func=verify)

    test = sub.add_parser("selftest")
    test.add_argument("--custody", default=str(DEFAULT_CUSTODY))
    test.set_defaults(func=selftest)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
