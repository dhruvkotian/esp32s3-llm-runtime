#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H3-B Secure Boot v2 matrix preparation gate.
#
# Host only. Runs the transformation self-test for the four-image acceptance
# matrix and proves the tool has no key-generation, enrolment, burn or flash
# path. It does not sign, enrol or burn anything, and it makes no signature
# enforcement claim: that result needs a separate Secure Boot v2 target.
#
# Run from host/: ./check_m4_h3b_matrix.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
TOOL="$REPO/tools/m4_h3b_matrix.py"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$TOOL" selftest; then
    pass "the four-variant transformation self-test passes"
else
    bad "the four-variant transformation self-test"
fi

# No key generation, enrolment, eFuse burn or flash write in the tool. Keys
# are supplied by the operator and destroyed after the run.
if grep -nE 'generate_signing_key|espefuse|burn_key|esp_efuse|write_flash|esp_partition_|nvs_set|nvs_commit' \
        "$TOOL"; then
    bad "the matrix tool has no key-generation, burn or flash path"
else
    pass "the matrix tool has no key-generation, burn or flash path"
fi

if grep -Fq '"sign_data"' "$TOOL" && grep -Fq '"digest_rsa_public_key"' "$TOOL"; then
    pass "signing and the public-key digest go through espsecure.py"
else
    bad "signing and the public-key digest go through espsecure.py"
fi

for variant in control modified wrong-key invalid-block; do
    if grep -Fq "\"$variant\"" "$TOOL"; then
        pass "the matrix names the $variant variant"
    else
        bad "the matrix names the $variant variant"
    fi
done

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" check_m4_h3b_matrix.sh; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 H3-B matrix preparation gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 H3-B matrix preparation gate PASS (no signing, no burn, no board)\n'
exit 0
