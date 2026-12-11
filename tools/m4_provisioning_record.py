#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""M4-I3 provisioning-record sidecar and verifier.

The WP1 body builder lives in tools/m4_manifest.py. This tool adds the
detached P_REL signature sidecar and the canonical record verifier described
in section 4 of M4-I3-DEVICE-PACKAGES.md.

A provisioning record is a directory:

    manifest.json      canonical JSON body, schema m4-provisioning-manifest/v1
    manifest.canonical canonical preimage, no manifest_sha256 field
    manifest.sha256    lowercase hex SHA-256 of the canonical preimage
    manifest.sig       detached P_REL RSA-3072 signature, 384 bytes

The verifier requires the expected P_REL public key. The record does not name
its own signing key, so a key carried inside the body is never trusted. An
optional pinned P_REL SHA-256 must match the DER SubjectPublicKeyInfo digest.

Verdicts follow the interface vocabulary: PASS, FAIL and BLOCKED.

Usage:
    python3 tools/m4_provisioning_record.py build \
        --manifest body.json --out record/ --p-rel-key p_rel.pem
    python3 tools/m4_provisioning_record.py verify \
        --record record/ --p-rel-pub p_rel_pub.pem \
        --p-rel-sha256 <hex> [--blob blob.bin]
    python3 tools/m4_provisioning_record.py fingerprint --p-rel-pub p_rel_pub.pem
    python3 tools/m4_provisioning_record.py self-test
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys
import tempfile

import m4_manifest as mm
import m4_identity as mi

try:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    HAVE_CRYPTO = True
except ImportError:  # pragma: no cover - exercised only without the package
    HAVE_CRYPTO = False

PASS = "PASS"
FAIL = "FAIL"
BLOCKED = "BLOCKED"

SCHEMA = mm.SCHEMA
MAX_BODY_BYTES = 4096
RSA_BITS = 3072
SIGNATURE_BYTES = RSA_BITS // 8

RECORD_FILES = (
    "manifest.json",
    "manifest.canonical",
    "manifest.sha256",
    "manifest.sig",
)

TOP_FIELDS = {
    "schema",
    "lifecycle_state",
    "device_class",
    "device_mac",
    "station_id",
    "provisioned_unix",
    "efuse_summary_sha256",
    "generation",
    "model_version",
    "secure_boot",
    "keys",
    "d_unwrap_blob",
    "manifest_sha256",
}

NESTED_FIELDS = {
    "generation": {
        "security_generation",
        "release_record_generation",
        "min_security_generation",
        "model_floor",
        "model_version_min",
        "model_version_max",
        "terminal",
    },
    "secure_boot": {
        "active_slot",
        "standby_slot",
        "revoked_slot",
        "active_digest_sha256",
        "standby_digest_sha256",
    },
    "keys": {
        "d_unwrap_public_pem",
        "d_unwrap_public_sha256",
        "d_id_public_pem",
        "d_id_public_sha256",
        "d_id",
    },
    "d_unwrap_blob": {
        "format_version",
        "device_key_generation",
        "key_algorithm",
        "nonce",
        "ciphertext_len",
        "blob_len",
        "stored_len",
        "blob_sha256",
    },
}


class RecordError(Exception):
    """A present record, field, hash or signature is wrong (FAIL)."""


class BlockedError(Exception):
    """A required input, key or signature is missing (BLOCKED)."""


# ------------------------------------------------------------------ helpers --

def _is_hex(value: object, nbytes: int) -> bool:
    return (isinstance(value, str) and len(value) == nbytes * 2
            and all(ch in "0123456789abcdef" for ch in value))


def public_key_fingerprint(public_pem: str) -> str:
    """SHA-256 over the DER SubjectPublicKeyInfo of a public key."""
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    try:
        key = serialization.load_pem_public_key(public_pem.encode("ascii"))
    except (ValueError, UnicodeEncodeError) as exc:
        raise BlockedError(f"the P_REL public key is not a PEM key: {exc}") from exc
    der = key.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    return hashlib.sha256(der).hexdigest()


