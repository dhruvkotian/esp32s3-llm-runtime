#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 Gate 3 readiness review gate.
#
# Gate 3 is destructive. This gate does not run hardware and does not authorise
# a burn. It checks that the readiness review is recorded, that all eleven
# preparation items are present and still NOT MET, that the decision is NOT
# READY, that the review cross-references the fixed design and qualification
# sections, that the design tag has not moved, and that the Gate 2 code and
# evidence commits remain in history.
#
# Moving the decision to READY is a reviewed change to this script and the
# readiness document, not a runtime toggle.
#
# The real run checks the authoritative local history and the live inventory.
# Public CI runs the same checker against sanitised fixtures with
# M4_GATE3_ROOT and M4_GATE3_HISTORY_MODE=fixture. The fixture mode replaces
# only the git history and tag lookup; it does not relax any readiness rule.
#
# Run from host/: ./check_m4_gate3_readiness.sh
# Fixture run: test_m4_gate3_readiness_fixtures.sh

set -u

ROOT=${M4_GATE3_ROOT:-..}
DOCS=${M4_GATE3_DOCS:-$ROOT/docs}
LOGS=${M4_GATE3_LOGS:-$ROOT/logs/m4/gate3-readiness}
TOOLS=${M4_GATE3_TOOLS:-$ROOT/tools}
REPO=${M4_GATE3_REPO:-$ROOT}
HISTORY_MODE=${M4_GATE3_HISTORY_MODE:-real}
HISTORY_FIXTURE=${M4_GATE3_HISTORY_FIXTURE:-$LOGS/history.json}

READINESS="$DOCS/M4-I3-GATE3-READINESS.md"
QUALIFICATION="$DOCS/M4-I3-HARDWARE-QUALIFICATION.md"
FROZEN="$DOCS/M4-PROVISIONING.md"
TAG=m4-design-baseline-v1
TAG_SHA=d98aaa5c935afee98a5bbd712673bf458e6d2c05
CODE_COMMIT=15fe14897aea16fc4229bae95dcf96d314ef995d
EVIDENCE_COMMIT=99a1542

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if [ -f "$READINESS" ]; then
    pass "the readiness review exists"
else
    bad "the readiness review exists"
    printf '\nM4-I3 Gate 3 readiness gate FAIL\n'
    exit 1
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$READINESS"; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

# The decision must remain an explicit NOT READY.
if grep -qx 'Decision: NOT READY' "$READINESS"; then
    pass "the decision is NOT READY"
else
    bad "the decision is NOT READY"
fi

if grep -qx 'Decision: READY' "$READINESS"; then
    bad "no READY decision is recorded"
else
    pass "no READY decision is recorded"
fi

# All eleven preparation items must be named.
for item in "Board allocation" "Operators" "Test keys" "Power-cut fixture" \
            "Starting state" "Expected changes" "Failure policy" \
            "Build provenance" "Qualification firmware" \
            "DS parameter conversion" "Authorization"; do
    if grep -q "| $item |" "$READINESS"; then
        pass "readiness item present: $item"
    else
        bad "readiness item present: $item"
    fi
done

# Every item must carry one of the three statuses. PREPARED counts as progress
# but not as credit. A MET item must cite evidence, not assert it.
if python3 - "$READINESS" <<'PY'
import pathlib
import sys

items = [
    "Board allocation",
    "Operators",
    "Test keys",
    "Power-cut fixture",
    "Starting state",
    "Expected changes",
    "Failure policy",
    "Build provenance",
    "Qualification firmware",
    "DS parameter conversion",
    "Authorization",
]
allowed = {"NOT MET", "PREPARED", "MET"}
counts = {"NOT MET": 0, "PREPARED": 0, "MET": 0}
seen = set()
problems = []

for line in pathlib.Path(sys.argv[1]).read_text().splitlines():
    if not line.startswith("|"):
        continue
    cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
    if len(cells) < 4 or cells[0] not in items:
        continue
    name, status, evidence = cells[0], cells[2], cells[3]
    seen.add(name)
    if status not in allowed:
        problems.append(f"{name}: unknown status {status!r}")
        continue
    counts[status] += 1
    if status == "MET" and evidence.lower() in {"none", ""}:
        problems.append(f"{name}: MET without an evidence reference")

missing = [name for name in items if name not in seen]
if missing:
    problems.append(f"missing items: {missing}")

for problem in problems:
    print(f"  {problem}")
