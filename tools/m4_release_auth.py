#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""M4-I3 release authorization artifacts.

This host tool builds and verifies the three artifacts from section 7 of
M4-I3-DEVICE-PACKAGES.md:

  - the binary M4RC chain that P_ROOT signs over the P_REL public key;
  - the canonical release record that P_REL signs; and
  - the generation acceptance sequence that joins the chain, the record and the
    hardware SECURE_VERSION value.

The model package itself stays MODEL-PACKAGE-FORMAT.md revision 2 and is not
re-encoded here. The tool never reads a production key and never touches a
board. All fixtures use ephemeral RSA-3072 keys.

Verdicts follow the interface vocabulary: PASS, FAIL and BLOCKED.

Usage:
    python3 tools/m4_release_auth.py chain-build \\
        --generation 1 --p-rel-pub p_rel_pub.pem \\
        --p-root-key p_root.pem --out chain.bin
    python3 tools/m4_release_auth.py chain-verify \\
        --chain chain.bin --p-root-pub p_root_pub.pem [--p-root-sha256 HEX]
    python3 tools/m4_release_auth.py record-build \\
        --model-id vector-model --model-version 1500 \\
        --package-root <hex> --p-rel-key p_rel.pem --out record/
    python3 tools/m4_release_auth.py record-verify \\
        --record record/ --p-rel-pub p_rel_pub.pem [--p-rel-sha256 HEX] \\
        [--chain chain.bin --p-root-pub p_root_pub.pem --g-hw 0]
    python3 tools/m4_release_auth.py self-test
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys
import tempfile

import m4_identity as mi
import m4_manifest as mm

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

CHAIN_MAGIC = b"M4RC"
CHAIN_VERSION = 1
CHAIN_FLAGS = 0
CHAIN_DOMAIN = b"m4/m4rc-chain/v1"
CHAIN_HEADER = struct.Struct(">4sHHIH")
CHAIN_HEADER_BYTES = CHAIN_HEADER.size
CHAIN_MAX_PUBLIC = 512
CHAIN_MAX_BYTES = CHAIN_HEADER_BYTES + CHAIN_MAX_PUBLIC + mi.SIGNATURE_BYTES

RELEASE_SCHEMA = "m4-release-record/v1"
RELEASE_DOMAIN = RELEASE_SCHEMA.encode("ascii")
RELEASE_MAX_BYTES = 1024
RELEASE_FILES = ("release-record.json", "release-record.sig")

MODEL_ID_BYTES = 32
MAX_GENERATION = mi.M4_MAX_GENERATION
VERSIONS_PER_GENERATION = mi.VERSIONS_PER_GENERATION
MODEL_CAP = mi.MODEL_CAP

RELEASE_FIELDS = {
    "schema",
    "model_id",
    "model_version",
    "package_root",
    "min_security_generation",
    "release_record_generation",
    "release_record_sha256",
}


class ReleaseError(Exception):
    """A present artifact, field, hash or signature is wrong (FAIL)."""


class BlockedError(Exception):
    """A required input, key or signature is missing (BLOCKED)."""


# ------------------------------------------------------------------ helpers --

def _is_hex(value: object, nbytes: int) -> bool:
    return (isinstance(value, str) and len(value) == nbytes * 2
            and all(ch in "0123456789abcdef" for ch in value))


def model_id_hex(text: str) -> str:
    """Encode a model id as the revision 2 32-byte zero-padded field, hex."""
    if not isinstance(text, str) or not text:
        raise ReleaseError("the model id must be a non-empty string")
    raw = text.encode("utf-8")
    if len(raw) > MODEL_ID_BYTES:
        raise ReleaseError(
            f"the model id is {len(raw)} bytes, above {MODEL_ID_BYTES}")
    return raw.ljust(MODEL_ID_BYTES, b"\0").hex()


def coerce_model_id_hex(value: str) -> str:
    """Accept a 64-character hex field or a plain model-id string."""
    if isinstance(value, str) and _is_hex(value, MODEL_ID_BYTES):
        return value
    return model_id_hex(value)


def model_id_text(value: str) -> str:
    if not _is_hex(value, MODEL_ID_BYTES):
        raise ReleaseError("the model id field is not 32-byte hex")
    return bytes.fromhex(value).rstrip(b"\0").decode("utf-8", "replace")


def public_key_fingerprint(public_pem: str) -> str:
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    try:
        key = serialization.load_pem_public_key(public_pem.encode("ascii"))
    except (ValueError, UnicodeEncodeError) as exc:
        raise BlockedError(f"the public key is not a PEM key: {exc}") from exc
    der = key.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo)
    return hashlib.sha256(der).hexdigest()