def unknown_field_errors(body: dict) -> list[str]:
    """Reject unknown fields rather than ignoring them."""
    errors: list[str] = []
    if not isinstance(body, dict):
        return ["manifest root must be an object"]
    for key in sorted(set(body) - TOP_FIELDS):
        errors.append(f"unknown field {key!r}")
    for name, allowed in NESTED_FIELDS.items():
        value = body.get(name)
        if isinstance(value, dict):
            for key in sorted(set(value) - allowed):
                errors.append(f"unknown field {name}.{key}")
    return errors


def generation_errors(body: dict) -> list[str]:
    """Cross-check the section 4 generation block independently."""
    errors: list[str] = []
    generation = body.get("generation")
    if not isinstance(generation, dict):
        return ["generation must be an object"]

    g_hw = generation.get("security_generation")
    model_version = body.get("model_version")
    if not isinstance(g_hw, int) or isinstance(g_hw, bool):
        return ["generation.security_generation must be an integer"]
    if not isinstance(model_version, int) or isinstance(model_version, bool):
        return ["model_version must be an integer"]
    if not (0 <= g_hw <= mm.M4_MAX_GENERATION):
        errors.append(
            f"generation.security_generation {g_hw} is outside "
            f"0..{mm.M4_MAX_GENERATION}")
    if not (mm.M4_VERSIONS_PER_GENERATION <= model_version <= mm.M4_MODEL_CAP):
        errors.append(
            f"model_version {model_version} is outside "
            f"{mm.M4_VERSIONS_PER_GENERATION}..{mm.M4_MODEL_CAP}")
        return errors

    release_generation = model_version // mm.M4_VERSIONS_PER_GENERATION
    model_min, model_max = mm.expected_model_range(release_generation)
    expected = {
        "release_record_generation": release_generation,
        "min_security_generation": release_generation,
        "model_floor": release_generation * mm.M4_VERSIONS_PER_GENERATION,
        "model_version_min": model_min,
        "model_version_max": model_max,
        "terminal": g_hw == mm.M4_MAX_GENERATION,
    }
    for field, want in expected.items():
        got = generation.get(field)
        if got != want:
            errors.append(f"generation.{field} is {got!r}, expected {want!r}")

    g_target = max(g_hw, release_generation)
    if g_target > mm.M4_MAX_GENERATION:
        errors.append(f"the target generation {g_target} is above "
                      f"{mm.M4_MAX_GENERATION}")
    if model_version < g_hw * mm.M4_VERSIONS_PER_GENERATION:
        errors.append(
            f"model_version {model_version} is below "
            f"C(G_hw)={g_hw * mm.M4_VERSIONS_PER_GENERATION}")
    if model_version < g_target * mm.M4_VERSIONS_PER_GENERATION:
        errors.append(
            f"model_version {model_version} is below "
            f"C(G_target)={g_target * mm.M4_VERSIONS_PER_GENERATION}")
    return errors


def validate_record(body: dict) -> list[str]:
    """Validate the body, the generation block, the size and the field set."""
    errors = list(mm.validate_body(body))
    if not errors:
        errors.extend(generation_errors(body))
    errors.extend(unknown_field_errors(body))
    try:
        size = len(mm.canonical_bytes(body))
    except (TypeError, ValueError) as exc:
        return errors + [f"the canonical body cannot be encoded: {exc}"]
    if size > MAX_BODY_BYTES:
        errors.append(
            f"the canonical body is {size} bytes, above {MAX_BODY_BYTES}")
    return list(dict.fromkeys(errors))


def _read_ascii(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="ascii")
    except FileNotFoundError as exc:
        raise BlockedError(f"{path.name} is missing") from exc
    except UnicodeDecodeError as exc:
        raise RecordError(f"{path.name} is not ASCII") from exc
    except OSError as exc:
        raise BlockedError(f"cannot read {path}: {exc}") from exc


