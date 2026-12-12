#!/usr/bin/env python3
"""H3-B Secure Boot v2 four-image acceptance matrix (preparation only).

Board A cannot prove signature enforcement: Secure Boot is disabled and no
eFuse burn is authorised. This tool prepares the four images that a separate
sacrificial target with an enrolled ephemeral key must run. It does not enrol
a key, burn an eFuse, write flash or claim a result.

Variants, all from the same unsigned app image:

  control        signed with key A, expected to boot
  modified       signed with key A, one payload byte changed, expected rejected
  wrong-key      signed with key B, expected rejected
  invalid-block  signed with key A, signature-block magic corrupted, expected
                 rejected

The modified byte is inside the image payload, not the header and not the
signature sector, so the image stays structurally parseable and the rejection
can only come from the signature check.

Secure Boot v2 signs a 4 KiB-aligned image and appends a 4096-byte signature
sector. Block 0 begins at the sector start with magic 0xE7 and version 0x02.
The tool uses those facts and shells out to ``espsecure.py`` for signing. It
never generates or stores a private key: the operator supplies two ephemeral
keys outside the repository and destroys them after the run.

Usage:
    m4_h3b_matrix.py plan --out build/h3b/
    m4_h3b_matrix.py build --unsigned app.bin --key-a /tmp/h3b/a.pem \\
        --key-b /tmp/h3b/b.pem --out build/h3b/
    m4_h3b_matrix.py selftest
"""

import argparse
import hashlib
import json
import pathlib
import subprocess
import sys

SECTOR_BYTES = 4096
SIG_BLOCK_BYTES = 1216
SIG_MAGIC = 0xE7
SIG_VERSION = 0x02
DEFAULT_MODIFY_OFFSET = 0x1000
VARIANTS = ("control", "modified", "wrong-key", "invalid-block")


class MatrixError(Exception):
    pass


def is_within(path, root):
    try:
        pathlib.Path(path).resolve().relative_to(pathlib.Path(root).resolve())
        return True
    except ValueError:
        return False


def signature_offset(blob):
    """Start of the appended signature sector, or None if not sector aligned."""
    if len(blob) < 2 * SECTOR_BYTES or len(blob) % SECTOR_BYTES != 0:
        return None
    return len(blob) - SECTOR_BYTES


def block_valid(blob):
    offset = signature_offset(blob)
    if offset is None:
        return False
    return blob[offset] == SIG_MAGIC and blob[offset + 1] == SIG_VERSION


def split_signed(blob):
    offset = signature_offset(blob)
    if offset is None:
        raise MatrixError("a signed image must be a whole number of 4 KiB sectors")
    if not block_valid(blob):
        raise MatrixError("the signature block magic or version is not valid")
    return blob[:offset], blob[offset:]


def modified_image(blob, offset=DEFAULT_MODIFY_OFFSET):
    """Flip one payload byte, leaving the signature sector untouched."""
    image, _ = split_signed(blob)
    if not (0x20 <= offset < len(image)):
        raise MatrixError("the modify offset must be inside the image payload")
    out = bytearray(blob)
    out[offset] ^= 0x01
    return bytes(out)


def invalid_block_image(blob):
    """Corrupt the first signature-block magic, leaving the image untouched."""
    offset = signature_offset(blob)
    if offset is None:
        raise MatrixError("a signed image must be a whole number of 4 KiB sectors")
    out = bytearray(blob)
    out[offset] = 0x00
    return bytes(out)


def describe(path, variant, key_digest=None):
    blob = pathlib.Path(path).read_bytes()
    offset = signature_offset(blob)
    document = {
        "variant": variant,
        "file": pathlib.Path(path).name,
        "bytes": len(blob),
        "sha256": hashlib.sha256(blob).hexdigest(),
        "signature_offset": offset,
        "signature_block_valid": block_valid(blob),
    }
    if key_digest is not None:
        document["host_public_key_digest"] = key_digest
    return document


def build_plan():
    """The four-variant matrix and the guardrails, as data."""
    return {
        "schema": "m4-h3b-matrix/v1",
        "note": (
            "Preparation only. Nothing here is a signature-enforcement result "
            "until it runs on a Secure Boot v2 target with the matching "
            "ephemeral key digest enrolled."),
        "variants": [
            {
                "variant": "control",
                "signed_with": "key A",
                "expected": "accepted and booted",
            },
            {
                "variant": "modified",
                "signed_with": "key A",
                "change": "one payload byte",
                "expected": "rejected",
            },
            {
                "variant": "wrong-key",
                "signed_with": "key B",
                "expected": "rejected",
            },
            {
                "variant": "invalid-block",
                "signed_with": "key A",
                "change": "signature-block magic corrupted",
                "expected": "rejected",
            },
        ],
        "guardrails": [
            "ephemeral test keys stay outside the repository",
            "no key is enrolled and no eFuse is burned by this tool",
            "no image is written to a board by this tool",
            "record the ROM bootloader rejection reason, not the application",
            "destroy both ephemeral keys after the run",
        ],
    }


def run_espsecure(args):
    command = ["espsecure.py"] + args
    print("running:", " ".join(command))
    try:
        subprocess.run(command, check=True)
    except FileNotFoundError as error:
        raise MatrixError("espsecure.py is not on PATH") from error
    except subprocess.CalledProcessError as error:
        raise MatrixError(f"espsecure.py failed with status {error.returncode}") from error


def sign(unsigned, key, destination):
    run_espsecure(["sign_data", "--version", "2", "--keyfile", str(key),
                   "--output", str(destination), str(unsigned)])


