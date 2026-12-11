#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H2 NVS qualification application gate.
#
# Host only. This gate does not run on a board and does not write flash. It
# checks that the qualification application exercises the real ESP-IDF NVS
# backend through the state port, that the required H2 cases are present, that
# no eFuse, partition, flash-driver or OTA access was added, and that the
# committed compile record matches the sources.
#
# A passing gate is not an H2 hardware result. H2 needs the application to run
# on a sacrificial board and the serial transcript to be captured and reviewed.
#
# Run from host/: ./check_m4_state_port_qual.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
APP="$REPO/test_apps/m4_state_port_qualification"
MAIN="$APP/main/main.c"
APP_CMAKE="$APP/CMakeLists.txt"
MAIN_CMAKE="$APP/main/CMakeLists.txt"
DEFAULTS="$APP/sdkconfig.defaults"
PARTITIONS="$APP/partitions.csv"
BUILD_TOOL="$REPO/tools/m4_state_port_qual_build.py"
PORT="$REPO/components/m4_state_port/m4_state_port.c"
QUALIFICATION="$REPO/docs/M4-I3-HARDWARE-QUALIFICATION.md"
RUNBOOK="$REPO/docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md"
H2_LOG="$REPO/logs/m4/h2/README.md"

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
for path in "$MAIN" "$APP_CMAKE" "$MAIN_CMAKE" "$DEFAULTS" "$PARTITIONS" \
        "$BUILD_TOOL" "$APP/README.md"; do
    if [ -f "$path" ]; then
        pass "present: ${path#$REPO/}"
    else
        bad "missing: ${path#$REPO/}"
    fi
done

# --------------------------------------------------------------- real NVS ---
have "$MAIN" "nvs_flash_init" \
     "the application initialises the real NVS backend"
have "$MAIN" "nvs_open" "the application opens real NVS namespaces"
have "$MAIN" "nvs_get_blob" "the application reads real NVS blobs"
have "$MAIN" "nvs_set_blob" "the application writes a deliberate bad slot"
have "$MAIN" "nvs_commit" "the application commits its test writes"
have "$MAIN" "nvs_erase_all" "the application scopes cleanup to its namespaces"
have "$MAIN" "m4_state_port_init" "the application drives the real state port"
have "$MAIN" "m4_state_port_ops" "the application uses the port operations table"
have "$MAIN" "m4_state_advance" "the application commits state transitions"
have "$MAIN" "m4_state_boot" "the application resolves the boot state"
have "$MAIN" "esp_restart" "the application crosses a reset for durability"
have "$PORT" "nvs_set_blob" "the port writes the slot through NVS"

# ------------------------------------------------------------ test matrix ---
for name in \
    "nvs: an empty namespace boots blank" \
    "nvs: blank to keys_ready commits" \
    "nvs: two-slot consistency after two commits" \
    "nvs: both slot HMACs verify" \
    "nvs: a bad newest MAC falls back to the older valid slot" \
    "nvs: two bad MACs resolve to blank, not a trusted state" \
    "nvs: adoption repairs after both slots are lost" \
    "nvs: a refused backend write returns FAIL, not a silent success" \
    "life: production_active commits at G=1" \
    "life: a record ahead of the eFuse generation is refused" \
    "power: a cut after the slot write reports staged, not committed" \
    "power: the next boot adopts the written record" \
    "isolation: a write in namespace A is not visible in namespace B" \
    "callbacks: keys_ready is refused when no identity is present" \
    "callbacks: a failing identity digest blocks adoption" \
    "durability: keys_ready survives the reset at counter 1" \
    "durability: the slot HMAC verifies after the reset"; do
    if grep -Fq -- "$name" "$MAIN"; then
        pass "case present: $name"
    else
        bad "case present: $name"
    fi
done

# --------------------------------------------------------- forbidden access --
absent "$MAIN" "esp_efuse" "the application touches no eFuse"
absent "$MAIN" "esp_partition" "the application touches no partition"
absent "$MAIN" "esp_flash_" "the application touches no flash driver"
absent "$MAIN" "esp_ota" "the application touches no OTA state"
absent "$MAIN" "esp_hmac_calculate" \
     "the application derives K_state only through the port"
absent "$MAIN" "m4_keys" "the application touches no key store"
absent "$APP_CMAKE" "m4_ota_port" "the application links no OTA port"
absent "$MAIN_CMAKE" "m4_ota_port" "the application links no OTA port"
have "$MAIN_CMAKE" "m4_state_port" "the application links the state port"
have "$MAIN_CMAKE" "nvs_flash" "the application links NVS"
have "$DEFAULTS" "CONFIG_APP_REPRODUCIBLE_BUILD=y" \
     "the application builds reproducibly"
have "$DEFAULTS" "CONFIG_PARTITION_TABLE_CUSTOM=y" \
     "the application uses the dedicated test layout"
have "$PARTITIONS" "0x110000" \
     "the test layout gives the suite its own NVS partition"
absent "$PARTITIONS" "data, nvs,     0x9000" \
     "the test layout does not reuse the device NVS at 0x9000"
have "$PARTITIONS" "0x100000" \
     "the test layout gives the factory app a bounded region"

# -------------------------------------------------------------- docs link ---
have "$QUALIFICATION" "### 7.2 H2 NVS state persistence" \
     "the qualification procedure records the H2 application"
have "$QUALIFICATION" "test_apps/m4_state_port_qualification" \
     "the qualification procedure names the H2 application"
have "$QUALIFICATION" "STATE-PORT-QUAL: PASS" \
     "the qualification procedure names the H2 transcript verdict"
have "$QUALIFICATION" "two-slot consistency" \
     "the qualification procedure records the two-slot check"
have "$RUNBOOK" "## 2. H2 real NVS hardware sequence" \
     "the hardware runbook carries the H2 sequence"
have "$RUNBOOK" "Physical power interruption" \
     "the hardware runbook separates a physical power cut"
have "$RUNBOOK" "previous valid state survives" \
     "the hardware runbook records the H2 acceptance key"
have "$H2_LOG" "docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md" \
     "the H2 evidence placeholder points at the runbook"

# -------------------------------------------------------------- build record --
if python3 "$BUILD_TOOL" --check; then
    pass "the committed compile record matches the H2 application"
else
    bad "the committed compile record matches the H2 application"
fi

# ------------------------------------------------------------------- hygiene --
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$MAIN" "$APP_CMAKE" "$MAIN_CMAKE" \
        "$DEFAULTS" "$PARTITIONS" "$BUILD_TOOL"; then
    bad "the H2 application files are ASCII only"
else
    pass "the H2 application files are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$MAIN" "$BUILD_TOOL"; then
    bad "the H2 application carries no private key material"
else
    pass "the H2 application carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 H2 NVS qualification app gate PASS (compile only, no board)\n'
else
    printf '\nM4-I3 H2 NVS qualification app gate FAIL\n'
fi
exit "$fail"