def read_record(directory: pathlib.Path
                ) -> tuple[dict, bytes, str, bytes | None]:
    """Read the four record files. Missing required files are BLOCKED."""
    body_path = directory / "manifest.json"
    if not body_path.is_file():
        raise BlockedError("manifest.json is missing")
    text = _read_ascii(body_path)
    try:
        body = json.loads(text)
    except json.JSONDecodeError as exc:
        raise RecordError(f"manifest.json is not valid JSON: {exc}") from exc
    if not isinstance(body, dict):
        raise RecordError("manifest.json root must be an object")

    sha_path = directory / "manifest.sha256"
    if not sha_path.is_file():
        raise BlockedError("manifest.sha256 is missing")
    sha_text = _read_ascii(sha_path).strip()

    sig_path = directory / "manifest.sig"
    if not sig_path.is_file():
        raise BlockedError("manifest.sig is missing")
    try:
        signature = sig_path.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {sig_path}: {exc}") from exc

    canonical_path = directory / "manifest.canonical"
    canonical = None
    if canonical_path.is_file():
        try:
            canonical = canonical_path.read_bytes()
        except OSError as exc:
            raise BlockedError(f"cannot read {canonical_path}: {exc}") from exc
    return body, signature, sha_text, canonical


def verify_record_directory(
        directory: pathlib.Path, *,
        p_rel_public_pem: str | None = None,
        p_rel_sha256: str | None = None,
        blob: bytes | None = None,
        d_unwrap_public_pem: str | None = None,
        d_id_public_pem: str | None = None) -> dict:
    """Verify a provisioning record directory or raise a verdict error."""
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    body, signature, sha_text, canonical = read_record(directory)

    errors: list[str] = []
    if not _is_hex(body.get("manifest_sha256"), 32):
        errors.append("manifest_sha256 must be a 32-byte hex digest")
    elif sha_text != body["manifest_sha256"]:
        errors.append("manifest.sha256 does not match the body")
    if canonical is not None:
        try:
            want = mm.canonical_bytes(body)
        except (TypeError, ValueError) as exc:
            raise RecordError(f"the canonical body cannot be encoded: {exc}") \
                from exc
        if canonical != want:
            errors.append("manifest.canonical does not match the body")

    errors.extend(validate_record(body))

    if len(signature) != SIGNATURE_BYTES:
        errors.append(
            f"manifest.sig must be {SIGNATURE_BYTES} bytes, "
            f"got {len(signature)}")

    if not p_rel_public_pem:
        raise BlockedError("the expected P_REL public key is missing")
    if p_rel_sha256 is not None:
        if not _is_hex(p_rel_sha256, 32):
            errors.append("the pinned P_REL digest must be 32-byte hex")
        else:
            actual = public_key_fingerprint(p_rel_public_pem)
            if actual != p_rel_sha256:
                errors.append(
                    "the P_REL public key does not match the pinned digest")

    verdict = mi.verify_record(body, signature, p_rel_public_pem)
    if verdict == BLOCKED:
        raise BlockedError("the P_REL signature cannot be checked")
    if verdict == FAIL:
        errors.append("the P_REL record signature is not valid")

    errors.extend(mm.verify_manifest(
        body, blob=blob,
        d_unwrap_public_pem=d_unwrap_public_pem,
        d_id_public_pem=d_id_public_pem))

    errors = list(dict.fromkeys(errors))
    if errors:
        raise RecordError("; ".join(errors))
    return body


