#!/usr/bin/env python3
"""Validate the Gate 3 eFuse change matrix and failure policy.

This is a host-only readiness check. It does not touch a board and does not
authorise a burn. It proves that the two documents that define the expected
fuse changes and the interruption outcomes are complete, internally consistent
and tied to the frozen design and the ESP-IDF eFuse table.

Exit codes: 0 pass, 1 fail, 3 eFuse table missing (BLOCKED).
"""

from __future__ import annotations

import argparse
import copy
import json
import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent

REQUIRED_STEPS = [
    "preflight",
    "s1-key1",
    "s2-droot",
    "s3-key3-skip",
    "s4-sb-digests",
    "s5-revoke2",
    "s6-rdkey12",
    "s7-wrkey",
    "s8-usrdata",
    "s9-debug",
    "s10-rdmap-skip",
    "s11-flashenc",
    "s12-images",
    "s13-secboot",
    "s15a-dsign",
    "s17-retire",
    "s18-lockdown",
]

# Fields a station step must never move away from 0. Only the device sequence
# may close KEY3 and the read-disable map.
DEVICE_ONLY = [
    "RD_DIS.BLOCK_KEY3",
    "WR_DIS.BLOCK_KEY3",
    "WR_DIS.KEY_PURPOSE_3",
    "WR_DIS.RD_DIS",
]

ALLOWED_OUTCOMES = {
    "resume",
    "attempt_resume",
    "quarantine",
    "scrap",
    "re_export_or_fail",
    "fail",
}


def fail(errors: list[str], message: str) -> None:
    errors.append(message)


def load_table(path: Path) -> dict[str, tuple[str, int, int]]:
    """Return name and every alias in brackets to (block, offset, width)."""
    table: dict[str, tuple[str, int, int]] = {}
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(",", 4)
        if len(parts) < 4:
            continue
        name, block, offset, width = (part.strip() for part in parts[:4])
        if not offset.lstrip("-").isdigit() or not width.isdigit():
            continue
        entry = (block, int(offset), int(width))
        table[name] = entry
        rest = parts[4] if len(parts) > 4 else ""
        match = re.search(r"\[([^\]]*)\]", rest)
        if match:
            for alias in match.group(1).split():
                table.setdefault(alias, entry)
    return table


def ascii_ok(errors: list[str], path: Path) -> None:
    text = path.read_text()
    for number, line in enumerate(text.splitlines(), 1):
        if any(ord(char) > 0x7F for char in line):
            fail(errors, f"{path.name}:{number}: non-ASCII character")


def field_value(value: str) -> str:
    return " ".join(value.split())


