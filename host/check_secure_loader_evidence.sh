#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Runtime secure-loader evidence gate.
#
# Runs the secure-loader evidence runner: package authentication ordering
# (HQ-2.4) plus the M1 secure-loader gate. The six identity, provisioning,
# generation and trust tests remain in the security repository.
#
# The gate then checks the record itself: HQ-2.4 is present, no security-owned
# test is, the verdict is PASS, every log, artifact and ordering-evidence hash
# matches its file, and the runner and wrapper hashes are recorded. It mutates
# copies of the record and proves the verifier rejects a missing test, a
# changed verdict, a changed log hash, a changed artifact hash, a changed
# ordering-evidence hash and an injected security test.
#
# This gate is host-only. It must not open a serial device or touch an eFuse.
#
# Run from host/: ./check_secure_loader_evidence.sh

set -u

RUNNER=../tools/secure_loader_runner.py
OUT=build/secure_loader/current
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$RUNNER" --allow-dirty --out "$OUT" >"$TMP/run.log" 2>&1; then
    pass "runtime secure-loader runner exits zero"
else
    bad "runtime secure-loader runner exits zero"
    cat "$TMP/run.log"
fi

if [ -f "$OUT/run.json" ]; then
    pass "runtime secure-loader record exists"
else
    bad "runtime secure-loader record exists"
    printf '\nruntime secure-loader evidence gate FAIL\n'
    exit 1
fi

if python3 ../tools/secure_loader_check.py "$OUT/run.json" \
        "$(cd .. && pwd)"; then
    pass "the runtime secure-loader record is complete and internally consistent"
else
    bad "the runtime secure-loader record is complete and internally consistent"
fi

# Tamper checks on a copy of the record.
if python3 ../tools/secure_loader_check.py "$OUT/run.json" \
        "$(cd .. && pwd)" --selftest; then
    pass "the verifier rejects the tampered records"
else
    bad "the verifier rejects the tampered records"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nruntime secure-loader evidence gate FAIL\n'
    exit 1
fi
printf '\nruntime secure-loader evidence gate PASS\n'
