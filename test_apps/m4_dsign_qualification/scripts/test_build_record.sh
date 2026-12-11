#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Test build_record.sh secure mode without production keys or hardware.
#
# The secure build uses the recorded Candidate A layout: partition table at
# 0xC000, factory application at 0x20000, partitions.secure.csv. Because build
# signing is disabled for the test, the bootloader is unsigned and verifies
# nothing; this test covers the provenance chain and layout record only. It does
# not test a signed image or the eFuse plan.
#
# Usage: scripts/test_build_record.sh

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
TMPBASE=${TMPDIR:-/tmp/opencode}
mkdir -p "$TMPBASE"
TMPD=$(mktemp -d "$TMPBASE/m4-build-record-test.XXXXXX")
A="$APP_DIR/build-recordtest-a"
B="$APP_DIR/build-recordtest-b"
C="$APP_DIR/build-recordtest-c"
M="$APP_DIR/build-recordtest-m"
N="$APP_DIR/build-recordtest-n"
FAILS=0

cleanup() {
    rm -rf "$TMPD" "$A" "$B" "$C" "$M" "$N"
}
trap cleanup EXIT

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }

if ! command -v idf.py >/dev/null 2>&1; then
    echo "FAIL  ESP-IDF is not in the environment; source export.sh first"
    exit 1
fi

# Disable build signing only. The secure defaults already select the recorded
# Candidate A layout: CONFIG_PARTITION_TABLE_OFFSET=0xC000 and
# CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.secure.csv".
make_overlay() {
    local out=$1
    sed -e 's|^CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=.*|CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n|' \
        -e 's|^CONFIG_SECURE_BOOT_SIGNING_KEY=.*|CONFIG_SECURE_BOOT_SIGNING_KEY="unused-in-test"|' \
        "$APP_DIR/sdkconfig.secure.defaults" > "$out"
}

make_overlay "$TMPD/sdkconfig.secure"
make_overlay "$TMPD/sdkconfig.secure.mod"
# Change one option that is present in the effective configuration, so the
# derived effective hash must change. The AES128 choice alone is not a reliable
# probe because kconfgen can keep the selected default. Do not probe the
# read-protection option here: the bootloader check now treats that as a hard
# requirement, not an arbitrary value.
printf '\nCONFIG_ESP_MAIN_TASK_STACK_SIZE=28672\n' >> "$TMPD/sdkconfig.secure.mod"

# The production expectation file requires build signing. The test build has
# signing disabled, so replace that one line and keep every other check.
sed 's/^CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=y/CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n/' \
    "$APP_DIR/scripts/secure_config_expectations.txt" > "$TMPD/expect-test.txt"
: > "$TMPD/expect-empty.txt"

build_one() {
    local dir=$1 overlay=$2 log=$3
    rm -rf "$dir"
    if idf.py -B "$dir" \
        -DSDKCONFIG="$dir/sdkconfig" \
        -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;$overlay" \
        build >"$log" 2>&1; then
        return 0
    fi
    echo "FAIL  build $dir"
    tail -20 "$log"
    return 1
}

run_record() {
    local build=$1 overlay=$2 defaults=$3 expect=$4 out=$5
    BUILD_RECORD_SECURE=1 \
    BUILD_RECORD_DEFAULTS="$defaults" \
    BUILD_RECORD_OVERLAY="$overlay" \
    BUILD_RECORD_EXPECT="$expect" \
    BUILD_RECORD_CONFIG_JSON="${out%.txt}.config.json" \
        "$APP_DIR/scripts/build_record.sh" "$build" "$out"
}

json_hash() {
    python3 - "$1" "$2" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
print(data["configuration_sha256"][sys.argv[2]])
PY
}

json_image_hash() {
    python3 - "$1" "$2" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
print(data["output_images"][sys.argv[2]]["sha256"])
PY
}

json_layout() {
    python3 - "$1" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
layout = data["partition_layout"]
print(layout["partition_table_offset"], layout["partition_csv"]["sha256"],
      layout["partition_csv"]["path"])
PY
}

json_margin() {
    python3 - "$1" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
margin = data["bootloader_margin"]
verdict = "ge" if margin["margin_bytes"] >= margin["minimum_required_bytes"] else "lt"
print(margin["minimum_required_bytes"], verdict, margin["check"])
PY
}

json_bootloader_config() {
    python3 - "$1" <<'PY'
import json
import re
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
entry = data["configuration"]["bootloader_effective_sdkconfig"]
ok = bool(re.fullmatch(r"[0-9a-f]{64}", str(entry.get("sha256", ""))))
opts = entry.get("required_options", {})
want = [
    "CONFIG_SECURE_BOOT",
    "CONFIG_SECURE_BOOT_V2_ENABLED",
    "CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS",
    "CONFIG_SECURE_FLASH_ENC_ENABLED",
]
if any(opts.get(k) != 1 for k in want):
    ok = False
print("ok" if ok else "bad", entry.get("path", ""))
PY
}

