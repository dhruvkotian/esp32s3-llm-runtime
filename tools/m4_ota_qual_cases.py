#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate the H3 OTA observation case matrix and otadata images.

The H3 application is read-only. The station stages each case by flashing a
crafted otadata sector, an erased slot, a corrupt descriptor, a corrupt image
or a wrongly signed image, then capturing the application's observation.

This tool writes the otadata images and a manifest with the expected
classification. It does not flash anything and does not run on a board.

The otadata layout matches ESP-IDF: two 32-byte entries in separate 4 KiB
sectors at offsets 0x0000 and 0x1000. The CRC covers only the 4-byte ota_seq
field, exactly as bootloader_common_ota_select_crc() does.

  tools/m4_ota_qual_cases.py --self-test
  tools/m4_ota_qual_cases.py --write --out build/m4-ota-qual-cases
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile

SCHEMA = "m4-ota-qual-cases/v1"
OTADATA_SIZE = 0x2000
OTADATA_SECTOR = 0x1000
ENTRY_BYTES = 32
ERASED_ENTRY = b"\xFF" * ENTRY_BYTES

IMG_NEW = 0
IMG_PENDING_VERIFY = 1
IMG_VALID = 2
IMG_INVALID = 3
IMG_ABORTED = 4
IMG_UNDEFINED = 0xFFFFFFFF

STATE_NAMES = {
    IMG_NEW: "new",
    IMG_PENDING_VERIFY: "pending_verify",
    IMG_VALID: "valid",
    IMG_INVALID: "invalid",
    IMG_ABORTED: "aborted",
    IMG_UNDEFINED: "undefined",
}


def entry_crc(seq: int) -> int:
    """CRC exactly as esp_rom_crc32_le(UINT32_MAX, &seq, 4).

    ESP-IDF inverts the caller's running value on entry and again on exit, so
    starting at UINT32_MAX is not the same as zlib.crc32(). The host probe
    compares the crafted image against the real port, which uses the ROM
    convention, so this must match the ROM bit for bit.
    """
    crc = 0xFFFFFFFF
    crc = (~crc) & 0xFFFFFFFF
    for byte in struct.pack("<I", seq):
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xEDB88320 if crc & 1 else 0)
    return (~crc) & 0xFFFFFFFF


def pack_entry(seq: int, state: int, crc_ok: bool) -> bytes:
    crc = entry_crc(seq) if crc_ok else 0xDEADBEEF
    return struct.pack("<I20sII", seq, b"\x00" * 20, state, crc)


def make_otadata(entries: list[tuple[int, int, bool] | None]) -> bytes:
    if len(entries) != 2:
        raise ValueError("exactly two otadata entries are required")
    image = bytearray(b"\xFF" * OTADATA_SIZE)
    for index, entry in enumerate(entries):
        if entry is None:
            continue
        seq, state, crc_ok = entry
        raw = pack_entry(seq, state, crc_ok)
        offset = index * OTADATA_SECTOR
        image[offset:offset + ENTRY_BYTES] = raw
    return bytes(image)


def probe_expect(seq0=None, state0="undefined", crc0=0, desc0=1, img0=1,
                 seq1=None, state1="undefined", crc1=0, desc1=1, img1=1,
                 initial=0, boot=0, burned=0, gen=1) -> dict:
    return {
        "flags": [desc0, img0, desc1, img1],
        "slot0": {"seq": 0xFFFFFFFF if seq0 is None else seq0,
                  "state": state0, "crc": crc0, "desc": desc0,
                  "image": img0},
        "slot1": {"seq": 0xFFFFFFFF if seq1 is None else seq1,
                  "state": state1, "crc": crc1, "desc": desc1,
                  "image": img1},
        "bank": {"initial": initial, "boot": boot, "burned": burned,
                 "gen": gen},
    }


