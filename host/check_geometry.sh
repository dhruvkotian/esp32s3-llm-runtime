#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# P2 attention geometry gate.
#
# Nine synthetic models: query heads are always eight, head size is 8, 16 or
# 32, and KV heads are 8, 2 or 1. Each cell is loaded and the int8 K/V cache is
# compared against the fp32 K/V cache on the same weights. The models are
# generated in the build directory so the gate needs no research weights.
set -eu

cd "$(dirname "$0")"
mkdir -p build/geometry

for hs in 8 16 32; do
    dim=$((8 * hs))
    for kvh in 8 2 1; do
        model="build/geometry/hs${hs}-kv${kvh}.m8"
        if [ ! -f "$model" ]; then
            python3 make_test_model.py "$model" \
                --dim "$dim" --hidden 64 --heads 8 --kv-heads "$kvh" \
                --layers 1 --seq 128 --ctx 128
        fi
        ./build/geometry_probe "$model" "$hs" "$kvh"
    done
done
