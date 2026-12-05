#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Backend-selection regression test.
#
# The Xtensa guard once read `#if defined(__riscv)`. The S3 is Xtensa, so the
# portable loop compiled and throughput halved with no error and identical
# ids. These cases make a silent fallback impossible:
#
#   1. host build           -> DOT_S8_BACKEND=HOST_PORTABLE
#   2. no backend defined   -> build fails, loudly
#   3. RT_ALLOW_SCALAR_DOT  -> DOT_S8_BACKEND=SCALAR_FALLBACK
#   4. host kernels on a
#      target build         -> build fails, loudly
#   5. linked runtime       -> llm_dot_s8_backend() agrees with the pragma
#   6. Xtensa toolchain     -> DOT_S8_BACKEND=XTENSA_PIE_ASM (ESP-IDF/Arduino)
#
# Run from host/: ./check_backend.sh

set -u

CC=${CC:-cc}
CFLAGS=${CFLAGS:--O2 -std=gnu11 -ffp-contract=off -Wall -Wextra}
INC="-I../src -I../src/core -I../src/platform"
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

build_llm() { # $1 = extra flags, $2 = output object
    # shellcheck disable=SC2086
    $CC $CFLAGS $INC $1 -c ../src/core/llm.c -o "$2" 2>"$TMP/err"
}

# 1. Host build selects the portable kernels.
if build_llm "-DRT_HOST_BUILD=1" "$TMP/llm_host.o"; then
    if grep -q 'DOT_S8_BACKEND=HOST_PORTABLE' "$TMP/err"; then
        pass "host build reports HOST_PORTABLE"
    else
        bad "host build did not report HOST_PORTABLE"
        sed 's/^/      /' "$TMP/err"
    fi
else
    bad "host build failed"
    sed 's/^/      /' "$TMP/err"
fi

# 2. A target build with no backend must not compile.
if build_llm "" "$TMP/llm_none.o"; then
    bad "build without RT_HOST_BUILD/RT_ALLOW_SCALAR_DOT succeeded"
else
    if grep -q 'No dot-product backend' "$TMP/err"; then
        pass "missing backend fails the build"
    else
        bad "missing backend failed for the wrong reason"
        sed 's/^/      /' "$TMP/err"
    fi
fi

# 3. The scalar path is opt-in and names itself.
if build_llm "-DRT_ALLOW_SCALAR_DOT" "$TMP/llm_scalar.o"; then
    if grep -q 'DOT_S8_BACKEND=SCALAR_FALLBACK' "$TMP/err"; then
        pass "RT_ALLOW_SCALAR_DOT reports SCALAR_FALLBACK"
    else
        bad "RT_ALLOW_SCALAR_DOT did not report SCALAR_FALLBACK"
    fi
else
    bad "RT_ALLOW_SCALAR_DOT build failed"
    sed 's/^/      /' "$TMP/err"
fi

# 4. The host kernels must refuse to build for the target.
if $CC $CFLAGS $INC -D__XTENSA__ -c dot_s8_host.c -o "$TMP/dot_target.o" \
        2>"$TMP/err"; then
    bad "dot_s8_host.c compiled for __XTENSA__"
else
    if grep -q 'host backend' "$TMP/err"; then
        pass "host kernels refuse a target build"
    else
        bad "host kernels failed for the wrong reason"
        sed 's/^/      /' "$TMP/err"
    fi
fi

# 5. The linked runtime agrees with the compile-time diagnostic.
cat >"$TMP/print.c" <<'EOF'
#include <stdio.h>
#include "core/llm.h"
int main(void) {
    printf("DOT_S8_BACKEND=%s\n", llm_dot_s8_backend());
    return 0;
}
EOF
# shellcheck disable=SC2086
if $CC $CFLAGS $INC -DRT_HOST_BUILD=1 -o "$TMP/print" \
        "$TMP/print.c" ../src/core/llm.c ../src/core/rt_tile_matmul.c ../src/core/kv_cache.c dot_s8_host.c rt_platform_posix.c \
        -lm -lpthread 2>"$TMP/err"; then
    out=$("$TMP/print")
    if [ "$out" = "DOT_S8_BACKEND=HOST_PORTABLE" ]; then
        pass "linked runtime reports HOST_PORTABLE"
    else
        bad "linked runtime reported: $out"
    fi
else
    bad "linked runtime build failed"
    sed 's/^/      /' "$TMP/err"
fi

# 6. The real target toolchain must select the PIE assembly. This is the same
#    compiler the ESP-IDF and Arduino builds use, so it covers both.
XTGCC=${XTGCC:-$(command -v xtensa-esp32s3-elf-gcc 2>/dev/null)}
if [ -z "$XTGCC" ]; then
    XTGCC=$(ls "$HOME"/.arduino15/packages/esp32/tools/esp-x32/*/bin/xtensa-esp32s3-elf-gcc \
            2>/dev/null | head -1)
fi
if [ -n "$XTGCC" ] && [ -x "$XTGCC" ]; then
    if "$XTGCC" -Os -std=gnu11 $INC -c ../src/core/llm.c -o "$TMP/llm_xt.o" \
            2>"$TMP/err"; then
        if grep -q 'DOT_S8_BACKEND=XTENSA_PIE_ASM' "$TMP/err"; then
            pass "Xtensa build reports XTENSA_PIE_ASM"
        else
            bad "Xtensa build did not report XTENSA_PIE_ASM"
            sed 's/^/      /' "$TMP/err"
        fi
    else
        bad "Xtensa build failed"
        sed 's/^/      /' "$TMP/err"
    fi
    if "$XTGCC" -Os -std=gnu11 $INC -c dot_s8_host.c -o "$TMP/dot_xt.o" \
            2>"$TMP/err"; then
        bad "host kernels compiled with the Xtensa compiler"
    else
        if grep -q 'host backend' "$TMP/err"; then
            pass "Xtensa compiler rejects the host kernels"
        else
            bad "Xtensa host-kernel build failed for the wrong reason"
            sed 's/^/      /' "$TMP/err"
        fi
    fi
else
    printf 'SKIP  Xtensa toolchain not found (set XTGCC to test the target)\n'
fi

if [ "$fail" -eq 0 ]; then
    printf '\nall backend checks passed\n'
else
    printf '\nbackend checks FAILED\n'
fi
exit "$fail"