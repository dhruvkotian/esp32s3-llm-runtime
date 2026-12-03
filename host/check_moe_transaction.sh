#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Transactional MoE binding gate.
#
# Two valid version 3 sidecars with different expert weights, one truncated
# sidecar, and a one-shot allocation fault injector. The probe proves that a
# refused or failed replacement leaves the previous sidecar generating its
# original tokens.
set -eu

cd "$(dirname "$0")"
out=build/moe-transaction
mkdir -p "$out"

model="$out/model.m8"
a="$out/a.bin"
b="$out/b.bin"
bad="$out/bad.bin"
if [ ! -f "$model" ] || [ ! -f "$a" ] || [ ! -f "$b" ]; then
    python3 make_test_model.py "$model" "$a" \
        --dim 64 --hidden 64 --heads 8 --kv-heads 2 --layers 2 \
        --seq 64 --ctx 64 --pattern 7 --moe-version 3 \
        --moe-pattern 1
    python3 make_test_model.py "$model" "$b" \
        --dim 64 --hidden 64 --heads 8 --kv-heads 2 --layers 2 \
        --seq 64 --ctx 64 --pattern 7 --moe-version 3 \
        --moe-pattern 2
fi
if [ ! -f "$bad" ]; then
    # Keep the header valid-looking but cut the payload, so staging fails on
    # the declared length rather than on a missing file.
    size=$(wc -c < "$a")
    head -c $((size / 2)) "$a" > "$bad"
fi

./build/moe_transaction_probe "$model" "$a" "$b" "$bad"