print(
    f"  status: {counts['MET']} MET, {counts['PREPARED']} PREPARED, "
    f"{counts['NOT MET']} NOT MET"
)
sys.exit(1 if problems else 0)
PY
then
    pass "the eleven items have valid statuses and MET items cite evidence"
else
    bad "the eleven items have valid statuses and MET items cite evidence"
fi

# No item may be MET while the decision is NOT READY unless the review is
# being held. This is checked by the status report above; the decision line is
# the authority. PREPARED is allowed and does not count toward READY.
if grep -qx 'Decision: NOT READY' "$READINESS" && grep -q '| MET |' "$READINESS"; then
    bad "a MET item exists while the decision is still NOT READY"
else
    pass "no MET item is claimed before the decision moves"
fi

# The eFuse change matrix and the failure policy must be complete and tied to
# the ESP-IDF table and the frozen design.
MATRIX="$LOGS/efuse-change-matrix.json"
POLICY="$LOGS/failure-policy.json"
CUSTODY="$LOGS/test-keys/custody.json"

matrix_check() {
    python3 "$TOOLS/m4_gate3_matrix.py" \
        --matrix "$MATRIX" --policy "$POLICY" --design "$FROZEN" "$@"
}

if matrix_check; then
    pass "the eFuse change matrix and failure policy are complete"
else
    bad "the eFuse change matrix and failure policy are complete"
fi

if matrix_check --selftest; then
    pass "the matrix checker rejects tampered inputs"
else
    bad "the matrix checker rejects tampered inputs"
fi

# The test key custody record must be test-only and must not hold the
# device-generated DS HMAC key.
if python3 "$TOOLS/m4_gate3_testkeys.py" verify --record-only \
        --custody "$CUSTODY"; then
    pass "the test key custody record is test-only"
else
    bad "the test key custody record is test-only"
fi

if python3 "$TOOLS/m4_gate3_testkeys.py" selftest --custody "$CUSTODY"; then
    pass "the custody checker rejects tampered records"
else
    bad "the custody checker rejects tampered records"
fi

# The review must carry the operational details that make it meaningful.
for term in "least two identified" "independent witness" \
            "read-only eFuse snapshot" "field-by-field" "resume" \
            "quarantine" "scrap" "exact firmware commit" "ESP-IDF" \
            "artifact hashes" "before each irreversible operation" "N14"; do
    if grep -q "$term" "$READINESS"; then
        pass "readiness term present: $term"
    else
        bad "readiness term present: $term"
    fi
done

# The fixed design and the qualification procedure are the authority.
if grep -q 'section 13' "$READINESS" && grep -q '13.6' "$READINESS" && \
   grep -q 'HQ-3.11' "$READINESS"; then
    pass "the review references the design order and the partial-burn matrix"
else
    bad "the review references the design order and the partial-burn matrix"
fi

if grep -q 'HQ-3.1' "$QUALIFICATION" && grep -q 'HQ-3.11' "$QUALIFICATION"; then
    pass "the qualification procedure still defines HQ-3.1 to HQ-3.11"
else
    bad "the qualification procedure still defines HQ-3.1 to HQ-3.11"
fi

if grep -q 'section 13' "$FROZEN"; then
    pass "the frozen design still carries section 13"
else
    bad "the frozen design still carries section 13"
fi

# A hash record is consistency evidence, not third-party attestation.
if grep -q 'not independent third-party attestation' "$READINESS"; then
    pass "the review limits the attestation claim"
else
    bad "the review limits the attestation claim"
fi

# The board count must come from the terminal-state matrix, and the captured
# snapshots must support the inventory that names it.
if [ -f "$LOGS/boards/inventory.json" ]; then
    pass "the board inventory exists"
else
    bad "the board inventory exists"
fi

if python3 - "$LOGS/boards" <<'PY'
import json
import pathlib
import re
import sys

base = pathlib.Path(sys.argv[1])
record = json.loads((base / "inventory.json").read_text())
errors = []

if record.get("schema") != "m4-gate3-board-inventory/v1":
    errors.append("schema")
if record.get("read_only") is not True:
    errors.append("read_only is not true")
if record.get("required_boards") != 6:
    errors.append("required_boards is not 6")
if record.get("recommended_with_spare") != 7:
    errors.append("recommended_with_spare is not 7")

boards = record.get("boards") or []
if record.get("allocated_boards") != len(boards):
    errors.append("allocated_boards disagrees with the board list")
