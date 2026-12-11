#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Regression tests for structural_check_secure.sh.
#
# The test builds a hermetic secure-profile fixture, proves it passes with zero
# failures, then mutates each enforced property and proves the checker rejects
# it. Every option in secure_config_expectations.txt is exercised, including
# the armed macros, the Candidate A offsets, the encrypted flags, the bootloader
# header, the partition geometry and the forbidden options.
#
# Usage: scripts/test_structural_check_secure.sh

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$APP_DIR/../.." && pwd)
CHECKER="$APP_DIR/scripts/structural_check_secure.sh"
EXPECTATIONS="$APP_DIR/scripts/secure_config_expectations.txt"
IDF_PATH=${IDF_PATH:-}
GEN="$IDF_PATH/components/partition_table/gen_esp32part.py"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/m4-structural-secure.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); printf 'PASS  %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf 'FAIL  %s\n' "$1"; }

if [ ! -f "$GEN" ]; then
    echo "SKIP: gen_esp32part.py not found at $GEN" >&2
    exit 0
fi
if [ ! -x "$CHECKER" ]; then
    echo "FAIL: checker is not executable: $CHECKER" >&2
    exit 1
fi

# ---------------------------------------------------------------- base fixture
APP="$TMP/test_apps/m4_dsign_qualification"
mkdir -p "$APP"
tar -C "$APP_DIR" \
    --exclude='build*' --exclude='artifacts' --exclude='*.log' \
    -cf - . | tar -C "$APP" -xf -
ln -s "$REPO/components" "$TMP/components"

BASE_BUILD="$TMP/base-build"
mkdir -p "$BASE_BUILD/bootloader/config" "$BASE_BUILD/partition_table"

make_sdkconfig() {
    local out=$1
    : > "$out"
    while IFS= read -r raw || [ -n "$raw" ]; do
        line=${raw%%#*}
        line=$(printf '%s' "$line" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
        [ -z "$line" ] && continue
        case "$line" in
            !*) printf '# %s is not set\n' "${line#!}" >> "$out" ;;
            *=*) printf '%s\n' "$line" >> "$out" ;;
        esac
    done < "$EXPECTATIONS"
    cat >> "$out" <<'EOF'
CONFIG_ESPTOOLPY_FLASHSIZE="16MB"
CONFIG_SPI_FLASH_ENABLE_ENCRYPTED_READ_WRITE=y
CONFIG_APP_REPRODUCIBLE_BUILD=y
CONFIG_APP_EXCLUDE_PROJECT_VER_VAR=y
CONFIG_ESP_MAIN_TASK_STACK_SIZE=24576
EOF
}

make_sdkconfig "$BASE_BUILD/sdkconfig"

cat > "$BASE_BUILD/compile_commands.json" <<'EOF'
[
  {
    "directory": "/tmp",
    "command": "cc -DM4Q_ALLOW_IRREVERSIBLE=1 -DM4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1 -c main.c",
    "file": "main.c"
  }
]
EOF

cat > "$BASE_BUILD/bootloader/config/sdkconfig.h" <<'EOF'
#define CONFIG_SECURE_BOOT 1
#define CONFIG_SECURE_BOOT_V2_ENABLED 1
#define CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS 1
#define CONFIG_SECURE_FLASH_ENC_ENABLED 1
EOF

python3 "$GEN" "$APP/partitions.secure.csv" \
    "$BASE_BUILD/partition_table/partition-table.bin" >/dev/null
truncate -s $((0xb000)) "$BASE_BUILD/bootloader/bootloader.bin"
truncate -s $((0x61000)) "$BASE_BUILD/m4_dsign_qualification.bin"

run_checker() {
    M4_STRUCTURAL_COMPONENTS="$TMP/components" \
    M4_SECURE_EXPECTATIONS="$EXPECTATIONS" \
        "$CHECKER" "$1" > "$2" 2>&1
    echo $?
}

new_case() {
    local dir
    dir=$(mktemp -d "$TMP/case.XXXXXX")
    cp -a "$BASE_BUILD/." "$dir/"
    printf '%s\n' "$dir"
}

expect_reject() {
    local name=$1
    local build=$2
    local rc
    rc=$(run_checker "$build" "$TMP/out.txt")
    if [ "$rc" -eq 0 ]; then
        fail "$name (accepted)"
    elif grep -q '^FAIL  ' "$TMP/out.txt"; then
        pass "$name"
    else
        fail "$name (rejected without a FAIL line)"
    fi
}

# ------------------------------------------------------------ positive case
if [ "$(run_checker "$BASE_BUILD" "$TMP/out.txt")" -eq 0 ] &&
    grep -q 'STRUCTURAL CHECK (SECURE): PASS' "$TMP/out.txt"; then
    pass "secure fixture passes with zero failures"
else
    fail "secure fixture did not pass"
    sed -n '1,40p' "$TMP/out.txt" >&2
fi