def _require_rsa3072(key, role: str) -> None:
    if not isinstance(key, rsa.RSAPrivateKey):
        raise BlockedError(f"{role} must be an RSA private key")
    if key.key_size != mi.RSA_BITS:
        raise BlockedError(f"{role} must be RSA-{mi.RSA_BITS}")


def _private_key(private_pem: str, role: str):
    try:
        key = serialization.load_pem_private_key(
            private_pem.encode("ascii"), password=None)
    except (ValueError, UnicodeEncodeError) as exc:
        raise BlockedError(f"{role} is not a PEM private key: {exc}") from exc
    _require_rsa3072(key, role)
    return key


def _public_key(public_pem: str, role: str):
    try:
        key = serialization.load_pem_public_key(public_pem.encode("ascii"))
    except (ValueError, UnicodeEncodeError) as exc:
        raise BlockedError(f"{role} is not a PEM public key: {exc}") from exc
    if not isinstance(key, rsa.RSAPublicKey):
        raise BlockedError(f"{role} must be an RSA public key")
    if key.key_size != mi.RSA_BITS:
        raise BlockedError(f"{role} must be RSA-{mi.RSA_BITS}")
    return key


def _sign(key, message: bytes) -> bytes:
    return key.sign(message, padding.PKCS1v15(), hashes.SHA256())


def _verify(key, message: bytes, signature: bytes) -> bool:
    try:
        key.verify(signature, message, padding.PKCS1v15(), hashes.SHA256())
    except InvalidSignature:
        return False
    return True


# -------------------------------------------------------------- M4RC chain --

def chain_body(generation: int, p_rel_public_der: bytes) -> bytes:
    """The exact body that P_ROOT signs, without the signature."""
    if not isinstance(generation, int) or isinstance(generation, bool):
        raise ReleaseError("the chain generation must be an integer")
    if not (0 <= generation <= MAX_GENERATION):
        raise ReleaseError(
            f"the chain generation {generation} is outside 0..{MAX_GENERATION}")
    if not isinstance(p_rel_public_der, (bytes, bytearray)):
        raise ReleaseError("the P_REL public key must be DER bytes")
    if not (1 <= len(p_rel_public_der) <= CHAIN_MAX_PUBLIC):
        raise ReleaseError(
            f"the P_REL public key is {len(p_rel_public_der)} bytes, "
            f"outside 1..{CHAIN_MAX_PUBLIC}")
    return CHAIN_HEADER.pack(
        CHAIN_MAGIC, CHAIN_VERSION, CHAIN_FLAGS, generation,
        len(p_rel_public_der)) + bytes(p_rel_public_der)


def build_chain(generation: int, p_rel_public_pem: str,
                p_root_private_pem: str) -> bytes:
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    p_rel = _public_key(p_rel_public_pem, "P_REL")
    p_root = _private_key(p_root_private_pem, "P_ROOT")
    der = p_rel.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo)
    body = chain_body(generation, der)
    return body + _sign(p_root, CHAIN_DOMAIN + body)


def parse_chain(data: bytes) -> dict:
    """Parse and bound-check a chain before any signature is trusted."""
    if not isinstance(data, (bytes, bytearray)):
        raise BlockedError("the chain is missing")
    data = bytes(data)
    if len(data) < CHAIN_HEADER_BYTES + mi.SIGNATURE_BYTES:
        raise ReleaseError("the chain is shorter than the fixed fields")
    if len(data) > CHAIN_MAX_BYTES:
        raise ReleaseError(
            f"the chain is {len(data)} bytes, above {CHAIN_MAX_BYTES}")
    magic, version, flags, generation, public_len = CHAIN_HEADER.unpack(
        data[:CHAIN_HEADER_BYTES])
    if magic != CHAIN_MAGIC:
        raise ReleaseError("the chain magic is not M4RC")
    if version != CHAIN_VERSION:
        raise ReleaseError(f"the chain version is {version}, not {CHAIN_VERSION}")
    if flags != CHAIN_FLAGS:
        raise ReleaseError(f"the chain flags are {flags}, not {CHAIN_FLAGS}")
    if not (0 <= generation <= MAX_GENERATION):
        raise ReleaseError(
            f"the chain generation {generation} is outside 0..{MAX_GENERATION}")
    if not (1 <= public_len <= CHAIN_MAX_PUBLIC):
        raise ReleaseError(
            f"the P_REL public key length {public_len} is outside "
            f"1..{CHAIN_MAX_PUBLIC}")
    body_end = CHAIN_HEADER_BYTES + public_len
    if len(data) != body_end + mi.SIGNATURE_BYTES:
        raise ReleaseError(
            f"the chain is {len(data)} bytes, expected "
            f"{body_end + mi.SIGNATURE_BYTES}")
    return {
        "generation": generation,
        "public_der": data[CHAIN_HEADER_BYTES:body_end],
        "body": data[:body_end],
        "signature": data[body_end:],
    }


