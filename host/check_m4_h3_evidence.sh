#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H3 evidence-pack validation gate.
#
# Host only. Runs the validator self-test, proves the validator is read-only
# against the board, and applies it to the recorded legacy H3 pack. The legacy
# pack must come back INCOMPLETE, not PASS: it has post-boot observations only
# and no independent witness. A change that lets it PASS fails here.
#
# Run from host/: ./check_m4_h3_evidence.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
TOOL="$REPO/tools/m4_h3_evidence_check.py"
LEGACY="$REPO/logs/m4/h3/2026-12-12-board-a"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$TOOL" selftest; then
    pass "the evidence validator self-test passes"
else
    bad "the evidence validator self-test"
fi

# The validator is read-only with respect to hardware. It must carry no flash,
# eFuse, OTA, NVS or key operation.
if grep -nE 'write_flash|espefuse|esp_efuse_|burn_key|esp_ota_|nvs_set|nvs_commit|esp_partition_write|esp_partition_erase' \
        "$TOOL"; then
    bad "the validator has no board, eFuse or OTA operation"
else
    pass "the validator has no board, eFuse or OTA operation"
fi

# The three exit codes are part of the contract: pass, fail and incomplete.
if grep -Fq 'return 3' "$TOOL" && grep -Fq 'return 1' "$TOOL" && \
   grep -Fq 'H3 evidence check INCOMPLETE' "$TOOL"; then
    pass "the validator distinguishes pass, fail and incomplete"
else
    bad "the validator distinguishes pass, fail and incomplete"
fi

# The two claim guards must be explicit.
if grep -Fq 'H3-A does not claim signature enforcement' "$TOOL" && \
   grep -Fq 'no signature claim is possible' "$TOOL"; then
    pass "the validator carries both signature claim guards"
else
    bad "the validator carries both signature claim guards"
fi

for case in erased valid-sequence lone-pending-verify invalid-crc \
            both-populated conflicting-metadata; do
    if grep -Fq "\"$case\"" "$TOOL"; then
        pass "the validator requires the $case case"
    else
        bad "the validator requires the $case case"
    fi
done

for variant in control modified wrong-key invalid-block; do
    if grep -Fq "\"$variant\"" "$TOOL"; then
        pass "the validator requires the $variant variant"
    else
        bad "the validator requires the $variant variant"
    fi
done

if [ -d "$LEGACY" ]; then
    python3 "$TOOL" check --pack "$LEGACY" >/tmp/h3-evidence.out 2>&1
    rc=$?
    if [ "$rc" -eq 3 ] && grep -Fq 'INCOMPLETE' /tmp/h3-evidence.out; then
        pass "the legacy H3 pack is INCOMPLETE, not PASS"
    else
        bad "the legacy H3 pack is INCOMPLETE, not PASS (exit $rc)"
    fi
    if grep -Fq 'the evidence contains no MAC' /tmp/h3-evidence.out; then
        pass "the legacy H3 pack passes sanitisation"
    else
        bad "the legacy H3 pack passes sanitisation"
    fi
else
    bad "the legacy H3 pack is present"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" check_m4_h3_evidence.sh; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 H3 evidence validation gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 H3 evidence validation gate PASS (read-only, no board)\n'
exit 0
