#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Structural checks for the secure-profile M4-I3 D_SIGN qualification build.
#
# This is the secure-profile successor to structural_check.sh. The disarmed
# checker is frozen for the disarmed build. This checker understands the armed
# configuration, the Candidate A partition layout, and every option in
# scripts/secure_config_expectations.txt. It has zero tolerance for unexplained
# failures: an option is either enforced here or absent from the expectation
# file.
#
# Usage: scripts/structural_check_secure.sh [build-dir]

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${1:-"$APP_DIR/build-secure"}
MAIN_DIR="$APP_DIR/main"
COMPONENTS=${M4_STRUCTURAL_COMPONENTS:-"$APP_DIR/../../components"}
EXPECTATIONS=${M4_SECURE_EXPECTATIONS:-"$APP_DIR/scripts/secure_config_expectations.txt"}
IDF_PATH=${IDF_PATH:-}
PARTITION_TABLE_OFFSET=0xC000
FACTORY_BYTES=$((0x300000))
MIN_BOOTLOADER_MARGIN=4096
FAILS=0
CHECKS=0

pass() {
    CHECKS=$((CHECKS + 1))
    printf 'PASS  %s\n' "$1"
}

fail() {
    CHECKS=$((CHECKS + 1))
    FAILS=$((FAILS + 1))
    printf 'FAIL  %s\n' "$1"
}

have_text() {
    local name=$1
    local file=$2
    local text=$3
    if grep -Fq -- "$text" "$file"; then
        pass "$name"
    else
        fail "$name (missing: $text)"
    fi
}

absent_text() {
    local name=$1
    local file=$2
    local text=$3
    if grep -Fq -- "$text" "$file"; then
        fail "$name (found: $text)"
    else
        pass "$name"
    fi
}

echo "== M4-I3 secure qualification structural checks =="
if [ -z "$IDF_PATH" ]; then
    echo "FAIL: IDF_PATH is not set; source the ESP-IDF export script first" >&2
    exit 2
fi
echo "app:   $APP_DIR"
echo "build: $BUILD_DIR"
echo

# ---------------------------------------------------------------- build state
if [ -f "$BUILD_DIR/compile_commands.json" ]; then
    if grep -Fq -- '-DM4Q_ALLOW_IRREVERSIBLE=1' "$BUILD_DIR/compile_commands.json"; then
        pass "build defines M4Q_ALLOW_IRREVERSIBLE=1"
    else
        fail "build does not define M4Q_ALLOW_IRREVERSIBLE=1"
    fi
    if grep -Fq -- '-DM4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1' "$BUILD_DIR/compile_commands.json"; then
        pass "build defines M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1"
    else
        fail "build does not define M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1"
    fi
    if grep -Fq -- '-DM4Q_ALLOW_IRREVERSIBLE=0' "$BUILD_DIR/compile_commands.json"; then
        fail "build also defines M4Q_ALLOW_IRREVERSIBLE=0"
    else
        pass "no disarmed definition is present"
    fi
else
    fail "compile_commands.json is missing; build the app first"
fi

