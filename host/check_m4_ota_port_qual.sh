#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H3 OTA observation qualification application gate.
#
# Host only. This gate does not run on a board and does not write flash. It
# checks that the qualification application observes the live otadata pair
# through the read-only port, that it never selects a boot partition, writes
# otadata, marks an image valid or touches eFuse, that the dedicated
# otadata/ota_0/ota_1 layout is present, that the Secure Boot profile enables
# signatures, and that the case matrix agrees with the real port and the pure
# model.
#
# A passing gate is not an H3 hardware result. Signature enforcement cannot be
# shown on Board A because Secure Boot is not enabled there and no burn is
# authorised.
#
# Run from host/: ./check_m4_ota_port_qual.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
APP="$REPO/test_apps/m4_ota_port_qualification"
MAIN="$APP/main/main.c"
APP_CMAKE="$APP/CMakeLists.txt"
MAIN_CMAKE="$APP/main/CMakeLists.txt"
DEFAULTS="$APP/sdkconfig.defaults"
SECURE_DEFAULTS="$APP/sdkconfig.secure.defaults"
PARTITIONS="$APP/partitions.csv"
CASES_TOOL="$REPO/tools/m4_ota_qual_cases.py"
BUILD_TOOL="$REPO/tools/m4_ota_port_qual_build.py"
PROBE_SRC="$REPO/host/m4_ota_qual_cases_probe.c"
PORT="$REPO/components/m4_ota_port/m4_ota_port.c"
QUALIFICATION="$REPO/docs/M4-I3-HARDWARE-QUALIFICATION.md"
RUNBOOK="$REPO/docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md"
H3_LOG="$REPO/logs/m4/h3/README.md"
HOST="$REPO/host"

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

# A symbol may be named in a comment that documents the read-only contract, but
# it must not appear in executable code.
absent_code() {
    if grep -nF -- "$2" "$1" | grep -qv '^[0-9]*:[[:space:]]*//'; then
        bad "$3 (found in code: $2)"
    else
        pass "$3"
    fi
}

# ---------------------------------------------------------------- file set --
for path in "$MAIN" "$APP_CMAKE" "$MAIN_CMAKE" "$DEFAULTS" \
        "$SECURE_DEFAULTS" "$PARTITIONS" "$CASES_TOOL" "$BUILD_TOOL" \
        "$PROBE_SRC" "$APP/README.md"; do
    if [ -f "$path" ]; then
        pass "present: ${path#$REPO/}"
    else
        bad "missing: ${path#$REPO/}"
    fi
done

# ------------------------------------------------------------- partition set --
have "$PARTITIONS" "otadata," "the dedicated layout carries otadata"
have "$PARTITIONS" "ota_0," "the dedicated layout carries ota_0"
have "$PARTITIONS" "ota_1," "the dedicated layout carries ota_1"
absent "$PARTITIONS" "factory," "the dedicated layout has no factory slot"

# ------------------------------------------------------------- observation ---
have "$MAIN" "m4_ota_port_read_bank" \
     "the application observes the live bank through the port"
have "$MAIN" "m4_ota_boot" "the application runs the pure boot model"
have "$MAIN" "m4_ota_port_active_slot" \
     "the application identifies the running slot"
have "$MAIN" "esp_secure_boot_enabled" \
     "the application reports the Secure Boot state"
have "$MAIN" "esp_efuse_read_secure_version" \
     "the application reads the anti-rollback generation"
have "$MAIN" "SIGNATURE-ENFORCEMENT" \
     "the application refuses to claim signature enforcement without it"
have "$MAIN" "FAIL-CLOSED" "the application fails closed on an unknown state"

# --------------------------------------------------------------- read only ---
absent_code "$MAIN" "esp_ota_set_boot_partition" \
     "the application never selects a boot partition"
absent_code "$MAIN" "esp_ota_mark_app_valid" \
     "the application never marks an image valid"
absent_code "$MAIN" "esp_ota_mark_app_invalid" \
     "the application never marks an image invalid"
absent_code "$MAIN" "esp_ota_begin" "the application never starts an OTA update"
absent_code "$MAIN" "esp_ota_write" "the application never writes an OTA image"
absent_code "$MAIN" "esp_partition_write" "the application writes no flash"
absent_code "$MAIN" "esp_partition_erase" "the application erases no flash"
absent_code "$MAIN" "nvs_set" "the application writes no NVS"
absent_code "$MAIN" "esp_efuse_burn" "the application burns no eFuse"
absent_code "$MAIN" "esp_efuse_write" "the application writes no eFuse"
have "$MAIN_CMAKE" "m4_ota_port" "the application links the OTA port"
absent "$MAIN_CMAKE" "m4_state_port" "the application links no state port"

# -------------------------------------------------------------- secure build --
have "$SECURE_DEFAULTS" "CONFIG_SECURE_BOOT=y" \
     "the secure profile enables Secure Boot"
