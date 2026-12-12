#!/usr/bin/env python3
"""H3 evidence-pack validator (read-only).

A completed H3 run is only useful if its evidence pack is complete, honest and
sanitised. This tool validates a pack directory against the schemas defined in
``docs/M4-I3-H3A-RUN-PACK.md`` and ``docs/M4-I3-H3B-RUN-PACK.md`` before the
pack is reviewed or published. It never touches a board, a key or a file in the
pack.

It enforces three things that a review can miss:

  * structure and vocabulary, so a case cannot be dropped or renamed;
  * claim guards, so a signature result cannot be recorded without Secure Boot
    evidence and a pre-boot pack cannot claim signature enforcement;
  * sanitisation, so a MAC, a private-key marker or an absolute host path
    cannot reach published evidence.

Exit codes:

  0  the pack passes every rule
  1  at least one rule fails
  3  the pack is well formed but incomplete: a complete claim is unsupported
     (no witness, a documented deviation, or a partial status)

Usage:
    m4_h3_evidence_check.py check --pack logs/m4/h3/<date>-<board>/
    m4_h3_evidence_check.py check --pack <pack>/results.json
    m4_h3_evidence_check.py selftest
"""

import argparse
import json
import pathlib
import re
import sys
import tempfile

H3A_SCHEMA = "m4-h3a-preboot-evidence/v1"
H3B_SCHEMA = "m4-h3b-signature-evidence/v1"
LEGACY_SCHEMA = "m4-h3-hardware-evidence/v1"

H3A_CASES = (
    "erased",
    "valid-sequence",
    "lone-pending-verify",
    "invalid-crc",
    "both-populated",
    "conflicting-metadata",
)
H3B_VARIANTS = ("control", "modified", "wrong-key", "invalid-block")

CASE_VERDICTS = ("match", "rewritten", "inconclusive")
PRE_VERDICTS = (
    "erased",
    "valid",
    "pending-verify",
    "invalid-crc",
    "both-populated",
    "conflicting",
)
ACTIVE_SLOTS = ("factory", "ota_0", "ota_1")
TIER_RESULTS = ("PASS", "FAIL", "BLOCKED", "PENDING")

HEX64 = re.compile(r"^[0-9a-f]{64}$")
MAC = re.compile(r"\b[0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5}\b")
KEY_MARKER = re.compile(r"BEGIN [A-Z ]*PRIVATE KEY|PRIVATE KEY-----")
HOST_PATH = re.compile(r"/home/|/Users/|C:\\Users")
TEXT_SUFFIXES = (".json", ".md", ".txt", ".sha256", ".log", ".csv")

PASS = "pass"
FAIL = "fail"
INCOMPLETE = "incomplete"


class EvidenceError(Exception):
    pass


def load_json(path):
    try:
        with open(path, encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, ValueError) as error:
        raise EvidenceError(f"cannot read {path}: {error}") from error


def is_hex64(value):
    return isinstance(value, str) and bool(HEX64.match(value))


def nonempty(value):
    return isinstance(value, str) and value.strip() != ""


def looks_like_mac(value):
    return isinstance(value, str) and bool(MAC.search(value))


class Report:
    def __init__(self):
        self.items = []

    def add(self, status, name, detail=""):
        self.items.append((status, name, detail))

    def ok(self, name, condition, detail=""):
        self.add(PASS if condition else FAIL, name, "" if condition else detail)

    def incomplete(self, name, condition, detail=""):
        self.add(PASS if condition else INCOMPLETE, name, "" if condition else detail)

    def count(self, status):
        return sum(1 for item in self.items if item[0] == status)

    def failures(self):
        return [item for item in self.items if item[0] == FAIL]

    def result(self):
        if self.count(FAIL):
            return FAIL
        if self.count(INCOMPLETE):
            return INCOMPLETE
        return PASS


