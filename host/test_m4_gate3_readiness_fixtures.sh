#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 Gate 3 readiness fixture selftest.
#
# Public CI cannot see the local Gate 2 milestone commits or the live board
# state. This harness runs the same readiness checker against a sanitised,
# deterministic fixture tree. It proves that the checker still parses the
# documents, validates the eleven item states, resolves the eFuse transitions
# and rejects tampered inputs. The authoritative run stays
# check_m4_gate3_readiness.sh, which reads the real history and inventory.
#
# Run from host/: ./test_m4_gate3_readiness_fixtures.sh

set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=$(dirname "$HERE")
CHECK="$HERE/check_m4_gate3_readiness.sh"
TABLE="$HERE/testdata/m4_gate3/efuse-table.csv"
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

BASE="$TMP/base"
checks=0
fail=0

ok() { checks=$((checks + 1)); printf 'PASS  %s\n' "$1"; }
no() { checks=$((checks + 1)); fail=1; printf 'FAIL  %s\n' "$1"; }

stage_base() {
    root="$1"
    mkdir -p "$root/docs" "$root/logs/m4/gate3-readiness/boards" \
        "$root/logs/m4/gate3-readiness/test-keys"
    cp "$REPO/docs/M4-I3-GATE3-READINESS.md" "$root/docs/"
    cp "$REPO/docs/M4-I3-HARDWARE-QUALIFICATION.md" "$root/docs/"
    cp "$REPO/docs/M4-PROVISIONING.md" "$root/docs/"
    cp "$REPO/logs/m4/gate3-readiness/efuse-change-matrix.json" \
        "$root/logs/m4/gate3-readiness/"
    cp "$REPO/logs/m4/gate3-readiness/failure-policy.json" \
        "$root/logs/m4/gate3-readiness/"
    cp "$REPO/logs/m4/gate3-readiness/test-keys/custody.json" \
        "$root/logs/m4/gate3-readiness/test-keys/"
    cp -a "$REPO/logs/m4/gate3-readiness/boards/." \
        "$root/logs/m4/gate3-readiness/boards/"
    cat > "$root/logs/m4/gate3-readiness/history.json" <<'JSON'
{
  "schema": "m4-gate3-history-fixture/v1",
  "tag": {
    "name": "m4-design-baseline-v1",
    "sha": "d98aaa5c935afee98a5bbd712673bf458e6d2c05"
  },
  "commits": {
    "15fe14897aea16fc4229bae95dcf96d314ef995d": {
      "ancestor": true
    },
    "99a1542": {
      "ancestor": true
    }
  }
}
JSON
}

run_check() {
    root="$1"
    M4_GATE3_ROOT="$root" \
    M4_GATE3_DOCS="$root/docs" \
    M4_GATE3_LOGS="$root/logs/m4/gate3-readiness" \
    M4_GATE3_TOOLS="$REPO/tools" \
    M4_GATE3_REPO="$REPO" \
    M4_GATE3_HISTORY_MODE=fixture \
    M4_EFUSE_TABLE="$TABLE" \
    "$CHECK"
}

new_case() {
    name="$1"
    dir="$TMP/$name"
    cp -a "$BASE" "$dir"
    printf '%s\n' "$dir"
}

expect_pass() {
    name="$1"
    root="$2"
    if output=$(run_check "$root" 2>&1) && \
       printf '%s\n' "$output" | grep -q 'readiness gate PASS'; then
        ok "$name"
    else
        no "$name"
        printf '%s\n' "$output" | sed -n '1,12p'
    fi
}

expect_fail() {
    name="$1"
    root="$2"
    pattern="$3"
    if output=$(run_check "$root" 2>&1); then
        no "$name (checker accepted a bad fixture)"
        return
    fi
    if printf '%s\n' "$output" | grep -q "$pattern"; then
        ok "$name"
    else
        no "$name (missing failure: $pattern)"
        printf '%s\n' "$output" | sed -n '1,12p'
    fi
}

mutate_readiness() {
    file="$1"
    mode="$2"
    case "$mode" in
        decision-ready)
            sed -i 's/^Decision: NOT READY$/Decision: READY/' "$file"
            ;;
        drop-item)
            sed -i '/^| Board allocation |/d' "$file"
            ;;
        invalid-status)
            sed -i '0,/| NOT MET |/s//| MAYBE |/' "$file"
            ;;
        met-without-evidence)
            sed -i 's/| Operators |\(.*\)| NOT MET | none |/| Operators |\1| MET | none |/' "$file"
            ;;
        non-ascii)
            printf '\nNon-ASCII marker: \342\200\224\n' >> "$file"
            ;;
        *)
            printf 'unknown readiness mode %s\n' "$mode" >&2
            exit 1
            ;;
    esac
}

