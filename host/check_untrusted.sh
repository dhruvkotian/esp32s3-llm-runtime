#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Deterministic malformed-input regression, built with ASan and UBSan when the
# compiler supports them. The fuzz targets in ../fuzz explore; this suite pins
# the cases that must stay fixed and runs on every push.
#
# Run from host/: ./check_untrusted.sh

set -u

CC=${CC:-clang}
if ! command -v "$CC" >/dev/null 2>&1; then
    CC=cc
fi

SAN=""
if printf 'int main(void){return 0;}\n' | \
   "$CC" -x c -fsanitize=address,undefined -o /dev/null - >/dev/null 2>&1; then
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
    echo "sanitizers: address,undefined ($CC)"
else
    echo "sanitizers: unavailable ($CC); running the same cases unsanitized"
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT INT TERM

python3 make_test_model.py "$TMP/model.m8" >/dev/null || exit 1

mkdir -p build
# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 \
    -I../src -I../src/core -I../src/platform \
    -o build/untrusted_probe untrusted_probe.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c ../src/rt_manifest.c \
    ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/untrusted_probe "$TMP/model.m8"

# The second model has head_size 12. The int8 K cache only addresses 8-wide
# heads, so this exercises the fp32 K/V fallback and would trip ASan if the
# guard were removed (quant_query wrote four bytes past qpad). Thirty-two
# tokens also cross HOT_POS, which is where the fallback is first read.
if [ -f ../models/synthetic48-q8.m8 ]; then
    # shellcheck disable=SC2086
    "$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
        -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 \
        -I../src -I../src/core -I../src/platform \
        -o build/manifest_probe_asan manifest_probe.c \
        ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
        ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c ../src/rt_manifest.c \
    ../src/rt_envelope.c \
        dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1
    out=$(ASAN_OPTIONS=detect_leaks=0 ./build/manifest_probe_asan gen \
        ../models synthetic48-q8 "Ben has a blue flower." 32) || exit 1
    printf '%s\n' "$out" | grep -q \
        "ids=410,459,423,423,412,300,419,261" || {
        echo "second model ids changed under ASan" >&2
        printf '%s\n' "$out" >&2
        exit 1
    }
    echo "second model head_size fallback: clean under ASan"
fi