CASES = [
    {
        "id": "empty-otadata",
        "expected": "empty",
        "entries": [None, None],
        "staging": "flash the image with an erased otadata partition",
        "expect": {
            "otadata": "EMPTY",
            "model_boot": "first bootable slot",
        },
        "probe": probe_expect(initial=1, boot=0),
    },
    {
        "id": "valid-otadata",
        "expected": "valid",
        "entries": [(1, IMG_VALID, True), None],
        "staging": "flash otadata-valid-otadata.bin at 0x15000",
        "expect": {
            "otadata": "POPULATED",
            "slot0_state": "valid",
            "slot0_seq": 1,
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1, boot=0),
    },
    {
        "id": "invalid-crc",
        "expected": "invalid-crc",
        "entries": [(5, IMG_VALID, True), (6, IMG_VALID, False)],
        "staging": "flash otadata-invalid-crc.bin at 0x15000",
        "expect": {
            "slot0_crc": 1,
            "slot1_crc": 0,
            "model_boot": "slot 0, never the bad-CRC slot 1",
        },
        "probe": probe_expect(seq0=5, state0="valid", crc0=1,
                              seq1=6, state1="valid", boot=0),
    },
    {
        "id": "two-populated-slots",
        "expected": "valid",
        "entries": [(1, IMG_VALID, True), (2, IMG_VALID, True)],
        "staging": "flash both slots and otadata-two-populated-slots.bin",
        "expect": {
            "both_slots": "present and verified",
            "model_boot": "slot 1, the higher sequence",
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1,
                              seq1=2, state1="valid", crc1=1, boot=1),
    },
    {
        "id": "pending-verify",
        "expected": "valid",
        "entries": [(1, IMG_PENDING_VERIFY, True), None],
        "staging": "flash otadata-pending-verify.bin at 0x15000",
        "expect": {
            "slot0_state": "pending_verify",
            "model_boot": "aborts the unconfirmed pending entry",
        },
        "probe": probe_expect(seq0=1, state0="pending_verify", crc0=1,
                              boot=0),
    },
    {
        "id": "unsupported-state",
        "expected": "unsupported-state",
        "entries": [(1, 99, True), None],
        "staging": "flash otadata-unsupported-state.bin at 0x15000",
        "expect": {
            "slot0_state": "undefined",
            "verdict": "fail closed",
        },
        "probe": probe_expect(seq0=1, state0="undefined", crc0=1, boot=0),
    },
    {
        "id": "missing-image",
        "expected": "missing-image",
        "entries": [(1, IMG_VALID, True), (2, IMG_VALID, True)],
        "staging": "select ota_1 in otadata but leave ota_1 erased",
        "expect": {
            "slot1_erased": 1,
            "model_boot": "does not select the missing image",
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1,
                              seq1=2, state1="valid", crc1=1,
                              desc1=0, img1=0, boot=0),
    },
    {
        "id": "invalid-descriptor",
        "expected": "invalid-descriptor",
        "entries": [(1, IMG_VALID, True), (2, IMG_VALID, True)],
        "staging": "select ota_1 and corrupt its app descriptor magic",
        "expect": {
            "slot1_desc": 0,
            "model_boot": "does not select the corrupt descriptor",
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1,
                              seq1=2, state1="valid", crc1=1,
                              desc1=0, img1=0, boot=0),
    },
    {
        "id": "invalid-checksum",
        "expected": "image-reject",
        "entries": [(1, IMG_VALID, True), (2, IMG_VALID, True)],
        "staging": "select ota_1 and corrupt its image checksum",
        "expect": {
            "slot1_desc": 1,
            "slot1_image": 0,
            "model_boot": "does not select the failed image",
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1,
                              seq1=2, state1="valid", crc1=1,
                              img1=0, boot=0),
    },
    {
        "id": "invalid-signature",
        "expected": "image-reject",
        "entries": [(1, IMG_VALID, True), (2, IMG_VALID, True)],
        "staging": "sign ota_1 with a key that is not enrolled; requires a "
                   "Secure Boot-capable board",
        "expect": {
            "secure_boot": "enabled",
            "slot1_image": 0,
            "verdict": "signature rejection, not a checksum verdict",
        },
        "probe": probe_expect(seq0=1, state0="valid", crc0=1,
                              seq1=2, state1="valid", crc1=1,
                              img1=0, boot=0),
    },
]


