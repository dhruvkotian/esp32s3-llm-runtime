#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I1 read-only preflight gate.
#
# Runs the host fixture matrix, checks the shipped factory manifest against the
# schema defaults, and proves at the source level that the preflight contains no
# eFuse write path. The device capture layer is compiled only by ESP-IDF; its
# eFuse calls are allowlisted to the two read APIs.
#
# Run from host/: ./check_m4_preflight.sh

set -u

CC=${CC:-cc}
SRC=../components/m4_preflight

SAN=""
if printf 'int main(void){return 0;}\n' | \
   "$CC" -x c -fsanitize=address,undefined -o /dev/null - >/dev/null 2>&1; then
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
    echo "sanitizers: address,undefined ($CC)"
else
    echo "sanitizers: unavailable ($CC); running the same cases unsanitized"
fi

mkdir -p build
# shellcheck disable=SC2086
"$CC" $SAN -O1 -std=gnu11 -Wall -Wextra -Werror \
    -I"$SRC/include" \
    -o build/m4_preflight_probe m4_preflight_probe.c \
    "$SRC/m4_preflight_manifest.c" \
    "$SRC/m4_preflight_schema.c" \
    "$SRC/m4_preflight_eval.c" || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_preflight_probe || exit 1
ASAN_OPTIONS=detect_leaks=0 ./build/m4_preflight_probe --check-manifest \
    ../examples/m4_preflight/main/manifest/factory.manifest || exit 1

# The host probe must not pull in any eFuse symbol, read or write.
if nm build/m4_preflight_probe 2>/dev/null | grep -q 'esp_efuse'; then
    echo "FAIL: host preflight binary references an eFuse symbol" >&2
    nm build/m4_preflight_probe | grep 'esp_efuse' >&2
    exit 1
fi
echo "PASS  host core has no eFuse symbol"

# No write, protect, commit or burn API anywhere in the preflight sources or
# the example that runs it. Whitespace and line breaks are irrelevant because
# the names are matched as plain text.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|espefuse'

if find "$SRC" ../examples/m4_preflight -type f \( -name '*.c' -o -name '*.h' \) \
        -exec grep -nE "$BANNED" {} + ; then
    echo "FAIL: an eFuse write/protect API appears in the preflight" >&2
    exit 1
fi
if grep -nE "$BANNED" m4_preflight_probe.c; then
    echo "FAIL: an eFuse write/protect API appears in the host probe" >&2
    exit 1
fi
echo "PASS  no eFuse write, protect, commit or burn API in the preflight"

# The capture layer may call only these two eFuse functions.
CALLS=$(grep -hoE 'esp_efuse_[a-z0-9_]+[[:space:]]*\(' \
    "$SRC/m4_preflight_s3.c" | sed 's/[[:space:]]*(//' | sort -u)
for call in $CALLS; do
    case "$call" in
    esp_efuse_read_field_blob|esp_efuse_read_block)
        ;;
    *)
        echo "FAIL: capture layer calls $call" >&2
        exit 1
        ;;
    esac
done
echo "PASS  capture layer uses only esp_efuse_read_field_blob and esp_efuse_read_block"

# The preflight must not depend on, or link, a provisioning component.
if grep -RInE 'm4_provisioning|m4_provision' \
        "$SRC/CMakeLists.txt" ../examples/m4_preflight/CMakeLists.txt \
        ../examples/m4_preflight/main/CMakeLists.txt 2>/dev/null; then
    echo "FAIL: the preflight depends on a provisioning component" >&2
    exit 1
fi
echo "PASS  preflight is independent of the provisioning component"
