#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# MoE generalisation regression test (v0.3.0, expert cap 8 in v0.4.0).
#
# Builds five synthetic fixtures with make_test_model.py and runs moe_probe
# under ASan/UBSan against each:
#
#   1. version 2, 4 experts, 3 layers, every layer enabled enabled
#   2. version 2, 4 experts, 3 layers, layer_mask 0 (dense control)
#   3. version 1, 2 experts, 3 layers (every layer, no mask field)
#   4. version 2, 2 experts, 32 layers (the envelope's layer maximum)
#   5. version 2, 8 experts, 3 layers (the envelope's expert maximum)
#
# The sidecar weights are zero, so the router is a pure tie and the expected
# selection order is the expert id ascending. That makes the deterministic
# tie-breaking and the gate math observable without a trained model. The probe
# also pins the silu/exp interpolation edges, where the table read used to run
# one entry past the end.
#
# Run from host/: ./check_moe.sh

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

python3 make_test_model.py "$TMP/v2.m8" "$TMP/v2.moe" --layers 3 \
    --moe-version 2 --moe-experts 4 >/dev/null || exit 1
python3 make_test_model.py "$TMP/v2.m8" "$TMP/dense.moe" --layers 3 \
    --moe-version 2 --moe-experts 4 --moe-layer-mask 0 >/dev/null || exit 1
python3 make_test_model.py "$TMP/v1.m8" "$TMP/v1.moe" --layers 3 \
    --moe-version 1 --moe-experts 2 >/dev/null || exit 1
python3 make_test_model.py "$TMP/deep.m8" "$TMP/deep.moe" --layers 32 \
    --moe-version 2 --moe-experts 2 >/dev/null || exit 1
python3 make_test_model.py "$TMP/eight.m8" "$TMP/eight.moe" --layers 3 \
    --moe-version 2 --moe-experts 8 >/dev/null || exit 1

mkdir -p build
# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 -DRT_TEST_FAULTS \
    -I../src -I../src/core -I../src/platform \
    -o build/moe_probe moe_probe.c rt_faults.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c ../src/rt_manifest.c \
    ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

rc=0
ASAN_OPTIONS=detect_leaks=0 ./build/moe_probe "$TMP/v2.m8" "$TMP/v2.moe" 4 3 \
    0x7 || rc=1
ASAN_OPTIONS=detect_leaks=0 ./build/moe_probe "$TMP/v2.m8" "$TMP/dense.moe" 4 3 \
    0x0 || rc=1
ASAN_OPTIONS=detect_leaks=0 ./build/moe_probe "$TMP/v1.m8" "$TMP/v1.moe" 2 3 \
    0x7 || rc=1
ASAN_OPTIONS=detect_leaks=0 ./build/moe_probe "$TMP/deep.m8" "$TMP/deep.moe" 2 32 \
    0xffffffff || rc=1
ASAN_OPTIONS=detect_leaks=0 ./build/moe_probe "$TMP/eight.m8" "$TMP/eight.moe" 8 3 \
    0x7 || rc=1
exit $rc