def build_case(case: dict) -> bytes:
    return make_otadata(case["entries"])


def verify_image(case: dict, image: bytes) -> list[str]:
    problems: list[str] = []
    if len(image) != OTADATA_SIZE:
        problems.append(f"{case['id']}: otadata size")
    if image[ENTRY_BYTES:OTADATA_SECTOR] != b"\xFF" * (
            OTADATA_SECTOR - ENTRY_BYTES):
        problems.append(f"{case['id']}: entry 0 padding is not erased")

    for index, expected in enumerate(case["entries"]):
        offset = index * OTADATA_SECTOR
        raw = image[offset:offset + ENTRY_BYTES]
        if expected is None:
            if raw != ERASED_ENTRY:
                problems.append(f"{case['id']}: entry {index} is not erased")
            continue
        seq, state, crc_ok = expected
        got_seq, _label, got_state, got_crc = struct.unpack("<I20sII", raw)
        if got_seq != seq:
            problems.append(f"{case['id']}: entry {index} seq")
        if got_state != state:
            problems.append(f"{case['id']}: entry {index} state")
        if crc_ok and got_crc != entry_crc(seq):
            problems.append(f"{case['id']}: entry {index} CRC")
        if not crc_ok and got_crc == entry_crc(seq):
            problems.append(f"{case['id']}: entry {index} CRC is not bad")
    return problems


def write_cases(out_dir: pathlib.Path) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    manifest = {
        "schema": SCHEMA,
        "note": "case matrix only; no board, no flash write",
        "otadata_offset": 0x15000,
        "otadata_size": OTADATA_SIZE,
        "entry_bytes": ENTRY_BYTES,
        "entry_sector_bytes": OTADATA_SECTOR,
        "cases": [],
    }
    for case in CASES:
        image = build_case(case)
        name = f"otadata-{case['id']}.bin"
        path = out_dir / name
        path.write_bytes(image)
        manifest["cases"].append({
            "id": case["id"],
            "expected": case["expected"],
            "staging": case["staging"],
            "expect": case["expect"],
            "probe": case["probe"],
            "otadata": name,
            "sha256": hashlib.sha256(image).hexdigest(),
        })
    (out_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n",
        encoding="ascii")
    return manifest


def parse_probe(text: str) -> tuple[dict[int, dict[str, str]], dict[str, str]]:
    slots: dict[int, dict[str, str]] = {}
    bank: dict[str, str] = {}
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        if parts[0] == "SLOT" and len(parts) > 2:
            slots[int(parts[1])] = dict(
                item.split("=", 1) for item in parts[2:] if "=" in item)
        elif parts[0] == "BANK":
            bank = dict(item.split("=", 1) for item in parts[1:] if "=" in item)
    return slots, bank


