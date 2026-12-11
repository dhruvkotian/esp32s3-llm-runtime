#!/usr/bin/env python3
"""Read-only eFuse map checker for the M4 secure boot and flash encryption plan.

This script never talks to the device and never burns anything. It parses the
JSON produced by:

    espefuse.py --port <port> summary --format json > summary.json

and asserts the exact field state required by
docs/M4-SECURE-BOOT-FE-PLAN.md revision 3.

After 3B the checker requires SPI_BOOT_CRYPT_CNT to be exactly 1, the canonical
development-mode state. Raw 7 is the release-mode state and is rejected here
because the release profile has its own validated campaign. Raw 0 and 3 are
disabled, and 2, 4, 5 and 6 are noncanonical.

Exit code 0 means PASS. Any mismatch is printed and exit code is 1.
"""

import argparse
import json
import sys

PHASES = ("pre-3b", "post-3b", "pre-3c", "post-3c", "post-3d")


def load_summary(path):
    with open(path, "r", encoding="utf-8") as handle:
        raw = handle.read()
    start = raw.find("{")
    if start < 0:
        raise SystemExit("no JSON object found in %s" % path)
    return json.loads(raw[start:])


def raw_int(field):
    return int(field["raw_value"], 16)


def bit(value, number):
    return (int(value) >> number) & 1


def popcount(value):
    return bin(int(value)).count("1")


def block_state(summary, number):
    field = summary["BLOCK_KEY%d" % number]
    tokens = field["value"].split()
    return {
        "readable": bool(field["readable"]),
        "writeable": bool(field["writeable"]),
        "blank": bool(tokens) and all(token == "00" for token in tokens),
    }


def purpose(summary, number):
    return raw_int(summary["KEY_PURPOSE_%d" % number])


class Report:
    def __init__(self):
        self.failures = []

    def check(self, condition, name, detail=""):
        if condition:
            print("PASS  %s" % name)
        else:
            print("FAIL  %s%s" % (name, (": " + detail) if detail else ""))
            self.failures.append(name)

    def equal(self, name, observed, expected):
        self.check(observed == expected, name,
                   "observed %r, expected %r" % (observed, expected))


def print_observed(summary):
    wr_dis = raw_int(summary["WR_DIS"])
    rd_dis = raw_int(summary["RD_DIS"])
    print("observed:")
    print("  SECURE_BOOT_EN           %d" % raw_int(summary["SECURE_BOOT_EN"]))
    print("  SECURE_VERSION           %s" % summary["SECURE_VERSION"]["raw_value"])
    print("  SPI_BOOT_CRYPT_CNT       %s (popcount %d)" % (
        summary["SPI_BOOT_CRYPT_CNT"]["raw_value"],
        popcount(raw_int(summary["SPI_BOOT_CRYPT_CNT"]))))
    print("  RD_DIS                   %s (bits %d)" % (
        summary["RD_DIS"]["raw_value"], rd_dis))
    print("  WR_DIS                   %s (0x%08x)" % (
        summary["WR_DIS"]["raw_value"], wr_dis))
    print("  SECURE_BOOT_KEY_REVOKE2  %d" % raw_int(
        summary["SECURE_BOOT_KEY_REVOKE2"]))
    for number in range(6):
        state = block_state(summary, number)
        print("  KEY%d purpose=%d readable=%d writeable=%d blank=%d" % (
            number, purpose(summary, number),
            int(state["readable"]), int(state["writeable"]),
            int(state["blank"])))
    print("")


def check_pre_3b(summary, report):
    report.equal("SECURE_BOOT_EN is 0", raw_int(summary["SECURE_BOOT_EN"]), 0)
    report.equal("SPI_BOOT_CRYPT_CNT is 0",
                 raw_int(summary["SPI_BOOT_CRYPT_CNT"]), 0)
    report.equal("RD_DIS is 4 (KEY2 only)", raw_int(summary["RD_DIS"]), 4)
    report.equal("SECURE_BOOT_KEY_REVOKE2 is 0",
                 raw_int(summary["SECURE_BOOT_KEY_REVOKE2"]), 0)

    key2 = block_state(summary, 2)
    report.equal("KEY2 purpose is 8", purpose(summary, 2), 8)
    report.check(not key2["readable"], "KEY2 is read-disabled")
    report.check(not key2["writeable"], "KEY2 is write-disabled")

    for number in (0, 1, 3, 4, 5):
        state = block_state(summary, number)
        report.equal("KEY%d purpose is 0" % number, purpose(summary, number), 0)
        report.check(state["readable"], "KEY%d is readable" % number)
        report.check(state["writeable"], "KEY%d is writable" % number)
        report.check(state["blank"], "KEY%d is blank" % number)

    wr_dis = raw_int(summary["WR_DIS"])
    report.check(bit(wr_dis, 10) == 1, "WR_DIS.KEY_PURPOSE_2 is set")
    report.check(bit(wr_dis, 25) == 1, "WR_DIS.BLOCK_KEY2 is set")
    report.check(bit(wr_dis, 26) == 0, "WR_DIS.BLOCK_KEY3 is clear")
    report.check(bit(wr_dis, 11) == 0, "WR_DIS.KEY_PURPOSE_3 is clear")
    report.check(bit(wr_dis, 0) == 0, "WR_DIS.RD_DIS is clear")


