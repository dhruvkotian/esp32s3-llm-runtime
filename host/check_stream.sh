#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Host gate for M2: bounded internal-memory tile execution.
#
# Builds a revision 2 package over the committed synthetic model with the
# deterministic test-only crypto backend, then checks the tile matmul seam,
# the DMA/in-place CTR probe, streamed-vs-dense greedy agreement, tamper
# rejection and the exposure counters. No board and no mbedTLS.

set -euo pipefail
cd "$(dirname "$0")/.."

BUILD="${STREAM_BUILD:-build/stream}"
mkdir -p "$BUILD"

CC="${CC:-cc}"
CFLAGS="-std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Werror \
        -I src -I src/core -I src/platform -I host"
CPPFLAGS="-DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1"
CORE="src/core/llm.c src/core/model_lib.c src/core/moe.c \
      src/core/kv_cache.c src/core/tokenizer.c src/core/rt_tile_matmul.c \
      src/rt_core.c src/rt_manifest.c src/rt_envelope.c"
SECURE="src/secure/rt_sec_format.c src/secure/rt_sec_payload.c \
        src/secure/rt_sec_verify.c src/secure/rt_sec_load.c \
        src/secure/rt_sec_stream.c src/secure/rt_sec_model.c \
        src/secure/rt_sec_dma.c src/secure/rt_sec_profile.c"
HOST="host/stream_probe.c host/dot_s8_host.c host/rt_platform_posix.c"

# shellcheck disable=SC2086
"$CC" $CFLAGS $CPPFLAGS -o "$BUILD/stream_probe" \
    $HOST $CORE $SECURE -lm -lpthread

python3 host/make_secure_fixture.py models/synthetic48-q8.m8 "$BUILD/pkg"
"$BUILD/stream_probe" models/synthetic48-q8.m8 "$BUILD/pkg"

# Sweep the four tile sizes M2 reports. 4 KiB is the smallest size that still
# splits the tokenizer into multiple raw entries, so this covers both the
# single-entry and split-entry reconstruction paths.
for tile in 4096 8192 16384 32768; do
    python3 host/make_secure_fixture.py models/synthetic48-q8.m8 \
        "$BUILD/pkg_$tile" --tile-size "$tile"
    "$BUILD/stream_probe" models/synthetic48-q8.m8 "$BUILD/pkg_$tile"
done

# Wide fixture: hidden=520 makes w1/w3 taller than one 8 KiB scale tile, so a
# q8 tile crosses a scale-tile boundary. The probe asserts the join path ran.
python3 host/make_test_model.py "$BUILD/wide.m8" \
    --dim 48 --hidden 520 --layers 4 --heads 4 --kv-heads 2 \
    --seq 256 --ctx 256 --pattern 1 >/dev/null
for tile in 4096 8192; do
    python3 host/make_secure_fixture.py "$BUILD/wide.m8" \
        "$BUILD/wide_pkg_$tile" --tile-size "$tile" >/dev/null
    "$BUILD/stream_probe" "$BUILD/wide.m8" "$BUILD/wide_pkg_$tile"
done
