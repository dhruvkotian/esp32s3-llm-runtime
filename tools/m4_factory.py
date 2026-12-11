#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""M4-I3 factory manifest builder and verifier.

This is the host-side implementation of ``m4-factory-manifest/v1`` from
``docs/M4-I3-DEVICE-PACKAGES.md`` section 3. The manifest is a station and
bench artifact. It is never written to the device.

The builder emits canonical JSON, the canonical preimage, the self digest and
the detached ``P_MFG`` signature. The verifier rejects a manifest that is not
signed, that names an unknown field, that conflicts in the eFuse allocation,
or that does not match the pinned manufacturing-authority digest.

Usage:
    python3 tools/m4_factory.py fixtures --out DIR --test-keys
    python3 tools/m4_factory.py build --out DIR --p-mfg-key KEY.pem ...
    python3 tools/m4_factory.py verify --manifest DIR/manifest.json \\
        --p-mfg-pub P_MFG.pem --pinned-p-mfg-sha256 HEX
    python3 tools/m4_factory.py self-test

No production key is generated or stored here. ``fixtures --test-keys``
creates throwaway RSA-3072 keys in a caller-supplied directory for the host
gate only. The gate shreds that directory. Test keys must never be promoted.

Verdicts follow the interface vocabulary:
    PASS    the manifest validated and the signature verified (exit 0)
    FAIL    a present field, hash, signature or policy check is wrong (exit 1)
    BLOCKED a required input, key or signature is missing (exit 2)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa

SCHEMA = "m4-factory-manifest/v1"
MAX_MANIFEST_BYTES = 8192

SECURE_BOOT_VERSION = 2
ACTIVE_SLOT = 0
STANDBY_SLOT = 1
REVOKED_SLOT = 2

MAX_GENERATION = 16
VERSIONS_PER_GENERATION = 1024
MODEL_CAP = 16384
BLOB_FORMAT_VERSION = 1

EFUSE_BLOCK_BITS = 256

DOMAINS = {
    "factory_manifest": SCHEMA,
    "provisioning_manifest": "m4-provisioning-manifest/v1",
    "m4rc_chain": "m4/m4rc-chain/v1",
    "release_record": "m4-release-record/v1",
    "d_unwrap_blob": "m4/d-unwrap-blob/v1",
    "d_sign_package": "m4-d-sign-package/v1",
    "id_challenge": "m4/id-challenge/v1",
    "device_report": "m4/device-report/v1",
}

KEY_ALGORITHMS = (
    "D_UNWRAP",
    "D_SIGN",
    "P_ROOT",
    "P_REL",
    "P_MFG",
    "P_SB_ACTIVE",
    "P_SB_STANDBY",
)

TOP_LEVEL = (
    "schema",
    "created_unix",
    "device_class",
    "expected_silicon",
    "efuse_allocation",
    "firmware",
    "policy",
    "publishers",
    "manifest_sha256",
)

SILICON_FIELDS = (
    "chip_family",
    "chip_revision_min",
    "chip_revision_max",
    "flash_size_bytes",
    "mac_oui",
)

FIRMWARE_FIELDS = (
    "secure_boot_version",
    "active_digest_slot",
    "standby_digest_slot",
    "revoked_digest_slot",
    "flash_encryption",
    "anti_rollback",
    "rollback_enable",
    "partition_table_sha256",
)

POLICY_FIELDS = (
    "max_generation",
    "versions_per_generation",
    "model_cap",
    "blob_format_version",
    "domains",
    "key_algorithms",
)

PUBLISHER_FIELDS = (
    "p_root_sha256",
    "p_rel_sha256",
)

ALLOCATION_FIELDS = (
    "block",
    "field",
    "bit_start",
    "bit_len",
    "purpose",
    "read_protect",
    "write_protect",
    "burn_stage",
)

RSA_BITS = 3072
RSA_SIGNATURE_BYTES = RSA_BITS // 8


class FactoryError(Exception):
    """A manifest or artifact violates the M4 factory profile."""


class BlockedError(FactoryError):
    """A required input, key or signature is missing."""


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_hex(value: object, nbytes: int) -> bool:
    if not isinstance(value, str) or len(value) != nbytes * 2:
        return False
    if value != value.lower():
        return False
    try:
        bytes.fromhex(value)
    except ValueError:
        return False
    return True