if len(boards) < 2:
    errors.append("fewer than two boards are captured")
if record.get("deficit_consumed") != max(
        0, record.get("required_boards", 0) - len(boards)):
    errors.append("deficit_consumed disagrees with the board list")

for board in boards:
    mac = board.get("mac", "")
    flash = base / board.get("flash_id_snapshot", "")
    efuse = base / board.get("efuse_snapshot", "")
    if not flash.is_file() or mac.lower() not in flash.read_text().lower():
        errors.append(f"{mac}: flash-id snapshot missing or mismatched")
    if not efuse.is_file():
        errors.append(f"{mac}: eFuse snapshot missing")
        continue
    text = efuse.read_text()
    if not re.search(r"SECURE_VERSION.*= 0 ", text):
        errors.append(f"{mac}: SECURE_VERSION is not 0")
    if not re.search(r"SECURE_BOOT_EN.*= False", text):
        errors.append(f"{mac}: SECURE_BOOT_EN is not False")
    if board.get("key3_blank") is not True:
        errors.append(f"{mac}: KEY3 is not recorded blank")
    block = re.search(r"BLOCK_KEY3 .*?\n(?:.*\n){0,4}", text)
    if block is None or not re.search(
            r"= 00 00 00 00 00 00 00 00", block.group(0)):
        errors.append(f"{mac}: BLOCK_KEY3 is not blank in the snapshot")

if errors:
    for error in errors:
        print(f"  {error}")
    sys.exit(1)
PY
then
    pass "the two captured boards have blank, matching read-only snapshots"
else
    bad "the two captured boards have blank, matching read-only snapshots"
fi

if grep -q 'Six boards are consumed' "$READINESS" && \
   grep -q 'four consumed boards' "$READINESS"; then
    pass "the board count and the current deficit are recorded"
else
    bad "the board count and the current deficit are recorded"
fi

if [ "$HISTORY_MODE" = "fixture" ]; then
    # Public CI mode. The fixture records the same three facts that the real
    # branch checks in git: the tag target and the two milestone commits.
    if python3 - "$HISTORY_FIXTURE" "$TAG" "$TAG_SHA" \
            "$CODE_COMMIT" "$EVIDENCE_COMMIT" <<'PY'
import json
import pathlib
import sys

path, tag, tag_sha, code, evidence = sys.argv[1:6]
ok = True

def good(message: str) -> None:
    print(f"PASS  {message}")

def bad(message: str) -> None:
    global ok
    ok = False
    print(f"FAIL  {message}")

try:
    record = json.loads(pathlib.Path(path).read_text())
except Exception as error:
    bad(f"history fixture is readable JSON ({error})")
    record = {}

if record.get("schema") != "m4-gate3-history-fixture/v1":
    bad("history fixture schema")
else:
    good("history fixture schema")

tag_record = record.get("tag") or {}
if tag_record.get("name") == tag and tag_record.get("sha") == tag_sha:
    good("the frozen tag is unchanged")
else:
    bad("the frozen tag is unchanged")

commits = record.get("commits") or {}
for commit in (code, evidence):
    entry = commits.get(commit) or {}
    if entry.get("ancestor") is True:
        good(f"Gate 2 milestone is preserved: {commit}")
    else:
        bad(f"Gate 2 milestone is preserved: {commit}")

sys.exit(0 if ok else 1)
PY
    then
        :
    else
        fail=1
    fi
else
    # The design tag must not move.
    if git -C "$REPO" rev-parse "$TAG^{}" 2>/dev/null | grep -q "^$TAG_SHA$"; then
        pass "the frozen tag is unchanged"
    else
        bad "the frozen tag is unchanged"
    fi

    # The Gate 2 code and evidence commits must remain in history.
    for commit in "$CODE_COMMIT" "$EVIDENCE_COMMIT"; do
        if git -C "$REPO" cat-file -e "$commit^{commit}" 2>/dev/null && \
           git -C "$REPO" merge-base --is-ancestor "$commit" HEAD 2>/dev/null; then
            pass "Gate 2 milestone is preserved: $commit"
        else
            bad "Gate 2 milestone is preserved: $commit"
        fi
    done
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 Gate 3 readiness gate PASS (Gate 3 remains BLOCKED)\n'
else
    printf '\nM4-I3 Gate 3 readiness gate FAIL\n'
fi
exit "$fail"