# ------------------------------------------- every configured secure option
while IFS= read -r raw || [ -n "$raw" ]; do
    line=${raw%%#*}
    line=$(printf '%s' "$line" | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
    [ -z "$line" ] && continue
    case "$line" in
        !*)
            sym=${line#!}
            case_build=$(new_case)
            printf '%s=y\n' "$sym" >> "$case_build/sdkconfig"
            expect_reject "forbidden option is rejected: $sym" "$case_build"
            ;;
        *=*)
            sym=${line%%=*}
            case_build=$(new_case)
            sed -i "s|^${sym}=.*|# ${sym} is not set|" "$case_build/sdkconfig"
            expect_reject "missing mandatory option is rejected: $sym" "$case_build"
            ;;
    esac
done < "$EXPECTATIONS"

# ------------------------------------------------------ armed macro mutations
case_build=$(new_case)
sed -i 's/-DM4Q_ALLOW_IRREVERSIBLE=1/-DM4Q_ALLOW_IRREVERSIBLE=0/' \
    "$case_build/compile_commands.json"
expect_reject "disarmed M4Q_ALLOW_IRREVERSIBLE is rejected" "$case_build"

case_build=$(new_case)
sed -i 's/-DM4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1/-DM4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=0/' \
    "$case_build/compile_commands.json"
expect_reject "disarmed M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE is rejected" "$case_build"

case_build=$(new_case)
sed -i 's/ -DM4Q_ALLOW_IRREVERSIBLE=1//' "$case_build/compile_commands.json"
expect_reject "missing M4Q_ALLOW_IRREVERSIBLE is rejected" "$case_build"

# --------------------------------------------------- bootloader header options
for sym in CONFIG_SECURE_BOOT CONFIG_SECURE_BOOT_V2_ENABLED \
           CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS CONFIG_SECURE_FLASH_ENC_ENABLED; do
    case_build=$(new_case)
    sed -i "/#define ${sym} 1/d" "$case_build/bootloader/config/sdkconfig.h"
    expect_reject "bootloader header missing ${sym} is rejected" "$case_build"
done

# ------------------------------------------------------ partition mutations
mutate_partition() {
    local name=$1
    local csv_mutation=$2
    local case_build
    case_build=$(new_case)
    local csv="$TMP/case-partitions.csv"
    cp "$APP/partitions.secure.csv" "$csv"
    eval "$csv_mutation"
    if ! python3 "$GEN" "$csv" "$case_build/partition_table/partition-table.bin" >/dev/null 2>&1; then
        fail "$name (fixture CSV did not generate)"
        return
    fi
    expect_reject "$name" "$case_build"
}

mutate_partition "wrong m4keys offset is rejected" \
    "sed -i -e 's/0x12000/0x14000/' -e 's/0x13000/0x15000/' \"\$csv\""
mutate_partition "wrong m4ds offset is rejected" \
    "sed -i 's/0x13000/0x15000/' \"\$csv\""
mutate_partition "wrong factory offset is rejected" \
    "sed -i 's/0x20000/0x40000/' \"\$csv\""
mutate_partition "missing m4keys encrypted flag is rejected" \
    "sed -i 's/^m4keys,   data, undefined, 0x12000, 0x1000, encrypted/m4keys,   data, undefined, 0x12000, 0x1000,/' \"\$csv\""
mutate_partition "missing m4ds encrypted flag is rejected" \
    "sed -i 's/^m4ds,     data, undefined, 0x13000, 0x1000, encrypted/m4ds,     data, undefined, 0x13000, 0x1000,/' \"\$csv\""
mutate_partition "an OTA partition is rejected" \
    "printf 'otadata, data, ota, 0x320000, 0x2000,\\n' >> \"\$csv\""

# ------------------------------------------------------- geometry mutations
case_build=$(new_case)
truncate -s $((0xc001)) "$case_build/bootloader/bootloader.bin"
expect_reject "bootloader margin below 0x1000 is rejected" "$case_build"

case_build=$(new_case)
truncate -s $((0x300001)) "$case_build/m4_dsign_qualification.bin"
expect_reject "application larger than the factory slot is rejected" "$case_build"

case_build=$(new_case)
sed -i '/CONFIG_PARTITION_TABLE_OFFSET=0xC000/d' "$case_build/sdkconfig"
expect_reject "missing partition-table offset is rejected" "$case_build"

case_build=$(new_case)
sed -i 's/CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.secure.csv"/CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"/' \
    "$case_build/sdkconfig"
expect_reject "wrong secure partition CSV is rejected" "$case_build"

case_build=$(new_case)
sed -i '/CONFIG_ESPTOOLPY_FLASHSIZE="16MB"/d' "$case_build/sdkconfig"
expect_reject "missing 16 MB flash option is rejected" "$case_build"

case_build=$(new_case)
sed -i '/CONFIG_ESP_MAIN_TASK_STACK_SIZE=/d' "$case_build/sdkconfig"
expect_reject "missing task stack size is rejected" "$case_build"

# ---------------------------------------------------------------- summary
echo
echo "checks: $((PASS + FAIL))  failures: $FAIL"
if [ "$FAIL" -ne 0 ]; then
    echo "SECURE STRUCTURAL TEST: FAIL"
    exit 1
fi
echo "SECURE STRUCTURAL TEST: PASS"