def verify_chain(data: bytes, p_root_public_pem: str | None,
                 p_root_sha256: str | None = None) -> dict:
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    parsed = parse_chain(data)
    if not p_root_public_pem:
        raise BlockedError("the expected P_ROOT public key is missing")
    root = _public_key(p_root_public_pem, "P_ROOT")
    if p_root_sha256 is not None:
        if not _is_hex(p_root_sha256, 32):
            raise ReleaseError("the pinned P_ROOT digest must be 32-byte hex")
        actual = public_key_fingerprint(p_root_public_pem)
        if actual != p_root_sha256:
            raise ReleaseError(
                "the P_ROOT public key does not match the pinned digest")
    if not _verify(root, CHAIN_DOMAIN + parsed["body"], parsed["signature"]):
        raise ReleaseError("the P_ROOT chain signature is not valid")
    try:
        p_rel = serialization.load_der_public_key(parsed["public_der"])
    except ValueError as exc:
        raise ReleaseError(f"the chain P_REL key is not DER SPKI: {exc}") from exc
    if not isinstance(p_rel, rsa.RSAPublicKey) or p_rel.key_size != mi.RSA_BITS:
        raise ReleaseError("the chain P_REL key is not RSA-3072")
    p_rel_pem = p_rel.public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo).decode("ascii")
    return {
        "generation": parsed["generation"],
        "p_rel_public_pem": p_rel_pem,
        "p_rel_sha256": public_key_fingerprint(p_rel_pem),
    }


# --------------------------------------------------------- release record --

def canonical_bytes(body: dict) -> bytes:
    """The release-record preimage, without any top-level self digest."""
    preimage = {k: v for k, v in body.items()
                if k != "release_record_sha256"}
    return json.dumps(preimage, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True).encode("ascii")


def signature_input(body: dict) -> bytes:
    return RELEASE_DOMAIN + canonical_bytes(body)


def build_record(*, model_id: str, model_version: int, package_root: str,
                 p_rel_private_pem: str) -> tuple[dict, bytes]:
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    body = {
        "schema": RELEASE_SCHEMA,
        "model_id": coerce_model_id_hex(model_id),
        "model_version": model_version,
        "package_root": package_root.lower()
        if isinstance(package_root, str) else package_root,
        "min_security_generation": (
            model_version // VERSIONS_PER_GENERATION
            if isinstance(model_version, int) else 0),
        "release_record_generation": (
            model_version // VERSIONS_PER_GENERATION
            if isinstance(model_version, int) else 0),
    }
    errors = validate_record(body)
    if errors:
        raise ReleaseError("; ".join(errors))
    key = _private_key(p_rel_private_pem, "P_REL")
    signature = _sign(key, signature_input(body))
    return body, signature


def unknown_field_errors(body: dict) -> list[str]:
    if not isinstance(body, dict):
        return ["the release record root must be an object"]
    return [f"unknown field {key!r}" for key in sorted(set(body) - RELEASE_FIELDS)]


