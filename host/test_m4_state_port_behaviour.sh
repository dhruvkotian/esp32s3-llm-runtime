#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning-state NVS port behavioural probe.
#
# Host only. Compiles the real port against fake ESP-IDF headers and exercises
# the behaviours a compile check cannot: HMAC domain separation, MAC mismatch,
# invalid and truncated slots, failed commits, two independent ports, namespace
# isolation, caller callback failures and power-loss points.
#
# This is a host model. It does not prove the HMAC peripheral, NVS durability or
# the silicon TRNG; those are H1 and H2 in docs/M4-I3-HARDWARE-QUALIFICATION.md.
#
# Run from host/: ./test_m4_state_port_behaviour.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
HOST="$REPO/host"
CC=${CC:-cc}
OUT="$HOST/build/m4_state_port_probe"
LOG="$HOST/build/m4_state_port_probe.log"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

mkdir -p "$HOST/build"

if "$CC" -std=c11 -Wall -Wextra -Werror -DESP_PLATFORM \
    -I"$HOST/port_fakes/include" \
    -I"$REPO/components/m4_state_port/include" \
    -I"$REPO/components/m4_provisioning/include" \
    -I"$REPO/components/m4_generation/include" \
    -I"$HOST/port_fakes" \
    "$HOST/m4_state_port_probe.c" \
    "$REPO/components/m4_state_port/m4_state_port.c" \
    "$REPO/components/m4_provisioning/m4_provisioning_state.c" \
    "$REPO/components/m4_generation/m4_generation.c" \
    "$HOST/port_fakes/fake_idf.c" \
    "$HOST/port_fakes/sha256.c" \
    -o "$OUT"; then
    pass "the port probe builds with -Werror"
else
    bad "the port probe builds with -Werror"
    exit 1
fi

if "$OUT" >"$LOG" 2>&1; then
    pass "the port probe exits clean"
else
    bad "the port probe exits clean"
    sed -n '1,200p' "$LOG"
    exit 1
fi

if grep -q '^FAIL ' "$LOG"; then
    bad "the port probe reports no failure lines"
    grep '^FAIL ' "$LOG"
else
    pass "the port probe reports no failure lines"
fi

count=$(grep -c '^PASS ' "$LOG")
if [ "$count" -ge 50 ]; then
    pass "the port probe ran at least 50 checks ($count)"
else
    bad "the port probe ran at least 50 checks (got $count)"
fi

if grep -q '^50 passed, 0 failed$' "$LOG"; then
    pass "the port probe summary is 50 passed, 0 failed"
else
    bad "the port probe summary is 50 passed, 0 failed"
fi

# Independent HMAC KAT: Python computes the same tag from the documented root,
# domain and 96-byte field encoding. A mismatch means the port's domain bytes,
# field width or HMAC composition drifted.
DOMAIN=$(sed -n 's/^KAT-DOMAIN //p' "$LOG")
TAG=$(sed -n 's/^KAT-TAG //p' "$LOG")
if [ -n "$DOMAIN" ] && [ -n "$TAG" ] && python3 - "$DOMAIN" "$TAG" <<'PY'
import hashlib
import hmac
import struct
import sys

domain = bytes.fromhex(sys.argv[1])
tag = sys.argv[2]
root = bytes(0x40 + i for i in range(32))
kstate = hmac.new(root, domain, hashlib.sha256).digest()
fields = (b"M4ST" + struct.pack("<HHHHIIIQ", 1, 1, 1, 0, 0, 0, 0, 7) +
          bytes([0x11]) * 32 + bytes(32))
want = hmac.new(kstate, fields[:96], hashlib.sha256).hexdigest()
sys.exit(0 if want == tag else 1)
PY
then
    pass "the HMAC tag matches an independent Python KAT"
else
    bad "the HMAC tag matches an independent Python KAT"
fi

if [ "$DOMAIN" = "6d342f70726f766973696f6e696e672d73746174652f7631" ]; then
    pass "the domain bytes are exactly m4/provisioning-state/v1"
else
    bad "the domain bytes are exactly m4/provisioning-state/v1"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$HOST/m4_state_port_probe.c" \
        "$HOST/port_fakes/fake_idf.c" "$HOST/port_fakes/sha256.c" \
        "$HOST/port_fakes/port_fakes.h" >/dev/null; then
    bad "the probe sources are ASCII only"
else
    pass "the probe sources are ASCII only"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 state port behaviour PASS (host model, not hardware)\n'
else
    printf '\nM4-I3 state port behaviour FAIL\n'
fi
exit "$fail"
