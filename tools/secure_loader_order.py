#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Secure loader ordering: package authentication and plaintext release.

The expected order is:

  1. verify the publisher signature and signed metadata;
  2. unwrap the DEK only after the signed metadata is accepted;
  3. verify the payload authentication tag with the unwrapped DEK;
  4. release plaintext only after the tag passes.

Unwrapping the DEK before the tag is correct and expected: the GCM/HMAC tag is
keyed by material derived from the DEK. The security property is that no
unauthenticated plaintext reaches the loader, not that the DEK is unwrapped
last.

The probe instruments the real reference verifier in tools/model_package.py.
It is host-only and uses ephemeral test keys. No board, no eFuse and no
production key are used.

Run from the repository root or from tools/:

  python3 tools/secure_loader_order.py --evidence /tmp/sl-order.json
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import pathlib
import sys
import tempfile

import model_package as mp
from cryptography.hazmat.primitives.asymmetric import rsa


CHECKS = 0
FAILURES = 0


def check(condition: bool, name: str, detail: str = "") -> None:
    global CHECKS, FAILURES
    CHECKS += 1
    if condition:
        print(f"PASS  {name}")
    else:
        FAILURES += 1
        print(f"FAIL  {name}" + (f": {detail}" if detail else ""))


@contextlib.contextmanager
def instrumented(events: list[str]):
    """Record the ordering of the real verifier's security operations."""

    originals: dict[str, object] = {}

    def wrap(module: object, name: str, event: str) -> None:
        original = getattr(module, name)

        def wrapper(*args, **kwargs):
            events.append(event)
            return original(*args, **kwargs)

        originals[name] = original
        setattr(module, name, wrapper)

    wrap(mp, "verify_signature", "signature")
    wrap(mp, "unwrap_dek", "unwrap")
    wrap(mp, "derive_keys", "derive")
    wrap(mp, "decrypt_tile", "plaintext")
    wrap(mp.hmac, "compare_digest", "tag")
    try:
        yield
    finally:
        for name, original in originals.items():
            module = mp.hmac if name == "compare_digest" else mp
            setattr(module, name, original)


def copy_package(source: pathlib.Path, target: pathlib.Path) -> None:
    target.mkdir(parents=True, exist_ok=True)
    (target / "manifest.bin").write_bytes((source / "manifest.bin").read_bytes())
    (target / "payload.bin").write_bytes((source / "payload.bin").read_bytes())


def mutate_byte(path: pathlib.Path, offset: int) -> None:
    data = bytearray(path.read_bytes())
    data[offset] ^= 0x01
    path.write_bytes(bytes(data))


def check_order(events: list[str], *, expect_unwrap: bool,
                allow_decrypt: bool, loaded: bool, name: str) -> None:
    if expect_unwrap:
        check("unwrap" in events, f"{name}: DEK unwrap attempted")
        if "unwrap" in events:
            check(events.index("signature") < events.index("unwrap"),
                  f"{name}: signature is verified before DEK unwrap")
    else:
        check("unwrap" not in events, f"{name}: no DEK unwrap")

    if not allow_decrypt:
        check("plaintext" not in events,
              f"{name}: no plaintext is released on failure")
    elif loaded:
        check("plaintext" in events, f"{name}: plaintext is released")
        if "plaintext" in events:
            first = events.index("plaintext")
            check("tag" in events[:first],
                  f"{name}: a tag check precedes plaintext release")
            check("unwrap" in events[:first],
                  f"{name}: DEK unwrap precedes plaintext release")
    # A late tamper may authenticate earlier tiles before the failing tile.
    # Decryption of those tiles is allowed; the caller must still receive
    # nothing, which run_case checks separately.


def run_case(source: pathlib.Path, publisher_public, device_private,
             *, name: str, mutate=None, expect_error: bool,
             expect_unwrap: bool, allow_decrypt: bool,
             evidence: dict) -> None:
    with tempfile.TemporaryDirectory(prefix="secure-loader-order-") as tmp:
        target = pathlib.Path(tmp) / "package"
        copy_package(source, target)
        if mutate is not None:
            mutate(target)
        events: list[str] = []
        error = None
        result = None
        with instrumented(events):
            try:
                result = mp.verify_package_bytes(
                    target, publisher_public, device_private)
            except Exception as exc:  # PackageError and cryptography errors
                error = exc
        loaded = result is not None and bool(result[1])
        if expect_error:
            check(error is not None, f"{name}: rejected",
                  "the verifier accepted the input")
            check(result is None,
                  f"{name}: no plaintext is returned to the caller")
        else:
            check(error is None, f"{name}: accepted",
                  f"{type(error).__name__}: {error}" if error else "")
        check_order(events, expect_unwrap=expect_unwrap,
                    allow_decrypt=allow_decrypt, loaded=loaded, name=name)
        evidence["cases"].append({
            "name": name,
            "error": None if error is None else type(error).__name__,
            "events": events,
            "decrypt_calls": events.count("plaintext"),
            "plaintext_entries": 0 if result is None else len(result[1]),
        })


def sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--evidence", type=pathlib.Path)
    args = parser.parse_args(argv)

    evidence = {"schema": "secure-loader-order-evidence/v1", "cases": []}

    with tempfile.TemporaryDirectory(prefix="secure-loader-order-keys-") as tmp:
        root = pathlib.Path(tmp)
        keys = mp.write_keys(root / "keys")
        publisher = mp.load_private_key(keys[0])
        publisher_public = mp.load_public_key(keys[1])
        device = mp.load_private_key(keys[2])
        device_public = mp.load_public_key(keys[3])
        other_device = rsa.generate_private_key(
            public_exponent=65537, key_size=2048)

        package = root / "package"
        manifest = mp.pack_package(
            package, mp.default_spec(), bytes(range(32)), bytes(range(16)),
            publisher, device_public, 0, None)

        evidence["package"] = {
            "manifest_sha256": sha256(package / "manifest.bin"),
            "payload_sha256": sha256(package / "payload.bin"),
            "model_id": manifest.model_id_text(),
            "model_version": manifest.model_version,
            "entries": len(manifest.entries),
        }

        def tampered_signature(target: pathlib.Path) -> None:
            mutate_byte(target / "manifest.bin", 16)

        def tampered_ciphertext(target: pathlib.Path) -> None:
            mutate_byte(target / "payload.bin", 0)

        def tampered_tag(target: pathlib.Path) -> None:
            entry = manifest.entries[0]
            _, _, plaintext_len = mp.tile_meta(entry, 0)
            mutate_byte(target / "payload.bin",
                        entry.offset + plaintext_len)

        def truncated_payload(target: pathlib.Path) -> None:
            data = (target / "payload.bin").read_bytes()
            (target / "payload.bin").write_bytes(data[:-1])

        def late_ciphertext(target: pathlib.Path) -> None:
            data = bytearray((target / "payload.bin").read_bytes())
            data[-64] ^= 0x01
            (target / "payload.bin").write_bytes(bytes(data))

        run_case(package, publisher_public, device, name="valid package",
                 expect_error=False, expect_unwrap=True,
                 allow_decrypt=True, evidence=evidence)
        run_case(package, publisher_public, device,
                 name="invalid publisher signature",
                 mutate=tampered_signature, expect_error=True,
                 expect_unwrap=False, allow_decrypt=False,
                 evidence=evidence)
        run_case(package, publisher_public, device,
                 name="tampered ciphertext",
                 mutate=tampered_ciphertext, expect_error=True,
                 expect_unwrap=True, allow_decrypt=False,
                 evidence=evidence)
        run_case(package, publisher_public, device,
                 name="tampered tag",
                 mutate=tampered_tag, expect_error=True,
                 expect_unwrap=True, allow_decrypt=False,
                 evidence=evidence)
        run_case(package, publisher_public, device,
                 name="late ciphertext after earlier tiles",
                 mutate=late_ciphertext, expect_error=True,
                 expect_unwrap=True, allow_decrypt=True,
                 evidence=evidence)
        run_case(package, publisher_public, device,
                 name="truncated payload",
                 mutate=truncated_payload, expect_error=True,
                 expect_unwrap=False, allow_decrypt=False,
                 evidence=evidence)
        run_case(package, publisher_public, other_device,
                 name="wrong device key", expect_error=True,
                 expect_unwrap=True, allow_decrypt=False,
                 evidence=evidence)
        run_case(package, publisher_public, None,
                 name="metadata only, no device key", expect_error=False,
                 expect_unwrap=False, allow_decrypt=False,
                 evidence=evidence)

    evidence["checks"] = CHECKS
    evidence["failures"] = FAILURES
    if args.evidence is not None:
        args.evidence.parent.mkdir(parents=True, exist_ok=True)
        args.evidence.write_text(
            json.dumps(evidence, indent=2, sort_keys=True) + "\n")

    print(f"{CHECKS} checks, {FAILURES} failures")
    print("HQ-2.4 PASS" if FAILURES == 0 else "HQ-2.4 FAIL")
    return 0 if FAILURES == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
