#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Streamed expert source and hot-set regression test (v0.4.0 Stage 4B).
#
# Builds synthetic version 3 sidecars with finite, expert-dependent weights and
# runs moe_cache_probe under ASan/UBSan. The probe checks:
#
#   1. resident and streamed logits are bit-identical for every expert, in both
#      access modes and for the learned top-1 and top-2 routes
#   2. LRU miss, hit and eviction counts over a forced-expert sequence
#   3. a pinned STATIC expert survives a sequence that evicts it under LRU
#   4. a reset invalidates the hot set
#   5. a rebind to a different sidecar does not reuse a stale block
#   6. a corrupt expert block fails the forward before the kernels read it
#   7. a capacity below one block, a streamed version 2 sidecar and a resident
#      source with a policy are refused
#   8. an 8-expert sidecar fills the whole clamped arena and its last expert
#      matches the resident logits
#
# Run from host/: ./check_moe_cache.sh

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

python3 make_test_model.py "$TMP/v3.m8" "$TMP/v3a.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 4 --moe-pattern 1 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/v3.m8" "$TMP/v3b.moe" --layers 3 \
    --pattern 3 --moe-version 3 --moe-experts 4 --moe-pattern 2 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/v2.m8" "$TMP/v2.moe" --layers 3 \
    --pattern 3 --moe-version 2 --moe-experts 4 >/dev/null || exit 1
python3 make_test_model.py "$TMP/v3.m8" "$TMP/eight.moe" --layers 3 \
    --pattern 5 --moe-version 3 --moe-experts 8 --moe-pattern 5 \
    >/dev/null || exit 1
python3 make_test_model.py "$TMP/v3.m8" "$TMP/v1up.moe" --layers 3 \
    --pattern 3 --moe-version 1 --moe-experts 4 --moe-pattern 1 \
    >/dev/null || exit 1

# The v3 upgrader must copy the payload byte for byte and only rewrite the
# header version, layer mask and per-expert CRC table.
python3 ../tools/moe_upgrade_v3.py "$TMP/v1up.moe" "$TMP/up.moe" >/dev/null \
    || { echo "FAIL moe_upgrade_v3 rejected a valid v1 sidecar"; exit 1; }
tail -c +4097 "$TMP/v1up.moe" > "$TMP/v1up.payload"
tail -c +4097 "$TMP/up.moe" > "$TMP/up.payload"
if ! cmp -s "$TMP/v1up.payload" "$TMP/up.payload"; then
    echo "FAIL moe_upgrade_v3 changed the payload"
    exit 1
fi
python3 ../tools/m8_manifest.py --model "$TMP/v3.m8" --moe "$TMP/up.moe" \
    --id v3 --name "v3" --license-weights CC0-1.0 --license-tokenizer CC0-1.0 \
    >/dev/null || { echo "FAIL manifest tool rejected the upgraded v3 sidecar"; exit 1; }
echo "PASS moe_upgrade_v3 copies the payload and produces a valid v3 sidecar"

# Flip one byte inside expert 0's w1q. The header stays valid, so only the
# per-expert CRC can detect the change.
python3 - "$TMP/v3a.moe" "$TMP/corrupt.moe" <<'PY' || exit 1
import struct
import sys
src, dst = sys.argv[1], sys.argv[2]
data = bytearray(open(src, "rb").read())
expert_off = struct.unpack_from("<I", data, 84)[0]
data[4096 + expert_off + 100] ^= 0xFF
open(dst, "wb").write(data)
PY

mkdir -p build

# The manifest tool must accept a version 3 sidecar and reject the corrupt
# block. This exercises the per-expert CRC path outside the C runtime.
python3 ../tools/m8_manifest.py --model "$TMP/v3.m8" --moe "$TMP/v3a.moe" \
    --id v3 --name "v3" --license-weights CC0-1.0 --license-tokenizer CC0-1.0 \
    >/dev/null || { echo "FAIL manifest tool rejected a valid v3 sidecar"; exit 1; }
if python3 ../tools/m8_manifest.py --model "$TMP/v3.m8" \
    --moe "$TMP/corrupt.moe" --id v3 --name "v3" \
    --license-weights CC0-1.0 --license-tokenizer CC0-1.0 >/dev/null 2>&1; then
    echo "FAIL manifest tool accepted a corrupt expert block"
    exit 1
fi
echo "PASS manifest tool accepts v3 and rejects a corrupt block"
# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -ffp-contract=off -Wall -Wextra \
    -DRT_HOST_BUILD=1 -DRT_SKIP_SANITY=1 \
    -I../src -I../src/core -I../src/platform \
    -o build/moe_cache_probe moe_cache_probe.c \
    ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/model_lib.c ../src/core/moe.c \
    ../src/core/kv_cache.c ../src/core/tokenizer.c ../src/rt_core.c \
    ../src/rt_manifest.c ../src/rt_envelope.c \
    dot_s8_host.c rt_platform_posix.c -lm -lpthread || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/moe_cache_probe "$TMP/v3.m8" \
    "$TMP/v3a.moe" "$TMP/v3b.moe" "$TMP/v2.moe" "$TMP/corrupt.moe" \
    "$TMP/eight.moe"
