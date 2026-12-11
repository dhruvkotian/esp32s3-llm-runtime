#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 qualification D_SIGN device adapter gate.
#
# This gate does not build firmware, touch a board, read an eFuse or call the
# DS peripheral. It checks the source mapping and the committed compile
# record. The compile record is consistency evidence, not board validation and
# not independent attestation. HQ-3.10 remains the hardware gate.
#
# Run from host/: ./check_m4_dsign_device.sh

set -u

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

for file in \
    ../components/m4_dsign_qual/m4_dsign_device.c \
    ../components/m4_dsign_qual/include/m4_dsign_device.h \
    ../components/m4_dsign_qual/include/m4_dsign_partition.h \
    ../components/m4_dsign_qual/CMakeLists.txt \
    ../components/m4_dsign_qual/README.md \
    ../test_apps/m4_dsign_device/CMakeLists.txt \
    ../test_apps/m4_dsign_device/main/main.c \
    ../tools/m4_dsign_device_check.py \
    ../tools/m4_dsign_device_build.py \
    ../logs/m4/gate3-readiness/dsign-device/build-check.json; do
    if [ -f "$file" ]; then
        pass "present: $file"
    else
        bad "present: $file"
    fi
done

if python3 ../tools/m4_dsign_device_check.py verify; then
    pass "the adapter structure and the compile record are consistent"
else
    bad "the adapter structure and the compile record are consistent"
fi

if python3 ../tools/m4_dsign_device_check.py selftest; then
    pass "the adapter checker rejects tampered mappings"
else
    bad "the adapter checker rejects tampered mappings"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' \
        ../components/m4_dsign_qual/m4_dsign_device.c \
        ../components/m4_dsign_qual/include/m4_dsign_device.h \
        ../components/m4_dsign_qual/include/m4_dsign_partition.h \
        ../components/m4_dsign_qual/README.md \
        ../test_apps/m4_dsign_device/CMakeLists.txt \
        ../test_apps/m4_dsign_device/main/main.c \
        ../tools/m4_dsign_device_check.py \
        ../tools/m4_dsign_device_build.py \
        ../logs/m4/gate3-readiness/dsign-device/build-check.json; then
    bad "the adapter package is ASCII only"
else
    pass "the adapter package is ASCII only"
fi

if grep -q 'M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE 0' \
        ../components/m4_dsign_qual/include/m4_dsign_device.h; then
    pass "the committed header leaves irreversible operations disabled"
else
    bad "the committed header leaves irreversible operations disabled"
fi

if grep -q '#include "bootloader_random.h"' \
        ../components/m4_dsign_qual/m4_dsign_device.c &&
    grep -q 'bootloader_random_enable();' \
        ../components/m4_dsign_qual/m4_dsign_device.c &&
    grep -q 'bootloader_random_disable();' \
        ../components/m4_dsign_qual/m4_dsign_device.c; then
    pass "the adapter brackets the run with an explicit entropy window"
else
    bad "the adapter does not bracket the run with an explicit entropy window"
fi

if grep -q 'bootloader_support' \
        ../components/m4_dsign_qual/CMakeLists.txt; then
    pass "the adapter component requires bootloader_support"
else
    bad "the adapter component does not require bootloader_support"
fi

if grep -q 'not board validation' \
        ../logs/m4/gate3-readiness/dsign-device/build-check.json; then
    pass "the compile record limits its claim"
else
    bad "the compile record limits its claim"
fi

if [ "$fail" -eq 0 ]; then
    echo
    echo "M4-I3 D_SIGN device adapter gate PASS (host only, no board, no burn)"
    exit 0
fi

echo
echo "M4-I3 D_SIGN device adapter gate FAIL"
exit 1
