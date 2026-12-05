#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Shape-envelope regression test.
#
# Builds three containers with make_test_model.py: a supported fixture, a
# structurally valid one with 33 layers, and (when the committed model is
# present) uses synthetic48-q8 as the live model. The point is that the
# envelope is enforced before the live model is touched, so a refusal cannot
# degrade the model that is already running.
#
# Run from host/: ./check_envelope.sh

set -u

CC=${CC:-cc}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

SAN=""
if printf 'int main(void){return 0;}\n' | \
   "$CC" -x c -fsanitize=address,undefined -o /dev/null - >/dev/null 2>&1; then
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
fi

python3 make_test_model.py "$TMP/valid.m8" >/dev/null || exit 1
python3 make_test_model.py "$TMP/deep.m8" --layers 33 >/dev/null || exit 1

# envelope_probe() checks that inspect() accepts the deep container and still
# reports it unsupported, which proves the parser accepted it and the envelope
# is what refuses it.

mkdir -p build
# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 \
    -I../src -I../src/core -I../src/platform \
    -o build/envelope_probe envelope_probe.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c ../src/rt_manifest.c \
    ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

if [ -f ../models/synthetic48-q8.m8 ]; then
    ASAN_OPTIONS=detect_leaks=0 ./build/envelope_probe "$TMP/valid.m8" \
        "$TMP/deep.m8" ../models/synthetic48-q8.m8
else
    echo "note: models/synthetic48-q8.m8 absent; using the synthetic fixture"
    ASAN_OPTIONS=detect_leaks=0 ./build/envelope_probe "$TMP/valid.m8" \
        "$TMP/deep.m8"
fi
