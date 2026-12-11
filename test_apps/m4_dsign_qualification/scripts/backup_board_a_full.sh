#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Read the complete SPI flash of Board A and record a verifiable snapshot.
#
# This script is read-only with respect to the device. It never writes flash,
# never burns an eFuse, and never changes the boot mode. It is the last
# plaintext restore point before Secure Boot and flash encryption are enabled.
#
# It refuses Board B by MAC, refuses to overwrite an existing snapshot, and
# records the flash geometry, SHA-256, a device readback comparison, and a
# second independent read hash in a JSON sidecar.
#
# Usage:
#   source /home/dhruvk/esp/esp-idf-v5.4.4/export.sh
#   scripts/backup_board_a_full.sh
#
# Environment:
#   EXPECT_MAC   default 7c:e8:b1:b0:47:a4
#   OUT_DIR      default <offline-backup>
#   BAUD         default 921600
#   FORCE        1 to replace an existing snapshot (default 0)
#   SECOND_READ  1 to do a second full read and compare (default 1)

set -euo pipefail

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
EXPECT_MAC=${EXPECT_MAC:-7c:e8:b1:b0:47:a4}
OUT_DIR=${OUT_DIR:-<offline-backup>}
BAUD=${BAUD:-921600}
FORCE=${FORCE:-0}
SECOND_READ=${SECOND_READ:-1}

say() { printf '[backup] %s\n' "$*"; }
die() { printf '[backup] FAIL: %s\n' "$*" >&2; exit 1; }

command -v esptool.py >/dev/null 2>&1 || die "esptool.py not in PATH; source the ESP-IDF export script first"
command -v python3 >/dev/null 2>&1 || die "python3 not found"
command -v sha256sum >/dev/null 2>&1 || die "sha256sum not found"

mkdir -p "$OUT_DIR"

# Discover the port by MAC. The port number is not an identity.
PORTS=()
for p in /dev/ttyACM* /dev/ttyUSB*; do
    [ -e "$p" ] || continue
    mac=$(esptool.py --port "$p" read_mac 2>/dev/null \
        | awk -F'MAC: ' '/MAC:/{print $2; exit}' | tr -d ' \r\n' || true)
    say "port $p mac ${mac:-unknown}"
    if [ "$mac" = "$EXPECT_MAC" ]; then
        PORTS+=("$p")
    fi
done

[ "${#PORTS[@]}" -eq 1 ] || die "expected exactly one port with MAC $EXPECT_MAC, found ${#PORTS[@]}"
PORT=${PORTS[0]}
say "Board A on $PORT"

# Read the eFuse state. Refuse to label a post-security read as a plaintext
# restore point.
SUMMARY="$OUT_DIR/.efuse-before-backup.$$.json"
espefuse.py --port "$PORT" summary --format json > "$SUMMARY" 2>/dev/null \
    || die "could not read the eFuse summary"

read -r SB_EN CRYPT_RAW < <(python3 - "$SUMMARY" <<'PY'
import json, sys
raw = open(sys.argv[1], encoding="utf-8").read()
start = raw.find("{")
if start < 0:
    raise SystemExit("no JSON object in summary")
d = json.loads(raw[start:])
print(int(d["SECURE_BOOT_EN"]["raw_value"], 16),
      int(d["SPI_BOOT_CRYPT_CNT"]["raw_value"], 16))
PY
)
rm -f "$SUMMARY"

ENCRYPTED=0
CRYPT_POP=$(( (CRYPT_RAW & 1) + ((CRYPT_RAW >> 1) & 1) + ((CRYPT_RAW >> 2) & 1) ))
if [ "$SB_EN" -ne 0 ] || [ $(( CRYPT_POP % 2 )) -eq 1 ]; then
    ENCRYPTED=1
fi
if [ "$ENCRYPTED" -ne 0 ]; then
    say "WARNING: SECURE_BOOT_EN=$SB_EN SPI_BOOT_CRYPT_CNT=$CRYPT_RAW"
    say "This read is not a pre-security plaintext snapshot and cannot be used as one."
    [ "${ALLOW_ENCRYPTED:-0}" = "1" ] || die "set ALLOW_ENCRYPTED=1 only if you intend to archive a post-security read"
else
    say "pre-security state confirmed: SECURE_BOOT_EN=0 SPI_BOOT_CRYPT_CNT=$CRYPT_RAW"
fi

# Flash geometry. Trust the device, not the module label.
FLASH_ID=$(esptool.py --port "$PORT" flash_id 2>&1) || die "flash_id failed"
SIZE_TEXT=$(printf '%s\n' "$FLASH_ID" | awk -F'Detected flash size: ' '/Detected flash size:/{print $2; exit}' | tr -d ' \r\n')
[ -n "$SIZE_TEXT" ] || die "could not parse flash size from flash_id"
case "$SIZE_TEXT" in
    *GB) SIZE_BYTES=$(( ${SIZE_TEXT%GB} * 1024 * 1024 * 1024 )) ;;
    *MB) SIZE_BYTES=$(( ${SIZE_TEXT%MB} * 1024 * 1024 )) ;;
    *KB) SIZE_BYTES=$(( ${SIZE_TEXT%KB} * 1024 )) ;;
    *) die "unexpected flash size '$SIZE_TEXT'" ;;
