#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 host OTA model gate.
#
# Builds the pure OTA selection and Option A transition model with sanitizers,
# runs the fixture matrix, and proves at the source level that the model has no
# flash, eFuse, NVS, OTA or partition dependency and no write, burn or espefuse
# symbol.
#
# Run from host/: ./check_m4_ota.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
GENDIR=../components/m4_generation
SRC="$PROVDIR/m4_ota_model.c"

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
    -o build/m4_ota_probe m4_ota_probe.c \
    $SRC "$GENDIR/m4_generation.c" || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_ota_probe || exit 1

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# The host model must not reference a hardware or storage symbol.
if nm build/m4_ota_probe 2>/dev/null | \
        grep -qE 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash'; then
    bad "host model binary has no hardware or storage symbol"
    nm build/m4_ota_probe | \
        grep -E 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash' >&2
else
    pass "host model binary has no hardware or storage symbol"
fi

# The model documents the IDF functions it mirrors in comments. Strip line
# comments before scanning so only real code is checked.
STRIPPED=build/m4_ota_stripped
rm -rf "$STRIPPED"
mkdir -p "$STRIPPED"
for f in $(find "$PROVDIR" -type f \( -name '*.c' -o -name '*.h' \)); do
    sed 's://.*$::' "$f" > "$STRIPPED/$(basename "$f")"
done

# No write, protect, commit, burn, OTA or flash API anywhere in the component.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|esp_ota_set_boot_partition|esp_ota_mark_app_valid_cancel_rollback|nvs_set|nvs_commit|nvs_erase|esp_partition_write|esp_partition_erase|esp_flash_write|espefuse'

if grep -nE "$BANNED" "$STRIPPED"/*.c "$STRIPPED"/*.h ; then
    bad "no write, burn, OTA or storage API in the component"
else
    pass "no write, burn, OTA or storage API in the component"
fi

# The model must stay free of hardware headers and error codes.
if grep -nE 'esp_efuse|esp_err|esp_flash|esp_ota|esp_partition|nvs_|esp_system' \
        "$STRIPPED/m4_ota_model.c" "$STRIPPED/m4_ota_model.h"; then
    bad "model is hardware independent"
else
    pass "model is hardware independent"
fi

# The model must retain the four selection behaviours it claims to mirror.
for token in get_active_otadata_with_check_anti_rollback \
             bootloader_common_select_otadata \
             bootloader_utility_load_boot_image \
             update_anti_rollback; do
    if grep -q "$token" "$PROVDIR/include/m4_ota_model.h" "$SRC"; then
        :
    else
        bad "the model records $token"
    fi
done
pass "the model records the four IDF selection behaviours"

# The symmetry rule must be stated in the header.
if grep -q 'inactive OTA slot' "$PROVDIR/include/m4_ota_model.h"; then
    pass "the header states the inactive-slot symmetry rule"
else
    bad "the header states the inactive-slot symmetry rule"
fi

# The Option A partner must carry exactly the target generation. A higher SV
# would advance the hardware counter when the bootloader selects the VALID
# entry, so the predicate must reject it.
if grep -q 'exactly target_g' "$PROVDIR/include/m4_ota_model.h" && \
   grep -q 'hardware counter' "$PROVDIR/include/m4_ota_model.h" && \
   grep -q 'secure_version != target_g' "$SRC"; then
    pass "the predicate requires an exact-generation replica"
else
    bad "the predicate requires an exact-generation replica"
fi

# The new sources and notes must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$SRC" \
        "$PROVDIR/include/m4_ota_model.h" \
        m4_ota_probe.c check_m4_ota.sh ../docs/M4-I3-PLAN.md \
        ../docs/M4-I3-REPLICA-IMAGE.md ../docs/M4-I3-OTA-COMPATIBILITY.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 OTA model gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 OTA model gate PASS\n'
exit 0