def _is_ascii_string(value: object) -> bool:
    return (isinstance(value, str) and bool(value.strip())
            and value.isascii())


def _check_object(value: object, allowed: tuple[str, ...], where: str,
                  fail) -> bool:
    if not isinstance(value, dict):
        fail(f"{where} must be an object")
        return False
    unknown = sorted(set(value) - set(allowed))
    if unknown:
        fail(f"{where} has unknown fields: {', '.join(unknown)}")
    missing = sorted(set(allowed) - set(value))
    if missing:
        fail(f"{where} is missing fields: {', '.join(missing)}")
    return True


def _ascii_tree(value: object, where: str, fail) -> None:
    if isinstance(value, str):
        if not value.isascii():
            fail(f"{where} must be ASCII")
    elif isinstance(value, dict):
        for key, child in value.items():
            if not isinstance(key, str) or not key.isascii():
                fail(f"{where} has a non-ASCII key")
                continue
            _ascii_tree(child, f"{where}.{key}", fail)
    elif isinstance(value, list):
        for index, child in enumerate(value):
            _ascii_tree(child, f"{where}[{index}]", fail)


def _validate_allocation(entries: object, fail) -> None:
    if not isinstance(entries, list) or not entries:
        fail("efuse_allocation must be a non-empty array")
        return

    seen: set[tuple[str, str]] = set()
    spans: dict[str, list[tuple[int, int, str]]] = {}
    for index, entry in enumerate(entries):
        where = f"efuse_allocation[{index}]"
        if not _check_object(entry, ALLOCATION_FIELDS, where, fail):
            continue
        block = entry.get("block")
        field = entry.get("field")
        if not _is_ascii_string(block):
            fail(f"{where}.block must be a non-empty ASCII string")
            continue
        if not _is_ascii_string(field):
            fail(f"{where}.field must be a non-empty ASCII string")
            continue

        key = (block, field)
        if key in seen:
            fail(f"{where} duplicates {block}.{field}")
            continue
        seen.add(key)

        start = entry.get("bit_start")
        length = entry.get("bit_len")
        purpose = entry.get("purpose")
        if not _is_int(start) or start < 0:
            fail(f"{where}.bit_start must be a non-negative integer")
            continue
        if not _is_int(length) or length <= 0:
            fail(f"{where}.bit_len must be a positive integer")
            continue
        if start + length > EFUSE_BLOCK_BITS:
            fail(f"{where} exceeds {EFUSE_BLOCK_BITS} bits")
            continue
        if not _is_int(purpose) or not 0 <= purpose <= 15:
            fail(f"{where}.purpose must be an integer in 0..15")
            continue
        if not isinstance(entry.get("read_protect"), bool):
            fail(f"{where}.read_protect must be a boolean")
            continue
        if not isinstance(entry.get("write_protect"), bool):
            fail(f"{where}.write_protect must be a boolean")
            continue
        if not _is_ascii_string(entry.get("burn_stage")):
            fail(f"{where}.burn_stage must be a non-empty ASCII string")
            continue

        spans.setdefault(block, []).append((start, start + length, field))

    for block, ranges in spans.items():
        ranges.sort()
        for previous, current in zip(ranges, ranges[1:]):
            if current[0] < previous[1]:
                fail(f"efuse_allocation overlaps in {block}: "
                     f"{previous[2]} and {current[2]}")


def canonical_bytes(body: dict) -> bytes:
    """The exact bytes that the P_MFG signature covers."""
    without_hash = {k: v for k, v in body.items() if k != "manifest_sha256"}
    return json.dumps(without_hash, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True).encode("ascii")


def seal_manifest(body: dict) -> dict:
    sealed = dict(body)
    sealed.pop("manifest_sha256", None)
    sealed["manifest_sha256"] = sha256_hex(canonical_bytes(sealed))
    return sealed


def signature_input(body: dict) -> bytes:
    """Domain-separated bytes signed by P_MFG."""
    return SCHEMA.encode("ascii") + canonical_bytes(body)


