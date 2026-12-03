#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# P2 attention geometry gate.
#
# Nine deterministic models: eight query heads, head size 8, 16 or 32, and 8,
# 2 or 1 KV heads. Each model is built by make_geometry_model.py, loaded by the
# runtime, checked for geometry, rotary indexing, projection shapes, attention
# selection and the int8/fp32 K/V layouts, then its logits are compared with
# the independent fp32 numpy reference from tools/ref_check.py.
#
# The models are generated in the build directory so the gate needs no
# research weights and no network.
set -eu

cd "$(dirname "$0")"
mkdir -p build/geometry

# 67 positions: after the 16-position hot window this covers every four-at-a-
# time tail (positions 64, 65 and 66 are tails 0, 1 and 2; the sequence also
# exercises every earlier tail). Token 7 is the fixture key and appears once.
IDS=$(python3 - <<'PY'
fill = [1 + (i * 13 + 17) % 256 for i in range(66)]
fill = [8 if v == 7 else v for v in fill]
print(",".join(str(v) for v in [7] + fill))
PY
)
ARGS=$(printf '%s' "$IDS" | tr ',' ' ')
TARGET=258

for hs in 8 16 32; do
    for kvh in 8 2 1; do
        model="build/geometry/hs${hs}-kv${kvh}.m8"
        dump="build/geometry/hs${hs}-kv${kvh}.logits"
        python3 make_geometry_model.py "$model" \
            --head-size "$hs" --kv-heads "$kvh" --target "$TARGET" >/dev/null
        ./build/geometry_probe "$model" "$hs" "$kvh" "$TARGET" "$dump" $ARGS
        python3 ../tools/geometry_check.py --model "$model" --dump "$dump" \
            --prompt "$IDS" --target "$TARGET"
    done
done