esac
[ "$SIZE_BYTES" -gt 0 ] || die "flash size is zero"
SIZE_HEX=$(printf '0x%x' "$SIZE_BYTES")
END_HEX=$(printf '0x%x' $(( SIZE_BYTES - 1 )))
say "flash size $SIZE_BYTES bytes, range 0x0-$END_HEX"

MAC_ID=$(printf '%s' "$EXPECT_MAC" | tr -d ':')
BASE="board-a-${MAC_ID}-full-0x0-${SIZE_HEX}"
FINAL="$OUT_DIR/${BASE}.bin"

if [ -e "$FINAL" ] && [ "$FORCE" != "1" ]; then
    die "snapshot already exists: $FINAL (set FORCE=1 to replace)"
fi

TMP=$(mktemp -d "$OUT_DIR/.backup-tmp.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

say "reading full flash, pass 1"
esptool.py --port "$PORT" --baud "$BAUD" read_flash 0x0 "$SIZE_HEX" "$TMP/pass1.bin" \
    || die "pass 1 read failed"

HASH1=$(sha256sum "$TMP/pass1.bin" | awk '{print $1}')
say "pass 1 sha256 $HASH1"

say "verifying device contents against the file"
VERIFY_TEXT=$(esptool.py --port "$PORT" --baud "$BAUD" verify_flash 0x0 "$TMP/pass1.bin" 2>&1) \
    || { printf '%s\n' "$VERIFY_TEXT"; die "verify_flash failed"; }
printf '%s\n' "$VERIFY_TEXT" | tail -5 | sed 's/^/[backup]   /'

HASH2=""
if [ "$SECOND_READ" = "1" ]; then
    say "reading full flash, pass 2, for an independent hash"
    esptool.py --port "$PORT" --baud "$BAUD" read_flash 0x0 "$SIZE_HEX" "$TMP/pass2.bin" \
        || die "pass 2 read failed"
    HASH2=$(sha256sum "$TMP/pass2.bin" | awk '{print $1}')
    say "pass 2 sha256 $HASH2"
    [ "$HASH1" = "$HASH2" ] || die "pass 1 and pass 2 differ"
    rm -f "$TMP/pass2.bin"
fi

mv "$TMP/pass1.bin" "$FINAL"
( cd "$OUT_DIR" && sha256sum "${BASE}.bin" > "${BASE}.bin.sha256" )

python3 - "$FINAL" "$HASH1" "$HASH2" "$SIZE_BYTES" "$SIZE_HEX" "$END_HEX" \
    "$EXPECT_MAC" "$PORT" "$BAUD" "$SIZE_TEXT" "$VERIFY_TEXT" "$ENCRYPTED" "$SB_EN" "$CRYPT_RAW" <<'PY'
import datetime, hashlib, json, os, sys

(path, h1, h2, size, size_hex, end_hex, mac, port, baud,
 size_text, verify_text, encrypted, sb_en, crypt_raw) = sys.argv[1:]

record = {
    "schema": "m4-board-a-full-flash-snapshot/v1",
    "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "board": {
        "id": "Board A",
        "mac": mac,
        "module": "ESP32-S3-WROOM-1-N16R8",
        "port": port,
    },
    "device_state_at_read": {
        "secure_boot_en": int(sb_en),
        "spi_boot_crypt_cnt_raw": int(crypt_raw),
        # argv values are strings; bool("0") is True, so coerce first.
        "flash_encryption_enabled": bool(int(encrypted)),
        "pre_security_plaintext_point": not bool(int(encrypted)),
    },
    "range": {
        "start": "0x000000",
        "end": end_hex,
        "size_bytes": int(size),
        "size_hex": size_hex,
        "detected_flash_size": size_text,
    },
    "file": {
        "name": os.path.basename(path),
        "bytes": os.path.getsize(path),
        "sha256": h1,
        "sha256_sidecar": os.path.basename(path) + ".sha256",
    },
    "verification": {
        "device_verify_flash": "PASS",
        "second_read_sha256": h2 or None,
        "second_read_matches": (h1 == h2) if h2 else None,
        "baud": int(baud),
        "esptool_version": os.popen("esptool.py version 2>&1 | head -1").read().strip(),
    },
    "restore_note": (
        "This snapshot is a plaintext restore point only while Secure Boot and "
        "flash encryption are disabled. It is not a recovery image after 3B. "
        "The signed recovery set is the post-3B recovery path."
    ),
    "logs": {"verify_flash_tail": verify_text.strip().splitlines()[-5:]},
}
out = path[:-4] + "-metadata.json"
with open(out, "w", encoding="utf-8") as f:
    json.dump(record, f, indent=2, sort_keys=True)
    f.write("\n")
print(out)
PY

say "snapshot written: $FINAL"
say "sha256 file:      ${FINAL}.sha256"
say "metadata:         ${FINAL%.bin}-metadata.json"
say "no eFuse was written, no flash was written, no boot mode was changed"
