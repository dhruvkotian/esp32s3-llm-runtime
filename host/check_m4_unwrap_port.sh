#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 D_UNWRAP device port structural gate.
#
# Host only. The port maps the pure record core onto mbedTLS AES-256-GCM, the
# hardware TRNG and the HMAC peripheral. This gate proves the mapping is
# present, that no eFuse, flash, NVS or OTA symbol was added, and that the
# committed compile record matches the source. It does not run on a board and
# does not authorise K_wrap derivation, GCM or D_UNWRAP use.
#
# Run from host/: ./check_m4_unwrap_port.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
PORT="$REPO/components/m4_unwrap_port"
HEADER="$PORT/include/m4_unwrap_port.h"
SOURCE="$PORT/m4_unwrap_port.c"
CMAKE="$PORT/CMakeLists.txt"
APP_CMAKE="$REPO/test_apps/m4_unwrap_port/CMakeLists.txt"
MAIN="$REPO/test_apps/m4_unwrap_port/main/main.c"
BUILD_TOOL="$REPO/tools/m4_unwrap_port_build.py"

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
have "$SOURCE" "mbedtls_gcm_crypt_and_tag" \
     "the port seals with mbedTLS AES-GCM"
have "$SOURCE" "mbedtls_gcm_auth_decrypt" \
     "the port opens with mbedTLS AES-GCM"
have "$SOURCE" "MBEDTLS_CIPHER_ID_AES" \
     "the port selects AES"
have "$SOURCE" "M4_UNWRAP_PORT_KEY_BYTES * 8u" \
     "the port uses a 256-bit key"
have "$SOURCE" "esp_fill_random" \
     "the port fills nonces from the hardware TRNG"
have "$SOURCE" "esp_hmac_calculate" \
     "the port derives K_wrap through the HMAC peripheral"
have "$SOURCE" "M4_UNWRAP_PORT_HMAC_KEY" \
     "the port names the D_ROOT key id"
have "$SOURCE" "heap_caps_malloc" \
     "the port decrypts into scratch before copying"
have "$SOURCE" "m4_unwrap_port_zeroise(scratch" \
     "the port wipes the scratch plaintext"
have "$SOURCE" "volatile uint8_t *p" \
     "the wipe uses a volatile pointer"
have "$SOURCE" "rc != 0 && plain_len > 0u" \
     "a failed seal zeroes the ciphertext"
have "$SOURCE" "memset(plain, 0, cipher_len)" \
     "a failed open zeroes the destination"

have "$HEADER" '#define M4_UNWRAP_PORT_KEY_BYTES 32u' \
     "the header fixes the K_wrap width"
have "$HEADER" '#define M4_UNWRAP_PORT_KWRAP_DOMAIN "m4/unwrap-key/v1"' \
     "the header names the K_wrap domain"
have "$HEADER" '#define M4_UNWRAP_PORT_HMAC_KEY 2' \
     "the header fixes the D_ROOT eFuse block"
have "$HEADER" "const m4_unwrap_aead_t *m4_unwrap_port_aead(void);" \
     "the header exposes the AEAD table"
have "$HEADER" "bool m4_unwrap_port_kwrap(" \
     "the header exposes K_wrap derivation"

have "$CMAKE" "m4_provisioning" "the component depends on the pure core"
have "$CMAKE" "mbedtls" "the component depends on mbedTLS"
have "$CMAKE" "esp_hw_support" "the component depends on the HMAC and TRNG"
have "$APP_CMAKE" 'set(IDF_TARGET "esp32s3")' \
     "the compile check targets the ESP32-S3"

# --------------------------------------------------------- forbidden access --
absent "$SOURCE" "esp_efuse" "the port reads no eFuse field directly"
absent "$SOURCE" "esp_partition" "the port touches no flash partition"
absent "$SOURCE" "nvs_" "the port touches no NVS"
absent "$SOURCE" "esp_ota" "the port touches no OTA state"
absent "$SOURCE" "esp_flash" "the port touches no flash driver"
absent "$SOURCE" "fopen" "the port opens no file"
absent "$MAIN" "m4_unwrap_port_kwrap(" \
     "the compile-only entry point does not derive K_wrap"
absent "$MAIN" "aead->seal(" \
     "the compile-only entry point does not seal"
absent "$MAIN" "aead->open(" \
     "the compile-only entry point does not open"
have "$MAIN" "K_wrap derivation and the GCM round trip are deliberately absent" \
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
    bad "the D_UNWRAP port files are ASCII only"
else
    pass "the D_UNWRAP port files are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$HEADER" "$SOURCE" "$BUILD_TOOL"; then
    bad "the D_UNWRAP port carries no private key material"
else
    pass "the D_UNWRAP port carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 D_UNWRAP port gate PASS (compile only, no board, no burn)\n'
else
    printf '\nM4-I3 D_UNWRAP port gate FAIL\n'
fi
exit "$fail"