def validate_record(body: dict) -> list[str]:
    errors = unknown_field_errors(body)
    if not isinstance(body, dict):
        return errors
    schema = body.get("schema")
    if schema != RELEASE_SCHEMA:
        errors.append(f"schema must be {RELEASE_SCHEMA}")
    if not _is_hex(body.get("model_id"), MODEL_ID_BYTES):
        errors.append("model_id must be 32-byte hex")
    if not _is_hex(body.get("package_root"), 32):
        errors.append("package_root must be 32-byte hex")

    model_version = body.get("model_version")
    if not isinstance(model_version, int) or isinstance(model_version, bool):
        errors.append("model_version must be an integer")
        return errors
    if not (VERSIONS_PER_GENERATION <= model_version <= MODEL_CAP):
        errors.append(
            f"model_version {model_version} is outside "
            f"{VERSIONS_PER_GENERATION}..{MODEL_CAP}")
        return errors

    expected = model_version // VERSIONS_PER_GENERATION
    if body.get("min_security_generation") != expected:
        errors.append(
            "min_security_generation is not floor(model_version / 1024)")
    if body.get("release_record_generation") != expected:
        errors.append(
            "release_record_generation is not min_security_generation")
    if body.get("release_record_generation") != body.get(
            "min_security_generation"):
        errors.append(
            "release_record_generation is not min_security_generation")

    if "release_record_sha256" in body:
        digest = body["release_record_sha256"]
        if not _is_hex(digest, 32):
            errors.append("release_record_sha256 must be 32-byte hex")
        elif digest != hashlib.sha256(canonical_bytes(body)).hexdigest():
            errors.append("release_record_sha256 does not match the preimage")

    try:
        size = len(canonical_bytes(body))
    except (TypeError, ValueError) as exc:
        errors.append(f"the canonical record cannot be encoded: {exc}")
    else:
        if size > RELEASE_MAX_BYTES:
            errors.append(
                f"the canonical record is {size} bytes, above "
                f"{RELEASE_MAX_BYTES}")
    return list(dict.fromkeys(errors))


def verify_record(body: dict, signature: bytes | None,
                  p_rel_public_pem: str | None) -> dict:
    if not HAVE_CRYPTO:
        raise BlockedError("python cryptography is unavailable")
    errors = validate_record(body)
    if errors:
        raise ReleaseError("; ".join(errors))
    if not p_rel_public_pem:
        raise BlockedError("the expected P_REL public key is missing")
    if not isinstance(signature, (bytes, bytearray)) or not signature:
        raise BlockedError("the release-record signature is missing")
    if len(signature) != mi.SIGNATURE_BYTES:
        raise ReleaseError(
            f"release-record.sig must be {mi.SIGNATURE_BYTES} bytes, "
            f"got {len(signature)}")
    key = _public_key(p_rel_public_pem, "P_REL")
    if not _verify(key, signature_input(body), bytes(signature)):
        raise ReleaseError("the P_REL release-record signature is not valid")
    return body


def read_record(directory: pathlib.Path) -> tuple[dict, bytes]:
    body_path = directory / "release-record.json"
    sig_path = directory / "release-record.sig"
    if not body_path.is_file():
        raise BlockedError("release-record.json is missing")
    if not sig_path.is_file():
        raise BlockedError("release-record.sig is missing")
    try:
        text = body_path.read_text(encoding="ascii")
    except UnicodeDecodeError as exc:
        raise ReleaseError("release-record.json is not ASCII") from exc
    except OSError as exc:
        raise BlockedError(f"cannot read {body_path}: {exc}") from exc
    try:
        body = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ReleaseError(f"release-record.json is not valid JSON: {exc}") \
            from exc
    if not isinstance(body, dict):
        raise ReleaseError("release-record.json root must be an object")
    try:
        signature = sig_path.read_bytes()
    except OSError as exc:
        raise BlockedError(f"cannot read {sig_path}: {exc}") from exc
    return body, signature


# ------------------------------------------------- generation acceptance --

def acceptance_errors(*, chain_generation: int, record: dict, g_hw: int,
                      package_model_id: str | None = None,
                      package_model_version: int | None = None,
                      package_root: str | None = None) -> list[str]:
    """Section 7.4 steps 2, 4 and 5, plus the package match.

    The caller verifies the chain and record signatures first. This function
    only compares the trusted fields and the hardware generation.
    """
    errors = validate_record(record)
    if errors:
        return errors
    if not isinstance(g_hw, int) or isinstance(g_hw, bool):
        return ["G_hw must be an integer"]

    model_version = record["model_version"]
    min_generation = record["min_security_generation"]
    release_generation = record["release_record_generation"]

    errors.extend(mi.authorization_errors(
        chain_generation=chain_generation,
        release_key_generation=release_generation,
        effective_generation=g_hw,
        min_security_generation=min_generation,
        model_version=model_version))

    if package_model_id is not None:
        if coerce_model_id_hex(package_model_id) != record["model_id"]:
            errors.append("the release record model_id does not match the "
                          "model package")
    if package_model_version is not None:
        if package_model_version != model_version:
            errors.append("the release record model_version does not match "
                          "the model package")
    if package_root is not None:
        if package_root.lower() != record["package_root"]:
            errors.append("the release record package_root does not match the "
                          "model package")
    return list(dict.fromkeys(errors))


def target_generation(g_hw: int, record: dict) -> int:
    return max(g_hw, record["min_security_generation"])