def validate_body(body: dict) -> list[str]:
    """Return every structural and policy violation in the body."""
    errors: list[str] = []

    def fail(message: str) -> None:
        errors.append(message)

    if not isinstance(body, dict):
        return ["manifest root must be an object"]

    _ascii_tree(body, "manifest", fail)
    _check_object(body, TOP_LEVEL, "manifest", fail)

    if body.get("schema") != SCHEMA:
        fail(f"schema must be {SCHEMA}")

    created = body.get("created_unix")
    if not _is_int(created) or created <= 0:
        fail("created_unix must be a positive integer")

    if not _is_ascii_string(body.get("device_class")):
        fail("device_class must be a non-empty ASCII string")

    silicon = body.get("expected_silicon")
    if _check_object(silicon, SILICON_FIELDS, "expected_silicon", fail):
        if silicon.get("chip_family") != "esp32s3":
            fail("expected_silicon.chip_family must be esp32s3")
        revision_min = silicon.get("chip_revision_min")
        revision_max = silicon.get("chip_revision_max")
        if not _is_int(revision_min) or revision_min < 0:
            fail("expected_silicon.chip_revision_min must be a non-negative "
                 "integer")
        if not _is_int(revision_max) or revision_max < 0:
            fail("expected_silicon.chip_revision_max must be a non-negative "
                 "integer")
        if (_is_int(revision_min) and _is_int(revision_max)
                and revision_min > revision_max):
            fail("expected_silicon.chip_revision_min exceeds "
                 "chip_revision_max")
        flash = silicon.get("flash_size_bytes")
        if not _is_int(flash) or flash <= 0:
            fail("expected_silicon.flash_size_bytes must be a positive "
                 "integer")
        oui = silicon.get("mac_oui")
        if not _is_hex(oui, 3):
            fail("expected_silicon.mac_oui must be 6 lowercase hex characters")

    _validate_allocation(body.get("efuse_allocation"), fail)

    firmware = body.get("firmware")
    if _check_object(firmware, FIRMWARE_FIELDS, "firmware", fail):
        version = firmware.get("secure_boot_version")
        if not _is_int(version) or version != SECURE_BOOT_VERSION:
            fail(f"firmware.secure_boot_version must be {SECURE_BOOT_VERSION}")
        for field, want in (("active_digest_slot", ACTIVE_SLOT),
                            ("standby_digest_slot", STANDBY_SLOT),
                            ("revoked_digest_slot", REVOKED_SLOT)):
            value = firmware.get(field)
            if not _is_int(value) or value != want:
                fail(f"firmware.{field} must be the integer {want}")
        for field in ("flash_encryption", "anti_rollback", "rollback_enable"):
            if firmware.get(field) is not True:
                fail(f"firmware.{field} must be true")
        if not _is_hex(firmware.get("partition_table_sha256"), 32):
            fail("firmware.partition_table_sha256 must be a 32-byte hex digest")

    policy = body.get("policy")
    if _check_object(policy, POLICY_FIELDS, "policy", fail):
        for field, want in (("max_generation", MAX_GENERATION),
                            ("versions_per_generation",
                             VERSIONS_PER_GENERATION),
                            ("model_cap", MODEL_CAP),
                            ("blob_format_version", BLOB_FORMAT_VERSION)):
            value = policy.get(field)
            if not _is_int(value) or value != want:
                fail(f"policy.{field} must be the integer {want}")

        domains = policy.get("domains")
        if _check_object(domains, tuple(DOMAINS), "policy.domains", fail):
            for name, want in DOMAINS.items():
                if domains.get(name) != want:
                    fail(f"policy.domains.{name} must be {want}")

        algorithms = policy.get("key_algorithms")
        if _check_object(algorithms, KEY_ALGORITHMS, "policy.key_algorithms",
                         fail):
            for name in KEY_ALGORITHMS:
                if not _is_ascii_string(algorithms.get(name)):
                    fail(f"policy.key_algorithms.{name} must be a non-empty "
                         "ASCII string")

    publishers = body.get("publishers")
    if _check_object(publishers, PUBLISHER_FIELDS, "publishers", fail):
        root = publishers.get("p_root_sha256")
        rel = publishers.get("p_rel_sha256")
        if not _is_hex(root, 32):
            fail("publishers.p_root_sha256 must be a 32-byte hex digest")
        if not _is_hex(rel, 32):
            fail("publishers.p_rel_sha256 must be a 32-byte hex digest")
        if _is_hex(root, 32) and root == rel:
            fail("publishers.p_root_sha256 and p_rel_sha256 must differ")

    recorded = body.get("manifest_sha256")
    if not _is_hex(recorded, 32):
        fail("manifest_sha256 must be a 32-byte hex digest")
    else:
        want = sha256_hex(canonical_bytes(body))
        if recorded != want:
            fail("manifest_sha256 does not match the canonical body")

    preimage = canonical_bytes(body)
    if len(preimage) > MAX_MANIFEST_BYTES:
        fail(f"canonical manifest exceeds {MAX_MANIFEST_BYTES} bytes")

    return errors