have "$SECURE_DEFAULTS" "CONFIG_SECURE_BOOT_V2_ENABLED=y" \
     "the secure profile enables Secure Boot v2"
have "$SECURE_DEFAULTS" "CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=y" \
     "the secure profile signs the binaries"
have "$SECURE_DEFAULTS" "CONFIG_SECURE_BOOT_INSECURE=n" \
     "the secure profile refuses the insecure shortcut"
have "$DEFAULTS" "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" \
     "the profile observes the rollback state"
have "$DEFAULTS" "CONFIG_PARTITION_TABLE_CUSTOM=y" \
     "the profile uses the dedicated layout"

# --------------------------------------------------------------- test matrix --
for case in empty-otadata valid-otadata invalid-crc two-populated-slots \
        pending-verify unsupported-state missing-image invalid-descriptor \
        invalid-checksum invalid-signature; do
    if grep -Fq -- "\"$case\"" "$CASES_TOOL"; then
        pass "case present: $case"
    else
        bad "case present: $case"
    fi
done
have "$CASES_TOOL" "separate 4 KiB sectors" \
     "the case tool mirrors the otadata sector layout"
absent "$CASES_TOOL" "import zlib" \
     "the case tool does not use an ordinary zlib CRC"
have "$CASES_TOOL" "0x4743989A" \
     "the case tool pins the ROM CRC known answer"
have "$MAIN" "CASE_UNKNOWN_STATE" "the application classifies an unknown state"
have "$MAIN" "CASE_MISSING_IMAGE" "the application classifies a missing image"
have "$MAIN" "CASE_BAD_DESCRIPTOR" \
     "the application classifies a corrupt descriptor"
have "$MAIN" "CASE_BAD_IMAGE" "the application classifies a rejected image"

# ------------------------------------------------------------ case agreement --
if python3 "$CASES_TOOL" --self-test; then
    pass "the case generator self-test passes"
else
    bad "the case generator self-test passes"
fi

mkdir -p "$HOST/build"
PROBE="$HOST/build/m4_ota_qual_cases_probe"
if "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -DESP_PLATFORM \
    -I"$HOST/port_fakes/include" \
    -I"$REPO/components/m4_ota_port/include" \
    -I"$REPO/components/m4_provisioning/include" \
    -I"$REPO/components/m4_generation/include" \
    -I"$HOST/port_fakes" \
    "$PROBE_SRC" \
    "$PORT" \
    "$REPO/components/m4_provisioning/m4_ota_model.c" \
    "$HOST/port_fakes/fake_idf.c" \
    "$HOST/port_fakes/sha256.c" \
    -o "$PROBE"; then
    pass "the case probe builds with -Werror"
    if python3 "$CASES_TOOL" --probe "$PROBE" \
            --out "$HOST/build/m4-ota-qual-cases"; then
        pass "every crafted case agrees with the real port and pure model"
    else
        bad "every crafted case agrees with the real port and pure model"
    fi
else
    bad "the case probe builds with -Werror"
fi

# -------------------------------------------------------------- docs link ---
have "$QUALIFICATION" "### 7.3 H3 OTA observation" \
     "the qualification procedure records the H3 application"
have "$QUALIFICATION" "test_apps/m4_ota_port_qualification" \
     "the qualification procedure names the H3 application"
have "$QUALIFICATION" "OTA-Q: PASS" \
     "the qualification procedure names the H3 transcript verdict"
have "$QUALIFICATION" "signature enforcement" \
     "the qualification procedure records the Secure Boot limit"
have "$RUNBOOK" "## 3. H3 real OTA observation sequence" \
     "the hardware runbook carries the H3 sequence"
have "$RUNBOOK" "Publisher authenticity" \
     "the hardware runbook separates publisher authenticity"
have "$RUNBOOK" "Secure Boot v2" \
     "the hardware runbook names the signature target"
have "$H3_LOG" "docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md" \
     "the H3 evidence placeholder points at the runbook"

# -------------------------------------------------------------- build record --
if python3 "$BUILD_TOOL" --check; then
    pass "the committed compile record matches the H3 application"
else
    bad "the committed compile record matches the H3 application"
fi

# ------------------------------------------------------------------- hygiene --
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$MAIN" "$APP_CMAKE" "$MAIN_CMAKE" \
        "$DEFAULTS" "$SECURE_DEFAULTS" "$PARTITIONS" "$CASES_TOOL" \
        "$PROBE_SRC"; then
    bad "the H3 application files are ASCII only"
else
    pass "the H3 application files are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$MAIN" "$CASES_TOOL" "$PROBE_SRC"; then
    bad "the H3 application carries no private key material"
else
    pass "the H3 application carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 H3 OTA observation app gate PASS (compile only, no board)\n'
else
    printf '\nM4-I3 H3 OTA observation app gate FAIL\n'
fi
exit "$fail"
