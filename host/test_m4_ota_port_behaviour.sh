#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 read-only OTA observation port behavioural probe.
#
# Host only. Compiles the real port against fake ESP-IDF headers and exercises
# both erased otadata sectors, invalid CRCs, corrupt descriptors, missing
# partitions, every OTA state, sequence ordering and rollback cases.
#
# This is a host model. It does not prove a real otadata pair, Secure Boot
# signature enforcement or bootloader selection; those are H3 in
# docs/M4-I3-HARDWARE-QUALIFICATION.md.
#
# Run from host/: ./test_m4_ota_port_behaviour.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
HOST="$REPO/host"
CC=${CC:-cc}
OUT="$HOST/build/m4_ota_port_probe"
LOG="$HOST/build/m4_ota_port_probe.log"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

mkdir -p "$HOST/build"

if "$CC" -std=c11 -Wall -Wextra -Werror -DESP_PLATFORM \
    -I"$HOST/port_fakes/include" \
    -I"$REPO/components/m4_ota_port/include" \
    -I"$REPO/components/m4_provisioning/include" \
    -I"$REPO/components/m4_generation/include" \
    -I"$HOST/port_fakes" \
    "$HOST/m4_ota_port_probe.c" \
    "$REPO/components/m4_ota_port/m4_ota_port.c" \
    "$REPO/components/m4_provisioning/m4_ota_model.c" \
    "$HOST/port_fakes/fake_idf.c" \
    "$HOST/port_fakes/sha256.c" \
    -o "$OUT"; then
    pass "the OTA port probe builds with -Werror"
else
    bad "the OTA port probe builds with -Werror"
    exit 1
fi

if "$OUT" >"$LOG" 2>&1; then
    pass "the OTA port probe exits clean"
else
    bad "the OTA port probe exits clean"
    sed -n '1,200p' "$LOG"
    exit 1
fi

if grep -q '^FAIL ' "$LOG"; then
    bad "the OTA port probe reports no failure lines"
    grep '^FAIL ' "$LOG"
else
    pass "the OTA port probe reports no failure lines"
fi

count=$(grep -c '^PASS ' "$LOG")
if [ "$count" -ge 68 ]; then
    pass "the OTA port probe ran at least 68 checks ($count)"
else
    bad "the OTA port probe ran at least 68 checks (got $count)"
fi

if grep -qE '^[0-9]+ passed, 0 failed$' "$LOG"; then
    pass "the OTA port probe summary reports no failures"
else
    bad "the OTA port probe summary reports no failures"
fi

# The probe must prove the specific failure modes, not just a total.
for name in \
    "erased: an erased entry has no valid CRC" \
    "order: the bad-CRC entry never wins" \
    "states: an unconfirmed pending entry aborts on the next boot" \
    "desc: a corrupt descriptor yields no secure_version" \
    "desc: a failed image verification is reported, not ignored" \
    "verify: verification uses the silent mode, not a printing mode" \
    "rollback: the model boots the only anti-rollback-qualified slot" \
    "layout: entry 1 is not at offset 32" \
    "layout: entry 1 is in the second 4 KiB sector" \
    "layout: entry 0 is still unset" \
    "layout: the bank reads the second sector" \
    "layout: an unset first entry stays unset" \
    "layout: the second entry is read with its CRC" \
    "crc: the ROM function matches the pinned vectors" \
    "crc: the pinned ROM CRC entry verifies" \
    "crc: the zlib CRC entry is rejected" \
    "errors: a null bank is refused, not treated as success"; do
    if grep -Fq "PASS  $name" "$LOG"; then
        pass "covered: $name"
    else
        bad "covered: $name"
    fi
done

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$HOST/m4_ota_port_probe.c" \
        "$HOST/port_fakes/fake_idf.c" >/dev/null; then
    bad "the probe sources are ASCII only"
else
    pass "the probe sources are ASCII only"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 OTA port behaviour PASS (host model, not hardware)\n'
else
    printf '\nM4-I3 OTA port behaviour FAIL\n'
fi
exit "$fail"