def validate_common(doc, report):
    report.ok("the pack names a schema", nonempty(doc.get("schema")),
              "schema is missing")
    report.ok("the pack names a board tag", nonempty(doc.get("board_tag")),
              "board_tag is missing")
    report.ok("the board tag is not a MAC", not looks_like_mac(doc.get("board_tag")),
              "board_tag looks like a MAC")
    report.ok("the published MAC is redacted",
              doc.get("mac", "REDACTED") == "REDACTED",
              "mac must be REDACTED or absent")
    report.ok("the operator is named", nonempty(doc.get("operator")),
              "operator is missing")
    report.ok("the authorisation is recorded", nonempty(doc.get("authorisation")),
              "authorisation is missing")
    report.incomplete("an independent witness is named",
                      nonempty(doc.get("independent_witness")),
                      "no independent witness; a complete claim is unsupported")


def validate_h3a(doc, report):
    report.ok("the schema is H3-A pre-boot evidence", doc.get("schema") == H3A_SCHEMA,
              f"got {doc.get('schema')!r}")

    backup = doc.get("backup") or {}
    report.ok("a full-flash backup hash is recorded", is_hex64(backup.get("sha256")),
              "backup.sha256 is not a SHA-256")
    report.ok("the restore hash matches the backup",
              is_hex64(backup.get("restore_sha256")) and
              backup.get("restore_sha256") == backup.get("sha256"),
              "restore hash differs from the backup hash")
    report.ok("the restore is marked verified", backup.get("restore_verified") is True,
              "restore_verified is not true")

    otadata = doc.get("otadata") or {}
    report.ok("the otadata range is recorded",
              nonempty(otadata.get("offset")) and nonempty(otadata.get("size")),
              "otadata offset or size is missing")
    report.ok("the otadata partition was discovered, not assumed",
              otadata.get("discovered") is True,
              "discovered is not true")
    report.ok("the discovered partition is data/ota",
              otadata.get("partition_name") == "data/ota",
              "partition_name is not data/ota")
    report.ok("the partition table hash is recorded",
              is_hex64(otadata.get("partition_table_sha256")),
              "partition_table_sha256 is not a SHA-256")

    cases = doc.get("cases")
    report.ok("the six pre-boot cases are present",
              isinstance(cases, dict) and all(case in cases for case in H3A_CASES),
              "one or more of the six cases is missing")

    tiers = doc.get("verification_tiers") or {}
    for tier in ("ota_metadata_crc", "image_checksum_and_descriptor"):
        report.ok(f"the {tier} tier is recorded",
                  tiers.get(tier) in TIER_RESULTS,
                  f"{tier} is missing or unknown")
    # Claim guard: H3-A can never demonstrate signature enforcement.
    report.ok("H3-A does not claim signature enforcement",
              tiers.get("secure_boot_signature") == "BLOCKED",
              "secure_boot_signature must be BLOCKED in an H3-A pack")

    if not isinstance(cases, dict):
        return
    for case in H3A_CASES:
        entry = cases.get(case)
        if not isinstance(entry, dict):
            report.ok(f"case {case} has an entry", False, "case entry is missing")
            continue
        pre = entry.get("pre") or {}
        post = entry.get("post") or {}
        report.ok(f"case {case} records a pre-boot verdict",
                  pre.get("verdict") in PRE_VERDICTS,
                  f"pre.verdict is {pre.get('verdict')!r}")
        report.ok(f"case {case} records the post-boot slot",
                  post.get("active_slot") in ACTIVE_SLOTS,
                  f"post.active_slot is {post.get('active_slot')!r}")
        report.ok(f"case {case} records whether a rewrite was observed",
                  isinstance(post.get("rewrite_observed"), bool),
                  "post.rewrite_observed is not a boolean")
        report.ok(f"case {case} has a comparison verdict",
                  entry.get("verdict") in CASE_VERDICTS,
                  f"verdict is {entry.get('verdict')!r}")
        report.incomplete(f"case {case} is conclusive",
                          entry.get("verdict") in ("match", "rewritten"),
                          "case verdict is inconclusive")