def crypt_cnt_name(raw):
    return {
        0: "disabled",
        1: "development-enabled",
        3: "disabled",
        7: "release-enabled",
    }.get(raw, "noncanonical")


def check_post_3b(summary, report, label, key3_prepared=False, rd_dis_frozen=False):
    report.equal("SECURE_BOOT_EN is 1 (%s)" % label,
                 raw_int(summary["SECURE_BOOT_EN"]), 1)
    crypt = raw_int(summary["SPI_BOOT_CRYPT_CNT"])
    report.check(
        crypt == 1,
        "SPI_BOOT_CRYPT_CNT is the canonical development state 1 (%s)" % label,
        "raw %d (%s); release mode 7 needs its own validated profile"
        % (crypt, crypt_cnt_name(crypt)))
    report.equal("SECURE_VERSION is 0 (%s)" % label,
                 raw_int(summary["SECURE_VERSION"]), 0)
    expected_rd_dis = 14 if key3_prepared else 6
    report.equal("RD_DIS is %d (%s)" % (expected_rd_dis, label),
                 raw_int(summary["RD_DIS"]), expected_rd_dis)
    report.equal("SECURE_BOOT_KEY_REVOKE2 is 1 (%s)" % label,
                 raw_int(summary["SECURE_BOOT_KEY_REVOKE2"]), 1)

    key0 = block_state(summary, 0)
    key1 = block_state(summary, 1)
    key2 = block_state(summary, 2)
    key4 = block_state(summary, 4)
    key5 = block_state(summary, 5)

    report.equal("KEY0 purpose is 9 (%s)" % label, purpose(summary, 0), 9)
    report.check(key0["readable"], "KEY0 is readable (%s)" % label)
    report.check(not key0["writeable"], "KEY0 is write-disabled (%s)" % label)
    report.check(not key0["blank"], "KEY0 is programmed (%s)" % label)

    report.equal("KEY1 purpose is 4 (%s)" % label, purpose(summary, 1), 4)
    report.check(not key1["readable"], "KEY1 is read-disabled (%s)" % label)
    report.check(not key1["writeable"], "KEY1 is write-disabled (%s)" % label)

    report.equal("KEY2 purpose is 8 (%s)" % label, purpose(summary, 2), 8)
    report.check(not key2["readable"], "KEY2 is read-disabled (%s)" % label)
    report.check(not key2["writeable"], "KEY2 is write-disabled (%s)" % label)

    if not key3_prepared:
        key3 = block_state(summary, 3)
        report.equal("KEY3 purpose is 0 (%s)" % label, purpose(summary, 3), 0)
        report.check(key3["readable"], "KEY3 is readable (%s)" % label)
        report.check(key3["writeable"], "KEY3 is writable (%s)" % label)
        report.check(key3["blank"], "KEY3 is blank (%s)" % label)

    report.equal("KEY4 purpose is 10 (%s)" % label, purpose(summary, 4), 10)
    report.check(key4["readable"], "KEY4 is readable (%s)" % label)
    report.check(not key4["writeable"], "KEY4 is write-disabled (%s)" % label)
    report.check(not key4["blank"], "KEY4 is programmed (%s)" % label)

    report.equal("KEY5 purpose is 0 (%s)" % label, purpose(summary, 5), 0)
    report.check(key5["readable"], "KEY5 is readable (%s)" % label)
    report.check(key5["writeable"], "KEY5 data is writable (%s)" % label)
    report.check(key5["blank"], "KEY5 data is blank (%s)" % label)

    wr_dis = raw_int(summary["WR_DIS"])
    must_be_set = {
        8: "KEY_PURPOSE_0", 9: "KEY_PURPOSE_1", 10: "KEY_PURPOSE_2",
        12: "KEY_PURPOSE_4", 13: "KEY_PURPOSE_5",
        22: "BLOCK_USR_DATA", 23: "BLOCK_KEY0", 24: "BLOCK_KEY1",
        25: "BLOCK_KEY2", 27: "BLOCK_KEY4",
    }
    if key3_prepared:
        must_be_set[11] = "KEY_PURPOSE_3"
        must_be_set[26] = "BLOCK_KEY3"
    for number, name in sorted(must_be_set.items()):
        report.check(bit(wr_dis, number) == 1,
                     "WR_DIS.%s is set (%s)" % (name, label))

    must_be_clear = {
        4: "SPI_BOOT_CRYPT_CNT",
        15: "SECURE_BOOT_EN", 18: "DIS_DOWNLOAD_MODE / SECURE_VERSION",
        19: "DIS_USB_OTG_DOWNLOAD_MODE",
        28: "BLOCK_KEY5",
    }
    if not key3_prepared:
        must_be_clear[11] = "KEY_PURPOSE_3"
        must_be_clear[26] = "BLOCK_KEY3"
    if not rd_dis_frozen:
        must_be_clear[0] = "RD_DIS"
    for number, name in sorted(must_be_clear.items()):
        report.check(bit(wr_dis, number) == 0,
                     "WR_DIS.%s is clear (%s)" % (name, label))

    # The documented secure overlay sets
    # CONFIG_SECURE_FLASH_UART_BOOTLOADER_ALLOW_ENC=y to keep the bench recovery
    # path open. On the ESP32-S3 that option selects
    # SECURE_FLASH_SKIP_WRITE_PROTECTION_CACHE, so the first boot deliberately
    # does NOT burn WR_DIS_DIS_ICACHE (bit 2). The old plan and this check said
    # it did; docs/M4-DECISION-3B-DELTA.md section 5.1 records the correction.
    # A profile that wants bit 2 set must not use ALLOW_ENC=y, or must burn the
    # cache disables and the write protection explicitly at the station.
    report.check(bit(wr_dis, 2) == 0,
                 "WR_DIS_DIS_ICACHE is clear under the ALLOW_ENC overlay (%s)" % label)

    for name in ("DIS_USB_JTAG", "DIS_PAD_JTAG", "DIS_DIRECT_BOOT",
                 "DIS_DOWNLOAD_DCACHE", "DIS_DOWNLOAD_ICACHE"):
        report.equal("%s is 1 (%s)" % (name, label),
                     raw_int(summary[name]), 1)
    report.equal("SOFT_DIS_JTAG is 7 (%s)" % label,
                 raw_int(summary["SOFT_DIS_JTAG"]), 7)

    for name in ("DIS_DOWNLOAD_MANUAL_ENCRYPT", "DIS_DOWNLOAD_MODE",
                 "DIS_USB_SERIAL_JTAG",
                 "DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE",
                 "DIS_USB_OTG_DOWNLOAD_MODE",
                 "SECURE_BOOT_AGGRESSIVE_REVOKE"):
        report.equal("%s is 0 (%s)" % (name, label), raw_int(summary[name]), 0)


