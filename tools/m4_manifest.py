#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""M4-I3 provisioning manifest and key-generation tooling.

This is the host-side record builder for the provisioning ledger. It does not
generate production keys, does not sign anything and does not touch a board.
It builds one canonical, self-describing manifest from the artifacts the
station already has:

  - the device identity (public keys, blob header and blob hash)
  - the eFuse summary hash
  - G_hw, the release record generation and the model floor
  - the Secure Boot digest indices

The manifest is the object that a station signs with P_REL in a later work
package. Keeping the canonical bytes stable is a prerequisite for that step.

Usage:
    python3 tools/m4_manifest.py build --out DIR ...
    python3 tools/m4_manifest.py verify --manifest DIR/manifest.json
    python3 tools/m4_manifest.py self-test

No production key is created here. The self-test uses a committed test public
key and a synthetic blob so the canonicalisation, hashing and rejection rules
can run in CI without a board or an HSM.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys

SCHEMA = "m4-provisioning-manifest/v1"
LIFECYCLE_STATE = "provisioned"

M4_MAX_GENERATION = 16
M4_VERSIONS_PER_GENERATION = 1024
M4_MODEL_CAP = 16384

BLOB_MAGIC = b"M4UB"
BLOB_FORMAT_VERSION = 1
BLOB_DEVICE_KEY_GENERATION = 1
BLOB_KEY_ALGORITHM_RSA3072_PKCS8 = 1
BLOB_HEADER_BYTES = 28
BLOB_TAG_BYTES = 16
BLOB_NONCE_BYTES = 12
BLOB_MAX_CIPHERTEXT = 2048
BLOB_MIN_CIPHERTEXT = 1

SECURE_BOOT_ACTIVE_SLOT = 0
SECURE_BOOT_STANDBY_SLOT = 1
SECURE_BOOT_REVOKED_SLOT = 2

HEX_DIGEST_BYTES = 32
D_ID_BYTES = 16


class ManifestError(Exception):
    """A manifest or artifact violates the M4 profile."""


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _is_hex(value: object, nbytes: int) -> bool:
    if not isinstance(value, str) or len(value) != nbytes * 2:
        return False
    try:
        bytes.fromhex(value)
    except ValueError:
        return False
    return True


def _is_mac(value: object) -> bool:
    if not isinstance(value, str):
        return False
    parts = value.split(":")
    if len(parts) != 6:
        return False
    for part in parts:
        if len(part) != 2:
            return False
        try:
            int(part, 16)
        except ValueError:
            return False
    return True


def _is_pem_public_key(value: object) -> bool:
    if not isinstance(value, str):
        return False
    text = value.strip()
    return (text.startswith("-----BEGIN PUBLIC KEY-----")
            and text.endswith("-----END PUBLIC KEY-----")
            and "-----END PUBLIC KEY-----" in text)


def align_up(value: int, unit: int = 16) -> int:
    return (value + unit - 1) // unit * unit


def parse_blob(data: bytes) -> dict:
    """Parse one stored D_UNWRAP record (section 3.4.1)."""
    if len(data) < BLOB_HEADER_BYTES + BLOB_TAG_BYTES:
        raise ManifestError("blob is shorter than the header plus tag")
    if data[0:4] != BLOB_MAGIC:
        raise ManifestError("blob magic is not M4UB")

    format_version = int.from_bytes(data[4:6], "big")
    device_key_generation = int.from_bytes(data[6:8], "big")
    key_algorithm = data[8]
    flags = data[9]
    nonce = data[10:22]
    reserved = int.from_bytes(data[22:24], "big")
    ciphertext_len = int.from_bytes(data[24:28], "big")

    if format_version != BLOB_FORMAT_VERSION:
        raise ManifestError(
            f"blob format_version is {format_version}, expected "
            f"{BLOB_FORMAT_VERSION}")
    if device_key_generation != BLOB_DEVICE_KEY_GENERATION:
        raise ManifestError(
            f"blob device_key_generation is {device_key_generation}, "
            f"expected {BLOB_DEVICE_KEY_GENERATION}")
    if key_algorithm != BLOB_KEY_ALGORITHM_RSA3072_PKCS8:
        raise ManifestError("blob key_algorithm is not RSA-3072 PKCS#8")
    if flags != 0:
        raise ManifestError("blob flags must be 0")
    if reserved != 0:
        raise ManifestError("blob reserved field must be 0")
    if not (BLOB_MIN_CIPHERTEXT <= ciphertext_len <= BLOB_MAX_CIPHERTEXT):
        raise ManifestError(
            f"blob ciphertext_len {ciphertext_len} is outside "
            f"{BLOB_MIN_CIPHERTEXT}..{BLOB_MAX_CIPHERTEXT}")
    if nonce == bytes(BLOB_NONCE_BYTES):
        raise ManifestError("blob nonce is all zero")

    blob_len = BLOB_HEADER_BYTES + ciphertext_len + BLOB_TAG_BYTES
    stored_len = align_up(blob_len)
    if len(data) != stored_len:
        raise ManifestError(
            f"stored blob is {len(data)} bytes, expected {stored_len} "
            f"(L_blob={blob_len})")
    if any(byte != 0 for byte in data[blob_len:stored_len]):
        raise ManifestError("blob padding is not zero")

    return {
        "format_version": format_version,
        "device_key_generation": device_key_generation,
        "key_algorithm": key_algorithm,
        "ciphertext_len": ciphertext_len,
        "nonce": nonce.hex(),
        "blob_len": blob_len,
        "stored_len": stored_len,
        "blob_sha256": sha256_hex(data),
    }


