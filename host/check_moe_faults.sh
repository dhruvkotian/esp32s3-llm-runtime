#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Failure and lifecycle regression test (v0.4.0 Stage 4E).
#
# Builds synthetic version 3 sidecars and runs moe_fault_probe under ASan/UBSan
# with allocation fault injection. The probe covers:
#
#   A. storage faults
#      missing sidecar, bad magic, bad header CRC, missing expert block,
#      short read, per-expert CRC mismatch, invalid expert index
#   B. allocation
#      zero capacity, below one block, one block, a request above PSRAM,
#      eight slots, an injected allocation failure, policy resizes
#   C. lifecycle
#      all four policies, repeated rebind, model switch, failed load,
#      failed bind, cache clear, sidecar switch, free and re-init
#   D. inference correctness
#      a failed fetch does not advance the KV length or emit a token, a
#      partial block never becomes a hit, a retry after repair succeeds, and
#      the top-1 and top-2 golden sequences are unchanged
#
# Run from host/: ./check_moe_faults.sh

set -u

cd "$(dirname "$0")" || exit 1
CC=${CC:-cc}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

SAN=""
if printf 'int main(void){return 0;}\n' | \
   "$CC" -x c -fsanitize=address,undefined -o /dev/null - >/dev/null 2>&1; then
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
fi

# One model shape for every sidecar. The sidecar carries its own expert
# weights, so the backbone pattern only has to stay stable across fixtures.
python3 make_test_model.py "$TMP/model.m8" --layers 3 --pattern 3 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/model.m8" "$TMP/v3a.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 4 --moe-pattern 1 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/model.m8" "$TMP/v3b.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 4 --moe-pattern 2 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/model.m8" "$TMP/eight.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 8 --moe-pattern 5 \
    >/dev/null || exit 1
# Stages cleanly, then fails the shape check, so the live model and sidecar
# must survive untouched.
python3 make_test_model.py "$TMP/badshape.m8" --layers 33 --pattern 3 \
    >/dev/null || exit 1

mkdir -p build

# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 -DRT_TEST_FAULTS \
    -I../src -I../src/core -I../src/platform \
    -o build/moe_fault_probe moe_fault_probe.c rt_faults.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c \
    ../src/rt_manifest.c ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/moe_fault_probe "$TMP/model.m8" \
    "$TMP/badshape.m8" "$TMP/v3a.moe" "$TMP/v3b.moe" "$TMP/eight.moe" "$TMP"