def key_digest(key, destination):
    run_espsecure(["digest_rsa_public_key", "--keyfile", str(key),
                   "--output", str(destination)])
    return pathlib.Path(destination).read_bytes().hex()


def cmd_plan(args):
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    document = build_plan()
    (out / "plan.json").write_text(
        json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"wrote the four-variant plan to {out / 'plan.json'}")
    return 0


def cmd_build(args):
    unsigned = pathlib.Path(args.unsigned).resolve()
    key_a = pathlib.Path(args.key_a).resolve()
    key_b = pathlib.Path(args.key_b).resolve()
    out = pathlib.Path(args.out).resolve()
    repo = pathlib.Path(__file__).resolve().parent.parent

    if not unsigned.is_file():
        raise MatrixError(f"unsigned image not found: {unsigned}")
    for key in (key_a, key_b):
        if not key.is_file():
            raise MatrixError(f"key not found: {key}")
        if is_within(key, repo):
            raise MatrixError("ephemeral keys must not live in the repository")
    if key_a == key_b:
        raise MatrixError("key A and key B must be different")

    out.mkdir(parents=True, exist_ok=True)
    control = out / "control.bin"
    wrong = out / "wrong-key.bin"
    sign(unsigned, key_a, control)
    sign(unsigned, key_b, wrong)

    signed = control.read_bytes()
    image, _ = split_signed(signed)
    if not (0x20 <= args.modify_offset < len(image)):
        raise MatrixError("the modify offset must be inside the image payload")

    modified = out / "modified.bin"
    modified.write_bytes(modified_image(signed, args.modify_offset))
    invalid = out / "invalid-block.bin"
    invalid.write_bytes(invalid_block_image(signed))

    digest_a = key_digest(key_a, out / "key-a-digest.bin")
    digest_b = key_digest(key_b, out / "key-b-digest.bin")
    manifest = {
        "schema": "m4-h3b-matrix/v1",
        "note": build_plan()["note"],
        "unsigned_sha256": hashlib.sha256(unsigned.read_bytes()).hexdigest(),
        "modify_offset": args.modify_offset,
        "images": [
            describe(control, "control", digest_a),
            describe(modified, "modified", digest_a),
            describe(wrong, "wrong-key", digest_b),
            describe(invalid, "invalid-block", digest_a),
        ],
    }
    (out / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"wrote the four variants and manifest to {out}")
    return 0


def selftest():
    checks = []

    def check(name, condition, detail=""):
        checks.append((name, condition, detail))

    image = b"\xAA" * SECTOR_BYTES
    block = bytes([SIG_MAGIC, SIG_VERSION]) + b"\x00" * (SECTOR_BYTES - 2)
    signed = image + block

    check("the signature sector starts at the last 4 KiB",
          signature_offset(signed) == SECTOR_BYTES)
    check("a fresh block is structurally valid", block_valid(signed))
    check("split returns the image and the block",
          split_signed(signed) == (image, block))

    modified = modified_image(signed, 0x100)
    check("modified changes exactly one payload byte",
          len(modified) == len(signed) and
          sum(a != b for a, b in zip(signed, modified)) == 1)
    check("modified leaves the signature sector untouched",
          modified[SECTOR_BYTES:] == block)
    check("modified stays structurally valid but must fail the signature",
          block_valid(modified))

    invalid = invalid_block_image(signed)
    check("invalid-block leaves the image untouched",
          invalid[:SECTOR_BYTES] == image)
    check("invalid-block clears the magic and is structurally invalid",
          invalid[SECTOR_BYTES] == 0x00 and not block_valid(invalid))
    check("invalid-block changes exactly one byte",
          sum(a != b for a, b in zip(signed, invalid)) == 1)

    for name, blob in (("short", b"\x00" * 100),
                       ("unaligned", image + b"\x00" * 16),
                       ("no-magic", image + b"\x00" * SECTOR_BYTES)):
        try:
            split_signed(blob)
        except MatrixError:
            check(f"split refuses a {name} image", True)
        else:
            check(f"split refuses a {name} image", False)

    try:
        modified_image(signed, 0)
    except MatrixError:
        check("the modify offset cannot point into the header", True)
    else:
        check("the modify offset cannot point into the header", False)

    repo = pathlib.Path(__file__).resolve().parent.parent
    check("a key inside the repository is refused",
          is_within(repo / "test.pem", repo))
    check("a key outside the repository is allowed",
          not is_within("/tmp/opencode/h3b/a.pem", repo))

    plan = build_plan()
    names = tuple(item["variant"] for item in plan["variants"])
    check("the plan names the four variants in order", names == VARIANTS)
    check("the plan states that no key is enrolled or burned",
          any("no key is enrolled" in line for line in plan["guardrails"]))

    failures = 0
    for name, condition, detail in checks:
        if condition:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}" + (f" ({detail})" if detail else ""))
    print(f"\n{len(checks)} checks, {failures} failures")
    return 0 if failures == 0 else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    plan = sub.add_parser("plan", help="write the four-variant plan")
    plan.add_argument("--out", required=True)
    plan.set_defaults(func=cmd_plan)

    build = sub.add_parser("build", help="sign and derive the four variants")
    build.add_argument("--unsigned", required=True)
    build.add_argument("--key-a", required=True)
    build.add_argument("--key-b", required=True)
    build.add_argument("--modify-offset", type=lambda v: int(v, 0),
                       default=DEFAULT_MODIFY_OFFSET)
    build.add_argument("--out", required=True)
    build.set_defaults(func=cmd_build)

    test = sub.add_parser("selftest", help="run the transformation self-test")
    test.set_defaults(func=lambda args: selftest())

    args = parser.parse_args()
    try:
        return args.func(args)
    except MatrixError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