def expected_model_range(release_generation: int) -> tuple[int, int]:
    floor = release_generation * M4_VERSIONS_PER_GENERATION
    return floor, min(floor + M4_VERSIONS_PER_GENERATION - 1, M4_MODEL_CAP)


def build_body(*, device_class: str, device_mac: str,
               efuse_summary_sha256: str, g_hw: int,
               model_version: int,
               secure_boot_active_digest_sha256: str,
               secure_boot_standby_digest_sha256: str,
               d_unwrap_public_pem: str, d_id_public_pem: str,
               blob: dict, station_id: str,
               provisioned_unix: int) -> dict:
    release_generation = model_version // M4_VERSIONS_PER_GENERATION
    model_floor = release_generation * M4_VERSIONS_PER_GENERATION
    model_min, model_max = expected_model_range(release_generation)
    return {
        "schema": SCHEMA,
        "lifecycle_state": LIFECYCLE_STATE,
        "device_class": device_class,
        "device_mac": device_mac,
        "station_id": station_id,
        "provisioned_unix": provisioned_unix,
        "efuse_summary_sha256": efuse_summary_sha256,
        "generation": {
            "security_generation": g_hw,
            "release_record_generation": release_generation,
            "min_security_generation": release_generation,
            "model_floor": model_floor,
            "model_version_min": model_min,
            "model_version_max": model_max,
            "terminal": g_hw == M4_MAX_GENERATION,
        },
        "model_version": model_version,
        "secure_boot": {
            "active_slot": SECURE_BOOT_ACTIVE_SLOT,
            "standby_slot": SECURE_BOOT_STANDBY_SLOT,
            "revoked_slot": SECURE_BOOT_REVOKED_SLOT,
            "active_digest_sha256": secure_boot_active_digest_sha256,
            "standby_digest_sha256": secure_boot_standby_digest_sha256,
        },
        "keys": {
            "d_unwrap_public_pem": d_unwrap_public_pem,
            "d_unwrap_public_sha256": sha256_hex(
                d_unwrap_public_pem.encode("utf-8")),
            "d_id_public_pem": d_id_public_pem,
            "d_id_public_sha256": sha256_hex(
                d_id_public_pem.encode("utf-8")),
            "d_id": sha256_hex(d_id_public_pem.encode("utf-8"))[:D_ID_BYTES * 2],
        },
        "d_unwrap_blob": dict(blob),
    }


def canonical_bytes(body: dict) -> bytes:
    """The exact bytes that a later P_REL signature covers.

    The manifest_sha256 field is derived and is never part of its own input.
    """
    without_hash = {k: v for k, v in body.items() if k != "manifest_sha256"}
    return json.dumps(without_hash, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True).encode("ascii")


def seal_manifest(body: dict) -> dict:
    sealed = dict(body)
    sealed.pop("manifest_sha256", None)
    sealed["manifest_sha256"] = sha256_hex(canonical_bytes(sealed))
    return sealed