def validate_h3b(doc, report):
    report.ok("the schema is H3-B signature evidence", doc.get("schema") == H3B_SCHEMA,
              f"got {doc.get('schema')!r}")

    secure = doc.get("secure_boot") or {}
    report.ok("Secure Boot is enabled on the target",
              secure.get("enabled") is True,
              "enabled is not true; no signature claim is possible")
    report.ok("the enrolled key digest is recorded",
              is_hex64(secure.get("enrolled_digest_sha256")),
              "enrolled_digest_sha256 is not a SHA-256")
    report.ok("the enrolled digest matches key A",
              secure.get("enrolled_digest_sha256") ==
              secure.get("key_a_digest_sha256"),
              "the enrolled digest differs from key A")

    efuse = doc.get("efuse") or {}
    report.ok("the read-only eFuse state before enrolment is recorded",
              is_hex64(efuse.get("before_sha256")), "efuse.before_sha256 is missing")
    report.ok("the read-only eFuse state after enrolment is recorded",
              is_hex64(efuse.get("after_sha256")), "efuse.after_sha256 is missing")

    variants = doc.get("variants")
    report.ok("the four variants are present",
              isinstance(variants, dict) and
              all(name in variants for name in H3B_VARIANTS),
              "one or more of the four variants is missing")
    if isinstance(variants, dict):
        for name in H3B_VARIANTS:
            entry = variants.get(name)
            if not isinstance(entry, dict):
                report.ok(f"variant {name} has an entry", False, "entry is missing")
                continue
            report.ok(f"variant {name} has a verdict",
                      entry.get("verdict") in CASE_VERDICTS,
                      f"verdict is {entry.get('verdict')!r}")
            report.ok(f"variant {name} records the ROM verdict",
                      nonempty(entry.get("rom_verdict")),
                      "rom_verdict is missing")
            report.ok(f"variant {name} records whether the application ran",
                      isinstance(entry.get("application_reached"), bool),
                      "application_reached is not a boolean")
            report.ok(f"variant {name} records the reset reason",
                      nonempty(entry.get("reset_reason")),
                      "reset_reason is missing")

        control = variants.get("control") or {}
        report.ok("the control image was accepted and booted",
                  control.get("rom_verdict") == "accepted" and
                  control.get("application_reached") is True and
                  control.get("verdict") == "match",
                  "control is not accepted, booted and matching")
        for name in ("modified", "wrong-key", "invalid-block"):
            entry = variants.get(name) or {}
            report.ok(f"the {name} variant was rejected by the ROM bootloader",
                      entry.get("rom_verdict") == "rejected",
                      f"{name} is not recorded as rejected")
            report.ok(f"the {name} variant did not run the application",
                      entry.get("application_reached") is False,
                      f"{name} reached the application")
            report.ok(f"the {name} variant matches its expectation",
                      entry.get("verdict") == "match",
                      f"{name} verdict is not match")

    destruction = doc.get("destruction") or {}
    report.ok("the key destruction is attested",
              nonempty(destruction.get("method")) and
              nonempty(destruction.get("operator")) and
              nonempty(destruction.get("witness")),
              "destruction method, operator or witness is missing")
    report.ok("the destruction confirms no copy remains",
              destruction.get("no_copy_remains") is True,
              "no_copy_remains is not true")
    report.ok("the destroyed key digests are recorded",
              isinstance(destruction.get("digests"), list) and
              len(destruction.get("digests")) >= 2,
              "destruction.digests has fewer than two digests")


def validate_legacy(doc, report):
    report.ok("the legacy H3 pack is read-only observation, not signature evidence",
              doc.get("status", "").startswith("PARTIAL"),
              "a legacy pack must not claim a complete status")
    tiers = doc.get("verification_tiers") or {}
    report.ok("the legacy pack does not claim signature enforcement",
              (tiers.get("secure_boot_signature") or {}).get("result") == "BLOCKED",
              "secure_boot_signature is not BLOCKED")
    report.incomplete("the legacy pack carries pre-boot captures",
                      False,
                      "the legacy pack has post-boot observations only")


