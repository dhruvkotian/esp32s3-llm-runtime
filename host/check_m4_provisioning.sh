#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning state gate.
#
# Builds the pure provisioning state record with sanitizers, runs the fixture
# matrix (including a power loss at every transition point), and proves at the
# source level that:
#   - the state module has no eFuse, flash, NVS, OTA or partition dependency,
#   - no write, protect, commit, burn or espefuse symbol appears,
#   - the provisioning component does not pull the generation component the
#     wrong way round (generation must stay independent of provisioning),
#   - the new sources and notes are ASCII with no em dashes.
#
# Run from host/: ./check_m4_provisioning.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
GENDIR=../components/m4_generation
SRC="$PROVDIR/m4_provisioning_state.c"
GEN="$GENDIR/m4_generation.c"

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
    -I../src -I"$GENDIR/include" -I"$PROVDIR/include" \
    -o build/m4_provisioning_probe m4_provisioning_probe.c \
    $SRC $GEN ../src/secure/rt_sec_format.c || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_provisioning_probe || exit 1

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# The host state module must not reference a hardware or storage symbol.
if nm build/m4_provisioning_probe 2>/dev/null | \
        grep -qE 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash'; then
    bad "host state binary has no hardware or storage symbol"
    nm build/m4_provisioning_probe | \
        grep -E 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash' >&2
else
    pass "host state binary has no hardware or storage symbol"
fi

# No write, protect, commit, burn or flash API anywhere in the component.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|esp_ota_set_boot_partition|esp_ota_mark_app_valid_cancel_rollback|nvs_set|nvs_commit|nvs_erase|esp_partition_write|esp_partition_erase|espefuse'

# Strip line comments: the OTA model documents the IDF functions it mirrors.
STRIPPED=build/m4_prov_stripped
rm -rf "$STRIPPED"
mkdir -p "$STRIPPED"
for f in $(find "$PROVDIR" -type f \( -name '*.c' -o -name '*.h' \)); do
    sed 's://.*$::' "$f" > "$STRIPPED/$(basename "$f")"
done

if grep -nE "$BANNED" "$STRIPPED"/*.c "$STRIPPED"/*.h ; then
    bad "no write, burn, OTA or storage API in the component"
else
    pass "no write, burn, OTA or storage API in the component"
fi

# The state module must stay free of hardware headers and error codes.
if grep -nE 'esp_efuse|esp_err|esp_flash|esp_ota|esp_partition|nvs_|esp_system' \
        "$SRC" "$PROVDIR/include/m4_provisioning_state.h"; then
    bad "state module is hardware independent"
else
    pass "state module is hardware independent"
fi

# The provisioning component may use the generation policy, but the generation
# component must not depend on provisioning.
if grep -RInE 'm4_provision|m4_state' "$GENDIR/CMakeLists.txt" \
        "$GENDIR/include/m4_generation.h" \
        "$GENDIR/include/m4_generation_txn.h" 2>/dev/null; then
    bad "generation component stays independent of provisioning"
else
    pass "generation component stays independent of provisioning"
fi

# The component must not require the eFuse driver or any hardware package.
if grep -nE 'REQUIRES|PRIV_REQUIRES' "$PROVDIR/CMakeLists.txt" 2>/dev/null | \
        grep -nE 'efuse|esp_hw_support|nvs_flash|app_update|bootloader_support'; then
    bad "provisioning component does not require hardware packages"
else
    pass "provisioning component does not require hardware packages"
fi

# The pure state source must not contain an em dash or a non-ASCII byte.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$SRC" \
        "$PROVDIR/include/m4_provisioning_state.h" \
        "$PROVDIR/CMakeLists.txt" \
        m4_provisioning_probe.c check_m4_provisioning.sh \
        ../docs/M4-I3-PLAN.md ../docs/M4-I3-OTA-COMPATIBILITY.md \
        ../tools/m4_manifest.py; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 provisioning state gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 provisioning state gate PASS\n'
exit 0
