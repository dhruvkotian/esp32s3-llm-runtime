#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Recompute the M4-I3 H1 HMAC tag on the station.

The device prints the domain, the 96-byte field vector and the tag. This tool
rebuilds the same vector from the published layout, derives
K_state = HMAC-SHA256(root, "m4/provisioning-state/v1"), then
tag = HMAC-SHA256(K_state, fields), and compares.

Read-only. It never contacts a board and never writes a key.

Examples:

    tools/m4_h1_hmac_verify.py --kat-root \
        --transcript logs/m4/h1/hmac-probe.txt

    tools/m4_h1_hmac_verify.py --root ~/.m4-gate3-testkeys/d_root.bin \
        --tag 9be36954...4ebc
"""

import argparse
import hashlib
import hmac
import re
import struct
import sys

DOMAIN = b"m4/provisioning-state/v1"
KAT_ROOT = bytes(range(32))
TAG_RE = re.compile(r"H1-TAG ([0-9a-f]{64})\b")


def build_fields() -> bytes:
    """The vector used by test_apps/m4_hmac_probe/main/main.c."""
    return (b"M4ST"
            + struct.pack("<HHHHIIIQ", 1, 1, 1, 0, 0, 0, 0, 7)
            + b"\x11" * 32
            + b"\x00" * 32)


def derive(root: bytes):
    kstate = hmac.new(root, DOMAIN, hashlib.sha256).digest()
    fields = build_fields()
    tag = hmac.new(kstate, fields, hashlib.sha256).hexdigest()
    return kstate, fields, tag


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--root", help="raw 32-byte HMAC root")
    source.add_argument("--kat-root", action="store_true",
                        help="use the public qualification vector 0x00..0x1f")
    parser.add_argument("--tag", help="expected 64-hex tag")
    parser.add_argument("--transcript",
                        help="serial transcript containing 'H1-TAG <hex>'")
    args = parser.parse_args()

    if args.kat_root:
        root = KAT_ROOT
        root_name = "public qualification KAT root 0x00..0x1f"
    else:
        try:
            with open(args.root, "rb") as fh:
                root = fh.read()
        except OSError as exc:
            print(f"cannot read root: {exc}", file=sys.stderr)
            return 2
        root_name = args.root

    if len(root) != 32:
        print(f"root must be 32 bytes, got {len(root)}", file=sys.stderr)
        return 2

    expected = args.tag
    if expected is None and args.transcript:
        try:
            with open(args.transcript, "r", encoding="ascii",
                      errors="replace") as fh:
                match = TAG_RE.search(fh.read())
        except OSError as exc:
            print(f"cannot read transcript: {exc}", file=sys.stderr)
            return 2
        if match is None:
            print("transcript has no H1-TAG line", file=sys.stderr)
            return 2
        expected = match.group(1)
    if expected is None:
        print("provide --tag or --transcript", file=sys.stderr)
        return 2

    kstate, fields, tag = derive(root)
    print(f"root:           {root_name}")
    print(f"root sha256:    {hashlib.sha256(root).hexdigest()}")
    print(f"domain:         {DOMAIN.decode('ascii')}")
    print(f"fields:         {fields.hex()}")
    print(f"fields sha256:  {hashlib.sha256(fields).hexdigest()}")
    print(f"K_state:        {kstate.hex()}")
    print(f"expected tag:   {tag}")
    print(f"device tag:     {expected}")
    verdict = hmac.compare_digest(tag, expected.lower())
    print(f"H1-VERIFY:      {'PASS' if verdict else 'FAIL'}")
    return 0 if verdict else 1


if __name__ == "__main__":
    raise SystemExit(main())
