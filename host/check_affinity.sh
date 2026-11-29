#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Worker-affinity policy regression.
#
# The attention worker's core is configurable (auto | same | 0 | 1). On the
# host there is one core, so this cannot measure placement; it proves the
# policy is applied and that it does not change the generated ids. Placement
# and throughput are checked on the board.
#
# Run from host/ after `make`:  ./check_affinity.sh

set -u

PROBE=./build/host_probe
MODEL=${MODEL:-models/default.m8}
MOE=${MOE:-models/moe.bin}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ ! -x "$PROBE" ]; then
    echo "build $PROBE first (make)" >&2
    exit 1
fi

fail=0
ref=""

for w in auto 0 1 same; do
    RT_WORKER_CORE=$w "$PROBE" "$MODEL" "$MOE" >"$TMP/$w.log" 2>&1
    rc=$?
    ids=$(grep -E '^t[12]A generated=24 ids=' "$TMP/$w.log")
    if [ "$rc" -ne 0 ]; then
        printf 'FAIL  %-4s probe exited %d\n' "$w" "$rc"
        fail=1
        continue
    fi
    if [ -z "$ids" ]; then
        printf 'FAIL  %-4s no ids in output\n' "$w"
        fail=1
        continue
    fi
    if ! grep -q "^worker_core=" "$TMP/$w.log"; then
        printf 'FAIL  %-4s policy not applied\n' "$w"
        fail=1
        continue
    fi
    if [ -z "$ref" ]; then
        ref=$ids
        printf 'PASS  %-4s ids captured\n' "$w"
    elif [ "$ids" = "$ref" ]; then
        printf 'PASS  %-4s ids match auto\n' "$w"
    else
        printf 'FAIL  %-4s ids differ from auto\n' "$w"
        fail=1
    fi
done

if [ "$fail" -eq 0 ]; then
    printf '\nall affinity checks passed (host: determinism only)\n'
else
    printf '\naffinity checks FAILED\n'
fi
exit "$fail"
