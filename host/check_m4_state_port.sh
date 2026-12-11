#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning-state NVS port structural gate.
#
# Host only. The port maps the pure two-slot state record onto NVS, the HMAC
# peripheral and mbedTLS SHA-256. This gate proves the mapping is present, that
# the lifecycle rules stay in the pure core, that no eFuse write, flash driver
# or OTA symbol was added, and that the committed compile record matches the
# source. It does not run on a board and does not authorise NVS writes, K_state
# derivation or a state transition.
#
# Run from host/: ./check_m4_state_port.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
PORT="$REPO/components/m4_state_port"
HEADER="$PORT/include/m4_state_port.h"
SOURCE="$PORT/m4_state_port.c"
CMAKE="$PORT/CMakeLists.txt"
APP_CMAKE="$REPO/test_apps/m4_state_port/CMakeLists.txt"
MAIN="$REPO/test_apps/m4_state_port/main/main.c"
BUILD_TOOL="$REPO/tools/m4_state_port_build.py"
CORE="$REPO/components/m4_provisioning/m4_provisioning_state.c"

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
have "$SOURCE" "nvs_open" "the port opens one NVS namespace"
have "$SOURCE" "nvs_get_blob" "the port reads a slot as a blob"
have "$SOURCE" "nvs_set_blob" "the port writes a slot as a blob"
have "$SOURCE" "nvs_commit" "the port commits a slot write"
have "$SOURCE" "esp_hmac_calculate" \
     "the port derives K_state through the HMAC peripheral"
have "$SOURCE" "M4_STATE_PORT_HMAC_KEY" "the port names the D_ROOT key id"
have "$SOURCE" "mbedtls_md_hmac" "the port seals with mbedTLS HMAC-SHA256"
have "$SOURCE" "mbedtls_sha256" "the port hashes with mbedTLS SHA-256"
have "$SOURCE" "M4_STATE_FIELDS_BYTES" "the HMAC covers the field bytes only"
have "$SOURCE" "m4_state_record_encode" "the port uses the core's encoding"
have "$SOURCE" "m4_state_record_decode" "the port uses the core's decoding"
have "$SOURCE" "volatile uint8_t diff" "the HMAC compare is constant time"
have "$SOURCE" "volatile uint8_t *p" "the wipe uses a volatile pointer"
have "$SOURCE" "port->ops = " "each port owns its operations table"
have "$SOURCE" "return &port->ops;" "the operations table names the port context"

have "$HEADER" '#define M4_STATE_PORT_KSTATE_DOMAIN "m4/provisioning-state/v1"' \
     "the header names the K_state domain"
have "$HEADER" '#define M4_STATE_PORT_HMAC_KEY 2' \
     "the header fixes the D_ROOT eFuse block"
have "$HEADER" '#define M4_STATE_PORT_KEY_BYTES 32u' \
     "the header fixes the K_state width"
have "$HEADER" "m4_state_port_identity_present_fn" \
     "the header takes identity presence from the caller"
have "$HEADER" "m4_state_port_power_lost_fn" \
     "the header takes the power-loss hook from the caller"
have "$HEADER" "m4_state_ops_t ops;" \
     "the port struct embeds its operations table"

have "$CMAKE" "m4_provisioning" "the component depends on the pure core"
have "$CMAKE" "nvs_flash" "the component depends on NVS"
have "$CMAKE" "mbedtls" "the component depends on mbedTLS"
have "$CMAKE" "esp_hw_support" "the component depends on the HMAC peripheral"
have "$APP_CMAKE" 'set(IDF_TARGET "esp32s3")' \
     "the compile check targets the ESP32-S3"

# --------------------------------------------------------- forbidden access --
absent "$SOURCE" "esp_efuse" "the port reads no eFuse field directly"
absent "$SOURCE" "esp_partition" "the port touches no flash partition"
absent "$SOURCE" "esp_flash" "the port touches no flash driver"
absent "$SOURCE" "esp_ota" "the port touches no OTA state"
absent "$SOURCE" "fopen" "the port opens no file"
absent "$SOURCE" "m4_state_advance" "the port enforces no transition"
absent "$SOURCE" "m4_state_boot" "the port resolves no boot state"
absent "$CORE" "nvs_" "the pure core still touches no NVS"
have "$CORE" "mixed state pair" "the pure core still owns slot ordering"

absent "$MAIN" "nvs_flash_init" "the compile-only entry point opens no NVS"
absent "$MAIN" "m4_state_port_init(&" \
     "the compile-only entry point opens no namespace"
absent "$MAIN" "m4_state_advance" \
     "the compile-only entry point advances no state"
absent "$MAIN" "esp_hmac_calculate" \
     "the compile-only entry point derives no K_state"
have "$MAIN" "K_state derivation, NVS and the state transition are deliberately" \
     "the entry point records that execution stays blocked"

# -------------------------------------------------------------- build record --
if python3 "$BUILD_TOOL" --check; then
    pass "the committed compile record matches the port and the core"
else
    bad "the committed compile record matches the port and the core"
fi

# ------------------------------------------------------------------- hygiene --
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$HEADER" "$SOURCE" "$CMAKE" \
        "$APP_CMAKE" "$MAIN" "$BUILD_TOOL"; then
    bad "the state port files are ASCII only"
else
    pass "the state port files are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$HEADER" "$SOURCE" "$BUILD_TOOL"; then
    bad "the state port carries no private key material"
else
    pass "the state port carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 provisioning-state port gate PASS (compile only, no board, no burn)\n'
else
    printf '\nM4-I3 provisioning-state port gate FAIL\n'
fi
exit "$fail"
