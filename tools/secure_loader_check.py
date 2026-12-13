#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify the runtime secure-loader evidence record.

The record must contain exactly HQ-2.4, the verdict must be PASS, every log
and artifact hash must match, the HQ-2.4 ordering evidence must be present with
a matching hash, and the runtime runner and wrapper hashes must be recorded.
The six security-owned Gate 2 tests stay in the security repository.

`--selftest` mutates a copy of a real record and proves each mutation is
rejected.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import pathlib
import sys

EXPECTED = {
    "HQ-2.4": "Package authentication ordering",
}

REQUIRED_RUNNER = (
    "tools/secure_loader_runner.py",
    "host/check_secure_loader_evidence.sh",
)

SECURITY_TESTS = {"HQ-2.1", "HQ-2.2", "HQ-2.3", "HQ-2.5", "HQ-2.6", "HQ-2.7"}


def digest(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def validate(record_path: pathlib.Path, repo_root: pathlib.Path) -> list[str]:
    record = json.loads(record_path.read_text())
    base = record_path.parent
    errors: list[str] = []

    if record.get("schema") != "runtime-secure-loader-evidence/v1":
        errors.append("wrong schema")
    if record.get("profile") != "runtime":
        errors.append(f"profile is {record.get('profile')}")
    if record.get("overall") != "PASS":
        errors.append(f"overall is {record.get('overall')}")
    if record.get("failures") != 0:
        errors.append("failures is not zero")

    tests = {item["id"]: item for item in record.get("tests", [])}
    if set(tests) != set(EXPECTED):
        errors.append(f"tests are {sorted(tests)}, not the runtime profile")
    extra_security = sorted(set(tests) & SECURITY_TESTS)
    if extra_security:
        errors.append(
            "security-owned tests must stay in the security repository: "
            + ", ".join(extra_security))

    for test_id, name in EXPECTED.items():
        item = tests.get(test_id)
        if item is None:
            continue
        if item.get("name") != name:
            errors.append(f"{test_id}: name {item.get('name')!r}")
        if item.get("verdict") != "PASS":
            errors.append(f"{test_id}: verdict {item.get('verdict')}")
        log = base / item["log"]
        if not log.is_file():
            errors.append(f"{test_id}: log is missing")
        elif digest(log) != item.get("log_sha256"):
            errors.append(f"{test_id}: log hash differs")
        for relative, want in (item.get("artifacts") or {}).items():
            path = repo_root / relative
            if not path.is_file():
                errors.append(f"{test_id}: artifact {relative} is missing")
            elif digest(path) != want:
                errors.append(f"{test_id}: artifact {relative} hash differs")
        extra = item.get("extra_evidence")
        if not extra:
            errors.append(f"{test_id}: ordering evidence is not recorded")
        else:
            evidence = base / extra["path"]
            if not evidence.is_file():
                errors.append(f"{test_id}: ordering evidence is missing")
            elif digest(evidence) != extra.get("sha256"):
                errors.append(f"{test_id}: ordering evidence hash differs")

    runner = record.get("runner_artifacts") or {}
    for relative in REQUIRED_RUNNER:
        if relative not in runner:
            errors.append(f"runner artifact {relative} is not recorded")
    return errors


def selftest(record_path: pathlib.Path, repo_root: pathlib.Path) -> int:
    base_record = json.loads(record_path.read_text())

    def write_and_validate(record: dict) -> list[str]:
        path = record_path.parent / ".selftest-run.json"
        try:
            path.write_text(json.dumps(record))
            return validate(path, repo_root)
        finally:
            path.unlink(missing_ok=True)

    cases = {}
    cases["missing test"] = copy.deepcopy(base_record)
    cases["missing test"]["tests"].pop(0)
    cases["changed verdict"] = copy.deepcopy(base_record)
    cases["changed verdict"]["tests"][0]["verdict"] = "FAIL"
    cases["changed log hash"] = copy.deepcopy(base_record)
    cases["changed log hash"]["tests"][0]["log_sha256"] = "0" * 64
    cases["changed artifact hash"] = copy.deepcopy(base_record)
    first_artifact = next(iter(cases["changed artifact hash"]["tests"][0]
                                ["artifacts"]))
    cases["changed artifact hash"]["tests"][0]["artifacts"][first_artifact] = \
        "0" * 64
    cases["changed ordering evidence hash"] = copy.deepcopy(base_record)
    cases["changed ordering evidence hash"]["tests"][0][
        "extra_evidence"]["sha256"] = "0" * 64
    cases["added security test"] = copy.deepcopy(base_record)
    cases["added security test"]["tests"].append(
        {"id": "HQ-2.1", "name": "Software HMAC-SHA256 KAT",
         "verdict": "PASS"})

    failures = 0
    for label, record in cases.items():
        errors = write_and_validate(record)
        if errors:
            print(f"PASS  the verifier rejects {label}")
        else:
            print(f"FAIL  the verifier accepted {label}")
            failures += 1
    return 0 if failures == 0 else 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("record", type=pathlib.Path)
    parser.add_argument("repo_root", type=pathlib.Path)
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        return selftest(args.record, args.repo_root.resolve())
    errors = validate(args.record, args.repo_root.resolve())
    if errors:
        for error in errors:
            print(f"FAIL  {error}")
        return 1
    print("PASS  the runtime secure-loader record is complete and internally "
          "consistent")
    return 0


if __name__ == "__main__":
    sys.exit(main())
