#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# P4.2 fault-injection group.
#
# Malformed model and sidecar input, transactional replacement, allocation
# failure at several stages, and the ASan/UBSan untrusted-input suite. These
# are the host cases behind P4.2-B and P4.2-C that cannot be injected through
# the target build without a dedicated allocator hook.

set -u

cd "$(dirname "$0")/../.." || exit 1
ORIG=$(pwd)
LOG=$(mktemp -d) || exit 1
trap 'rm -rf "$LOG"' EXIT INT TERM

fail=0
run() {
    name=$1
    shift
    if "$@" >"$LOG/$name.txt" 2>&1; then
        echo "FAULT $name PASS"
    else
        echo "FAULT $name FAIL"
        tail -20 "$LOG/$name.txt" | sed 's/^/  /'
        fail=1
    fi
}

cd "$ORIG/host" || exit 1

run untrusted make check-untrusted
run envelope make check-envelope
run moe make check-moe
run moe_cache make check-moe-cache
run moe_faults make check-moe-faults
run moe_transaction make check-moe-transaction

echo "FAULT_GROUP status=$([ "$fail" -eq 0 ] && echo PASS || echo FAIL)"
exit "$fail"
