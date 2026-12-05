#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Storage backend regression test (v0.4.0 Stage 5).
#
# The probe reads one sidecar image three ways: resident from a file, streamed
# with partition reads, and streamed from a read-only mapping. It checks:
#
#   1. every expert matches the resident logits in both access modes
#   2. a 16-byte aligned partition image works in both modes; mode B reads the
#      PSRAM hot set, not the mapping
#   3. a mapping with 8-byte skew still works in both modes, because the loader
#      stages each block into the aligned PSRAM hot set
#   4. mapping to reads to resident and back does not reuse a block
#   5. a missing partition, a resident partition source and an invalid policy
#      are refused without leaving the engine unusable
#
# Run from host/: ./check_storage.sh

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

python3 make_test_model.py "$TMP/storage.m8" "$TMP/storage.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 4 --moe-pattern 1 \
    >/dev/null || exit 1

mkdir -p build

# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 \
    -I../src -I../src/core -I../src/platform \
    -o build/storage_probe storage_probe.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c \
    ../src/rt_manifest.c ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/storage_probe "$TMP/storage.m8" \
    "$TMP/storage.moe"
