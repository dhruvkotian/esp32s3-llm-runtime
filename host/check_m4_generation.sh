#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I2 security-generation gate.
#
# Builds the pure policy and transaction state machine with sanitizers, runs the
# fixture matrix (including a power loss at every transition), and proves at the
# source level that:
#   - the host state machine has no eFuse dependency at all,
#   - the ESP32-S3 adapter calls only esp_efuse_read_field_blob(),
#   - no write, batch, commit, protect or update_secure_version API appears,
#   - the adapter's advancement entry point is disabled.
#
# Run from host/: ./check_m4_generation.sh

set -u

CC=${CC:-cc}
GENDIR=../components/m4_generation
SRC="$GENDIR/m4_generation.c $GENDIR/m4_generation_txn.c"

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
    -I../src -I"$GENDIR/include" \
    -o build/m4_generation_probe m4_generation_probe.c \
    $SRC ../src/secure/rt_sec_format.c || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_generation_probe || exit 1

# The host state machine must not reference an eFuse symbol at all.
if nm build/m4_generation_probe 2>/dev/null | grep -q 'esp_efuse'; then
    echo "FAIL: host generation binary references an eFuse symbol" >&2
    nm build/m4_generation_probe | grep 'esp_efuse' >&2
    exit 1
fi
echo "PASS  host policy and transaction have no eFuse symbol"

# No write, protect, commit or burn API anywhere in the component or example.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|espefuse'

if find "$GENDIR" ../examples/m4_generation -type f \
        \( -name '*.c' -o -name '*.h' \) -exec grep -nE "$BANNED" {} + ; then
    echo "FAIL: an eFuse write/protect/advance API appears in the source" >&2
    exit 1
fi
if grep -nE "$BANNED" m4_generation_probe.c; then
    echo "FAIL: an eFuse write/protect/advance API appears in the host probe" >&2
    exit 1
fi
echo "PASS  no eFuse write, protect, commit or advance API in the source"

# The adapter may call only esp_efuse_read_field_blob().
CALLS=$(grep -hoE 'esp_efuse_[a-z0-9_]+[[:space:]]*\(' \
    "$GENDIR/m4_generation_s3.c" | sed 's/[[:space:]]*(//' | sort -u)
if [ -z "$CALLS" ]; then
    echo "FAIL: the adapter calls no eFuse read API" >&2
    exit 1
fi
for call in $CALLS; do
    case "$call" in
    esp_efuse_read_field_blob)
        ;;
    *)
        echo "FAIL: adapter calls $call" >&2
        exit 1
        ;;
    esac
done
echo "PASS  adapter uses only esp_efuse_read_field_blob"

# The pure and transaction sources must remain hardware independent.
if grep -nE 'esp_efuse|esp_err|esp_flash' $SRC \
        "$GENDIR/include/m4_generation.h" \
        "$GENDIR/include/m4_generation_txn.h"; then
    echo "FAIL: a hardware dependency leaked into the pure state machine" >&2
    exit 1
fi
echo "PASS  pure policy and transaction are hardware independent"

# The advancement entry point must stay disabled in this milestone.
if ! grep -q 'm4_gen_s3_advance_enabled(void)' "$GENDIR/m4_generation_s3.c"; then
    echo "FAIL: adapter does not expose the advancement query" >&2
    exit 1
fi
if ! grep -q 'return ESP_ERR_NOT_SUPPORTED;' "$GENDIR/m4_generation_s3.c"; then
    echo "FAIL: adapter advancement is not disabled" >&2
    exit 1
fi
echo "PASS  adapter advancement is disabled"

# The component must not depend on the provisioning component.
if grep -RInE 'm4_provision' "$GENDIR/CMakeLists.txt" \
        ../examples/m4_generation/CMakeLists.txt \
        ../examples/m4_generation/main/CMakeLists.txt 2>/dev/null; then
    echo "FAIL: the generation component depends on provisioning" >&2
    exit 1
fi
echo "PASS  generation component is independent of provisioning"
