#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Host gate for the confidential loader.
#
# Builds a revision 2 package with the deterministic test-only crypto scheme,
# then drives the real parser, AAD builder, root checks and reconstruction
# code. No board, no mbedTLS, no private key and no network are required.

set -euo pipefail
cd "$(dirname "$0")/.."

BUILD="${SECURE_BUILD:-build/secure}"
mkdir -p "$BUILD"

CC="${CC:-cc}"
CFLAGS="-std=c11 -O2 -Wall -Wextra -Werror -I src"

"$CC" $CFLAGS -o "$BUILD/secure_probe" \
    host/secure_probe.c \
    src/secure/rt_sec_format.c \
    src/secure/rt_sec_payload.c \
    src/secure/rt_sec_verify.c \
    src/secure/rt_sec_load.c

# A matching .m8 and MOE1 pair, so the package contains expert entries and
# the entry-substitution test has something to re-label.
python3 host/make_test_model.py "$BUILD/model.m8" "$BUILD/model.moe" \
    --dim 48 --hidden 128 --layers 4 \
    --moe-version 3 --moe-experts 2 --moe-pattern 1 --pattern 1
python3 host/make_secure_fixture.py "$BUILD/model.m8" "$BUILD/pkg_pair" \
    --moe "$BUILD/model.moe"
"$BUILD/secure_probe" "$BUILD/pkg_pair" "$BUILD/model.m8"

# The committed real .m8 fixture on its own. This is the artifact the device
# acceptance test reconstructs.
python3 host/make_secure_fixture.py models/synthetic48-q8.m8 \
    "$BUILD/pkg_committed"
"$BUILD/secure_probe" "$BUILD/pkg_committed" models/synthetic48-q8.m8