mutate_history() {
    file="$1"
    mode="$2"
    python3 - "$file" "$mode" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
mode = sys.argv[2]
if mode == "malformed":
    path.write_text("{\n")
    raise SystemExit(0)
record = json.loads(path.read_text())
if mode == "tag-moved":
    record["tag"]["sha"] = "0" * 64
elif mode == "code-missing":
    record["commits"]["15fe14897aea16fc4229bae95dcf96d314ef995d"] = {
        "ancestor": False,
    }
elif mode == "evidence-missing":
    record["commits"]["99a1542"] = {"ancestor": False}
else:
    raise SystemExit(f"unknown history mode {mode}")
path.write_text(json.dumps(record, indent=2) + "\n")
PY
}

mutate_inventory() {
    root="$1"
    mode="$2"
    python3 - "$root" "$mode" <<'PY'
import json
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
mode = sys.argv[2]
path = root / "logs/m4/gate3-readiness/boards/inventory.json"
if mode == "malformed":
    path.write_text("{\n")
    raise SystemExit(0)
record = json.loads(path.read_text())
board = record["boards"][0]
flash = path.parent / board["flash_id_snapshot"]
efuse = path.parent / board["efuse_snapshot"]

if mode == "flash-mismatch":
    flash.write_text("00:00:00:00:00:00\n")
elif mode == "secure-version":
    text = efuse.read_text()
    text = re.sub(r"(SECURE_VERSION[^\n]*= )0( )", r"\g<1>1\g<2>", text, count=1)
    efuse.write_text(text)
elif mode == "secure-boot":
    text = efuse.read_text()
    text = re.sub(r"(SECURE_BOOT_EN[^\n]*= )False", r"\g<1>True", text, count=1)
    efuse.write_text(text)
elif mode == "key3-blank":
    text = efuse.read_text()
    match = re.search(r"BLOCK_KEY3[^\n]*\n(?:.*\n){0,4}", text)
    if match is None:
        raise SystemExit("BLOCK_KEY3 block not found")
    block = match.group(0)
    changed = block.replace(
        "= 00 00 00 00 00 00 00 00",
        "= 11 11 11 11 11 11 11 11",
        1,
    )
    text = text[:match.start()] + changed + text[match.end():]
    efuse.write_text(text)
else:
    raise SystemExit(f"unknown inventory mode {mode}")
PY
}

mutate_matrix() {
    root="$1"
    python3 - "$root" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1]) / "logs/m4/gate3-readiness/efuse-change-matrix.json"
matrix = json.loads(path.read_text())
matrix["steps"][0]["fields"][0]["after"] = "0x0002"
path.write_text(json.dumps(matrix, indent=2) + "\n")
PY
}

mutate_policy() {
    root="$1"
    python3 - "$root" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1]) / "logs/m4/gate3-readiness/failure-policy.json"
policy = json.loads(path.read_text())
policy["rows"] = policy["rows"][:-1]
path.write_text(json.dumps(policy, indent=2) + "\n")
PY
}

stage_base "$BASE"

# 1. A valid sanitised fixture passes.
expect_pass "valid fixture passes" "$BASE"

# 2. The decision line is authoritative.
case_dir=$(new_case "decision-ready")
mutate_readiness "$case_dir/docs/M4-I3-GATE3-READINESS.md" "decision-ready"
expect_fail "READY decision is rejected" "$case_dir" "FAIL  the decision is NOT READY"

# 3. Every preparation item must be present.
case_dir=$(new_case "missing-item")
mutate_readiness "$case_dir/docs/M4-I3-GATE3-READINESS.md" "drop-item"
expect_fail "missing preparation item is rejected" "$case_dir" "readiness item present: Board allocation"

# 4. Every item state must be one of the three allowed values.
case_dir=$(new_case "invalid-status")
mutate_readiness "$case_dir/docs/M4-I3-GATE3-READINESS.md" "invalid-status"
expect_fail "unknown item status is rejected" "$case_dir" "the eleven items have valid statuses"