echo "== clean builds =="
build_one "$A" "$TMPD/sdkconfig.secure" "$TMPD/build-a.log" || exit 1
build_one "$B" "$TMPD/sdkconfig.secure" "$TMPD/build-b.log" || exit 1
pass "two clean builds completed"

echo "== records =="
if run_record "$A" "$TMPD/sdkconfig.secure" "$APP_DIR/sdkconfig.secure.defaults" \
    "$TMPD/expect-test.txt" "$TMPD/record-a.txt" >/dev/null; then
    pass "record A written"
else
    fail "record A failed"
fi
if run_record "$B" "$TMPD/sdkconfig.secure" "$APP_DIR/sdkconfig.secure.defaults" \
    "$TMPD/expect-test.txt" "$TMPD/record-b.txt" >/dev/null; then
    pass "record B written"
else
    fail "record B failed"
fi

if [ -f "$TMPD/record-a.config.json" ] && [ -f "$TMPD/record-b.config.json" ]; then
    for key in sdkconfig_secure_defaults sdkconfig_secure effective_sdkconfig bootloader_effective_sdkconfig; do
        HA=$(json_hash "$TMPD/record-a.config.json" "$key")
        HB=$(json_hash "$TMPD/record-b.config.json" "$key")
        if [ "$HA" = "$HB" ]; then
            pass "reproducible $key hash"
        else
            fail "non-reproducible $key hash"
        fi
    done
    for image in application bootloader partition_table; do
        HA=$(json_image_hash "$TMPD/record-a.config.json" "$image")
        HB=$(json_image_hash "$TMPD/record-b.config.json" "$image")
        if [ "$HA" = "$HB" ]; then
            pass "reproducible $image image"
        else
            fail "non-reproducible $image image"
        fi
    done
    LA=$(json_layout "$TMPD/record-a.config.json")
    LB=$(json_layout "$TMPD/record-b.config.json")
    if [ "$LA" = "$LB" ]; then
        pass "reproducible partition layout record"
    else
        fail "non-reproducible partition layout record"
    fi
    case "$LA" in
        0xC000\ *) pass "partition table offset is 0xC000" ;;
        *) fail "unexpected partition table offset: $LA" ;;
    esac
    case "$LA" in
        *partitions.secure.csv) pass "partition CSV is partitions.secure.csv" ;;
        *) fail "unexpected partition CSV: $LA" ;;
    esac
    if grep -q "  partitions.secure.csv$" "$TMPD/record-a.txt"; then
        pass "secure partition CSV is in the source manifest"
    else
        fail "secure partition CSV is missing from the source manifest"
    fi
    SUM_PATHS=$(python3 - "$TMPD/record-a.config.json" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="ascii") as f:
    data = json.load(f)
for line in data["sha256sums"]:
    print(line.split("  ", 1)[1])
PY
    )
    if printf '%s\n' "$SUM_PATHS" | grep -qxF "$APP_DIR/partitions.secure.csv"; then
        pass "secure partition CSV is in sha256sums"
    else
        fail "secure partition CSV is missing from sha256sums"
    fi

    MA=$(json_margin "$TMPD/record-a.config.json")
    MB=$(json_margin "$TMPD/record-b.config.json")
    if [ "$MA" = "$MB" ]; then
        pass "reproducible bootloader margin record"
    else
        fail "non-reproducible bootloader margin record"
    fi
    case "$MA" in
        4096\ ge\ PASS) pass "bootloader margin meets the 0x1000 minimum" ;;
        *) fail "unexpected bootloader margin record: $MA" ;;
    esac
    if grep -q "^bootloader_margin$" "$TMPD/record-a.txt"; then
        pass "bootloader_margin block is in the record"
    else
        fail "bootloader_margin block is missing from the record"
    fi
    BC=$(json_bootloader_config "$TMPD/record-a.config.json")
    case "$BC" in
        ok\ *bootloader/config/sdkconfig.h)
            pass "bootloader effective configuration is recorded and hashed" ;;
        *) fail "unexpected bootloader configuration record: $BC" ;;
    esac
    if grep -q "^  bootloader_required_options: CONFIG_SECURE_BOOT=1 CONFIG_SECURE_BOOT_V2_ENABLED=1 CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=1 CONFIG_SECURE_FLASH_ENC_ENABLED=1$" "$TMPD/record-a.txt"; then
        pass "bootloader required options are recorded with their values"
    else
        fail "bootloader required option values are missing from the record"
    fi
else
    fail "record JSON missing"
fi