def write_record(directory: pathlib.Path, body: dict,
                 private_pem: str) -> dict:
    """Seal the body, sign it and write the four record files."""
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    if "manifest_sha256" in body:
        errors = validate_record(body)
        if errors:
            raise RecordError("; ".join(errors))
        sealed = body
    else:
        sealed = mm.seal_manifest(body)
        errors = validate_record(sealed)
        if errors:
            raise RecordError("; ".join(errors))

    signature = mi.sign_record(sealed, private_pem)
    if len(signature) != SIGNATURE_BYTES:
        raise RecordError(
            f"unexpected P_REL signature length {len(signature)}")

    directory.mkdir(parents=True, exist_ok=True)
    (directory / "manifest.json").write_text(
        json.dumps(sealed, indent=2, sort_keys=True) + "\n",
        encoding="ascii")
    (directory / "manifest.canonical").write_bytes(mm.canonical_bytes(sealed))
    (directory / "manifest.sha256").write_text(
        sealed["manifest_sha256"] + "\n", encoding="ascii")
    (directory / "manifest.sig").write_bytes(signature)

    key = mi._private_key(private_pem)
    public_pem = key.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo).decode("ascii")
    return {
        "manifest_sha256": sealed["manifest_sha256"],
        "signer_sha256": public_key_fingerprint(public_pem),
        "signature_bytes": len(signature),
        "canonical_bytes": len(mm.canonical_bytes(sealed)),
    }


# ----------------------------------------------------------------- self-test --

def _generate_keypair():
    key = rsa.generate_private_key(public_exponent=65537, key_size=RSA_BITS)
    private_pem = key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption()).decode("ascii")
    public_pem = key.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo).decode("ascii")
    return private_pem, public_pem


