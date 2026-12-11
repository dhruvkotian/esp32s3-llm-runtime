#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 read-only OTA observation port structural gate.
#
# Host only. The port fills the pure OTA model bank from the live partition
# table, otadata and app descriptors. This gate proves the mapping is present,
# that the selection and anti-rollback rules stay in the pure core, that no
# write, boot-selection, mark-valid or eFuse symbol was added, and that the
# committed compile record matches the source. It does not run on a board and
# does not authorise an OTA transition.
#
# Run from host/: ./check_m4_ota_port.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
PORT="$REPO/components/m4_ota_port"
HEADER="$PORT/include/m4_ota_port.h"
SOURCE="$PORT/m4_ota_port.c"
CMAKE="$PORT/CMakeLists.txt"
APP_CMAKE="$REPO/test_apps/m4_ota_port/CMakeLists.txt"
MAIN="$REPO/test_apps/m4_ota_port/main/main.c"
BUILD_TOOL="$REPO/tools/m4_ota_port_build.py"
CORE="$REPO/components/m4_provisioning/m4_ota_model.c"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

have() {
    if grep -Fq -- "$2" "$1"; then
        pass "$3"
    else
        bad "$3 (missing: $2)"
    fi
}

absent() {
    if grep -Fq -- "$2" "$1"; then
        bad "$3 (found: $2)"
    else
        pass "$3"
    fi
}

# ---------------------------------------------------------------- file set --
for path in "$HEADER" "$SOURCE" "$CMAKE" "$APP_CMAKE" "$MAIN" "$BUILD_TOOL"; do
    if [ -f "$path" ]; then
        pass "present: ${path#$REPO/}"
    else
        bad "missing: ${path#$REPO/}"
    fi
done

# ------------------------------------------------------------ port mapping --
have "$SOURCE" "esp_partition_find_first" \
     "the port finds the otadata and app partitions"
have "$SOURCE" "esp_partition_read" "the port reads otadata"
have "$SOURCE" "esp_rom_crc32_le(UINT32_MAX" \
     "the port checks the otadata CRC with the ROM convention"
have "$SOURCE" "M4_OTA_PORT_OTADATA_SECTOR_BYTES 0x1000u" \
     "the port spaces the two otadata entries by 4 KiB"
absent "$SOURCE" "zlib" "the port does not use an ordinary zlib CRC"
have "$SOURCE" "ESP_OTA_IMG_PENDING_VERIFY" \
     "the port maps the IDF otadata states"
have "$SOURCE" "esp_ota_get_partition_description" \
     "the port reads each app descriptor"
have "$SOURCE" "esp_image_verify(ESP_IMAGE_VERIFY_SILENT" \
     "the port verifies each present image silently"
have "$SOURCE" "esp_ota_get_running_partition" \
     "the port reports the running slot"
have "$SOURCE" "M4_OTA_FACTORY_INDEX" \
     "the port handles a factory-running image"
have "$SOURCE" "bank->generation = generation" \
     "the port copies the caller's generation"

have "$HEADER" "bool m4_ota_port_read_bank(m4_ota_bank_t *bank, unsigned generation);" \
     "the header exposes the bank reader"
have "$HEADER" "int m4_ota_port_active_slot(void);" \
     "the header exposes the active slot"
have "$HEADER" "m4_ota_img_state_t m4_ota_port_map_state(uint32_t ota_state);" \
     "the header exposes the state mapping"

have "$CMAKE" "m4_provisioning" "the component depends on the pure model"
have "$CMAKE" "app_update" "the component depends on the OTA API"
have "$CMAKE" "bootloader_support" "the component depends on image verification"
have "$CMAKE" "esp_partition" "the component depends on the partition API"
have "$APP_CMAKE" 'set(IDF_TARGET "esp32s3")' \
     "the compile check targets the ESP32-S3"

# --------------------------------------------------------- forbidden writes --
absent "$SOURCE" "esp_partition_write" "the port writes no partition"
absent "$SOURCE" "esp_partition_erase_range" "the port erases no partition"
absent "$SOURCE" "esp_ota_write" "the port writes no OTA image"
absent "$SOURCE" "esp_ota_begin" "the port begins no OTA update"
absent "$SOURCE" "esp_ota_end" "the port ends no OTA update"
absent "$SOURCE" "esp_ota_set_boot_partition" \
     "the port selects no boot partition"
absent "$SOURCE" "esp_ota_mark_app_valid" "the port marks no image valid"
absent "$SOURCE" "esp_ota_mark_app_invalid" "the port marks no image invalid"
absent "$SOURCE" "esp_efuse" "the port reads and writes no eFuse"
absent "$SOURCE" "nvs_" "the port touches no NVS"
absent "$SOURCE" "fopen" "the port opens no file"

# ----------------------------------------------- rules stay in the pure core --
absent "$CORE" '#include "esp_' "the pure model still includes no IDF header"
absent "$CORE" '#include <esp_' "the pure model still includes no IDF header"
absent "$CORE" "nvs_" "the pure model still touches no NVS"
have "$CORE" "m4_ota_transition_next" "the pure core still owns the transition"
have "$CORE" "m4_ota_symmetry_ok" "the pure core still owns the symmetry rule"
have "$CORE" "update_anti_rollback" \
     "the pure core still documents the bootloader burn path"
absent "$MAIN" "m4_ota_port_read_bank(" \
     "the compile-only entry point reads no partition"
absent "$MAIN" "m4_ota_port_active_slot(" \
     "the compile-only entry point queries no running slot"
have "$MAIN" "The bank reader and the active-slot query stay unexercised" \
     "the entry point records that observation stays blocked"

# -------------------------------------------------------------- build record --
if python3 "$BUILD_TOOL" --check; then
    pass "the committed compile record matches the port and the model"
else
    bad "the committed compile record matches the port and the model"
fi

# ------------------------------------------------------------------- hygiene --
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$HEADER" "$SOURCE" "$CMAKE" \
        "$APP_CMAKE" "$MAIN" "$BUILD_TOOL"; then
    bad "the OTA port files are ASCII only"
else
    pass "the OTA port files are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$HEADER" "$SOURCE" "$BUILD_TOOL"; then
    bad "the OTA port carries no private key material"
else
    pass "the OTA port carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 read-only OTA port gate PASS (compile only, no board, no write)\n'
else
    printf '\nM4-I3 read-only OTA port gate FAIL\n'
fi
exit "$fail"