def check_post_3c(summary, report, frozen):
    label = "post-3d" if frozen else "post-3c"
    check_post_3b(summary, report, label,
                  key3_prepared=True, rd_dis_frozen=frozen)

    key3 = block_state(summary, 3)
    report.equal("KEY3 purpose is 7 (%s)" % label, purpose(summary, 3), 7)
    report.check(not key3["readable"], "KEY3 is read-disabled (%s)" % label)
    report.check(not key3["writeable"], "KEY3 is write-disabled (%s)" % label)

    wr_dis = raw_int(summary["WR_DIS"])
    report.check(bit(wr_dis, 26) == 1,
                 "WR_DIS.BLOCK_KEY3 is set (%s)" % label)
    report.check(bit(wr_dis, 11) == 1,
                 "WR_DIS.KEY_PURPOSE_3 is set (%s)" % label)

    if frozen:
        report.check(bit(wr_dis, 0) == 1,
                     "WR_DIS.RD_DIS is 1 (%s)" % label)
    else:
        report.check(bit(wr_dis, 0) == 0,
                     "WR_DIS.RD_DIS is 0 (%s)" % label)

    rd_dis = raw_int(summary["RD_DIS"])
    for number in (0, 4, 5):
        report.check(bit(rd_dis, number) == 0,
                     "RD_DIS bit %d is clear (%s)" % (number, label))


def main():
    parser = argparse.ArgumentParser(
        description="Read-only eFuse map checker. It never touches the device.")
    parser.add_argument("summary", help="JSON from espefuse.py summary --format json")
    parser.add_argument("--phase", required=True, choices=PHASES)
    args = parser.parse_args()

    summary = load_summary(args.summary)
    print_observed(summary)

    report = Report()
    if args.phase == "pre-3b":
        check_pre_3b(summary, report)
    elif args.phase in ("post-3b", "pre-3c"):
        check_post_3b(summary, report, args.phase)
    elif args.phase == "post-3c":
        check_post_3c(summary, report, frozen=False)
    elif args.phase == "post-3d":
        check_post_3c(summary, report, frozen=True)

    print("")
    if report.failures:
        print("MAP CHECK: FAIL (%d)" % len(report.failures))
        return 1
    print("MAP CHECK: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