def check_matrix(errors: list[str], matrix: dict, table: dict) -> dict:
    if matrix.get("schema") != "m4-gate3-efuse-change-matrix/v1":
        fail(errors, "matrix schema is not m4-gate3-efuse-change-matrix/v1")

    steps = matrix.get("steps")
    if not isinstance(steps, list):
        fail(errors, "matrix has no step list")
        return {}

    ids = [step.get("id") for step in steps]
    if ids != REQUIRED_STEPS:
        fail(errors, f"matrix steps are not the required ordered list: {ids}")

    running: dict[str, str] = {}
    burned_to_one: set[str] = set()
    seen_device_step = False
    protections: list[tuple[str, str]] = []

    for step in steps:
        step_id = step.get("id", "?")
        actor = step.get("actor")
        if actor not in {"station", "device"}:
            fail(errors, f"{step_id}: actor is not station or device")
        if actor == "device":
            seen_device_step = True
        if not step.get("source"):
            fail(errors, f"{step_id}: no design source")
        if not step.get("action"):
            fail(errors, f"{step_id}: no action")

        for entry in step.get("fields") or []:
            name = entry.get("field", "")
            if name not in table:
                fail(errors, f"{step_id}: unknown eFuse field {name!r}")
                continue
            block, offset, width = table[name]
            before = field_value(str(entry.get("before", "")))
            after = field_value(str(entry.get("after", "")))
            if not before or not after:
                fail(errors, f"{step_id}: {name} has an empty before or after")

            # Continuity: a field cannot be stated with a different starting
            # value from the one the previous step left.
            if name in running and running[name] != before:
                fail(
                    errors,
                    f"{step_id}: {name} starts at {before!r} but the previous "
                    f"step left {running[name]!r}",
                )
            running[name] = after
            if after == "1":
                burned_to_one.add(name)

            # Only the device sequence may close KEY3 protection.
            if actor == "station" and name in DEVICE_ONLY and after != "0":
                fail(errors, f"{step_id}: a station step moves {name} to {after}")

            for key in ("write_protected_by", "read_protected_by"):
                protector = entry.get(key)
                if protector:
                    if protector not in table:
                        fail(errors, f"{step_id}: {name}: unknown {key} {protector!r}")
                    else:
                        protections.append((name, protector))

    # Every named protection bit must exist and end at 1.
    for field, protector in protections:
        if protector not in burned_to_one:
            fail(
                errors,
                f"{field}: protection bit {protector} is named but never burned to 1",
            )

    def final(name: str) -> str | None:
        return running.get(name)

    if final("SECURE_VERSION") != "0x0001":
        fail(errors, "SECURE_VERSION does not end at 0x0001")
    if final("KEY_PURPOSE_3") != "7 HMAC_DOWN_DIGITAL_SIGNATURE":
        fail(errors, "KEY_PURPOSE_3 does not end as purpose 7")
    if final("RD_DIS.BLOCK_KEY3") != "1":
        fail(errors, "RD_DIS.BLOCK_KEY3 does not end at 1")
    if final("WR_DIS.BLOCK_KEY3") != "1":
        fail(errors, "WR_DIS.BLOCK_KEY3 does not end at 1")
    if final("WR_DIS.KEY_PURPOSE_3") != "1":
        fail(errors, "WR_DIS.KEY_PURPOSE_3 does not end at 1")
    if final("WR_DIS.RD_DIS") != "1":
        fail(errors, "WR_DIS.RD_DIS does not end at 1")
    for name in (
        "RD_DIS.BLOCK_KEY0",
        "RD_DIS.BLOCK_KEY4",
        "RD_DIS.BLOCK_KEY5",
        "WR_DIS.BLOCK_KEY5",
        "WR_DIS.BLOCK_SYS_DATA2",
        "RD_DIS.BLOCK_SYS_DATA2",
    ):
        if final(name) != "0":
            fail(errors, f"{name} does not stay at 0")
    if final("SPI_BOOT_CRYPT_CNT") != "7":
        fail(errors, "SPI_BOOT_CRYPT_CNT does not end at 7")
    if final("SECURE_BOOT_EN") != "1":
        fail(errors, "SECURE_BOOT_EN does not end at 1")
    if not seen_device_step:
        fail(errors, "matrix has no device step")

    return running


def parse_design_matrix(path: Path) -> list[tuple[str, str, str]]:
    text = path.read_text().splitlines()
    rows: list[tuple[str, str, str]] = []
    in_section = False
    for line in text:
        if line.startswith("### 13.6"):
            in_section = True
            continue
        if in_section and line.startswith("### 13.7"):
            break
        if not in_section or not line.startswith("|"):
            continue
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) != 3:
            continue
        if cells[0] in {"Point of reset", ""} or set(cells[0]) <= {"-"}:
            continue
        rows.append((normalise(cells[0]), normalise(cells[1]), normalise(cells[2])))
    return rows


def normalise(text: str) -> str:
    return " ".join(text.replace("`", "").split())