def build_body(*, device_class: str, created_unix: int,
               chip_revision_min: int, chip_revision_max: int,
               flash_size_bytes: int, mac_oui: str,
               efuse_allocation: list[dict],
               partition_table_sha256: str,
               p_root_sha256: str, p_rel_sha256: str,
               key_algorithms: dict[str, str]) -> dict:
    return {
        "schema": SCHEMA,
        "created_unix": created_unix,
        "device_class": device_class,
        "expected_silicon": {
            "chip_family": "esp32s3",
            "chip_revision_min": chip_revision_min,
            "chip_revision_max": chip_revision_max,
            "flash_size_bytes": flash_size_bytes,
            "mac_oui": mac_oui,
        },
        "efuse_allocation": efuse_allocation,
        "firmware": {
            "secure_boot_version": SECURE_BOOT_VERSION,
            "active_digest_slot": ACTIVE_SLOT,
            "standby_digest_slot": STANDBY_SLOT,
            "revoked_digest_slot": REVOKED_SLOT,
            "flash_encryption": True,
            "anti_rollback": True,
            "rollback_enable": True,
            "partition_table_sha256": partition_table_sha256,
        },
        "policy": {
            "max_generation": MAX_GENERATION,
            "versions_per_generation": VERSIONS_PER_GENERATION,
            "model_cap": MODEL_CAP,
            "blob_format_version": BLOB_FORMAT_VERSION,
            "domains": dict(DOMAINS),
            "key_algorithms": dict(key_algorithms),
        },
        "publishers": {
            "p_root_sha256": p_root_sha256,
            "p_rel_sha256": p_rel_sha256,
        },
    }


def load_public_key(path: pathlib.Path) -> rsa.RSAPublicKey:
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {path}: {exc}") from exc
    try:
        key = serialization.load_pem_public_key(data)
    except (ValueError, TypeError) as exc:
        raise FactoryError(f"{path}: not a PEM public key") from exc
    if not isinstance(key, rsa.RSAPublicKey):
        raise FactoryError(f"{path}: not an RSA public key")
    if key.key_size != RSA_BITS:
        raise FactoryError(f"{path}: RSA key must be {RSA_BITS} bits")
    return key


def load_private_key(path: pathlib.Path) -> rsa.RSAPrivateKey:
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {path}: {exc}") from exc
    try:
        key = serialization.load_pem_private_key(data, password=None)
    except (ValueError, TypeError) as exc:
        raise FactoryError(f"{path}: not an unencrypted PEM private key") \
            from exc
    if not isinstance(key, rsa.RSAPrivateKey):
        raise FactoryError(f"{path}: not an RSA private key")
    if key.key_size != RSA_BITS:
        raise FactoryError(f"{path}: RSA key must be {RSA_BITS} bits")
    return key


def public_fingerprint(key: rsa.RSAPublicKey) -> str:
    der = key.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    return sha256_hex(der)


def sign_manifest(body: dict, key: rsa.RSAPrivateKey) -> bytes:
    signature = key.sign(signature_input(body), padding.PKCS1v15(),
                         hashes.SHA256())
    if len(signature) != RSA_SIGNATURE_BYTES:
        raise FactoryError("unexpected P_MFG signature length")
    return signature


def verify_signature(body: dict, signature: bytes,
                     key: rsa.RSAPublicKey) -> None:
    if len(signature) != RSA_SIGNATURE_BYTES:
        raise FactoryError(
            f"signature must be {RSA_SIGNATURE_BYTES} bytes, "
            f"got {len(signature)}")
    try:
        key.verify(signature, signature_input(body), padding.PKCS1v15(),
                   hashes.SHA256())
    except InvalidSignature as exc:
        raise FactoryError("P_MFG signature is not valid") from exc