def verify_release(*, chain: bytes, chain_generation: int | None = None,
                   record: dict, signature: bytes,
                   p_root_public_pem: str | None,
                   p_rel_public_pem: str | None = None,
                   p_root_sha256: str | None = None,
                   p_rel_sha256: str | None = None,
                   g_hw: int | None = None,
                   package_model_id: str | None = None,
                   package_model_version: int | None = None,
                   package_root: str | None = None) -> dict:
    """Verify the chain, the release record and the generation acceptance."""
    verified_chain = verify_chain(chain, p_root_public_pem, p_root_sha256)
    if chain_generation is not None and chain_generation != \
            verified_chain["generation"]:
        raise ReleaseError(
            f"the chain generation {chain_generation} does not match the "
            f"decoded value {verified_chain['generation']}")
    p_rel = p_rel_public_pem or verified_chain["p_rel_public_pem"]
    if p_rel_sha256 is not None:
        if not _is_hex(p_rel_sha256, 32):
            raise ReleaseError("the pinned P_REL digest must be 32-byte hex")
        if public_key_fingerprint(p_rel) != p_rel_sha256:
            raise ReleaseError(
                "the P_REL public key does not match the pinned digest")
    verify_record(record, signature, p_rel)
    errors: list[str] = []
    if g_hw is not None:
        errors.extend(acceptance_errors(
            chain_generation=verified_chain["generation"], record=record,
            g_hw=g_hw, package_model_id=package_model_id,
            package_model_version=package_model_version,
            package_root=package_root))
    elif any(value is not None for value in (
            package_model_id, package_model_version, package_root)):
        raise ReleaseError("G_hw is required to match the model package")
    if errors:
        raise ReleaseError("; ".join(errors))
    return {
        "chain_generation": verified_chain["generation"],
        "p_rel_sha256": public_key_fingerprint(p_rel),
        "release_record_generation": record["release_record_generation"],
        "model_version": record["model_version"],
        "g_target": (target_generation(g_hw, record)
                     if g_hw is not None else None),
    }


# ----------------------------------------------------------------- self-test --