echo "== overlay sensitivity =="
build_one "$C" "$TMPD/sdkconfig.secure.mod" "$TMPD/build-c.log" || exit 1
if run_record "$C" "$TMPD/sdkconfig.secure.mod" "$APP_DIR/sdkconfig.secure.defaults" \
    "$TMPD/expect-empty.txt" "$TMPD/record-c.txt" >/dev/null; then
    pass "record C written with a modified overlay"
else
    fail "record C failed"
fi
HA_OVERLAY=$(json_hash "$TMPD/record-a.config.json" sdkconfig_secure)
HC_OVERLAY=$(json_hash "$TMPD/record-c.config.json" sdkconfig_secure)
HA_EFFECTIVE=$(json_hash "$TMPD/record-a.config.json" effective_sdkconfig)
HC_EFFECTIVE=$(json_hash "$TMPD/record-c.config.json" effective_sdkconfig)
[ "$HA_OVERLAY" != "$HC_OVERLAY" ] && pass "overlay hash changes" || fail "overlay hash did not change"
[ "$HA_EFFECTIVE" != "$HC_EFFECTIVE" ] && pass "effective hash changes" || fail "effective hash did not change"

echo "== defaults sensitivity =="
cp "$APP_DIR/sdkconfig.secure.defaults" "$TMPD/defaults.mod"
printf '\n# test-only comment\n' >> "$TMPD/defaults.mod"
if run_record "$A" "$TMPD/sdkconfig.secure" "$TMPD/defaults.mod" \
    "$TMPD/expect-empty.txt" "$TMPD/record-d.txt" >/dev/null; then
    pass "record D written with a modified defaults file"
else
    fail "record D failed"
fi
HD_DEFAULTS=$(json_hash "$TMPD/record-d.config.json" sdkconfig_secure_defaults)
HD_OVERLAY=$(json_hash "$TMPD/record-d.config.json" sdkconfig_secure)
HD_EFFECTIVE=$(json_hash "$TMPD/record-d.config.json" effective_sdkconfig)
[ "$HD_DEFAULTS" != "$(json_hash "$TMPD/record-a.config.json" sdkconfig_secure_defaults)" ] \
    && pass "defaults hash changes" || fail "defaults hash did not change"
[ "$HD_OVERLAY" = "$HA_OVERLAY" ] && pass "overlay hash unchanged" || fail "overlay hash changed"
[ "$HD_EFFECTIVE" = "$HA_EFFECTIVE" ] && pass "effective hash unchanged" || fail "effective hash changed"

echo "== missing file fails =="
if BUILD_RECORD_SECURE=1 \
    BUILD_RECORD_OVERLAY="$TMPD/does-not-exist" \
    BUILD_RECORD_EXPECT="$TMPD/expect-test.txt" \
    "$APP_DIR/scripts/build_record.sh" "$A" "$TMPD/record-missing.txt" \
    >"$TMPD/missing.log" 2>&1; then
    fail "missing overlay was accepted"
else
    pass "missing overlay rejected"
fi

echo "== bootloader margin policy =="
cp -a "$A" "$M"
# 0xBC00 leaves 0x400 (1024) bytes below the 0xC000 table, below the 0x1000
# minimum. Padding the copy tests the policy without weakening the constant.
truncate -s 48128 "$M/bootloader/bootloader.bin"
if run_record "$M" "$TMPD/sdkconfig.secure" "$APP_DIR/sdkconfig.secure.defaults" \
    "$TMPD/expect-test.txt" "$TMPD/record-margin.txt" >"$TMPD/margin.log" 2>&1; then
    fail "bootloader margin below 0x1000 was accepted"
else
    if grep -q "below the required 4096 bytes" "$TMPD/margin.log"; then
        pass "bootloader margin below 0x1000 rejected"
    else
        fail "margin failure had an unexpected message"
        tail -3 "$TMPD/margin.log"
    fi
fi

echo "== bootloader read-protection window policy =="
cp -a "$A" "$N"
# The read-protection option is a bootloader property. Remove it from the
# generated bootloader configuration and prove the record refuses the build.
sed -i 's/^#define CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS 1$/#define CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS 0/' \
    "$N/bootloader/config/sdkconfig.h"
if run_record "$N" "$TMPD/sdkconfig.secure" "$APP_DIR/sdkconfig.secure.defaults" \
    "$TMPD/expect-test.txt" "$TMPD/record-rddis.txt" >"$TMPD/rddis.log" 2>&1; then
    fail "a bootloader without ALLOW_EFUSE_RD_DIS was accepted"
else
    if grep -q "does not enable CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS" \
        "$TMPD/rddis.log"; then
        pass "a bootloader without ALLOW_EFUSE_RD_DIS is rejected"
    else
        fail "read-protection failure had an unexpected message"
        tail -3 "$TMPD/rddis.log"
    fi
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "build record test PASS"
    exit 0
fi
echo "build record test FAIL: $FAILS failure(s)"
exit 1