def self_test() -> int:
    if not HAVE_CRYPTO:
        print("BLOCKED  python cryptography is unavailable")
        return 2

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

    def expect_ok(name: str, directory: pathlib.Path, **kwargs) -> None:
        try:
            verify_record_directory(directory, **kwargs)
        except (RecordError, BlockedError) as exc:
            check(False, name, str(exc))
        else:
            check(True, name)

    def expect_fail(name: str, directory: pathlib.Path, **kwargs) -> None:
        try:
            verify_record_directory(directory, **kwargs)
        except RecordError:
            check(True, name)
        except BlockedError as exc:
            check(False, name, f"BLOCKED: {exc}")
        else:
            check(False, name, "accepted")

    def expect_blocked(name: str, directory: pathlib.Path, **kwargs) -> None:
        try:
            verify_record_directory(directory, **kwargs)
        except BlockedError:
            check(True, name)
        except RecordError as exc:
            check(False, name, f"FAIL: {exc}")
        else:
            check(False, name, "accepted")

    def rewrite(directory: pathlib.Path, mutate) -> dict:
        body = json.loads((directory / "manifest.json").read_text())
        mutate(body)
        body = mm.seal_manifest(body)
        (directory / "manifest.json").write_text(
            json.dumps(body, indent=2, sort_keys=True) + "\n")
        return body

    p_rel_private, p_rel_public = _generate_keypair()
    other_private, other_public = _generate_keypair()
    p_rel_sha = public_key_fingerprint(p_rel_public)

    blob = mm.make_test_blob()
    body = mm.seal_manifest(mm.make_test_body(blob))

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        record = root / "record"
        summary = write_record(record, body, p_rel_private)
        check(summary["signature_bytes"] == SIGNATURE_BYTES,
              "the detached signature is 384 bytes")
        check(summary["signer_sha256"] == p_rel_sha,
              "the writer reports the P_REL identity")
        check(set(p.name for p in record.iterdir()) == set(RECORD_FILES),
              "the record directory holds the four documented files")

        expect_ok("a valid record verifies", record,
                  p_rel_public_pem=p_rel_public, p_rel_sha256=p_rel_sha,
                  blob=blob)
        expect_ok("a valid record verifies without the canonical sidecar",
                  record, p_rel_public_pem=p_rel_public)
        expect_fail("a pinned P_REL digest mismatch is rejected", record,
                    p_rel_public_pem=p_rel_public, p_rel_sha256="00" * 32)
        expect_fail("a substituted P_REL key is rejected", record,
                    p_rel_public_pem=other_public)
        expect_blocked("a missing expected P_REL key is BLOCKED", record)

        # Structure and sidecar negatives.
        for name, filename in (
                ("a missing manifest.json is BLOCKED", "manifest.json"),
                ("a missing manifest.sha256 is BLOCKED", "manifest.sha256"),
                ("a missing manifest.sig is BLOCKED", "manifest.sig")):
            case = root / f"missing-{filename}"
            case.mkdir()
            for src in record.iterdir():
                if src.name != filename:
                    (case / src.name).write_bytes(src.read_bytes())
            expect_blocked(name, case, p_rel_public_pem=p_rel_public)

        case = root / "bad-hash"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        (case / "manifest.sha256").write_text("00" * 32 + "\n")
        expect_fail("a mismatched manifest.sha256 sidecar is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "bad-canonical"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        (case / "manifest.canonical").write_bytes(b"{}")
        expect_fail("a mismatched canonical sidecar is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "non-ascii"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        (case / "manifest.json").write_bytes(b"\xff\xfe")
        expect_fail("a non-ASCII manifest is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "short-signature"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        (case / "manifest.sig").write_bytes(
            (record / "manifest.sig").read_bytes()[:-1])
        expect_fail("a short detached signature is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "bit-flip"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        signature = bytearray((record / "manifest.sig").read_bytes())
        signature[0] ^= 0x01
        (case / "manifest.sig").write_bytes(bytes(signature))
        expect_fail("a one-bit signature change is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "wrong-domain"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        key = mi._private_key(p_rel_private)
        wrong_domain = key.sign(
            b"m4-provisioning-manifest/v2" + mm.canonical_bytes(body),
            padding.PKCS1v15(), hashes.SHA256())
        (case / "manifest.sig").write_bytes(wrong_domain)
        expect_fail("a signature in the wrong domain is rejected", case,
                    p_rel_public_pem=p_rel_public)

        # Body negatives: re-seal the hash, so the signature is what rejects.
        case = root / "body-tamper"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b.__setitem__("model_version",
                                              b["model_version"] + 1))
        expect_fail("a re-sealed body change is rejected by the signature",
                    case, p_rel_public_pem=p_rel_public)

        case = root / "hash-tamper"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        body = json.loads((case / "manifest.json").read_text())
        body["generation"]["model_floor"] = 0
        (case / "manifest.json").write_text(
            json.dumps(body, indent=2, sort_keys=True) + "\n")
        expect_fail("a body change without re-sealing is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "unknown-top"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b.__setitem__("extra", 1))
        expect_fail("an unknown top-level field is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "unknown-nested"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__("extra", 1))
        expect_fail("an unknown nested field is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "legacy-field"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__("floor", 1024))
        expect_fail("a legacy generation field is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "generation-mismatch"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__(
            "model_version_min", 0))
        expect_fail("a generation mismatch is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "g-above-max"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__(
            "security_generation", 17))
        expect_fail("a security generation above 16 is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "model-below-hw"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__(
            "security_generation", 2))
        expect_fail("a model below C(G_hw) is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "terminal-mismatch"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["generation"].__setitem__(
            "terminal", True))
        expect_fail("a terminal flag mismatch is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "d-id-mismatch"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b["keys"].__setitem__("d_id", "00" * 16))
        expect_fail("a D_ID mismatch is rejected", case,
                    p_rel_public_pem=p_rel_public)

        case = root / "too-large"
        case.mkdir()
        for src in record.iterdir():
            (case / src.name).write_bytes(src.read_bytes())
        rewrite(case, lambda b: b.__setitem__("device_class", "x" * 5000))
        expect_fail("a canonical body above 4096 bytes is rejected", case,
                    p_rel_public_pem=p_rel_public)

        # Blob and public-key file checks.
        expect_fail("a blob that does not match the descriptor is rejected",
                    record, p_rel_public_pem=p_rel_public,
                    blob=mm.make_test_blob(ciphertext_len=65))
        expect_fail("a D_UNWRAP public key file mismatch is rejected",
                    record, p_rel_public_pem=p_rel_public,
                    d_unwrap_public_pem=mi._generate_keypair()[1])

        # The writer refuses an invalid body before it signs.
        try:
            bad = root / "bad-write"
            write_record(bad, {"schema": SCHEMA}, p_rel_private)
        except RecordError:
            check(True, "the writer refuses an invalid body")
        else:
            check(False, "the writer refuses an invalid body", "accepted")

    print(f"\n{checks} checks, {failures} failures")
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI --

def cmd_build(args: argparse.Namespace) -> int:
    try:
        body = json.loads(args.manifest.read_text(encoding="ascii"))
    except FileNotFoundError as exc:
        raise BlockedError(f"manifest body is missing: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise RecordError(f"manifest body is not ASCII: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise RecordError(f"manifest body is not valid JSON: {exc}") from exc
    if not isinstance(body, dict):
        raise RecordError("manifest body root must be an object")
    try:
        private_pem = args.p_rel_key.read_text(encoding="ascii")
    except FileNotFoundError as exc:
        raise BlockedError(f"P_REL key is missing: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise RecordError(f"P_REL key is not ASCII: {exc}") from exc
    summary = write_record(args.out, body, private_pem)
    print(f"wrote {args.out}")
    print(f"manifest_sha256 {summary['manifest_sha256']}")
    print(f"signer_sha256 {summary['signer_sha256']}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    try:
        p_rel_public = args.p_rel_pub.read_text(encoding="ascii")
    except FileNotFoundError as exc:
        raise BlockedError(f"P_REL public key is missing: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise RecordError(f"P_REL public key is not ASCII: {exc}") from exc
    blob = args.blob.read_bytes() if args.blob is not None else None
    d_unwrap = (args.d_unwrap_pub.read_text(encoding="ascii")
                if args.d_unwrap_pub is not None else None)
    d_id = (args.d_id_pub.read_text(encoding="ascii")
            if args.d_id_pub is not None else None)
    body = verify_record_directory(
        args.record,
        p_rel_public_pem=p_rel_public,
        p_rel_sha256=args.p_rel_sha256,
        blob=blob,
        d_unwrap_public_pem=d_unwrap,
        d_id_public_pem=d_id)
    print(f"PASS  {args.record} is a valid M4-I3 provisioning record")
    print(f"manifest_sha256 {body['manifest_sha256']}")
    return 0


def cmd_fingerprint(args: argparse.Namespace) -> int:
    try:
        public_pem = args.p_rel_pub.read_text(encoding="ascii")
    except FileNotFoundError as exc:
        raise BlockedError(f"P_REL public key is missing: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise RecordError(f"P_REL public key is not ASCII: {exc}") from exc
    print(public_key_fingerprint(public_pem))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    build = sub.add_parser(
        "build", help="add the detached signature sidecar to a WP1 body")
    build.add_argument("--manifest", type=pathlib.Path, required=True,
                       help="canonical body from tools/m4_manifest.py")
    build.add_argument("--out", type=pathlib.Path, required=True,
                       help="record directory to write")
    build.add_argument("--p-rel-key", type=pathlib.Path, required=True,
                       help="P_REL RSA-3072 private key PEM, test only")
    build.set_defaults(func=cmd_build)

    verify = sub.add_parser(
        "verify", help="verify a provisioning record directory")
    verify.add_argument("--record", type=pathlib.Path, required=True)
    verify.add_argument("--p-rel-pub", type=pathlib.Path, required=True)
    verify.add_argument("--p-rel-sha256",
                        help="pinned P_REL DER SPKI SHA-256")
    verify.add_argument("--blob", type=pathlib.Path)
    verify.add_argument("--d-unwrap-pub", type=pathlib.Path)
    verify.add_argument("--d-id-pub", type=pathlib.Path)
    verify.set_defaults(func=cmd_verify)

    fingerprint = sub.add_parser(
        "fingerprint", help="print the pinned P_REL DER SPKI digest")
    fingerprint.add_argument("--p-rel-pub", type=pathlib.Path, required=True)
    fingerprint.set_defaults(func=cmd_fingerprint)

    selftest = sub.add_parser("self-test", help="run the negative fixtures")
    selftest.set_defaults(func=lambda _args: self_test())

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except BlockedError as exc:
        print(f"BLOCKED  {exc}", file=sys.stderr)
        return 2
    except RecordError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
