#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Host gate for M3: selective authenticated MoE expert execution.
#
# Builds a revision 2 package over a synthetic .m8 + MOE1 pair with the
# deterministic test-only crypto backend, then checks:
#   - the secure selective path matches the resident dense MoE path bit for bit
#     at top-1 and top-2;
#   - an unselected expert's payload range is never read during inference;
#   - expert plaintext residency stays bounded and is measured;
#   - selected-expert tampering, expert-ID substitution, directory modification,
#     truncation and invalid routing fail closed;
#   - the q8/scale tile-boundary join is exercised on a wide fixture.
#
# The fixtures are synthetic. This proves the authenticated directory, the
# selection logic, tile execution, the straddle fix and negative-test coverage.
# It does not prove real MoE quality or real checkpoint compatibility, and the
# host timing is not an ESP32-S3 measurement. No board and no mbedTLS.

set -euo pipefail
cd "$(dirname "$0")/.."

BUILD="${M3_BUILD:-build/m3}"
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
        src/secure/rt_sec_moe.c src/secure/rt_sec_dma.c \
        src/secure/rt_sec_profile.c"
HOST="host/m3_probe.c host/dot_s8_host.c host/rt_platform_posix.c"

# shellcheck disable=SC2086
"$CC" $CFLAGS $CPPFLAGS -o "$BUILD/m3_probe" \
    $HOST $CORE $SECURE -lm -lpthread

# small fixture: no q8/scale straddle, the common case
python3 host/make_test_model.py "$BUILD/small.m8" "$BUILD/small.moe" \
    --dim 48 --hidden 128 --layers 4 --heads 4 --kv-heads 2 \
    --seq 256 --ctx 256 --pattern 1 \
    --moe-version 3 --moe-experts 2 --moe-pattern 1 >/dev/null
for tile in 4096 8192 16384 32768; do
    python3 host/make_secure_fixture.py "$BUILD/small.m8" \
        "$BUILD/small_pkg_$tile" --moe "$BUILD/small.moe" \
        --tile-size "$tile" >/dev/null
    "$BUILD/m3_probe" "$BUILD/small.m8" "$BUILD/small.moe" \
        "$BUILD/small_pkg_$tile"
done

# wide fixture: hidden=520 makes w1/w3 taller than one 8 KiB scale tile, so the
# q8/scale join path runs. The probe asserts that it did.
python3 host/make_test_model.py "$BUILD/wide.m8" "$BUILD/wide.moe" \
    --dim 48 --hidden 520 --layers 4 --heads 4 --kv-heads 2 \
    --seq 256 --ctx 256 --pattern 1 \
    --moe-version 3 --moe-experts 2 --moe-pattern 1 >/dev/null
for tile in 4096 8192 16384 32768; do
    python3 host/make_secure_fixture.py "$BUILD/wide.m8" \
        "$BUILD/wide_pkg_$tile" --moe "$BUILD/wide.moe" \
        --tile-size "$tile" >/dev/null
    "$BUILD/m3_probe" "$BUILD/wide.m8" "$BUILD/wide.moe" \
        "$BUILD/wide_pkg_$tile"
done

# Ablation and profiler plumbing. The device app in examples/moe_ablation is
# the performance harness. This host run only checks that the five modes open,
# that the full mode reproduces the dense tokens, and that every profiler
# summary is readable. The toy crypto backend makes no timing claim.
# shellcheck disable=SC2086
"$CC" $CFLAGS $CPPFLAGS -DRT_SEC_PROFILE=1 -o "$BUILD/ablation_probe" \
    host/ablation_probe.c host/dot_s8_host.c host/rt_platform_posix.c \
    $CORE $SECURE -lm -lpthread
"$BUILD/ablation_probe" "$BUILD/small.m8" "$BUILD/small.moe" \
    "$BUILD/small_pkg_8192"