def check_policy(errors: list[str], policy: dict, design: list[tuple[str, str, str]]) -> None:
    if policy.get("schema") != "m4-gate3-failure-policy/v1":
        fail(errors, "policy schema is not m4-gate3-failure-policy/v1")

    if len(design) != 11:
        fail(errors, f"design 13.6 table has {len(design)} rows, expected 11")

    rows = policy.get("rows") or []
    if len(rows) != len(design):
        fail(errors, f"policy has {len(rows)} rows, design has {len(design)}")

    design_points = [normalise(point) for point, _, _ in design]
    policy_points = [normalise(row.get("point", "")) for row in rows]
    if policy_points != design_points:
        missing = sorted(set(design_points) - set(policy_points))
        extra = sorted(set(policy_points) - set(design_points))
        if missing:
            fail(errors, f"policy omits design points: {missing}")
        if extra:
            fail(errors, f"policy invents points: {extra}")
        if not missing and not extra:
            fail(errors, "policy rows are not in design order")

    authority = policy.get("decision_authority") or {}
    for outcome in ("resume", "quarantine", "scrap", "fail"):
        if outcome not in authority:
            fail(errors, f"decision authority missing for {outcome}")

    by_point = {normalise(row.get("point", "")): row for row in rows}

    for design_point, design_key3, _ in design:
        point = normalise(design_point)
        key3 = normalise(design_key3)
        row = by_point.get(point)
        if row is None:
            continue
        outcome = row.get("outcome")
        if outcome not in ALLOWED_OUTCOMES:
            fail(errors, f"{point}: unknown outcome {outcome!r}")
        row_key3 = normalise(row.get("key3", "")).lower()
        key3_text = key3.lower()
        if row_key3 != key3_text:
            fail(errors, f"{point}: key3 {row_key3!r} does not match design {key3_text!r}")
        blank = key3_text == "blank"
        if blank and outcome != "resume":
            fail(errors, f"{point}: a blank KEY3 must resume, got {outcome}")
        if not blank and outcome == "resume":
            fail(errors, f"{point}: a non-blank KEY3 cannot resume unconditionally")
        if "partial" in key3_text and outcome != "scrap":
            fail(errors, f"{point}: a partial key must be scrapped, got {outcome}")
        if outcome == "attempt_resume":
            if not row.get("success") or not row.get("failure"):
                fail(errors, f"{point}: attempt_resume needs success and failure")
            if row.get("failure") not in {"quarantine", "scrap", "fail"}:
                fail(errors, f"{point}: failure outcome is not terminal")
        for key in ("marking", "evidence", "board_after"):
            if not row.get(key):
                fail(errors, f"{point}: missing {key}")

    terminal = policy.get("terminal_states") or []
    if [item.get("id") for item in terminal] != ["T1", "T2", "T3", "T4", "T5"]:
        fail(errors, "terminal_states are not T1 to T5 in order")
    for item in terminal:
        point = normalise(item.get("point", ""))
        row = by_point.get(point)
        if row is None:
            fail(errors, f"{item.get('id')}: terminal state names an unknown point")
            continue
        if item.get("outcome") not in {"quarantine", "scrap", "fail"}:
            fail(errors, f"{item.get('id')}: outcome is not terminal")
        if row.get("terminal_on_failure") is not True:
            fail(errors, f"{item.get('id')}: policy row is not terminal on failure")