def _generate_keypair():
    key = rsa.generate_private_key(public_exponent=65537, key_size=mi.RSA_BITS)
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

    def expect_ok(name: str, func, *args, **kwargs) -> None:
        try:
            func(*args, **kwargs)
        except (ReleaseError, BlockedError) as exc:
            check(False, name, str(exc))
        else:
            check(True, name)

    def expect_fail(name: str, func, *args, **kwargs) -> None:
        try:
            func(*args, **kwargs)
        except ReleaseError:
            check(True, name)
        except BlockedError as exc:
            check(False, name, f"BLOCKED: {exc}")
        else:
            check(False, name, "accepted")

    def expect_blocked(name: str, func, *args, **kwargs) -> None:
        try:
            func(*args, **kwargs)
        except BlockedError:
            check(True, name)
        except ReleaseError as exc:
            check(False, name, f"FAIL: {exc}")
        else:
            check(False, name, "accepted")

    def expect_acceptance_ok(name: str, **kwargs) -> None:
        errors = acceptance_errors(**kwargs)
        check(not errors, name, "; ".join(errors))

    def expect_acceptance_fail(name: str, **kwargs) -> None:
        errors = acceptance_errors(**kwargs)
        check(bool(errors), name, "accepted")

    p_root_private, p_root_public = _generate_keypair()
    p_rel_private, p_rel_public = _generate_keypair()
    other_private, other_public = _generate_keypair()
    p_root_sha = public_key_fingerprint(p_root_public)
    p_rel_sha = public_key_fingerprint(p_rel_public)
    package_root = "ab" * 32

    chain = build_chain(1, p_rel_public, p_root_private)
    check(len(chain) <= CHAIN_MAX_BYTES, "the chain fits the 910-byte bound")
    verified = verify_chain(chain, p_root_public, p_root_sha)
    check(verified["generation"] == 1, "the chain generation decodes")
    check(verified["p_rel_sha256"] == p_rel_sha,
          "the chain establishes the P_REL identity")

    body, signature = build_record(
        model_id="vector-model", model_version=1500,
        package_root=package_root, p_rel_private_pem=p_rel_private)
    check(body["min_security_generation"] == 1,
          "the release record derives generation 1")
    check(body["release_record_generation"] == 1,
          "the release record carries the signed generation")
    check(_is_hex(body["model_id"], MODEL_ID_BYTES),
          "the model id is the 32-byte field as hex")
    check(model_id_text(body["model_id"]) == "vector-model",
          "the model id round-trips")
    check(len(signature) == mi.SIGNATURE_BYTES,
          "the release-record signature is 384 bytes")

    expect_ok("a G=0 release to generation 1 authorises", verify_release,
              chain=chain, record=body, signature=signature,
              p_root_public_pem=p_root_public, g_hw=0,
              package_model_id="vector-model",
              package_model_version=1500, package_root=package_root)
    expect_ok("a G=1 release at the same generation authorises",
              verify_release, chain=chain, record=body, signature=signature,
              p_root_public_pem=p_root_public, g_hw=1,
              p_rel_sha256=p_rel_sha)
    check(target_generation(0, body) == 1, "G_target is the release generation")
    check(target_generation(1, body) == 1,
          "G_target does not exceed the hardware generation")

    # Chain negatives.
    bad = bytearray(chain)
    bad[0] ^= 0x01
    expect_fail("a chain magic change is rejected", verify_chain, bytes(bad),
                p_root_public)
    expect_fail("a chain signed by another P_ROOT is rejected", verify_chain,
                chain, other_public)
    expect_fail("a chain with a moved P_ROOT pin is rejected", verify_chain,
                chain, p_root_public, "00" * 32)
    expect_blocked("a chain with no expected P_ROOT is BLOCKED", verify_chain,
                   chain, None)
    expect_fail("a chain above the maximum is rejected", verify_chain,
                chain + b"\0", p_root_public)

    body_bytes = chain[:CHAIN_HEADER_BYTES]
    magic, version, flags, generation, public_len = CHAIN_HEADER.unpack(
        body_bytes)
    for name, header in (
            ("a chain version change is rejected",
             CHAIN_HEADER.pack(magic, 2, flags, generation, public_len)),
            ("a chain flag change is rejected",
             CHAIN_HEADER.pack(magic, version, 1, generation, public_len)),
            ("a chain generation above 16 is rejected",
             CHAIN_HEADER.pack(magic, version, flags, 17, public_len)),
            ("a chain with a zero public-key length is rejected",
             CHAIN_HEADER.pack(magic, version, flags, generation, 0))):
        mutated = header + chain[CHAIN_HEADER_BYTES:]
        expect_fail(name, verify_chain, mutated, p_root_public)

    tampered = bytearray(chain)
    tampered[-1] ^= 0x01
    expect_fail("a one-bit chain signature change is rejected", verify_chain,
                bytes(tampered), p_root_public)

    # Release record negatives.
    expect_fail("a one-bit record signature change is rejected", verify_record,
                body, bytes([signature[0] ^ 1]) + signature[1:], p_rel_public)
    expect_fail("a record signed by another P_REL is rejected", verify_record,
                body, signature, other_public)
    wrong_domain = _sign(
        _private_key(p_rel_private, "P_REL"),
        b"m4-release-record/v2" + canonical_bytes(body))
    expect_fail("a record in the wrong domain is rejected", verify_record,
                body, wrong_domain, p_rel_public)
    expect_blocked("a record with no expected P_REL is BLOCKED", verify_record,
                   body, signature, None)
    expect_blocked("a record with no signature is BLOCKED", verify_record,
                   body, b"", p_rel_public)
    expect_fail("a short record signature is rejected", verify_record, body,
                signature[:-1], p_rel_public)

    for name, mutate in (
            ("a record schema change is rejected",
             lambda b: b.__setitem__("schema", "m4-release-record/v2")),
            ("a model version below 1024 is rejected",
             lambda b: b.__setitem__("model_version", 1023)),
            ("a model version above 16384 is rejected",
             lambda b: b.__setitem__("model_version", 16385)),
            ("a model id field of the wrong width is rejected",
             lambda b: b.__setitem__("model_id", "00" * 16)),
            ("a package root of the wrong width is rejected",
             lambda b: b.__setitem__("package_root", "00" * 16)),
            ("a min generation mismatch is rejected",
             lambda b: b.__setitem__("min_security_generation", 2)),
            ("a release generation mismatch is rejected",
             lambda b: b.__setitem__("release_record_generation", 2)),
            ("an unknown record field is rejected",
             lambda b: b.__setitem__("extra", 1))):
        mutated = dict(body)
        mutate(mutated)
        expect_fail(name, verify_record, mutated, signature, p_rel_public)

    # Generation acceptance negatives.
    for name, kwargs in (
            ("a revoked release below G is rejected",
             dict(chain_generation=1, record=body, g_hw=2)),
            ("a chain generation mismatch is rejected",
             dict(chain_generation=2, record=body, g_hw=0)),
            ("a model id mismatch is rejected",
             dict(chain_generation=1, record=body, g_hw=0,
                  package_model_id="other-model")),
            ("a model version mismatch is rejected",
             dict(chain_generation=1, record=body, g_hw=0,
                  package_model_version=1501)),
            ("a package root mismatch is rejected",
             dict(chain_generation=1, record=body, g_hw=0,
                  package_root="cd" * 32))):
        expect_acceptance_fail(name, **kwargs)

    terminal_body = dict(body)
    terminal_body["model_version"] = 16000
    terminal_body["min_security_generation"] = 15
    terminal_body["release_record_generation"] = 15
    expect_acceptance_ok("a terminal-adjacent release at G=15 authorises",
                         chain_generation=15, record=terminal_body, g_hw=15)

    # Self digest and size.
    sealed = dict(body)
    sealed["release_record_sha256"] = hashlib.sha256(
        canonical_bytes(sealed)).hexdigest()
    expect_ok("an optional self digest is accepted", verify_record, sealed,
              _sign(_private_key(p_rel_private, "P_REL"),
                    signature_input(sealed)), p_rel_public)
    bad_digest = dict(sealed)
    bad_digest["release_record_sha256"] = "00" * 32
    expect_fail("a wrong self digest is rejected", verify_record, bad_digest,
                signature, p_rel_public)

    # File-level fixtures.
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        record = root / "record"
        record.mkdir()
        (record / "release-record.json").write_text(
            json.dumps(body, indent=2, sort_keys=True) + "\n", encoding="ascii")
        (record / "release-record.sig").write_bytes(signature)
        read_body, read_sig = read_record(record)
        check(read_body == body and read_sig == signature,
              "the two record files round-trip")
        (root / "missing").mkdir()
        expect_blocked("a missing release-record.json is BLOCKED", read_record,
                       root / "missing")
        (root / "missing-sig").mkdir()
        (root / "missing-sig" / "release-record.json").write_text(
            json.dumps(body) + "\n", encoding="ascii")
        expect_blocked("a missing release-record.sig is BLOCKED", read_record,
                       root / "missing-sig")
        (root / "bad-json").mkdir()
        (root / "bad-json" / "release-record.json").write_text("{")
        (root / "bad-json" / "release-record.sig").write_bytes(signature)
        expect_fail("malformed record JSON is rejected", read_record,
                    root / "bad-json")

    # Writer and boundary negatives.
    expect_fail("the writer rejects a model version below 1024", build_record,
                model_id="vector-model", model_version=1023,
                package_root=package_root, p_rel_private_pem=p_rel_private)
    expect_fail("the writer rejects a bad model id", build_record,
                model_id="x" * 33, model_version=1500,
                package_root=package_root, p_rel_private_pem=p_rel_private)
    expect_fail("the writer rejects a short package root", build_record,
                model_id="vector-model", model_version=1500,
                package_root="ab", p_rel_private_pem=p_rel_private)
    expect_blocked("the writer needs a P_REL key", build_record,
                   model_id="vector-model", model_version=1500,
                   package_root=package_root, p_rel_private_pem="")

    print(f"\n{checks} checks, {failures} failures")
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI --

def _read_text(path: pathlib.Path, label: str) -> str:
    try:
        return path.read_text(encoding="ascii")
    except FileNotFoundError as exc:
        raise BlockedError(f"{label} is missing: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise ReleaseError(f"{label} is not ASCII: {exc}") from exc
    except OSError as exc:
        raise BlockedError(f"cannot read {label}: {exc}") from exc


def cmd_chain_build(args: argparse.Namespace) -> int:
    chain = build_chain(
        args.generation,
        _read_text(args.p_rel_pub, "the P_REL public key"),
        _read_text(args.p_root_key, "the P_ROOT private key"))
    args.out.write_bytes(chain)
    print(f"wrote {args.out} ({len(chain)} bytes, generation {args.generation})")
    return 0


def cmd_chain_verify(args: argparse.Namespace) -> int:
    data = args.chain.read_bytes() if args.chain.is_file() else None
    if data is None:
        raise BlockedError(f"the chain is missing: {args.chain}")
    result = verify_chain(
        data, _read_text(args.p_root_pub, "the P_ROOT public key"),
        args.p_root_sha256)
    print(f"PASS  chain generation {result['generation']}")
    print(f"P_REL sha256 {result['p_rel_sha256']}")
    return 0


def cmd_record_build(args: argparse.Namespace) -> int:
    body, signature = build_record(
        model_id=args.model_id, model_version=args.model_version,
        package_root=args.package_root,
        p_rel_private_pem=_read_text(args.p_rel_key, "the P_REL key"))
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "release-record.json").write_text(
        json.dumps(body, indent=2, sort_keys=True) + "\n", encoding="ascii")
    (args.out / "release-record.sig").write_bytes(signature)
    print(f"wrote {args.out}")
    print(f"model_version {body['model_version']}")
    print(f"release_record_generation {body['release_record_generation']}")
    print(f"canonical_bytes {len(canonical_bytes(body))}")
    return 0


