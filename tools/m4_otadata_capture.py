#!/usr/bin/env python3
"""H3-A pre-boot OTA metadata capture (read-only).

The ESP-IDF bootloader normalises otadata before the application runs, so an
application observer cannot see the exact pre-boot bytes. This tool preserves
them in two ways that never change the boot selection:

  plan     build the six review images for the pre-boot case matrix
  read     read both otadata sectors from a board in ROM download mode
  decode   decode a saved sector image
  selftest run the decoder against the six case images

`read` uses esptool.py only for `read_flash`. It leaves the chip in download
mode (`--after no_reset`) so no application boot can normalise the sectors
before the operator decides what to do. The tool has no write path: staging a
case image is a deliberate boot-selection change and needs separate
authorisation, a verified full-flash backup and a sacrificial board.

The entry is the 32-byte `esp_ota_select_entry_t`:

    uint32_t ota_seq;
    uint8_t  seq_label[20];
    uint32_t ota_state;
    uint32_t crc;      /* CRC32 of the ota_seq field only */

The CRC is `esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4)`, which is the standard
reflected CRC-32 over the 4-byte little-endian sequence with an initial value
of 0xFFFFFFFF, i.e. zlib.crc32(seq_le, 0xFFFFFFFF).

Usage:
    m4_otadata_capture.py plan --out cases/
    m4_otadata_capture.py read --port /dev/ttyACM0 --board board-a --out cap/
    m4_otadata_capture.py decode cap/otadata.bin
    m4_otadata_capture.py selftest
"""

import argparse
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import zlib

SECTOR_BYTES = 4096
PARTITION_BYTES = 8192
DEFAULT_OFFSET = 0xE000

ENTRY = struct.Struct("<I20sII")
ENTRY_BYTES = ENTRY.size

OTA_NEW = 0x0
OTA_PENDING_VERIFY = 0x1
OTA_VALID = 0x2
OTA_INVALID = 0x3
OTA_ABORTED = 0x4
OTA_UNDEFINED = 0xFFFFFFFF

STATE_NAMES = {
    OTA_NEW: "new",
    OTA_PENDING_VERIFY: "pending_verify",
    OTA_VALID: "valid",
    OTA_INVALID: "invalid",
    OTA_ABORTED: "aborted",
    OTA_UNDEFINED: "undefined",
}

INVALID_STATES = (OTA_INVALID, OTA_ABORTED)


def crc_for(seq):
    """CRC32 of the ota_seq field, matching esp_rom_crc32_le(UINT32_MAX)."""
    data = struct.pack("<I", seq & 0xFFFFFFFF)
    return zlib.crc32(data, 0xFFFFFFFF) & 0xFFFFFFFF


def erased_sector():
    return b"\xff" * SECTOR_BYTES


def make_sector(seq, state, label=b"", crc=None):
    """Build one 4096-byte sector holding a single select entry."""
    if crc is None:
        crc = crc_for(seq)
    body = ENTRY.pack(seq & 0xFFFFFFFF, label[:20].ljust(20, b"\x00"),
                      state & 0xFFFFFFFF, crc & 0xFFFFFFFF)
    return body + b"\xff" * (SECTOR_BYTES - ENTRY_BYTES)


def decode_sector(raw):
    """Decode one sector and classify the entry from the IDF rules."""
    if len(raw) < ENTRY_BYTES:
        raise ValueError("sector is shorter than one select entry")
    seq, label, state, crc = ENTRY.unpack(raw[:ENTRY_BYTES])
    erased = raw == b"\xff" * len(raw)
    computed = crc_for(seq)
    crc_ok = crc == computed
    valid = (not erased and seq != OTA_UNDEFINED and
             state not in INVALID_STATES and crc_ok)
    return {
        "erased": erased,
        "ota_seq": seq,
        "seq_label_hex": label.rstrip(b"\x00").hex(),
        "ota_state": state,
        "ota_state_name": STATE_NAMES.get(state, "unknown"),
        "crc": crc,
        "crc_computed": computed,
        "crc_ok": crc_ok,
        "valid": valid,
    }


def select_entry(entries):
    """Return the index the IDF bootloader selects, or None.

    Two valid entries: the higher ota_seq wins, and a tie selects entry 1,
    matching bootloader_common_get_active_otadata().
    """
    valid = [index for index, entry in enumerate(entries) if entry["valid"]]
    if not valid:
        return None
    if len(valid) == 2:
        return 0 if entries[0]["ota_seq"] > entries[1]["ota_seq"] else 1
    return valid[0]