def iter_text_files(pack):
    for path in sorted(pack.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix.lower() in TEXT_SUFFIXES:
            yield path
            continue
        try:
            data = path.read_bytes()
        except OSError:
            continue
        if b"\x00" in data:
            continue
        try:
            data.decode("utf-8")
        except UnicodeDecodeError:
            continue
        yield path


def validate_sanitisation(pack, report):
    mac_hits = []
    key_hits = []
    path_hits = []
    non_ascii = []
    for path in iter_text_files(pack):
        try:
            data = path.read_bytes()
        except OSError as error:
            report.ok(f"can read {path.name}", False, str(error))
            continue
        rel = path.relative_to(pack)
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            non_ascii.append(str(rel))
            continue
        if any(ord(char) > 0x7E for char in text.replace("\n", "").replace("\t", "")):
            non_ascii.append(str(rel))
        if MAC.search(text):
            mac_hits.append(str(rel))
        if KEY_MARKER.search(text):
            key_hits.append(str(rel))
        if HOST_PATH.search(text):
            path_hits.append(str(rel))

    report.ok("the evidence text is ASCII only", not non_ascii,
              "non-ASCII in: " + ", ".join(non_ascii[:5]))
    report.ok("the evidence contains no MAC", not mac_hits,
              "MAC-like text in: " + ", ".join(mac_hits[:5]))
    report.ok("the evidence contains no private-key marker", not key_hits,
              "key marker in: " + ", ".join(key_hits[:5]))
    report.ok("the evidence contains no absolute host path", not path_hits,
              "host path in: " + ", ".join(path_hits[:5]))


def detect_kind(doc):
    schema = doc.get("schema")
    if schema == H3A_SCHEMA:
        return H3A_SCHEMA
    if schema == H3B_SCHEMA:
        return H3B_SCHEMA
    if schema == LEGACY_SCHEMA:
        return LEGACY_SCHEMA
    raise EvidenceError(f"unknown evidence schema: {schema!r}")


def evaluate(pack):
    if pack.is_dir():
        results = pack / "results.json"
    else:
        results = pack
        pack = pack.parent
    if not results.is_file():
        raise EvidenceError(f"no results.json in {pack}")

    doc = load_json(results)
    kind = detect_kind(doc)
    report = Report()
    validate_common(doc, report)
    if kind == H3A_SCHEMA:
        validate_h3a(doc, report)
    elif kind == H3B_SCHEMA:
        validate_h3b(doc, report)
    else:
        validate_legacy(doc, report)
    validate_sanitisation(pack, report)
    return kind, report


def cmd_check(args):
    pack = pathlib.Path(args.pack)
    try:
        kind, report = evaluate(pack)
    except EvidenceError as error:
        print(f"FAIL  {error}")
        return 1

    for status, name, detail in report.items:
        line = f"{status.upper():10s}  {name}"
        if detail:
            line += f" ({detail})"
        print(line)

    print(f"\nkind: {kind}")
    print(f"{report.count(PASS)} pass, {report.count(FAIL)} fail, "
          f"{report.count(INCOMPLETE)} incomplete")
    result = report.result()
    if result == FAIL:
        print("H3 evidence check FAIL")
        return 1
    if result == INCOMPLETE:
        print("H3 evidence check INCOMPLETE (a complete claim is unsupported)")
        return 3
    print("H3 evidence check PASS")
    return 0


# ---------------------------------------------------------------- selftest --

def write_pack(root, doc, extra=None):
    pack = pathlib.Path(root)
    pack.mkdir(parents=True, exist_ok=True)
    (pack / "results.json").write_text(
        json.dumps(doc, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    for name, text in (extra or {}).items():
        target = pack / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
    return pack


def base_h3a():
    return {
        "schema": H3A_SCHEMA,
        "status": "COMPLETE",
        "board_tag": "h3a-sacrificial-01",
        "mac": "REDACTED",
        "operator": "operator-a",
        "independent_witness": "witness-b",
        "authorisation": "ticket H3A-001",
        "backup": {
            "sha256": "a" * 64,
            "restore_sha256": "a" * 64,
            "restore_verified": True,
        },
        "otadata": {
            "offset": "0x15000",
            "size": "0x2000",
            "partition_name": "data/ota",
            "discovered": True,
            "partition_table_sha256": "b" * 64,
        },
        "verification_tiers": {
            "ota_metadata_crc": "PASS",
            "image_checksum_and_descriptor": "PASS",
            "secure_boot_signature": "BLOCKED",
        },
        "cases": {
            case: {
                "pre": {"verdict": PRE_VERDICTS[index]},
                "post": {"active_slot": "ota_0", "rewrite_observed": False},
                "verdict": "match",
            }
            for index, case in enumerate(H3A_CASES)
        },
    }


def base_h3b():
    return {
        "schema": H3B_SCHEMA,
        "status": "COMPLETE",
        "board_tag": "h3b-sacrificial-01",
        "mac": "REDACTED",
        "operator": "operator-a",
        "independent_witness": "witness-b",
        "authorisation": "ticket H3B-001",
        "secure_boot": {
            "enabled": True,
            "enrolled_digest_sha256": "c" * 64,
            "key_a_digest_sha256": "c" * 64,
        },
        "efuse": {"before_sha256": "d" * 64, "after_sha256": "e" * 64},
        "variants": {
            "control": {
                "verdict": "match", "rom_verdict": "accepted",
                "application_reached": True, "reset_reason": "software",
            },
            **{
                name: {
                    "verdict": "match", "rom_verdict": "rejected",
                    "application_reached": False, "reset_reason": "sig-check",
                }
                for name in ("modified", "wrong-key", "invalid-block")
            },
        },
        "destruction": {
            "method": "overwrite and delete",
            "operator": "operator-a",
            "witness": "witness-b",
            "no_copy_remains": True,
            "digests": ["c" * 64, "f" * 64],
        },
    }


def selftest():
    checks = []

    def check(name, condition, detail=""):
        checks.append((name, condition, detail))

    def run(doc, extra=None):
        with tempfile.TemporaryDirectory() as tmp:
            pack = write_pack(tmp, doc, extra)
            return evaluate(pack)

    def expect(doc, status, extra=None):
        try:
            _, report = run(doc, extra)
        except EvidenceError:
            return False
        return report.result() == status

    # Valid packs.
    check("a complete H3-A pack passes", expect(base_h3a(), PASS))
    check("a complete H3-B pack passes", expect(base_h3b(), PASS))

    # H3-A structure and claim guard.
    doc = base_h3a()
    del doc["cases"]["erased"]
    check("a missing case fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["cases"]["erased"]["verdict"] = "PASS"
    check("an unknown case verdict fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["cases"]["erased"]["post"]["rewrite_observed"] = "no"
    check("a non-boolean rewrite flag fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["backup"]["restore_sha256"] = "0" * 64
    check("a restore hash mismatch fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["backup"]["restore_verified"] = False
    check("an unverified restore fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["otadata"]["discovered"] = False
    check("an assumed otadata offset fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["otadata"]["partition_name"] = "m4keys"
    check("the wrong discovered partition fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["verification_tiers"]["secure_boot_signature"] = "PASS"
    check("an H3-A signature claim fails", expect(doc, FAIL))

    doc = base_h3a()
    doc["independent_witness"] = None
    check("a pack without a witness is incomplete", expect(doc, INCOMPLETE))

    doc = base_h3a()
    doc["cases"]["erased"]["verdict"] = "inconclusive"
    check("an inconclusive case is incomplete", expect(doc, INCOMPLETE))

    # H3-B structure and claim guard.
    doc = base_h3b()
    doc["secure_boot"]["enabled"] = False
    check("a disabled Secure Boot target fails", expect(doc, FAIL))

    doc = base_h3b()
    doc["secure_boot"]["enrolled_digest_sha256"] = "0" * 64
    check("an enrolled digest mismatch fails", expect(doc, FAIL))

    doc = base_h3b()
    doc["variants"]["control"]["rom_verdict"] = "rejected"
    check("a rejected control fails", expect(doc, FAIL))

    for name in ("modified", "wrong-key", "invalid-block"):
        doc = base_h3b()
        doc["variants"][name]["rom_verdict"] = "accepted"
        check(f"an accepted {name} variant fails", expect(doc, FAIL))

        doc = base_h3b()
        doc["variants"][name]["application_reached"] = True
        check(f"a {name} variant that ran the app fails", expect(doc, FAIL))

    doc = base_h3b()
    del doc["variants"]["wrong-key"]
    check("a missing H3-B variant fails", expect(doc, FAIL))

    doc = base_h3b()
    del doc["destruction"]
    check("missing key destruction fails", expect(doc, FAIL))

    doc = base_h3b()
    doc["destroyed"] = True
    del doc["destruction"]
    check("a destruction shortcut without an attestation fails", expect(doc, FAIL))

    # Sanitisation.
    doc = base_h3a()
    check("an unredacted MAC in an extra file fails",
          expect(doc, FAIL, {"note.txt": "device 02:00:00:00:00:01\n"}))

    doc = base_h3a()
    check("an unredacted MAC in a transcript fails",
          expect(doc, FAIL, {"transcript.txt": "MAC 02:00:00:00:00:02\n"}))

    doc = base_h3a()
    check("a private-key marker fails",
          expect(doc, FAIL, {"key.txt": "-----BEGIN RSA PRIVATE KEY-----\n"}))

    doc = base_h3a()
    check("an absolute host path fails",
          expect(doc, FAIL, {"note.txt": "saved to /home/operator/cap.bin\n"}))

    doc = base_h3a()
    check("non-ASCII evidence fails",
          expect(doc, FAIL, {"note.txt": "caf\u00e9\n"}))

    doc = base_h3a()
    check("a binary sector image is not treated as text",
          expect(doc, PASS, {"otadata.bin": "\x00\x01\x02"}))

    # Legacy and detection.
    legacy = {
        "schema": LEGACY_SCHEMA,
        "status": "PARTIAL_READ_ONLY_OBSERVED_SIGNATURE_BLOCKED",
        "board_tag": "board-a",
        "mac": "REDACTED",
        "operator": "operator-a",
        "authorisation": "ticket H3-001",
        "verification_tiers": {
            "secure_boot_signature": {"result": "BLOCKED"},
        },
    }
    check("the legacy pack is incomplete, not failed", expect(legacy, INCOMPLETE))

    with tempfile.TemporaryDirectory() as tmp:
        packet = pathlib.Path(tmp) / "results.json"
        packet.write_text("{not json", encoding="utf-8")
        try:
            evaluate(packet)
        except EvidenceError:
            check("unreadable JSON is refused", True)
        else:
            check("unreadable JSON is refused", False)

    doc = base_h3a()
    doc["schema"] = "m4-unknown/v9"
    with tempfile.TemporaryDirectory() as tmp:
        pack = write_pack(tmp, doc)
        try:
            evaluate(pack)
        except EvidenceError:
            check("an unknown schema is refused", True)
        else:
            check("an unknown schema is refused", False)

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

    check = sub.add_parser("check", help="validate an evidence pack")
    check.add_argument("--pack", required=True)
    check.set_defaults(func=cmd_check)

    test = sub.add_parser("selftest", help="run the validator self-test")
    test.set_defaults(func=lambda args: selftest())

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
