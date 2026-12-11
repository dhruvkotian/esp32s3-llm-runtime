#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 identity export and publisher authorisation gate.
#
# Runs the host verifier with ephemeral RSA-3072 test keys. The verifier proves
# the provisioning record signature, the D_ID derivation, the D_SIGN challenge
# response with replay refusal, and the release-chain generation equality. No
# production key and no board are used.
#
# Run from host/: ./check_m4_identity.sh

set -u

TOOL=../tools/m4_identity.py
LOG=build/m4_identity.log
mkdir -p build

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }
blocked() { printf 'BLOCKED  %s\n' "$1"; fail=1; }

if python3 "$TOOL" self-test >"$LOG" 2>&1; then
    pass "identity and authorisation self-test"
else
    if grep -q '^BLOCKED' "$LOG"; then
        blocked "identity and authorisation self-test"
    else
        bad "identity and authorisation self-test"
    fi
    cat "$LOG"
fi
tail -n 1 "$LOG" 2>/dev/null

# The verifier must not read a production key or reach a device.
if grep -nE 'esp_efuse|esptool|/dev/tty|serial\.|subprocess|prod.*\.pem' \
        "$TOOL"; then
    bad "no device or production-key access in the verifier"
else
    pass "no device or production-key access in the verifier"
fi

# The verifier must use the same PKCS#1 v1.5 SHA-256 scheme as rt_sec_verify.
if grep -q 'PKCS1v15' "$TOOL" && grep -q 'hashes.SHA256' "$TOOL"; then
    pass "the record signature uses PKCS#1 v1.5 SHA-256"
else
    bad "the record signature uses PKCS#1 v1.5 SHA-256"
fi

# The new sources and notes must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" check_m4_identity.sh \
        ../docs/M4-I3-PLAN.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 identity gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 identity gate PASS\n'
exit 0