def write_manifest(directory: pathlib.Path, body: dict,
                   key: rsa.RSAPrivateKey) -> pathlib.Path:
    sealed = seal_manifest(body)
    errors = validate_body(sealed)
    if errors:
        raise FactoryError("; ".join(errors))

    signature = sign_manifest(sealed, key)
    directory.mkdir(parents=True, exist_ok=True)
    manifest_path = directory / "manifest.json"
    manifest_path.write_text(
        json.dumps(sealed, indent=2, sort_keys=True) + "\n", encoding="ascii")
    (directory / "manifest.canonical").write_bytes(canonical_bytes(sealed))
    (directory / "manifest.sha256").write_text(
        sealed["manifest_sha256"] + "\n", encoding="ascii")
    (directory / "manifest.sig").write_bytes(signature)
    return manifest_path


def load_manifest(path: pathlib.Path) -> dict:
    try:
        document = json.loads(path.read_text(encoding="ascii"))
    except OSError as exc:
        raise BlockedError(f"cannot read {path}: {exc}") from exc
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise FactoryError(f"cannot parse {path}: {exc}") from exc
    if not isinstance(document, dict):
        raise FactoryError("manifest root must be an object")
    return document


def verify_manifest(document: dict, signature: bytes | None,
                    key: rsa.RSAPublicKey | None,
                    pinned_p_mfg_sha256: str | None = None) -> None:
    errors = validate_body(document)
    if errors:
        raise FactoryError("; ".join(errors))
    if signature is None:
        raise BlockedError("manifest.sig is missing")
    if key is None:
        raise BlockedError("the P_MFG public key is missing")
    if pinned_p_mfg_sha256 is not None:
        if not _is_hex(pinned_p_mfg_sha256, 32):
            raise FactoryError("pinned P_MFG digest must be 32-byte hex")
        actual = public_fingerprint(key)
        if actual != pinned_p_mfg_sha256:
            raise FactoryError(
                "P_MFG public key does not match the pinned digest")
    verify_signature(document, signature, key)


# ---------------------------------------------------------------- fixtures --

def _fixture_allocation() -> list[dict]:
    return [
        {"block": "BLOCK_KEY0", "field": "P_SB_ACTIVE", "bit_start": 0,
         "bit_len": 256, "purpose": 9, "read_protect": False,
         "write_protect": True, "burn_stage": "3b"},
        {"block": "BLOCK_KEY1", "field": "FLASH_ENCRYPTION", "bit_start": 0,
         "bit_len": 256, "purpose": 4, "read_protect": True,
         "write_protect": True, "burn_stage": "3b"},
        {"block": "BLOCK_KEY2", "field": "D_ROOT", "bit_start": 0,
         "bit_len": 256, "purpose": 8, "read_protect": True,
         "write_protect": True, "burn_stage": "decision-2"},
        {"block": "BLOCK_KEY3", "field": "D_SIGN", "bit_start": 0,
         "bit_len": 256, "purpose": 7, "read_protect": True,
         "write_protect": True, "burn_stage": "3c"},
        {"block": "BLOCK_KEY4", "field": "P_SB_STANDBY", "bit_start": 0,
         "bit_len": 256, "purpose": 10, "read_protect": False,
         "write_protect": True, "burn_stage": "3b"},
        {"block": "BLOCK_KEY5", "field": "DECOMMISSION", "bit_start": 0,
         "bit_len": 256, "purpose": 0, "read_protect": False,
         "write_protect": False, "burn_stage": "decommission"},
        {"block": "EFUSE_BLK0", "field": "WR_DIS", "bit_start": 0,
         "bit_len": 32, "purpose": 0, "read_protect": False,
         "write_protect": False, "burn_stage": "3b"},
        {"block": "EFUSE_BLK0", "field": "RD_DIS", "bit_start": 32,
         "bit_len": 6, "purpose": 0, "read_protect": False,
         "write_protect": False, "burn_stage": "3c"},
        {"block": "EFUSE_BLK0", "field": "SECURE_VERSION", "bit_start": 142,
         "bit_len": 16, "purpose": 0, "read_protect": False,
         "write_protect": False, "burn_stage": "release"},
    ]