def decode_partition(raw):
    if len(raw) < SECTOR_BYTES:
        raise ValueError("partition image is shorter than one sector")
    sectors = [raw[i * SECTOR_BYTES:(i + 1) * SECTOR_BYTES]
               for i in range(len(raw) // SECTOR_BYTES)]
    entries = [decode_sector(sector) for sector in sectors[:2]]
    while len(entries) < 2:
        entries.append(decode_sector(erased_sector()))
    selected = select_entry(entries)
    return {
        "bytes": len(raw),
        "sector_sha256": [hashlib.sha256(sector).hexdigest()
                          for sector in sectors[:2]],
        "entries": entries,
        "selected_entry": selected,
        "selected_ota_seq": (entries[selected]["ota_seq"]
                             if selected is not None else None),
    }


def build_cases():
    """The six H3-A pre-boot cases, as two sectors each."""
    return {
        "erased": [erased_sector(), erased_sector()],
        "valid-sequence": [
            make_sector(1, OTA_VALID),
            make_sector(2, OTA_VALID),
        ],
        "lone-pending-verify": [
            make_sector(1, OTA_PENDING_VERIFY),
            erased_sector(),
        ],
        "invalid-crc": [
            make_sector(1, OTA_VALID),
            make_sector(2, OTA_VALID, crc=crc_for(2) ^ 0xFFFFFFFF),
        ],
        "both-populated": [
            make_sector(1, OTA_VALID),
            make_sector(2, OTA_NEW),
        ],
        "conflicting-metadata": [
            make_sector(3, OTA_INVALID),
            make_sector(2, OTA_VALID),
        ],
    }


def write_json(path, document):
    path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n",
                    encoding="utf-8")


def cmd_plan(args):
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    cases = build_cases()
    summary = {}
    for name, sectors in cases.items():
        files = []
        for index, sector in enumerate(sectors):
            path = out / f"case-{name}-sector{index}.bin"
            path.write_bytes(sector)
            files.append(path.name)
        decoded = decode_partition(b"".join(sectors))
        summary[name] = {
            "files": files,
            "selected_entry": decoded["selected_entry"],
            "selected_ota_seq": decoded["selected_ota_seq"],
            "entries": decoded["entries"],
        }
    document = {
        "schema": "m4-h3a-preboot-cases/v1",
        "note": "Review images only. The tool does not write them to a board.",
        "cases": summary,
    }
    write_json(out / "cases.json", document)
    print(f"wrote {len(cases)} cases to {out}")
    return 0


def cmd_decode(args):
    raw = pathlib.Path(args.image).read_bytes()
    decoded = decode_partition(raw)
    if args.json:
        write_json(pathlib.Path(args.json), decoded)
    json.dump(decoded, sys.stdout, indent=2, sort_keys=True)
    print()
    return 0


def cmd_read(args):
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    image = out / "otadata.bin"
    command = [
        "esptool.py", "--chip", "esp32s3", "-p", args.port,
        "--before", "default_reset", "--after", "no_reset",
        "read_flash", f"0x{args.offset:x}", f"0x{args.size:x}", str(image),
    ]
    print("running:", " ".join(command))
    subprocess.run(command, check=True)
    raw = image.read_bytes()
    decoded = decode_partition(raw)
    decoded["schema"] = "m4-h3a-preboot-capture/v1"
    decoded["board_tag"] = args.board
    decoded["flash_offset"] = f"0x{args.offset:x}"
    decoded["flash_size"] = f"0x{args.size:x}"
    decoded["image_sha256"] = hashlib.sha256(raw).hexdigest()
    decoded["capture_note"] = (
        "Read with the chip in ROM download mode and left there. The "
        "application bootloader has not run, so these are the pre-boot bytes.")
    write_json(out / "capture.json", decoded)
    json.dump(decoded, sys.stdout, indent=2, sort_keys=True)
    print()
    return 0


def selftest():
    cases = build_cases()
    checks = []

    def check(name, condition, detail=""):
        checks.append((name, condition, detail))

    decoded = {name: decode_partition(b"".join(sectors))
               for name, sectors in cases.items()}

    check("erased selects no entry",
          decoded["erased"]["selected_entry"] is None)
    check("valid sequence selects the newer slot",
          decoded["valid-sequence"]["selected_entry"] == 1 and
          decoded["valid-sequence"]["selected_ota_seq"] == 2)
    check("a lone pending_verify entry is preserved as pending_verify",
          decoded["lone-pending-verify"]["entries"][0]["ota_state_name"] ==
          "pending_verify")
    check("a bad CRC is visible and not valid",
          not decoded["invalid-crc"]["entries"][1]["valid"] and
          not decoded["invalid-crc"]["entries"][1]["crc_ok"])
    check("the valid older entry is selected despite the bad newer CRC",
          decoded["invalid-crc"]["selected_entry"] == 0)
    check("both populated selects the newer state",
          decoded["both-populated"]["selected_entry"] == 1)
    check("an invalid state loses to a valid older entry",
          decoded["conflicting-metadata"]["selected_entry"] == 1)
    check("the CRC matches the IDF rule for seq 1",
          crc_for(1) == 0x4743989A)
    check("an erased sector decodes as undefined",
          decoded["erased"]["entries"][0]["ota_state_name"] == "undefined")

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

    plan = sub.add_parser("plan", help="write the six review case images")
    plan.add_argument("--out", required=True)
    plan.set_defaults(func=cmd_plan)

    read = sub.add_parser("read", help="read both otadata sectors (read-only)")
    read.add_argument("--port", default="/dev/ttyACM0")
    read.add_argument("--board", required=True)
    read.add_argument("--offset", type=lambda v: int(v, 0),
                      default=DEFAULT_OFFSET)
    read.add_argument("--size", type=lambda v: int(v, 0),
                      default=PARTITION_BYTES)
    read.add_argument("--out", required=True)
    read.set_defaults(func=cmd_read)

    decode = sub.add_parser("decode", help="decode a saved sector image")
    decode.add_argument("image")
    decode.add_argument("--json")
    decode.set_defaults(func=cmd_decode)

    test = sub.add_parser("selftest", help="run the decoder self-test")
    test.set_defaults(func=lambda args: selftest())

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
