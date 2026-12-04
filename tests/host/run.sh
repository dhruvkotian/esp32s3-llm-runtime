#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# P4.2 host regression group.
#
# Runs the deterministic host gates that cover model inspection, generation,
# atomic switch, KV, geometry, worker protocol, tokenizer, serving, the memory
# planner and the committed performance pipeline. Each gate prints one
# machine-readable line. A missing board or model is not a pass.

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
        echo "HOST $name PASS"
    else
        echo "HOST $name FAIL"
        tail -20 "$LOG/$name.txt" | sed 's/^/  /'
        fail=1
    fi
}

cd "$ORIG/host" || exit 1

run backend make check-backend
run manifest make check-manifest
run version make check-version
run planner make check-plan
run kv make check-kv
run geometry make check-geometry
run dualcore make check-dualcore
run task make check-task
run tokenizer make check-tokenizer
run serving make check-serving
run storage make check-storage
run model_tool make check-model-tool
run bench_reports make check-bench-reports
run perf_suite make check-perf-suite
run compat_table make check-compat-table

echo "HOST_GROUP status=$([ "$fail" -eq 0 ] && echo PASS || echo FAIL)"
exit "$fail"