# ------------------------------------------------------- effective sdkconfig
SDKCONFIG="$BUILD_DIR/sdkconfig"
if [ -f "$SDKCONFIG" ]; then
    if [ ! -f "$EXPECTATIONS" ]; then
        fail "secure expectation file is missing: $EXPECTATIONS"
    else
        while IFS= read -r raw || [ -n "$raw" ]; do
            line=${raw%%#*}
            line=$(printf '%s' "$line" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
            [ -z "$line" ] && continue
            case "$line" in
                !*)
                    sym=${line#!}
                    if grep -qE "^${sym}=y$" "$SDKCONFIG"; then
                        fail "expected ${sym} to be disabled"
                    else
                        pass "mandatory option disabled: ${sym}"
                    fi
                    ;;
                *=*)
                    sym=${line%%=*}
                    val=${line#*=}
                    if [ "$val" = "n" ]; then
                        if grep -qE "^${sym}=y$" "$SDKCONFIG"; then
                            fail "expected ${sym} to be disabled"
                        else
                            pass "mandatory option disabled: ${sym}"
                        fi
                    elif grep -qxF -- "$line" "$SDKCONFIG"; then
                        pass "mandatory option: ${line}"
                    else
                        fail "missing mandatory option: ${line}"
                    fi
                    ;;
                *)
                    fail "malformed secure expectation: ${line}"
                    ;;
            esac
        done < "$EXPECTATIONS"
    fi

    have_text "16 MB flash is configured" "$SDKCONFIG" \
        'CONFIG_ESPTOOLPY_FLASHSIZE="16MB"'
    have_text "encrypted read and write is compiled in" "$SDKCONFIG" \
        'CONFIG_SPI_FLASH_ENABLE_ENCRYPTED_READ_WRITE=y'
    have_text "reproducible build is enabled" "$SDKCONFIG" \
        'CONFIG_APP_REPRODUCIBLE_BUILD=y'
    have_text "project version is excluded" "$SDKCONFIG" \
        'CONFIG_APP_EXCLUDE_PROJECT_VER_VAR=y'
    if grep -Eq '^CONFIG_ESP_MAIN_TASK_STACK_SIZE=([0-9]+)$' "$SDKCONFIG"; then
        STACK=$(sed -n 's/^CONFIG_ESP_MAIN_TASK_STACK_SIZE=//p' "$SDKCONFIG")
        if [ "$STACK" -ge 16384 ]; then
            pass "main task stack is at least 16 KiB ($STACK)"
        else
            fail "main task stack is too small ($STACK)"
        fi
    else
        fail "main task stack size is missing from sdkconfig"
    fi
else
    fail "effective sdkconfig is missing; build the app first"
fi

# ---------------------------------------------------- bootloader config header
BL_HEADER="$BUILD_DIR/bootloader/config/sdkconfig.h"
if [ -f "$BL_HEADER" ]; then
    have_text "bootloader defines CONFIG_SECURE_BOOT" "$BL_HEADER" \
        '#define CONFIG_SECURE_BOOT 1'
    have_text "bootloader defines CONFIG_SECURE_BOOT_V2_ENABLED" "$BL_HEADER" \
        '#define CONFIG_SECURE_BOOT_V2_ENABLED 1'
    have_text "bootloader defines CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS" "$BL_HEADER" \
        '#define CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS 1'
    have_text "bootloader defines CONFIG_SECURE_FLASH_ENC_ENABLED" "$BL_HEADER" \
        '#define CONFIG_SECURE_FLASH_ENC_ENABLED 1'
else
    fail "bootloader sdkconfig.h is missing"
fi

# ---------------------------------------------------------------- partition
if command -v python3 >/dev/null 2>&1 && [ -f "$BUILD_DIR/partition_table/partition-table.bin" ]; then
    PART_CSV=$(mktemp)
    if python3 "$IDF_PATH/components/partition_table/gen_esp32part.py" \
        "$BUILD_DIR/partition_table/partition-table.bin" "$PART_CSV" >/dev/null 2>&1; then
        have_text "nvs is 16 KiB at 0xd000" "$PART_CSV" \
            'nvs,data,nvs,0xd000,16K,'
        have_text "phy_init is 4 KiB at 0x11000" "$PART_CSV" \
            'phy_init,data,phy,0x11000,4K,'
        have_text "m4keys is 4 KiB encrypted at 0x12000" "$PART_CSV" \
            'm4keys,data,undefined,0x12000,4K,encrypted'
        have_text "m4ds is 4 KiB encrypted at 0x13000" "$PART_CSV" \
            'm4ds,data,undefined,0x13000,4K,encrypted'
        have_text "factory is 3 MiB at 0x20000" "$PART_CSV" \
            'factory,app,factory,0x20000,3M,'
        if grep -Eq '^m4keys,data,undefined,0x12000,4K,encrypted$' "$PART_CSV" &&
            grep -Eq '^m4ds,data,undefined,0x13000,4K,encrypted$' "$PART_CSV"; then
            pass "both secret partitions carry the encrypted flag"
        else
            fail "a secret partition is not 4 KiB encrypted data/undefined"
        fi
        if grep -Eq '^(otadata|ota_0|ota_1),' "$PART_CSV"; then
            fail "an OTA partition exists in a qualification-only layout"
        else
            pass "no OTA partitions in the qualification layout"
        fi
    else
        fail "partition table could not be decoded"
    fi
    rm -f "$PART_CSV"
else
    fail "partition-table.bin is missing"
fi

# -------------------------------------------------------- partition geometry
if [ -f "$SDKCONFIG" ]; then
    have_text "partition table offset is 0xC000" "$SDKCONFIG" \
        'CONFIG_PARTITION_TABLE_OFFSET=0xC000'
    have_text "partition table is partitions.secure.csv" "$SDKCONFIG" \
        'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.secure.csv"'
fi
BOOTLOADER_BIN="$BUILD_DIR/bootloader/bootloader.bin"
APP_BIN="$BUILD_DIR/m4_dsign_qualification.bin"
if [ -f "$BOOTLOADER_BIN" ]; then
    BL_BYTES=$(stat -c '%s' "$BOOTLOADER_BIN")
    MARGIN=$((PARTITION_TABLE_OFFSET - BL_BYTES))
    if [ "$MARGIN" -ge "$MIN_BOOTLOADER_MARGIN" ]; then
        pass "signed bootloader leaves $MARGIN bytes of margin"
    else
        fail "signed bootloader margin is $MARGIN bytes, below $MIN_BOOTLOADER_MARGIN"
    fi
else
    fail "bootloader.bin is missing"
fi
if [ -f "$APP_BIN" ]; then
    APP_BYTES=$(stat -c '%s' "$APP_BIN")
    if [ "$APP_BYTES" -le "$FACTORY_BYTES" ]; then
        pass "application fits the 3 MiB factory partition"
    else
        fail "application is $APP_BYTES bytes, larger than $FACTORY_BYTES"
    fi
else
    fail "application image is missing"
fi

# ------------------------------------------------------------ source constants
have_text "m4ds record width is 1604 bytes" "$MAIN_DIR/m4q_flash.h" \
    '#define M4Q_DS_RECORD_BYTES 1604u'
have_text "m4ds stored width is 1616 bytes" "$MAIN_DIR/m4q_flash.h" \
    '#define M4Q_DS_STORED_BYTES 1616u'
have_text "partition width is 4096 bytes" "$MAIN_DIR/m4q_flash.h" \
    '#define M4Q_PARTITION_BYTES 4096u'
have_text "KEY2 uses HMAC_UP" "$MAIN_DIR/m4q_efuse.c" \
    'ESP_EFUSE_KEY_PURPOSE_HMAC_UP'
have_text "KEY3 uses purpose 7" "$MAIN_DIR/m4q_efuse.c" \
    'ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE'
have_text "K_state label is the frozen label" "$MAIN_DIR/m4q_test_key.h" \
    '#define M4Q_LABEL_STATE "m4/provisioning-state/v1"'
have_text "K_wrap label is the frozen label" "$MAIN_DIR/m4q_test_key.h" \
    '#define M4Q_LABEL_UNWRAP "m4/unwrap-key/v1"'
have_text "K_floor label is the frozen label" "$MAIN_DIR/m4q_test_key.h" \
    '#define M4Q_LABEL_FLOOR "m4/version-floor/v1"'

# ------------------------------------------------------------ rng entropy
IDENTITY_BODY=$(sed -n '/^static bool identity_run(void)/,/^bool m4q_engine_encrypt/p' \
    "$MAIN_DIR/m4q_engine.c")
if printf '%s\n' "$IDENTITY_BODY" | grep -Fq -- 'm4q_key_generate()' &&
    printf '%s\n' "$IDENTITY_BODY" | grep -Fq -- 'm4q_flash_seal_unwrap()' &&
    printf '%s\n' "$IDENTITY_BODY" | grep -Fq -- 'm4q_random(g.hmac_key' &&
    grep -A20 '^bool m4q_engine_identity(void)' "$MAIN_DIR/m4q_engine.c" |
        grep -Fq -- 'bootloader_random_enable();' &&
    grep -A20 '^bool m4q_engine_identity(void)' "$MAIN_DIR/m4q_engine.c" |
        grep -Fq -- 'bootloader_random_disable();'; then
    pass "the identity stage generates keys inside an entropy window"
else
    fail "the identity stage does not bracket key generation with an entropy window"
fi
have_text "the application requires the bootloader entropy API" \
    "$MAIN_DIR/CMakeLists.txt" 'bootloader_support'
have_text "the adapter requires the bootloader entropy API" \
    "$COMPONENTS/m4_dsign_qual/CMakeLists.txt" 'bootloader_support'

# The entropy source is not reference counted. Exactly one enable and one
# disable per file, and no nested owner, is what makes the window safe.
for rel in "test_apps/m4_dsign_qualification/main/m4q_engine.c" \
           "components/m4_dsign_qual/m4_dsign_device.c"; do
    file="$APP_DIR/../.."
    file="$file/$rel"
    if [ "$(grep -c 'bootloader_random_enable();' "$file")" -eq 1 ] &&
        [ "$(grep -c 'bootloader_random_disable();' "$file")" -eq 1 ]; then
        pass "exactly one entropy window in $rel"
    else
        fail "expected one entropy enable and one disable in $rel"
    fi
done

# The qualification application has its own stage-5 path. It must not call the
# adapter or the frozen core, or the windows would nest.
if grep -Eq 'm4_dsign_device_run\(|m4_dsign_run\(' "$MAIN_DIR"/*.c; then
    fail "the qualification application calls the adapter or core inside stage 5"
else
    pass "stage 5 does not call the adapter or the frozen core"
fi

# No other component may open an entropy window around either path. Count
# calls in C sources only: the adapter header documents the ownership contract
# and is expected to name the API.
NESTED=$(grep -rl 'bootloader_random_enable();' \
    "$COMPONENTS" "$APP_DIR/main" --include='*.c' |
    grep -v 'm4_dsign_device.c' | grep -v 'm4q_engine.c')
if [ -z "$NESTED" ]; then
    pass "no other source opens a nested entropy window"
else
    fail "unexpected entropy owner: $NESTED"
fi

# The ESP32-S3 RNG uses the SAR ADC. The app and adapter must not use RF, ADC
# or I2S while the window is open.
if grep -Eq 'esp_wifi_|esp_bt_|esp_bluedroid|adc_oneshot_|adc_continuous_|adc1_|adc2_|i2s_' \
    "$MAIN_DIR"/*.c "$MAIN_DIR"/*.h \
    "$COMPONENTS/m4_dsign_qual"/*.c "$COMPONENTS/m4_dsign_qual"/include/*.h; then
    fail "an RF, ADC or I2S caller exists in the entropy-window sources"
else
    pass "no RF, ADC or I2S caller exists in the entropy-window sources"
fi

# The RSA callbacks draw directly from esp_fill_random. There is no DRBG or
# entropy context to seed or reseed in this path.
if grep -Eq 'mbedtls_ctr_drbg|mbedtls_entropy|mbedtls_hardware_poll' \
    "$MAIN_DIR"/*.c "$MAIN_DIR"/*.h \
    "$COMPONENTS/m4_dsign_qual"/*.c "$COMPONENTS/m4_dsign_qual"/include/*.h; then
    fail "a DRBG or entropy context exists in the entropy-window sources"
else
    pass "the RSA callbacks use esp_fill_random directly with no DRBG context"
fi
have_text "the D_SIGN keygen passes the hardware RNG callback" \
    "$MAIN_DIR/m4q_crypto.c" 'mbedtls_rsa_gen_key(&key->rsa, esp_rng, NULL, 3072, 65537)'
have_text "the D_UNWRAP keygen passes the hardware RNG callback" \
    "$MAIN_DIR/m4q_flash.c" 'mbedtls_rsa_gen_key(rsa, esp_rng, NULL, 3072, 65537)'

# Ordering: enable, then the work, then disable.
if [ "$(grep -n 'bootloader_random_enable();' "$COMPONENTS/m4_dsign_qual/m4_dsign_device.c" | cut -d: -f1)" -lt \
     "$(grep -n 'm4_dsign_run(&ops' "$COMPONENTS/m4_dsign_qual/m4_dsign_device.c" | cut -d: -f1)" ] &&
    [ "$(grep -n 'm4_dsign_run(&ops' "$COMPONENTS/m4_dsign_qual/m4_dsign_device.c" | cut -d: -f1)" -lt \
     "$(grep -n 'bootloader_random_disable();' "$COMPONENTS/m4_dsign_qual/m4_dsign_device.c" | cut -d: -f1)" ]; then
    pass "the adapter orders enable, run, disable"
else
    fail "the adapter entropy window is not ordered enable, run, disable"
fi
if [ "$(grep -n 'bootloader_random_enable();' "$MAIN_DIR/m4q_engine.c" | cut -d: -f1)" -lt \
     "$(grep -n 'ok = identity_run();' "$MAIN_DIR/m4q_engine.c" | cut -d: -f1)" ] &&
    [ "$(grep -n 'ok = identity_run();' "$MAIN_DIR/m4q_engine.c" | cut -d: -f1)" -lt \
     "$(grep -n 'bootloader_random_disable();' "$MAIN_DIR/m4q_engine.c" | cut -d: -f1)" ]; then
    pass "the identity stage orders enable, work, disable"
else
    fail "the identity stage entropy window is not ordered enable, work, disable"
fi

# ------------------------------------------------------------- burn interlocks
have_text "armed build check exists" "$MAIN_DIR/m4q_engine.c" \
    'if (!armed_build())'
have_text "the source still documents the disarmed refusal" "$MAIN_DIR/m4q_engine.c" \
    'M4Q_ALLOW_IRREVERSIBLE=0'
if [ "$(grep -c 'esp_efuse_write_key(' "$MAIN_DIR/m4q_efuse.c")" -eq 2 ]; then
    pass "exactly two per-block key writes exist (KEY2, KEY3)"
else
    fail "expected exactly two esp_efuse_write_key() calls"
fi
absent_text "no combined multi-key burn helper" "$MAIN_DIR/m4q_efuse.c" \
    'esp_efuse_write_keys('
for file in "$MAIN_DIR"/*.c; do
    if [ "$(basename "$file")" = "m4q_efuse.c" ]; then
        continue
    fi
    if grep -Fq -- 'esp_efuse_write_key(' "$file" ||
        grep -Fq -- 'esp_efuse_write_field_bit(' "$file"; then
        fail "eFuse write outside m4q_efuse.c: $(basename "$file")"
    fi
done
pass "no eFuse write outside m4q_efuse.c"

# --------------------------------------------------------------- stage order
STAGE_ORDER=$(
    grep -nE 'bool m4q_engine_(inspect|preflight|key2_burn|kat|identity|encrypt|pending|key3_burn|protect_burn|sign|ready)\(' \
        "$MAIN_DIR/m4q_engine.c" | cut -d: -f1
)
if [ "$(printf '%s\n' "$STAGE_ORDER" | wc -l)" -eq 11 ]; then
    if printf '%s\n' "$STAGE_ORDER" | awk 'NR==1{p=$1;next} $1<=p{exit 1} {p=$1}' ; then
        pass "all eleven stage handlers appear in section 13.5 order"
    else
        fail "stage handlers are not in section 13.5 order"
    fi
else
    fail "expected eleven stage handlers, found $(printf '%s\n' "$STAGE_ORDER" | wc -l)"
fi

# ------------------------------------------------- no automatic provisioning
AUTO_CHECK=$(awk '
    /^void app_main\(void\)/ { in_main = 1 }
    in_main && /for \(;;\)/ { loop = 1 }
    in_main && /^}/ { exit }
    in_main && /m4q_engine_(key2_burn|key3_burn|protect_burn|identity|encrypt|pending|sign|ready)\(/ {
        if (!loop) { print "early:" NR; bad = 1 }
    }
    END { if (!bad) print "ok" }
' "$MAIN_DIR/main.c")
if [ "$AUTO_CHECK" = "ok" ]; then
    pass "app_main performs no staged or burn operation before the command loop"
else
    fail "app_main performs an operation before the command loop: $AUTO_CHECK"
fi

# ------------------------------------------------------------- secret output
SECRET_HITS=$(
    grep -nE 'm4q_console_print_hex\([^;]*(hmac_key|g\.params|params\.)' \
        "$MAIN_DIR"/*.c || true
    grep -nE 'fwrite\([^;]*(hmac_key|g\.params|g\.key)' "$MAIN_DIR"/*.c || true
    grep -nE 'printf\([^;]*%[0-9]*[sx][^;]*(hmac_key|g\.params|der_start)' \
        "$MAIN_DIR"/*.c || true
)
if [ -z "$SECRET_HITS" ]; then
    pass "no print path emits the private key, the HMAC key or plaintext DS operands"
else
    fail "a print path references secret material: $SECRET_HITS"
fi
if grep -Eq 'fwrite\((g\.pem|pem)' "$MAIN_DIR/m4q_engine.c" &&
    grep -Eq 'm4q_console_print_hex\("\[stage 10\] signature' \
        "$MAIN_DIR/m4q_engine.c"; then
    pass "the exported evidence is the public PEM and the signature only"
else
    fail "the public PEM and signature export path was not found"
fi

# ------------------------------------------------------- store authentication
have_text "pending records are HMAC sealed" "$MAIN_DIR/m4q_store.c" \
    'mbedtls_md_hmac'
have_text "sealed records are verified in constant time" "$MAIN_DIR/m4q_store.c" \
    'constant_time_equal'
have_text "K_state is derived from KEY2" "$MAIN_DIR/m4q_store.c" \
    'esp_hmac_calculate(HMAC_KEY2'
if grep -Eq 'nvs_set_blob\([^,]+, *(M4Q_KEY_PENDING|M4Q_KEY_READY|M4Q_KEY_FAULT)' \
    "$MAIN_DIR/m4q_store.c"; then
    pass "only the sealed pending, ready and fault records are persisted"
else
    fail "the sealed persistent records were not found"
fi
if grep -Fq -- 'M4_DSIGN_STEP_PENDING' "$MAIN_DIR/m4q_store.c" ||
    grep -Fq -- 'm4_dsign_pending_encode' "$MAIN_DIR/m4q_store.c"; then
    pass "pending encoding uses the frozen record layout"
else
    fail "pending encoding does not use the frozen layout"
fi

# ------------------------------------------------------------ reset and resume
have_text "reset refuses once KEY3 is burned" "$MAIN_DIR/m4q_engine.c" \
    'KEY3 is no longer blank'
have_text "resume reads the stored record" "$MAIN_DIR/m4q_engine.c" \
    'load_pending_and_record'
have_text "resume quarantines a mismatched stored record" "$MAIN_DIR/m4q_engine.c" \
    'M4_DSIGN_QUARANTINE'
if [ "$(grep -c 'm4q_encrypt_params(&g.params' "$MAIN_DIR/m4q_engine.c")" -eq 1 ]; then
    pass "DS parameters are encrypted in exactly one stage"
else
    fail "DS parameter encryption appears outside stage 6"
fi
have_text "m4ds tail is checked with a raw read" "$MAIN_DIR/m4q_flash.c" \
    'esp_partition_read_raw'

# -------------------------------------------------------------------- ASCII
python3 - "$APP_DIR" <<'PY'
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
bad = []
for path in sorted(root.rglob('*')):
    if not path.is_file():
        continue
    if any(part.startswith('build') or part == 'artifacts' for part in path.parts):
        continue
    if path.suffix not in {'.c', '.h', '.txt', '.csv', '.sh', '.md',
                           '.defaults', '.cmake'} and path.name != 'CMakeLists.txt':
        continue
    data = path.read_bytes()
    for offset, byte in enumerate(data):
        if byte > 0x7F:
            bad.append(f"{path.relative_to(root)} at byte {offset}")
            break
    if b'\xe2\x80\x94' in data:
        bad.append(f"{path.relative_to(root)} contains an em dash")
if bad:
    print("FAIL  ASCII-only check: " + "; ".join(bad))
    sys.exit(1)
print("PASS  all qualification sources are ASCII and contain no em dash")
PY
if [ $? -ne 0 ]; then
    FAILS=$((FAILS + 1))
fi
CHECKS=$((CHECKS + 1))

echo
echo "checks: $CHECKS  failures: $FAILS"
if [ "$FAILS" -ne 0 ]; then
    echo "STRUCTURAL CHECK (SECURE): FAIL"
    exit 1
fi
echo "STRUCTURAL CHECK (SECURE): PASS"
