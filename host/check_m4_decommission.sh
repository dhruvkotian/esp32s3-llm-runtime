#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 KEY5 decommission planner gate.
#
# Builds the pure planner with sanitizers, runs the fixture matrix (marker,
# classification, key-operation refusal, terminal advance, capability gate,
# retry and quarantine, ceremony sequence), and proves at the source level that
# the planner has no eFuse, flash, NVS, OTA or partition dependency and no
# write, burn or espefuse symbol.
#
# Run from host/: ./check_m4_decommission.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
GENDIR=../components/m4_generation
SRC="$PROVDIR/m4_decommission.c"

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
    -o build/m4_decommission_probe m4_decommission_probe.c \
    $SRC "$GENDIR/m4_generation.c" || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_decommission_probe || exit 1

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# The host planner must not reference a hardware or storage symbol.
if nm build/m4_decommission_probe 2>/dev/null | \
        grep -qE 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash'; then
    bad "host planner binary has no hardware or storage symbol"
    nm build/m4_decommission_probe | \
        grep -E 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash' >&2
else
    pass "host planner binary has no hardware or storage symbol"
fi

# No write, protect, commit, burn, OTA or flash API anywhere in the component.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|esp_ota_set_boot_partition|esp_ota_mark_app_valid_cancel_rollback|nvs_set|nvs_commit|nvs_erase|esp_partition_write|esp_partition_erase|esp_flash_write|espefuse'

# Strip line comments: the OTA model documents the IDF functions it mirrors.
STRIPPED=build/m4_decom_stripped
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

# The planner must stay free of hardware headers and error codes.
if grep -nE 'esp_efuse|esp_err|esp_flash|esp_ota|esp_partition|nvs_|esp_system' \
        "$SRC" "$PROVDIR/include/m4_decommission.h"; then
    bad "planner is hardware independent"
else
    pass "planner is hardware independent"
fi

# The planner is the disabled adapter contract: it must expose the capability
# record and must not contain a device burn path.
if ! grep -q 'm4_decom_caps_t' "$PROVDIR/include/m4_decommission.h"; then
    bad "planner exposes the capability record"
else
    pass "planner exposes the capability record"
fi

# The marker must be the documented 32-byte string.
if ! grep -q "'M', '4', 'D', 'E', 'C', 'O', 'M', 'M'" "$SRC"; then
    bad "marker literal is M4DECOMMISSIONED"
else
    pass "marker literal is M4DECOMMISSIONED"
fi

# The new sources and notes must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$SRC" \
        "$PROVDIR/include/m4_decommission.h" \
        m4_decommission_probe.c check_m4_decommission.sh \
        ../docs/M4-I3-PLAN.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 KEY5 decommission gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 KEY5 decommission gate PASS\n'
exit 0