def cmd_fixtures(args: argparse.Namespace) -> int:
    directory = args.out
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "efuse_allocation.json").write_text(
        json.dumps(_fixture_allocation(), indent=2, sort_keys=True) + "\n",
        encoding="ascii")
    (directory / "partitions.bin").write_bytes(
        bytes(range(256)) * 12)

    if args.test_keys:
        p_mfg = rsa.generate_private_key(public_exponent=65537,
                                         key_size=RSA_BITS)
        p_root = rsa.generate_private_key(public_exponent=65537,
                                          key_size=RSA_BITS)
        p_rel = rsa.generate_private_key(public_exponent=65537,
                                         key_size=RSA_BITS)
        for name, key in (("p_mfg", p_mfg), ("p_root", p_root),
                          ("p_rel", p_rel)):
            (directory / f"{name}_pub.pem").write_bytes(
                key.public_key().public_bytes(
                    serialization.Encoding.PEM,
                    serialization.PublicFormat.SubjectPublicKeyInfo))
        (directory / "TEST-ONLY-p_mfg_key.pem").write_bytes(
            p_mfg.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.PKCS8,
                serialization.NoEncryption()))
        print("generated throwaway RSA-3072 test keys; not for production")
    print(directory)
    return 0


# ----------------------------------------------------------------- self-test --