# 5. MET must cite evidence.
case_dir=$(new_case "met-without-evidence")
mutate_readiness "$case_dir/docs/M4-I3-GATE3-READINESS.md" "met-without-evidence"
expect_fail "MET without evidence is rejected" "$case_dir" "MET without an evidence reference"

# 6. The readiness document is ASCII only.
case_dir=$(new_case "non-ascii")
mutate_readiness "$case_dir/docs/M4-I3-GATE3-READINESS.md" "non-ascii"
expect_fail "non-ASCII readiness text is rejected" "$case_dir" "ASCII only"

# 7. The inventory must be valid JSON.
case_dir=$(new_case "inventory-malformed")
mutate_inventory "$case_dir" "malformed"
expect_fail "malformed inventory is rejected" "$case_dir" "two captured boards have blank"

# 8. The flash-id snapshot must name the board MAC.
case_dir=$(new_case "flash-mismatch")
mutate_inventory "$case_dir" "flash-mismatch"
expect_fail "flash-id mismatch is rejected" "$case_dir" "two captured boards have blank"

# 9. SECURE_VERSION must still be 0.
case_dir=$(new_case "secure-version")
mutate_inventory "$case_dir" "secure-version"
expect_fail "non-zero SECURE_VERSION is rejected" "$case_dir" "SECURE_VERSION is not 0"

# 10. SECURE_BOOT_EN must still be False.
case_dir=$(new_case "secure-boot")
mutate_inventory "$case_dir" "secure-boot"
expect_fail "SECURE_BOOT_EN true is rejected" "$case_dir" "SECURE_BOOT_EN is not False"

# 11. KEY3 must still be blank.
case_dir=$(new_case "key3-blank")
mutate_inventory "$case_dir" "key3-blank"
expect_fail "non-blank KEY3 is rejected" "$case_dir" "BLOCK_KEY3 is not blank"

# 12. The frozen tag target must not move.
case_dir=$(new_case "tag-moved")
mutate_history "$case_dir/logs/m4/gate3-readiness/history.json" "tag-moved"
expect_fail "moved design tag is rejected" "$case_dir" "FAIL  the frozen tag is unchanged"

# 13. The Gate 2 code commit must remain an ancestor.
case_dir=$(new_case "code-missing")
mutate_history "$case_dir/logs/m4/gate3-readiness/history.json" "code-missing"
expect_fail "missing Gate 2 code commit is rejected" "$case_dir" "Gate 2 milestone is preserved: 15fe148"

# 14. The Gate 2 evidence commit must remain an ancestor.
case_dir=$(new_case "evidence-missing")
mutate_history "$case_dir/logs/m4/gate3-readiness/history.json" "evidence-missing"
expect_fail "missing Gate 2 evidence commit is rejected" "$case_dir" "Gate 2 milestone is preserved: 99a1542"

# 15. The readiness document must exist.
case_dir=$(new_case "missing-readiness")
rm "$case_dir/docs/M4-I3-GATE3-READINESS.md"
expect_fail "missing readiness document is rejected" "$case_dir" "FAIL  the readiness review exists"

# 16. The eFuse transition matrix must stay consistent.
case_dir=$(new_case "matrix-tampered")
mutate_matrix "$case_dir"
expect_fail "tampered eFuse matrix is rejected" "$case_dir" "eFuse change matrix and failure policy are complete"

# 17. The failure policy must cover every interruption row.
case_dir=$(new_case "policy-tampered")
mutate_policy "$case_dir"
expect_fail "tampered failure policy is rejected" "$case_dir" "eFuse change matrix and failure policy are complete"

# 18. The custody record must stay test-only.
case_dir=$(new_case "custody-production")
python3 - "$case_dir/logs/m4/gate3-readiness/test-keys/custody.json" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
record = json.loads(path.read_text())
record["production_key"] = True
path.write_text(json.dumps(record, indent=2) + "\n")
PY
expect_fail "production custody record is rejected" "$case_dir" "test key custody record is test-only"

# 19. A malformed history fixture fails closed.
case_dir=$(new_case "history-malformed")
mutate_history "$case_dir/logs/m4/gate3-readiness/history.json" "malformed"
expect_fail "malformed history fixture is rejected" "$case_dir" "history fixture is readable JSON"

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 Gate 3 readiness fixture selftest PASS (%d cases)\n' "$checks"
else
    printf '\nM4-I3 Gate 3 readiness fixture selftest FAIL (%d cases)\n' "$checks"
fi
exit "$fail"
