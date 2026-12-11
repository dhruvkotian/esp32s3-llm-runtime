#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""M4-I3 identity export and publisher authorisation checks.

This is a host-only verifier. It uses ephemeral RSA-3072 test keys generated in
memory by the self-test and never reads or writes a production key. It proves
four things that the device path will rely on:

  - the provisioning record signature over the canonical manifest bytes,
    using the same PKCS#1 v1.5 SHA-256 scheme as rt_sec_verify;
  - D_ID is the first 16 bytes of the D_SIGN public-key digest;
  - the D_SIGN challenge-response over a station nonce, with replay refusal;
  - the P_ROOT chain, release-key and model-floor generation equality from
    sections 4.1, 4.4 and 5.2.

Verdicts are PASS, FAIL and BLOCKED. FAIL means a signature or policy check
rejected the input. BLOCKED means a required input or crypto backend is
missing, so the decision cannot be made safely.

Usage:
    python3 tools/m4_identity.py self-test
"""

from __future__ import annotations

import argparse
import hashlib
import sys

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

AUTH_DOMAIN = b"m4/id-challenge/v1"
RECORD_DOMAIN = mm.SCHEMA.encode("ascii")
NONCE_BYTES = 32
D_ID_BYTES = mm.D_ID_BYTES
RSA_BITS = 3072
SIGNATURE_BYTES = RSA_BITS // 8

M4_MAX_GENERATION = mm.M4_MAX_GENERATION
VERSIONS_PER_GENERATION = mm.M4_VERSIONS_PER_GENERATION
MODEL_CAP = mm.M4_MODEL_CAP


class AuthError(Exception):
    """An input cannot be checked."""


# ------------------------------------------------------------------ helpers --

def d_id_from_pem(public_pem: str) -> bytes:
    """D_ID = SHA-256(D_SIGN public key PEM)[:16].

    The manifest records the full digest as d_id_public_sha256 and the
    truncated value as d_id, so the two are always consistent.
    """
    if not isinstance(public_pem, str) or not public_pem:
        raise AuthError("the D_SIGN public key is missing")
    return hashlib.sha256(public_pem.encode("utf-8")).digest()[:D_ID_BYTES]


def _private_key(private_pem: str):
    return serialization.load_pem_private_key(
        private_pem.encode("utf-8"), password=None)


def _public_key(public_pem: str):
    return serialization.load_pem_public_key(public_pem.encode("utf-8"))


def record_signature_input(body: dict) -> bytes:
    """The domain-separated bytes that a P_REL record signature covers.

    Section 4 of M4-I3-DEVICE-PACKAGES.md fixes the preimage as the ASCII
    schema domain followed by the canonical body with manifest_sha256 removed.
    """
    return RECORD_DOMAIN + mm.canonical_bytes(body)


def sign_record(body: dict, private_pem: str) -> bytes:
    """Sign the canonical manifest bytes with P_REL (test key only)."""
    if not HAVE_CRYPTO:
        raise AuthError("python cryptography is unavailable")
    key = _private_key(private_pem)
    if key.key_size != RSA_BITS:
        raise AuthError("P_REL must be RSA-3072")
    return key.sign(record_signature_input(body), padding.PKCS1v15(),
                    hashes.SHA256())


def verify_record(body: dict, signature: bytes | None,
                  public_pem: str | None) -> str:
    """Verify a provisioning record signature over the canonical manifest."""
    if not HAVE_CRYPTO:
        return BLOCKED
    if not isinstance(signature, (bytes, bytearray)) or not signature:
        return BLOCKED
    if not isinstance(public_pem, str) or not public_pem:
        return BLOCKED
    if len(signature) != SIGNATURE_BYTES:
        return FAIL
    try:
        key = _public_key(public_pem)
    except ValueError:
        return BLOCKED
    try:
        key.verify(bytes(signature), record_signature_input(body),
                   padding.PKCS1v15(), hashes.SHA256())
    except InvalidSignature:
        return FAIL
    return PASS


def challenge_message(nonce: bytes, d_id: bytes, generation: int) -> bytes:
    """The exact bytes that D_SIGN signs for a provisioning challenge."""
    if len(nonce) != NONCE_BYTES:
        raise AuthError("the station nonce must be 32 bytes")
    if len(d_id) != D_ID_BYTES:
        raise AuthError("D_ID must be 16 bytes")
    if not isinstance(generation, int) or isinstance(generation, bool):
        raise AuthError("the generation must be an integer")
    if not (0 <= generation <= M4_MAX_GENERATION):
        raise AuthError("the generation must be 0..16")
    return (AUTH_DOMAIN + bytes(nonce) + bytes(d_id) +
            generation.to_bytes(2, "big"))


def sign_challenge(private_pem: str, nonce: bytes, d_id: bytes,
                   generation: int) -> bytes:
    if not HAVE_CRYPTO:
        raise AuthError("python cryptography is unavailable")
    key = _private_key(private_pem)
    return key.sign(challenge_message(nonce, d_id, generation),
                    padding.PKCS1v15(), hashes.SHA256())


def verify_challenge(public_pem: str | None, nonce: bytes, d_id: bytes,
                     generation: int, signature: bytes | None,
                     seen_nonces: set[bytes]) -> str:
    """Verify the D_SIGN challenge and refuse a replayed nonce.

    `seen_nonces` is the station ledger. A verified nonce is recorded, so a
    second presentation of the same nonce is a replay and fails. The function
    does not record a nonce that failed verification.
    """
    if not HAVE_CRYPTO:
        return BLOCKED
    if not isinstance(public_pem, str) or not public_pem:
        return BLOCKED
    if not isinstance(signature, (bytes, bytearray)) or not signature:
        return BLOCKED
    if len(signature) != SIGNATURE_BYTES:
        return FAIL
    if nonce in seen_nonces:
        return FAIL
    try:
        if d_id_from_pem(public_pem) != bytes(d_id):
            return FAIL
        message = challenge_message(nonce, d_id, generation)
        key = _public_key(public_pem)
    except (AuthError, ValueError):
        return BLOCKED
    try:
        key.verify(bytes(signature), message, padding.PKCS1v15(),
                   hashes.SHA256())
    except InvalidSignature:
        return FAIL
    seen_nonces.add(bytes(nonce))
    return PASS


def authorization_errors(*, chain_generation: int, release_key_generation: int,
                         effective_generation: int,
                         min_security_generation: int,
                         model_version: int) -> list[str]:
    """Section 4.4 and 5.2 generation checks for a release.

    release_key_generation is the frozen release-record and NVS field name. In
    the provisioning manifest schema the same value is
    release_record_generation. effective_generation is G_hw from SECURE_VERSION.
    """
    errors: list[str] = []

    for name, value in (("chain_generation", chain_generation),
                        ("release_key_generation", release_key_generation),
                        ("effective_generation", effective_generation),
                        ("min_security_generation", min_security_generation)):
        if not isinstance(value, int) or isinstance(value, bool) or value < 0:
            errors.append(f"{name} must be a non-negative integer")
    if errors:
        return errors
    if not isinstance(model_version, int) or isinstance(model_version, bool):
        return ["model_version must be an integer"]

    if min_security_generation != model_version // VERSIONS_PER_GENERATION:
        errors.append(
            "min_security_generation is not floor(model_version / 1024)")
    if release_key_generation != min_security_generation:
        errors.append(
            "release_key_generation is not min_security_generation")
    if effective_generation > M4_MAX_GENERATION:
        errors.append("the effective generation is above 16")
        return errors

    g_target = max(effective_generation, min_security_generation)
    if g_target > M4_MAX_GENERATION:
        errors.append("the target generation is above 16")
        return errors

    if release_key_generation < effective_generation:
        errors.append("the release key generation is revoked by G")
    if release_key_generation != g_target:
        errors.append("the release key generation is not the target")

    if chain_generation != release_key_generation:
        errors.append("the P_ROOT chain generation is not the release key "
                      "generation")

    floor = g_target * VERSIONS_PER_GENERATION
    if model_version > MODEL_CAP:
        errors.append("the model version is above the cap")
    if model_version < floor:
        errors.append("the model version is below C(G_target)")
    if floor < MODEL_CAP and model_version >= floor + VERSIONS_PER_GENERATION:
        errors.append("the model version is outside the interval")
    return errors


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

    def check_verdict(got: str, want: str, name: str) -> None:
        check(got == want, name, f"got {got}, want {want}")

    p_rel_private, p_rel_public = _generate_keypair()
    d_sign_private, d_sign_public = _generate_keypair()

    body = mm.seal_manifest(mm.make_test_body(mm.make_test_blob()))
    check(mm.validate_body(body) == [], "baseline manifest validates")

    # D_ID derivation and the manifest cross-check.
    d_id = d_id_from_pem(d_sign_public)
    check(len(d_id) == D_ID_BYTES, "D_ID is 16 bytes")
    check(d_id.hex() == hashlib.sha256(
        d_sign_public.encode("utf-8")).hexdigest()[:D_ID_BYTES * 2],
        "D_ID is the truncated D_SIGN digest")
    check(body["keys"]["d_id"] == body["keys"]["d_id_public_sha256"]
          [:D_ID_BYTES * 2], "the manifest D_ID matches its digest")
    try:
        d_id_from_pem("")
    except AuthError:
        check(True, "an empty public key has no D_ID")
    else:
        check(False, "an empty public key has no D_ID", "accepted")

    # Provisioning record signature.
    signature = sign_record(body, p_rel_private)
    check(len(signature) == SIGNATURE_BYTES,
          "a P_REL signature is 384 bytes")
    check_verdict(verify_record(body, signature, p_rel_public), PASS,
                  "a valid P_REL record signature verifies")
    check_verdict(verify_record(body, signature, d_sign_public), FAIL,
                  "a substituted public key is rejected")

    tampered = mm.seal_manifest(mm._mutate(body, ("model_version",),
                                           body["model_version"] + 1))
    check_verdict(verify_record(tampered, signature, p_rel_public), FAIL,
                  "a re-sealed record with a changed field is rejected")

    bad_sig = bytearray(signature)
    bad_sig[0] ^= 0x01
    check_verdict(verify_record(body, bytes(bad_sig), p_rel_public), FAIL,
                  "a one-bit signature change is rejected")
    wrong_domain = _private_key(p_rel_private).sign(
        b"m4-provisioning-manifest/v2" + mm.canonical_bytes(body),
        padding.PKCS1v15(), hashes.SHA256())
    check_verdict(verify_record(body, wrong_domain, p_rel_public), FAIL,
                  "a signature in the wrong domain is rejected")
    check_verdict(verify_record(body, b"", p_rel_public), BLOCKED,
                  "a missing signature is BLOCKED")
    check_verdict(verify_record(body, signature, None), BLOCKED,
                  "a missing public key is BLOCKED")
    check_verdict(verify_record(body, b"\x00" * (SIGNATURE_BYTES - 1),
                                p_rel_public), FAIL,
                  "a short signature is rejected")

    # Release chain and generation policy.
    def chain_ok(**kwargs) -> bool:
        return authorization_errors(**kwargs) == []

    check(chain_ok(chain_generation=1, release_key_generation=1,
                   effective_generation=1, min_security_generation=1,
                   model_version=1024),
          "a G=1 release authorises")
    check(chain_ok(chain_generation=2, release_key_generation=2,
                   effective_generation=1, min_security_generation=2,
                   model_version=2048),
          "a staged release to G=2 authorises")
    check(chain_ok(chain_generation=16, release_key_generation=16,
                   effective_generation=16, min_security_generation=16,
                   model_version=16384),
          "the terminal G=16 release authorises")

    negatives = [
        ("a revoked release below G",
         dict(chain_generation=0, release_key_generation=0,
              effective_generation=1, min_security_generation=0,
              model_version=0)),
        ("a chain generation mismatch",
         dict(chain_generation=2, release_key_generation=1,
              effective_generation=1, min_security_generation=1,
              model_version=1024)),
        ("a release above the target generation",
         dict(chain_generation=2, release_key_generation=2,
              effective_generation=1, min_security_generation=1,
              model_version=1024)),
        ("a release below the target generation",
         dict(chain_generation=1, release_key_generation=1,
              effective_generation=1, min_security_generation=2,
              model_version=2048)),
        ("a target generation above 16",
         dict(chain_generation=17, release_key_generation=17,
              effective_generation=1, min_security_generation=17,
              model_version=17408)),
        ("a model below C(G_target)",
         dict(chain_generation=1, release_key_generation=1,
              effective_generation=1, min_security_generation=1,
              model_version=1023)),
        ("a model above the interval",
         dict(chain_generation=1, release_key_generation=1,
              effective_generation=1, min_security_generation=1,
              model_version=2048)),
        ("a model above the cap",
         dict(chain_generation=16, release_key_generation=16,
              effective_generation=16, min_security_generation=16,
              model_version=16385)),
    ]
    for name, kwargs in negatives:
        check(not chain_ok(**kwargs), f"reject: {name}")

    # D_SIGN challenge-response.
    nonce = bytes(range(NONCE_BYTES))
    challenge_sig = sign_challenge(d_sign_private, nonce, d_id, 1)
    seen: set[bytes] = set()
    check_verdict(verify_challenge(d_sign_public, nonce, d_id, 1,
                                   challenge_sig, seen), PASS,
                  "a fresh D_SIGN challenge verifies")
    check(nonce in seen, "the station records the accepted nonce")
    check_verdict(verify_challenge(d_sign_public, nonce, d_id, 1,
                                   challenge_sig, seen), FAIL,
                  "a replayed nonce is rejected")
    check_verdict(verify_challenge(p_rel_public, nonce, d_id, 1,
                                   challenge_sig, set()), FAIL,
                  "a substituted D_SIGN key is rejected")
    check_verdict(verify_challenge(d_sign_public, nonce,
                                   d_id_from_pem(p_rel_public), 1,
                                   challenge_sig, set()), FAIL,
                  "a mismatched D_ID is rejected")
    check_verdict(verify_challenge(d_sign_public, nonce, d_id, 2,
                                   challenge_sig, set()), FAIL,
                  "a mismatched generation is rejected")
    check_verdict(verify_challenge(d_sign_public, bytes(range(1, 33)), d_id,
                                   1, challenge_sig, set()), FAIL,
                  "a tampered nonce is rejected")
    check_verdict(verify_challenge(None, nonce, d_id, 1, challenge_sig, set()),
                  BLOCKED, "a missing D_SIGN key is BLOCKED")
    check_verdict(verify_challenge(d_sign_public, nonce, d_id, 1, b"", set()),
                  BLOCKED, "a missing challenge signature is BLOCKED")

    # The challenge message is domain separated and length checked.
    message = challenge_message(nonce, d_id, 1)
    check(message.startswith(AUTH_DOMAIN),
          "the challenge starts with the domain string")
    check(len(message) == len(AUTH_DOMAIN) + NONCE_BYTES + D_ID_BYTES + 2,
          "the challenge carries nonce, D_ID and generation")
    for bad_nonce, bad_d_id, bad_generation in (
            (b"", d_id, 1),
            (nonce, b"", 1),
            (nonce, d_id, 17)):
        try:
            challenge_message(bad_nonce, bad_d_id, bad_generation)
        except AuthError:
            check(True, "a malformed challenge input is rejected")
        else:
            check(False, "a malformed challenge input is rejected", "accepted")

    print(f"\n{checks} checks, {failures} failures")
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI --

def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("self-test", help="run the host authorization fixture")
    args = parser.parse_args(argv)
    if args.command == "self-test":
        return self_test()
    return 2


if __name__ == "__main__":
    sys.exit(main())