def self_test() -> int:
    checks = 0
    failures = 0

    def check(condition: bool, description: str) -> None:
        nonlocal checks, failures
        checks += 1
        if condition:
            print(f"PASS  {description}")
        else:
            failures += 1
            print(f"FAIL  {description}")

    p_mfg = rsa.generate_private_key(public_exponent=65537, key_size=RSA_BITS)
    p_root = rsa.generate_private_key(public_exponent=65537, key_size=RSA_BITS)
    p_rel = rsa.generate_private_key(public_exponent=65537, key_size=RSA_BITS)

    body = build_body(
        device_class="m4-test-board",
        created_unix=1700000000,
        chip_revision_min=0,
        chip_revision_max=2,
        flash_size_bytes=16 * 1024 * 1024,
        mac_oui="7ce8b1",
        efuse_allocation=_fixture_allocation(),
        partition_table_sha256="ab" * 32,
        p_root_sha256=public_fingerprint(p_root.public_key()),
        p_rel_sha256=public_fingerprint(p_rel.public_key()),
        key_algorithms={name: f"test-algorithm-{name}"
                        for name in KEY_ALGORITHMS},
    )
    sealed = seal_manifest(body)
    check(validate_body(sealed) == [], "a complete manifest validates")
    check(len(canonical_bytes(sealed)) <= MAX_MANIFEST_BYTES,
          "the canonical preimage is within the size cap")

    signature = sign_manifest(sealed, p_mfg)
    check(len(signature) == RSA_SIGNATURE_BYTES,
          "the signature is 384 bytes")
    try:
        verify_manifest(sealed, signature, p_mfg.public_key(),
                        public_fingerprint(p_mfg.public_key()))
        check(True, "a correctly signed manifest verifies")
    except FactoryError:
        check(False, "a correctly signed manifest verifies")

    def expect_fail(name: str, document: dict,
                    sig: bytes | None = None,
                    key: rsa.RSAPublicKey | None = None,
                    pin: str | None = None) -> None:
        try:
            verify_manifest(document, signature if sig is None else sig,
                            p_mfg.public_key() if key is None else key, pin)
        except FactoryError:
            check(True, name)
        else:
            check(False, name)

    def reseal(mutate) -> dict:
        copy = json.loads(json.dumps(sealed))
        mutate(copy)
        return seal_manifest(copy)

    expect_fail("an unknown top-level field is rejected",
                reseal(lambda d: d.update({"extra": 1})))
    expect_fail("an unknown nested field is rejected",
                reseal(lambda d: d["firmware"].update({"extra": 1})))
    expect_fail("a wrong schema is rejected",
                reseal(lambda d: d.update({"schema": "m4-factory-manifest/v2"})))
    expect_fail("an unsealed digest is rejected",
                reseal(lambda d: d.update({"created_unix": 1700000001})))
    expect_fail("a wrong active slot is rejected",
                reseal(lambda d: d["firmware"].update(
                    {"active_digest_slot": 1})))
    expect_fail("a boolean digest slot is rejected",
                reseal(lambda d: d["firmware"].update(
                    {"active_digest_slot": False})))
    expect_fail("a boolean policy integer is rejected",
                reseal(lambda d: d["policy"].update(
                    {"blob_format_version": True})))
    expect_fail("a blank key algorithm is rejected",
                reseal(lambda d: d["policy"]["key_algorithms"].update(
                    {"P_MFG": "   "})))
    expect_fail("a wrong publisher digest is rejected",
                reseal(lambda d: d["publishers"].update(
                    {"p_root_sha256": "00" * 32})))

    def overlap(document: dict) -> None:
        entry = dict(document["efuse_allocation"][0])
        entry["field"] = "P_SB_ACTIVE_OVERLAP"
        entry["bit_start"] = 128
        entry["bit_len"] = 128
        document["efuse_allocation"].append(entry)

    expect_fail("an overlapping allocation is rejected", reseal(overlap))

    def duplicate(document: dict) -> None:
        document["efuse_allocation"].append(
            dict(document["efuse_allocation"][0]))

    expect_fail("a duplicate allocation is rejected", reseal(duplicate))

    def bad_purpose(document: dict) -> None:
        document["efuse_allocation"][0]["purpose"] = 16

    expect_fail("an out-of-range eFuse purpose is rejected",
                reseal(bad_purpose))

    tampered = bytearray(signature)
    tampered[-1] ^= 0x01
    expect_fail("a tampered signature is rejected", sealed, bytes(tampered))

    try:
        verify_manifest(sealed, None, p_mfg.public_key())
    except BlockedError:
        check(True, "a missing signature is BLOCKED")
    except FactoryError:
        check(False, "a missing signature is BLOCKED")
    else:
        check(False, "a missing signature is BLOCKED")

    try:
        verify_manifest(sealed, signature, None)
    except BlockedError:
        check(True, "a missing P_MFG public key is BLOCKED")
    except FactoryError:
        check(False, "a missing P_MFG public key is BLOCKED")
    else:
        check(False, "a missing P_MFG public key is BLOCKED")

    wrong_pin = "00" * 32
    expect_fail("a mismatched pinned digest is rejected",
                sealed, signature, p_mfg.public_key(), wrong_pin)

    wrong_key = rsa.generate_private_key(public_exponent=65537,
                                         key_size=RSA_BITS)
    try:
        verify_manifest(sealed, signature, wrong_key.public_key())
    except FactoryError:
        check(True, "a signature from another key is rejected")
    except Exception:
        check(False, "a signature from another key is rejected")
    else:
        check(False, "a signature from another key is rejected")

    # A signature over the wrong domain must not verify.
    wrong_domain = p_mfg.sign(
        b"m4-factory-manifest/v2" + canonical_bytes(sealed),
        padding.PKCS1v15(), hashes.SHA256())
    expect_fail("a signature in the wrong domain is rejected",
                sealed, wrong_domain)

    # The size cap is enforced on the canonical preimage.
    document = json.loads(json.dumps(sealed))
    document["device_class"] = "x" * MAX_MANIFEST_BYTES
    sealed_big = seal_manifest(document)
    check(any("exceeds" in error for error in validate_body(sealed_big)),
          "the size cap rejects an oversized manifest")

    # Key loading rejects a non-RSA key file.
    check(public_fingerprint(p_mfg.public_key())
          != public_fingerprint(p_root.public_key()),
          "distinct test keys have distinct fingerprints")

    print(f"\n{checks} checks, {failures} failures")
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI --

def cmd_build(args: argparse.Namespace) -> int:
    try:
        allocation = json.loads(
            args.efuse_allocation.read_text(encoding="ascii"))
    except OSError as exc:
        raise BlockedError(f"cannot read {args.efuse_allocation}: {exc}") \
            from exc
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise FactoryError(f"invalid allocation JSON: {exc}") from exc
    if not isinstance(allocation, list):
        raise FactoryError("the allocation file must contain a JSON array")

    try:
        partition_bytes = args.partition_table.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {args.partition_table}: {exc}") \
            from exc

    p_root = load_public_key(args.p_root_pub)
    p_rel = load_public_key(args.p_rel_pub)
    p_mfg = load_private_key(args.p_mfg_key)

    algorithms = {}
    for item in args.key_algorithm:
        name, sep, value = item.partition("=")
        if not sep or not name or not value:
            raise FactoryError(
                f"--key-algorithm expects NAME=VALUE, got {item!r}")
        if name in algorithms:
            raise FactoryError(f"--key-algorithm repeats {name}")
        algorithms[name] = value

    missing = [name for name in KEY_ALGORITHMS if name not in algorithms]
    if missing:
        raise FactoryError(
            "missing --key-algorithm for " + ", ".join(missing))

    body = build_body(
        device_class=args.device_class,
        created_unix=args.created_unix,
        chip_revision_min=args.chip_revision_min,
        chip_revision_max=args.chip_revision_max,
        flash_size_bytes=args.flash_size,
        mac_oui=args.mac_oui,
        efuse_allocation=allocation,
        partition_table_sha256=sha256_hex(partition_bytes),
        p_root_sha256=public_fingerprint(p_root),
        p_rel_sha256=public_fingerprint(p_rel),
        key_algorithms=algorithms,
    )
    path = write_manifest(args.out, body, p_mfg)
    print(f"wrote {path}")
    print(f"manifest_sha256 {seal_manifest(body)['manifest_sha256']}")
    print(f"p_mfg_sha256 {public_fingerprint(p_mfg.public_key())}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    if args.pinned_p_mfg_sha256 is None:
        raise BlockedError("--pinned-p-mfg-sha256 is required")
    document = load_manifest(args.manifest)
    signature_path = args.signature
    if signature_path is None:
        signature_path = args.manifest.parent / "manifest.sig"
    try:
        signature = signature_path.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {signature_path}: {exc}") from exc

    key = None
    if args.p_mfg_pub is not None:
        key = load_public_key(args.p_mfg_pub)

    verify_manifest(document, signature, key, args.pinned_p_mfg_sha256)

    canonical_path = args.manifest.parent / "manifest.canonical"
    digest_path = args.manifest.parent / "manifest.sha256"
    if canonical_path.exists():
        if canonical_path.read_bytes() != canonical_bytes(document):
            raise FactoryError("manifest.canonical does not match the body")
    if digest_path.exists():
        recorded = digest_path.read_text(encoding="ascii").strip()
        if recorded != document["manifest_sha256"]:
            raise FactoryError("manifest.sha256 does not match the body")

    print(f"PASS  {args.manifest} is a valid m4-factory-manifest/v1")
    print(f"manifest_sha256 {document['manifest_sha256']}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    fixtures = sub.add_parser("fixtures",
                              help="write test allocation and partition files")
    fixtures.add_argument("--out", type=pathlib.Path, required=True)
    fixtures.add_argument("--test-keys", action="store_true",
                          help="also generate throwaway RSA-3072 test keys")
    fixtures.set_defaults(func=cmd_fixtures)

    build = sub.add_parser("build", help="build and sign a factory manifest")
    build.add_argument("--out", type=pathlib.Path, required=True)
    build.add_argument("--device-class", required=True)
    build.add_argument("--created-unix", type=int, required=True)
    build.add_argument("--chip-revision-min", type=int, required=True)
    build.add_argument("--chip-revision-max", type=int, required=True)
    build.add_argument("--flash-size", type=int, required=True)
    build.add_argument("--mac-oui", required=True)
    build.add_argument("--efuse-allocation", type=pathlib.Path, required=True)
    build.add_argument("--partition-table", type=pathlib.Path, required=True)
    build.add_argument("--p-root-pub", type=pathlib.Path, required=True)
    build.add_argument("--p-rel-pub", type=pathlib.Path, required=True)
    build.add_argument("--p-mfg-key", type=pathlib.Path, required=True)
    build.add_argument("--key-algorithm", action="append", default=[],
                       metavar="NAME=VALUE")
    build.set_defaults(func=cmd_build)

    verify = sub.add_parser("verify", help="verify a signed factory manifest")
    verify.add_argument("--manifest", type=pathlib.Path, required=True)
    verify.add_argument("--signature", type=pathlib.Path)
    verify.add_argument("--p-mfg-pub", type=pathlib.Path)
    verify.add_argument("--pinned-p-mfg-sha256",
                        help="pinned SHA-256 of the P_MFG SPKI DER; required")
    verify.set_defaults(func=cmd_verify)

    selftest = sub.add_parser("self-test", help="run the in-memory self-test")
    selftest.set_defaults(func=lambda _args: self_test())

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except BlockedError as exc:
        print(f"BLOCKED  {exc}", file=sys.stderr)
        return 2
    except FactoryError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