def run_selftest(matrix: dict, policy: dict, design: list, table: dict) -> int:
    """Show that the checker is not vacuous.

    Each case mutates a deep copy and states whether the mutation must be
    rejected. A checker that accepted everything would fail every reject case.
    """
    cases: list[tuple[str, bool, bool]] = []

    def check(name: str, expect_ok: bool, mutated_matrix=None, mutated_policy=None) -> None:
        errors: list[str] = []
        check_matrix(
            errors,
            matrix if mutated_matrix is None else mutated_matrix,
            table,
        )
        check_policy(
            errors,
            policy if mutated_policy is None else mutated_policy,
            design,
        )
        cases.append((name, not errors, expect_ok))

    def field(step_id: str, matrix: dict, name: str) -> dict:
        step = next(step for step in matrix["steps"] if step["id"] == step_id)
        return next(entry for entry in step["fields"] if entry["field"] == name)

    check("valid inputs are accepted", True)

    mutated = copy.deepcopy(matrix)
    next(step for step in mutated["steps"] if step["id"] == "s7-wrkey")[
        "fields"
    ].append({"field": "RD_DIS.BLOCK_KEY3", "before": "0", "after": "1"})
    check("a station step closes KEY3 read protection", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(matrix)
    field("s15a-dsign", mutated, "WR_DIS.RD_DIS")["after"] = "0"
    check("the read-disable map is left unfrozen", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(matrix)
    mutated["steps"] = [
        step for step in mutated["steps"] if step["id"] != "s5-revoke2"
    ]
    check("a design step is missing", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(matrix)
    field("s15a-dsign", mutated, "RD_DIS.BLOCK_KEY3")["before"] = "1"
    check("a before value contradicts the previous step", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(matrix)
    field("s15a-dsign", mutated, "BLOCK_KEY3")["write_protected_by"] = (
        "WR_DIS.BLOCK_SYS_DATA2"
    )
    check("a named protection bit is never burned", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(matrix)
    mutated["steps"][0]["fields"].append(
        {"field": "NOT_A_FUSE", "before": "0", "after": "0"}
    )
    check("an unknown eFuse field is accepted", False, mutated_matrix=mutated)

    mutated = copy.deepcopy(policy)
    mutated["rows"] = mutated["rows"][:-1]
    check("an interruption row is missing", False, mutated_policy=mutated)

    mutated = copy.deepcopy(policy)
    mutated["rows"][0]["outcome"] = "scrap"
    check("a blank KEY3 row is scrapped", False, mutated_policy=mutated)

    mutated = copy.deepcopy(policy)
    for row in mutated["rows"]:
        if "partial" in row["key3"].lower():
            row["outcome"] = "resume"
    check("a partial key row resumes", False, mutated_policy=mutated)

    mutated = copy.deepcopy(policy)
    mutated["rows"][0], mutated["rows"][1] = mutated["rows"][1], mutated["rows"][0]
    check("the interruption rows are reordered", False, mutated_policy=mutated)

    mutated = copy.deepcopy(policy)
    mutated["rows"][0]["key3"] = "Burned, protected"
    check("a KEY3 state differs from the design", False, mutated_policy=mutated)

    failures = [name for name, accepted, expect in cases if accepted != expect]
    for name, accepted, expect in cases:
        verdict = "ok " if accepted == expect else "BAD"
        print(f"  {verdict} {name}: {'accepted' if accepted else 'rejected'}")
    if failures:
        print(f"\nM4-I3 Gate 3 matrix selftest FAIL ({len(failures)} case(s))")
        return 1
    print(f"\nM4-I3 Gate 3 matrix selftest PASS ({len(cases)} cases)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--efuse-table",
        default=os.environ.get(
            "M4_EFUSE_TABLE",
            str(Path.home() / "esp/esp-idf-v5.4.4/components/efuse/esp32s3/esp_efuse_table.csv"),
        ),
    )
    parser.add_argument(
        "--matrix",
        default=str(REPO / "logs/m4/gate3-readiness/efuse-change-matrix.json"),
    )
    parser.add_argument(
        "--policy",
        default=str(REPO / "logs/m4/gate3-readiness/failure-policy.json"),
    )
    parser.add_argument(
        "--design",
        default=str(REPO / "docs/M4-PROVISIONING.md"),
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="prove the checker rejects tampered matrices and policies",
    )
    args = parser.parse_args()

    table_path = Path(args.efuse_table)
    if not table_path.is_file():
        print(f"BLOCKED  eFuse table not found: {table_path}")
        return 3

    errors: list[str] = []
    table = load_table(table_path)

    matrix_path = Path(args.matrix)
    policy_path = Path(args.policy)
    design_path = Path(args.design)
    for path in (matrix_path, policy_path, design_path):
        if not path.is_file():
            print(f"FAIL  missing input: {path}")
            return 1
        ascii_ok(errors, path)

    try:
        matrix = json.loads(matrix_path.read_text())
        policy = json.loads(policy_path.read_text())
    except json.JSONDecodeError as error:
        print(f"FAIL  invalid JSON: {error}")
        return 1

    check_matrix(errors, matrix, table)
    design = parse_design_matrix(design_path)

    if args.selftest:
        return run_selftest(matrix, policy, design, table)

    check_policy(errors, policy, design)

    if errors:
        for error in errors:
            print(f"  {error}")
        print(f"\nM4-I3 Gate 3 matrix check FAIL ({len(errors)} problem(s))")
        return 1

    print(
        "M4-I3 Gate 3 matrix check PASS "
        f"({len(matrix['steps'])} steps, {len(policy['rows'])} interruption rows)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