def run_probes(probe: pathlib.Path, out_dir: pathlib.Path) -> int:
    problems: list[str] = []
    for case in CASES:
        expectation = case["probe"]
        generation = expectation["bank"]["gen"]
        args = [str(probe), str(out_dir), case["id"]]
        args.extend(str(flag) for flag in expectation["flags"])
        args.extend([str(generation), "1"])
        result = subprocess.run(args, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
        if result.returncode != 0:
            problems.append(f"{case['id']}: probe exited "
                            f"{result.returncode}: {result.stderr.strip()}")
            continue
        slots, bank = parse_probe(result.stdout)
        for index in (0, 1):
            want = expectation[f"slot{index}"]
            got = slots.get(index, {})
            for key in ("seq", "state", "crc", "desc", "image"):
                if got.get(key) != str(want[key]):
                    problems.append(
                        f"{case['id']}: slot {index} {key} is "
                        f"{got.get(key)!r}, expected {want[key]!r}")
        for key in ("initial", "boot", "burned", "gen"):
            if bank.get(key) != str(expectation["bank"][key]):
                problems.append(
                    f"{case['id']}: bank {key} is {bank.get(key)!r}, "
                    f"expected {expectation['bank'][key]!r}")

    for problem in problems:
        print(f"FAIL  {problem}")
    if problems:
        return 1
    print(f"PASS  {len(CASES)} crafted cases agree with the real port and "
          "pure model")
    return 0


def self_test() -> int:
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as tmp:
        out = pathlib.Path(tmp)
        manifest = write_cases(out)
        if manifest.get("schema") != SCHEMA:
            problems.append("manifest schema")
        if len(manifest.get("cases", [])) != len(CASES):
            problems.append("manifest case count")
        for case in CASES:
            image = (out / f"otadata-{case['id']}.bin").read_bytes()
            problems.extend(verify_image(case, image))
            digest = hashlib.sha256(image).hexdigest()
            entry = next((item for item in manifest["cases"]
                          if item["id"] == case["id"]), None)
            if entry is None or entry.get("sha256") != digest:
                problems.append(f"{case['id']}: manifest hash")

        # The two entries must be in separate sectors, not adjacent.
        sample = (out / "otadata-valid-otadata.bin").read_bytes()
        if sample[ENTRY_BYTES] != 0xFF:
            problems.append("entry 1 is adjacent to entry 0")
        if struct.unpack("<I", sample[0:4])[0] != 1:
            problems.append("entry 0 sequence")
        if sample[OTADATA_SECTOR:OTADATA_SECTOR + 32] != ERASED_ENTRY:
            problems.append("entry 1 is not erased")

        # Pinned known answers for esp_rom_crc32_le(UINT32_MAX, &seq, 4).
        # These stop a silent revert to zlib.crc32(), whose values differ.
        for seq, rom, zlib in ((0, 0xFFFFFFFF, 0x2144DF1C),
                               (1, 0x4743989A, 0x99F8B879),
                               (7, 0x6228C746, 0xBC93E7A5),
                               (0xFFFFFFFF, 0x2144DF1C, 0xFFFFFFFF)):
            if entry_crc(seq) != rom:
                problems.append(f"ROM CRC vector for seq {seq:#x}")
            if entry_crc(seq) == zlib:
                problems.append(f"CRC for seq {seq:#x} is the zlib value")

        kat = (out / "otadata-valid-otadata.bin").read_bytes()
        if kat[28:32] != bytes((0x9A, 0x98, 0x43, 0x47)):
            problems.append("the packed CRC is not the pinned ROM value")

        empty = (out / "otadata-empty-otadata.bin").read_bytes()
        if empty != b"\xFF" * OTADATA_SIZE:
            problems.append("empty otadata is not fully erased")

        bad = (out / "otadata-invalid-crc.bin").read_bytes()
        got_crc = struct.unpack("<I", bad[OTADATA_SECTOR + 28:][:4])[0]
        got_seq = struct.unpack("<I", bad[OTADATA_SECTOR:][:4])[0]
        if got_crc == entry_crc(got_seq):
            problems.append("invalid-crc case has a valid CRC")

    for problem in problems:
        print(f"FAIL  {problem}")
    if problems:
        return 1
    print(f"PASS  {len(CASES)} OTA observation cases generated and parsed")
    print("PASS  otadata entries use separate 4 KiB sectors")
    print("PASS  the empty case is fully erased")
    print("PASS  the invalid-crc case carries a bad CRC")
    print("PASS  manifest hashes match the generated images")
    print("PASS  pinned ROM CRC vectors match and differ from zlib")
    print("PASS  the packed CRC uses the ROM convention")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--out", default="build/m4-ota-qual-cases")
    parser.add_argument("--probe", default=None,
                        help="run the compiled case probe over generated cases")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if args.probe:
        out = pathlib.Path(args.out).expanduser()
        write_cases(out)
        return run_probes(pathlib.Path(args.probe).expanduser(), out)
    if args.write:
        out = pathlib.Path(args.out).expanduser()
        manifest = write_cases(out)
        print(f"PASS  wrote {len(manifest['cases'])} cases to {out}")
        return 0
    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