def validate_body(body: dict) -> list[str]:
    errors: list[str] = []

    def fail(message: str) -> None:
        errors.append(message)

    if body.get("schema") != SCHEMA:
        fail(f"schema must be {SCHEMA}")
    if body.get("lifecycle_state") != LIFECYCLE_STATE:
        fail(f"lifecycle_state must be {LIFECYCLE_STATE}")

    for field in ("device_class", "station_id"):
        value = body.get(field)
        if not isinstance(value, str) or not value.strip():
            fail(f"{field} must be a non-empty string")
    if not _is_mac(body.get("device_mac")):
        fail("device_mac must be aa:bb:cc:dd:ee:ff")
    if not _is_hex(body.get("efuse_summary_sha256"), HEX_DIGEST_BYTES):
        fail("efuse_summary_sha256 must be a 32-byte hex digest")

    provisioned = body.get("provisioned_unix")
    if not isinstance(provisioned, int) or isinstance(provisioned, bool):
        fail("provisioned_unix must be an integer")
    elif provisioned <= 0:
        fail("provisioned_unix must be positive")

    generation = body.get("generation")
    if not isinstance(generation, dict):
        fail("generation must be an object")
        generation = {}

    # The legacy revision 1 block is rejected, not accepted as an alias.
    for legacy in ("floor", "release_key_generation"):
        if legacy in generation:
            fail(f"generation.{legacy} is the legacy field; use "
                 f"release_record_generation and model_floor")

    g_hw = generation.get("security_generation")
    if not isinstance(g_hw, int) or isinstance(g_hw, bool) or not (
            0 <= g_hw <= M4_MAX_GENERATION):
        fail(f"security_generation must be 0..{M4_MAX_GENERATION}")
        g_hw = 0

    model_version = body.get("model_version")
    release_generation = None
    if not isinstance(model_version, int) or isinstance(model_version, bool):
        fail("model_version must be an integer")
    elif not (M4_VERSIONS_PER_GENERATION <= model_version <= M4_MODEL_CAP):
        fail(f"model_version {model_version} is outside "
             f"{M4_VERSIONS_PER_GENERATION}..{M4_MODEL_CAP}")
    else:
        release_generation = model_version // M4_VERSIONS_PER_GENERATION
        model_floor = release_generation * M4_VERSIONS_PER_GENERATION
        model_min, model_max = expected_model_range(release_generation)
        if model_version < g_hw * M4_VERSIONS_PER_GENERATION:
            fail(f"model_version {model_version} is below "
                 f"C(G_hw)={g_hw * M4_VERSIONS_PER_GENERATION}")
        expected = {
            "release_record_generation": release_generation,
            "min_security_generation": release_generation,
            "model_floor": model_floor,
            "model_version_min": model_min,
            "model_version_max": model_max,
            "terminal": g_hw == M4_MAX_GENERATION,
        }
        for field, want in expected.items():
            got = generation.get(field)
            if got != want:
                fail(f"generation.{field} is {got!r}, expected {want!r}")

    if release_generation is None and \
            generation.get("terminal") != (g_hw == M4_MAX_GENERATION):
        fail(f"generation.terminal is {generation.get('terminal')!r}, "
             f"expected {g_hw == M4_MAX_GENERATION!r}")

    secure_boot = body.get("secure_boot")
    if not isinstance(secure_boot, dict):
        fail("secure_boot must be an object")
        secure_boot = {}
    slot_expectations = {
        "active_slot": SECURE_BOOT_ACTIVE_SLOT,
        "standby_slot": SECURE_BOOT_STANDBY_SLOT,
        "revoked_slot": SECURE_BOOT_REVOKED_SLOT,
    }
    for field, want in slot_expectations.items():
        if secure_boot.get(field) != want:
            fail(f"secure_boot.{field} is {secure_boot.get(field)!r}, "
                 f"expected {want!r}")
    for field in ("active_digest_sha256", "standby_digest_sha256"):
        if not _is_hex(secure_boot.get(field), HEX_DIGEST_BYTES):
            fail(f"secure_boot.{field} must be a 32-byte hex digest")

    keys = body.get("keys")
    if not isinstance(keys, dict):
        fail("keys must be an object")
        keys = {}
    for stem in ("d_unwrap", "d_id"):
        pem = keys.get(f"{stem}_public_pem")
        digest = keys.get(f"{stem}_public_sha256")
        if not _is_pem_public_key(pem):
            fail(f"keys.{stem}_public_pem is not a public-key PEM")
        else:
            want = sha256_hex(pem.encode("utf-8"))
            if digest != want:
                fail(f"keys.{stem}_public_sha256 does not match the PEM")
    d_id = keys.get("d_id")
    d_id_pem = keys.get("d_id_public_pem")
    if not _is_hex(d_id, D_ID_BYTES):
        fail(f"keys.d_id must be {D_ID_BYTES} bytes of hex")
    elif _is_pem_public_key(d_id_pem):
        want = sha256_hex(d_id_pem.encode("utf-8"))[:D_ID_BYTES * 2]
        if d_id != want:
            fail("keys.d_id does not match the D_SIGN public key")

    blob = body.get("d_unwrap_blob")
    if not isinstance(blob, dict):
        fail("d_unwrap_blob must be an object")
        blob = {}
    if blob.get("format_version") != BLOB_FORMAT_VERSION:
        fail(f"d_unwrap_blob.format_version must be {BLOB_FORMAT_VERSION}")
    if blob.get("device_key_generation") != BLOB_DEVICE_KEY_GENERATION:
        fail("d_unwrap_blob.device_key_generation must be "
             f"{BLOB_DEVICE_KEY_GENERATION}")
    if blob.get("key_algorithm") != BLOB_KEY_ALGORITHM_RSA3072_PKCS8:
        fail("d_unwrap_blob.key_algorithm must be RSA-3072 PKCS#8")
    if not _is_hex(blob.get("nonce"), BLOB_NONCE_BYTES):
        fail(f"d_unwrap_blob.nonce must be {BLOB_NONCE_BYTES} bytes of hex")
    ciphertext_len = blob.get("ciphertext_len")
    if not isinstance(ciphertext_len, int) or isinstance(ciphertext_len, bool):
        fail("d_unwrap_blob.ciphertext_len must be an integer")
        ciphertext_len = 0
    elif not (BLOB_MIN_CIPHERTEXT <= ciphertext_len <= BLOB_MAX_CIPHERTEXT):
        fail("d_unwrap_blob.ciphertext_len is out of range")
    blob_len = BLOB_HEADER_BYTES + ciphertext_len + BLOB_TAG_BYTES
    stored_len = align_up(blob_len)
    if blob.get("blob_len") != blob_len:
        fail(f"d_unwrap_blob.blob_len is {blob.get('blob_len')!r}, "
             f"expected {blob_len}")
    if blob.get("stored_len") != stored_len:
        fail(f"d_unwrap_blob.stored_len is {blob.get('stored_len')!r}, "
             f"expected {stored_len}")
    if not _is_hex(blob.get("blob_sha256"), HEX_DIGEST_BYTES):
        fail("d_unwrap_blob.blob_sha256 must be a 32-byte hex digest")

    if "manifest_sha256" in body:
        want = sha256_hex(canonical_bytes(body))
        if body["manifest_sha256"] != want:
            fail("manifest_sha256 does not match the canonical body")

    return errors


