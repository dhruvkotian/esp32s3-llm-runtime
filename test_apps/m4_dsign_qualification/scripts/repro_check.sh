#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Reproducibility check. Builds the same disarmed configuration into two fresh
# directories and compares the application, bootloader and partition table
# images byte for byte. Requires a sourced ESP-IDF environment and roughly ten
# minutes of build time.
#
# Usage: scripts/repro_check.sh

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
A="$APP_DIR/build-repro-a"
B="$APP_DIR/build-repro-b"
FAILS=0

echo "== reproducibility build =="
rm -rf "$A" "$B"
if ! idf.py -B "$A" build >"$A.log" 2>&1; then
    echo "FAIL  first build"
    tail -20 "$A.log"
    exit 1
fi
if ! idf.py -B "$B" build >"$B.log" 2>&1; then
    echo "FAIL  second build"
    tail -20 "$B.log"
    exit 1
fi

for image in \
    "m4_dsign_qualification.bin" \
    "bootloader/bootloader.bin" \
    "partition_table/partition-table.bin"; do
    A_HASH=$(sha256sum "$A/$image" | awk '{print $1}')
    B_HASH=$(sha256sum "$B/$image" | awk '{print $1}')
    if [ "$A_HASH" = "$B_HASH" ]; then
        printf 'PASS  %s %s\n' "$A_HASH" "$image"
    else
        printf 'FAIL  %s\n      %s %s\n      %s %s\n' "$image" \
            "$A_HASH" "$A" "$B_HASH" "$B"
        FAILS=$((FAILS + 1))
    fi
done

echo
if [ "$FAILS" -ne 0 ]; then
    echo "REPRODUCIBILITY: FAIL"
    exit 1
fi
echo "REPRODUCIBILITY: PASS"