def cmd_record_verify(args: argparse.Namespace) -> int:
    body, signature = read_record(args.record)
    if args.chain is not None:
        if args.p_root_pub is None:
            raise BlockedError("the P_ROOT public key is missing")
        chain = args.chain.read_bytes() if args.chain.is_file() else None
        if chain is None:
            raise BlockedError(f"the chain is missing: {args.chain}")
        result = verify_release(
            chain=chain, record=body, signature=signature,
            p_root_public_pem=_read_text(args.p_root_pub,
                                         "the P_ROOT public key"),
            p_rel_public_pem=_read_text(args.p_rel_pub,
                                        "the P_REL public key"),
            p_root_sha256=args.p_root_sha256,
            p_rel_sha256=args.p_rel_sha256, g_hw=args.g_hw,
            package_model_id=args.expect_model_id,
            package_model_version=args.expect_model_version,
            package_root=args.expect_package_root)
    else:
        if args.g_hw is not None or args.expect_model_id is not None or \
                args.expect_model_version is not None or \
                args.expect_package_root is not None:
            raise BlockedError("the chain is required for acceptance checks")
        verify_record(
            body, signature,
            _read_text(args.p_rel_pub, "the P_REL public key"))
        result = {"release_record_generation":
                  body["release_record_generation"],
                  "model_version": body["model_version"],
                  "g_target": None}
    print(f"PASS  {args.record} is a valid M4-I3 release record")
    print(f"model_version {result['model_version']}")
    print(f"release_record_generation {result['release_record_generation']}")
    if result.get("g_target") is not None:
        print(f"G_target {result['g_target']}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    chain_build = sub.add_parser(
        "chain-build", help="sign a P_REL public key into an M4RC chain")
    chain_build.add_argument("--generation", type=int, required=True)
    chain_build.add_argument("--p-rel-pub", type=pathlib.Path, required=True)
    chain_build.add_argument("--p-root-key", type=pathlib.Path, required=True)
    chain_build.add_argument("--out", type=pathlib.Path, required=True)
    chain_build.set_defaults(func=cmd_chain_build)

    chain_verify = sub.add_parser(
        "chain-verify", help="verify an M4RC chain against P_ROOT")
    chain_verify.add_argument("--chain", type=pathlib.Path, required=True)
    chain_verify.add_argument("--p-root-pub", type=pathlib.Path, required=True)
    chain_verify.add_argument("--p-root-sha256")
    chain_verify.set_defaults(func=cmd_chain_verify)

    record_build = sub.add_parser(
        "record-build", help="build and sign a release record")
    record_build.add_argument("--model-id", required=True)
    record_build.add_argument("--model-version", type=int, required=True)
    record_build.add_argument("--package-root", required=True)
    record_build.add_argument("--p-rel-key", type=pathlib.Path, required=True)
    record_build.add_argument("--out", type=pathlib.Path, required=True)
    record_build.set_defaults(func=cmd_record_build)

    record_verify = sub.add_parser(
        "record-verify", help="verify a release record and its generation")
    record_verify.add_argument("--record", type=pathlib.Path, required=True)
    record_verify.add_argument("--p-rel-pub", type=pathlib.Path, required=True)
    record_verify.add_argument("--p-rel-sha256")
    record_verify.add_argument("--chain", type=pathlib.Path)
    record_verify.add_argument("--p-root-pub", type=pathlib.Path)
    record_verify.add_argument("--p-root-sha256")
    record_verify.add_argument("--g-hw", type=int)
    record_verify.add_argument("--expect-model-id")
    record_verify.add_argument("--expect-model-version", type=int)
    record_verify.add_argument("--expect-package-root")
    record_verify.set_defaults(func=cmd_record_verify)

    selftest = sub.add_parser("self-test", help="run the negative fixtures")
    selftest.set_defaults(func=lambda _args: self_test())

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except BlockedError as exc:
        print(f"BLOCKED  {exc}", file=sys.stderr)
        return 2
    except ReleaseError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