def write_manifest(directory: pathlib.Path, body: dict) -> pathlib.Path:
    sealed = seal_manifest(body)
    errors = validate_body(sealed)
    if errors:
        raise ManifestError("; ".join(errors))
    directory.mkdir(parents=True, exist_ok=True)
    manifest_path = directory / "manifest.json"
    canonical_path = directory / "manifest.canonical"
    digest_path = directory / "manifest.sha256"
    manifest_path.write_text(
        json.dumps(sealed, indent=2, sort_keys=True) + "\n", encoding="ascii")
    canonical_path.write_bytes(canonical_bytes(sealed))
    digest_path.write_text(sealed["manifest_sha256"] + "\n", encoding="ascii")
    return manifest_path


def load_manifest(path: pathlib.Path) -> dict:
    try:
        document = json.loads(path.read_text(encoding="ascii"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ManifestError(f"cannot read {path}: {exc}") from exc
    if not isinstance(document, dict):
        raise ManifestError("manifest root must be an object")
    return document


def read_optional(path: pathlib.Path | None) -> bytes | None:
    if path is None:
        return None
    try:
        return path.read_bytes()
    except OSError as exc:
        raise ManifestError(f"cannot read {path}: {exc}") from exc


def verify_manifest(document: dict, *, blob: bytes | None = None,
                    d_unwrap_public_pem: str | None = None,
                    d_id_public_pem: str | None = None) -> list[str]:
    errors = validate_body(document)
    if errors:
        return errors

    if blob is not None:
        try:
            parsed = parse_blob(blob)
        except ManifestError as exc:
            return [str(exc)]
        recorded = document.get("d_unwrap_blob", {})
        for field, want in parsed.items():
            if recorded.get(field) != want:
                errors.append(
                    f"d_unwrap_blob.{field} does not match the blob file")
    for stem, supplied in (("d_unwrap", d_unwrap_public_pem),
                           ("d_id", d_id_public_pem)):
        if supplied is None:
            continue
        recorded = document.get("keys", {}).get(f"{stem}_public_pem")
        if recorded != supplied:
            errors.append(f"keys.{stem}_public_pem does not match the file")
    return errors


# ---------------------------------------------------------------- self-test --

TEST_D_UNWRAP_PEM = """-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAtLt+p5Z89VhrBfKxiW6A
865nbQtvfTjWDY43VdmpUWP+LcoZanYrfX6E5s6iR2PQ9SC/eVkIyqOLla2gexqM
IoDuuUK9aKSzCk7/64CjrwwRrJJN+nBEfI7lqbc6ax2dGNTcWxswi1KOlpPEQWjo
PsZ5FeNan1yXYYVnUela1yeFjf+u8uz6fESISJ3VCRdcOzwam6vfBfaxTbZS0k8g
fW+itpkl9nbZcK8HbHePCYp1G/9rRzpOOXZlijL72epxFmm+oidwdYSo17EGGWC0
1EIRPVHpc2spLiAT8z1feR3KPt5H3PjL/GgJ6icybwifLCyNRqS0EGVR60uNNNPQ
AQIDAQAB
-----END PUBLIC KEY-----"""

TEST_D_ID_PEM = """-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAtLt+p5Z89VhrBfKxiW6A
865nbQtvfTjWDY43VdmpUWP+LcoZanYrfX6E5s6iR2PQ9SC/eVkIyqOLla2gexqM
IoDuuUK9aKSzCk7/64CjrwwRrJJN+nBEfI7lqbc6ax2dGNTcWxswi1KOlpPEQWjo
PsZ5FeNan1yXYYVnUela1yeFjf+u8uz6fESISJ3VCRdcOzwam6vfBfaxTbZS0k8g
fW+itpkl9nbZcK8HbHePCYp1G/9rRzpOOXZlijL72epxFmm+oidwdYSo17EGGWC0
1EIRPVHpc2spLiAT8z1feR3KPt5H3PjL/GgJ6icybwifLCyNRqS0EGVR60uNNNPQ
AQIDAQAB
-----END PUBLIC KEY-----"""


def make_test_blob(ciphertext_len: int = 64,
                   nonce: bytes = bytes(range(12))) -> bytes:
    header = bytearray()
    header += BLOB_MAGIC
    header += BLOB_FORMAT_VERSION.to_bytes(2, "big")
    header += BLOB_DEVICE_KEY_GENERATION.to_bytes(2, "big")
    header += bytes([BLOB_KEY_ALGORITHM_RSA3072_PKCS8, 0])
    header += nonce
    header += (0).to_bytes(2, "big")
    header += ciphertext_len.to_bytes(4, "big")
    body = header + bytes((i * 7) & 0xFF for i in range(ciphertext_len))
    body += bytes(16)
    return bytes(body) + bytes(align_up(len(body)) - len(body))


def make_test_body(blob: bytes, *, g_hw: int = 0,
                   model_version: int = M4_VERSIONS_PER_GENERATION) -> dict:
    return build_body(
        device_class="m4-test-board",
        device_mac="3c:dc:75:6f:09:ac",
        efuse_summary_sha256="11" * 32,
        g_hw=g_hw,
        model_version=model_version,
        secure_boot_active_digest_sha256="22" * 32,
        secure_boot_standby_digest_sha256="33" * 32,
        d_unwrap_public_pem=TEST_D_UNWRAP_PEM,
        d_id_public_pem=TEST_D_ID_PEM,
        blob=parse_blob(blob),
        station_id="station-test",
        provisioned_unix=1_700_000_000,
    )


def _mutate(body: dict, path: tuple[str, ...], value: object) -> dict:
    out = json.loads(json.dumps(body))
    node = out
    for key in path[:-1]:
        node = node[key]
    node[path[-1]] = value
    return out


def self_test() -> int:
    checks = 0
    failures = 0

    def check(condition: bool, name: str, detail: str = "") -> None:
        nonlocal checks, failures
        checks += 1
        if condition:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}" + (f": {detail}" if detail else ""))

    blob = make_test_blob()
    parsed = parse_blob(blob)
    check(parsed["blob_len"] == 28 + 64 + 16, "blob length is header+ct+tag")
    check(parsed["stored_len"] == align_up(parsed["blob_len"]),
          "stored length is 16-byte aligned")
    check(parsed["nonce"] == bytes(range(12)).hex(), "nonce is preserved")

    # The factory case is G_hw = 0 with a generation-1 model.
    body = make_test_body(blob)
    sealed = seal_manifest(body)
    check(validate_body(sealed) == [], "factory manifest validates")
    check(sealed["generation"]["security_generation"] == 0,
          "factory G_hw is 0")
    check(sealed["generation"]["release_record_generation"] == 1,
          "factory release record generation is 1")
    check(sealed["generation"]["min_security_generation"] == 1,
          "factory min security generation is 1")
    check(sealed["generation"]["model_floor"] == 1024,
          "factory model floor is 1024")
    check(sealed["generation"]["model_version_min"] == 1024,
          "factory model min is 1024")
    check(sealed["generation"]["model_version_max"] == 2047,
          "factory model max is 2047")
    check(sealed["generation"]["terminal"] is False,
          "factory G_hw=0 is not terminal")

    # A later release derives its generation from the model version.
    later = seal_manifest(make_test_body(blob, g_hw=0, model_version=2048))
    check(validate_body(later) == [], "G_hw=0 generation-2 manifest validates")
    check(later["generation"]["release_record_generation"] == 2,
          "generation-2 release record generation is 2")
    check(later["generation"]["model_floor"] == 2048,
          "generation-2 model floor is 2048")
    check(later["generation"]["model_version_max"] == 3071,
          "generation-2 model max is 3071")

    # Canonical bytes are stable under key reordering and a re-seal.
    reordered = dict(reversed(list(sealed.items())))
    check(canonical_bytes(reordered) == canonical_bytes(sealed),
          "canonical bytes ignore key order")
    check(seal_manifest(reordered)["manifest_sha256"]
          == sealed["manifest_sha256"],
          "manifest hash is stable under key order")
    check(validate_body(_mutate(sealed, ("manifest_sha256",), "00" * 32))
          != [], "tampered manifest hash is rejected")

    negatives = [
        ("legacy floor field", ("generation", "floor"), 1024),
        ("legacy release key field",
         ("generation", "release_key_generation"), 1),
        ("release record generation mismatch",
         ("generation", "release_record_generation"), 2),
        ("min security generation mismatch",
         ("generation", "min_security_generation"), 2),
        ("model floor mismatch", ("generation", "model_floor"), 0),
        ("model min mismatch", ("generation", "model_version_min"), 0),
        ("model max mismatch", ("generation", "model_version_max"), 4096),
        ("terminal mismatch", ("generation", "terminal"), True),
        ("G above 16", ("generation", "security_generation"), 17),
        ("model below 1024", ("model_version",), 1023),
        ("model above the cap", ("model_version",), 16385),
        ("wrong active slot", ("secure_boot", "active_slot"), 1),
        ("wrong standby slot", ("secure_boot", "standby_slot"), 0),
        ("wrong revoked slot", ("secure_boot", "revoked_slot"), 3),
        ("bad efuse digest", ("efuse_summary_sha256",), "zz"),
        ("bad mac", ("device_mac",), "3c:dc:75:6f:09"),
        ("zero provisioned time", ("provisioned_unix",), 0),
        ("empty station", ("station_id",), ""),
        ("wrong lifecycle", ("lifecycle_state",), "production_active"),
    ]
    for name, path, value in negatives:
        mutated = _mutate(sealed, path, value)
        # Re-seal only the hash, so the policy check is what rejects the body.
        mutated = seal_manifest(mutated)
        check(validate_body(mutated) != [], f"reject: {name}")

    # A model below the hardware anti-rollback floor is rejected even though
    # its own release interval is internally consistent.
    below_hw = seal_manifest(
        make_test_body(blob, g_hw=2, model_version=1024))
    check(validate_body(below_hw) != [],
          "reject: model below C(G_hw)")

    # A mismatched key digest must be rejected.
    bad_keys = _mutate(sealed, ("keys", "d_unwrap_public_sha256"), "00" * 32)
    check(validate_body(seal_manifest(bad_keys)) != [],
          "reject: public key digest mismatch")

    # D_ID is the first 16 bytes of the D_SIGN public-key digest.
    check(sealed["keys"]["d_id"]
          == sealed["keys"]["d_id_public_sha256"][:D_ID_BYTES * 2],
          "D_ID is the truncated D_SIGN digest")
    bad_d_id = _mutate(sealed, ("keys", "d_id"), "00" * D_ID_BYTES)
    check(validate_body(seal_manifest(bad_d_id)) != [],
          "reject: D_ID mismatch")
    bad_d_id = _mutate(sealed, ("keys", "d_id"), "zz")
    check(validate_body(seal_manifest(bad_d_id)) != [],
          "reject: malformed D_ID")

    # Blob negatives.
    blob_negatives = [
        ("bad magic", b"XXXX" + blob[4:]),
        ("bad format version", blob[:4] + b"\x00\x02" + blob[6:]),
        ("bad generation", blob[:6] + b"\x00\x02" + blob[8:]),
        ("bad algorithm", blob[:8] + b"\x09" + blob[9:]),
        ("nonzero flags", blob[:9] + b"\x01" + blob[10:]),
        ("nonzero reserved", blob[:22] + b"\x00\x01" + blob[24:]),
        ("zero nonce", blob[:10] + bytes(12) + blob[22:]),
        ("short blob", blob[:-1]),
        ("nonzero padding", blob[:-1] + b"\x01"),
    ]
    for name, bad_blob in blob_negatives:
        try:
            parse_blob(bad_blob)
        except ManifestError:
            check(True, f"reject blob: {name}")
        else:
            check(False, f"reject blob: {name}", "accepted")

    # Terminal policy.
    terminal = seal_manifest(
        make_test_body(make_test_blob(1), g_hw=16, model_version=16384))
    check(validate_body(terminal) == [], "G_hw=16 terminal manifest validates")
    check(terminal["generation"]["model_floor"] == M4_MODEL_CAP,
          "G_hw=16 model floor is 16384")
    check(terminal["generation"]["model_version_min"] == M4_MODEL_CAP,
          "G_hw=16 model min is 16384")
    check(terminal["generation"]["model_version_max"] == M4_MODEL_CAP,
          "G_hw=16 model max is 16384")
    check(terminal["generation"]["terminal"] is True,
          "G_hw=16 is terminal")

    # Terminal tracks G_hw, not the release record generation.
    top = seal_manifest(
        make_test_body(make_test_blob(1), g_hw=0, model_version=16384))
    check(validate_body(top) == [],
          "G_hw=0 generation-16 manifest validates")
    check(top["generation"]["release_record_generation"] == 16,
          "G_hw=0 generation-16 release record is 16")
    check(top["generation"]["terminal"] is False,
          "G_hw=0 is not terminal even at a generation-16 model")

    # File round trip.
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        directory = pathlib.Path(tmp)
        path = write_manifest(directory, body)
        loaded = load_manifest(path)
        check(validate_body(loaded) == [], "manifest file round trips")
        check(verify_manifest(loaded, blob=blob) == [],
              "manifest verifies against the blob")
        check((directory / "manifest.sha256").read_text().strip()
              == loaded["manifest_sha256"],
              "sidecar hash matches the manifest")
        check((directory / "manifest.canonical").read_bytes()
              == canonical_bytes(loaded),
              "canonical sidecar matches the body")

    print(f"\n{checks} checks, {failures} failures")
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI --

def cmd_build(args: argparse.Namespace) -> int:
    blob = read_optional(args.blob)
    if blob is None:
        raise ManifestError("--blob is required for build")
    d_unwrap = read_optional(args.d_unwrap_pub)
    d_id = read_optional(args.d_id_pub)
    if d_unwrap is None or d_id is None:
        raise ManifestError("--d-unwrap-pub and --d-id-pub are required")
    try:
        d_unwrap_pem = d_unwrap.decode("utf-8")
        d_id_pem = d_id.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise ManifestError(f"public key is not UTF-8: {exc}") from exc

    body = build_body(
        device_class=args.device_class,
        device_mac=args.device_mac,
        efuse_summary_sha256=args.efuse_summary,
        g_hw=args.g_hw,
        model_version=args.model_version,
        secure_boot_active_digest_sha256=args.secure_boot_active_digest,
        secure_boot_standby_digest_sha256=args.secure_boot_standby_digest,
        d_unwrap_public_pem=d_unwrap_pem,
        d_id_public_pem=d_id_pem,
        blob=parse_blob(blob),
        station_id=args.station_id,
        provisioned_unix=args.provisioned_unix,
    )
    path = write_manifest(args.out, body)
    print(f"wrote {path}")
    print(f"manifest_sha256 {seal_manifest(body)['manifest_sha256']}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    document = load_manifest(args.manifest)
    blob = read_optional(args.blob)
    d_unwrap = read_optional(args.d_unwrap_pub)
    d_id = read_optional(args.d_id_pub)
    errors = verify_manifest(
        document, blob=blob,
        d_unwrap_public_pem=(d_unwrap.decode("utf-8")
                             if d_unwrap is not None else None),
        d_id_public_pem=(d_id.decode("utf-8")
                         if d_id is not None else None))
    if errors:
        for error in errors:
            print(f"FAIL  {error}", file=sys.stderr)
        return 1
    print(f"PASS  {args.manifest} is a valid M4-I3 manifest")
    print(f"manifest_sha256 {document['manifest_sha256']}")
    return 0


def cmd_fixtures(args: argparse.Namespace) -> int:
    """Write a deterministic test blob and two public-key PEM files."""
    directory = args.out
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "blob.bin").write_bytes(make_test_blob())
    (directory / "d_unwrap_pub.pem").write_text(TEST_D_UNWRAP_PEM,
                                                encoding="ascii")
    (directory / "d_id_pub.pem").write_text(TEST_D_ID_PEM,
                                            encoding="ascii")
    print(directory)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    build = sub.add_parser("build", help="build a canonical manifest")
    build.add_argument("--out", type=pathlib.Path, required=True)
    build.add_argument("--device-class", required=True)
    build.add_argument("--device-mac", required=True)
    build.add_argument("--station-id", required=True)
    build.add_argument("--efuse-summary", required=True,
                       help="32-byte hex eFuse summary hash")
    build.add_argument("--g-hw", type=int, required=True,
                       help="hardware security generation G_hw (0..16)")
    build.add_argument("--model-version", type=int, required=True,
                       help="model version; the release generation is derived")
    build.add_argument("--secure-boot-active-digest", required=True,
                       help="32-byte hex SHA-256 of P_SB_ACTIVE")
    build.add_argument("--secure-boot-standby-digest", required=True,
                       help="32-byte hex SHA-256 of P_SB_STANDBY")
    build.add_argument("--d-unwrap-pub", type=pathlib.Path, required=True)
    build.add_argument("--d-id-pub", type=pathlib.Path, required=True)
    build.add_argument("--blob", type=pathlib.Path, required=True)
    build.add_argument("--provisioned-unix", type=int, required=True)
    build.set_defaults(func=cmd_build)

    verify = sub.add_parser("verify", help="verify a canonical manifest")
    verify.add_argument("--manifest", type=pathlib.Path, required=True)
    verify.add_argument("--blob", type=pathlib.Path)
    verify.add_argument("--d-unwrap-pub", type=pathlib.Path)
    verify.add_argument("--d-id-pub", type=pathlib.Path)
    verify.set_defaults(func=cmd_verify)

    fixtures = sub.add_parser("fixtures", help="write deterministic test files")
    fixtures.add_argument("--out", type=pathlib.Path, required=True)
    fixtures.set_defaults(func=cmd_fixtures)

    selftest = sub.add_parser("self-test", help="run the host fixture matrix")
    selftest.set_defaults(func=lambda _args: self_test())

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except ManifestError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
