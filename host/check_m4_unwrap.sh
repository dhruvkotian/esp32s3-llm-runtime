#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 D_UNWRAP storage record gate.
#
# Builds the pure record module with sanitizers, runs the fixture matrix, and
# proves at the source level that the module has no flash, eFuse, NVS, OTA or
# mbedTLS dependency and no write, burn or espefuse symbol.
#
# It also cross-checks the header and AAD bytes against a real AES-256-GCM
# known-answer vector. The C probe prints the 28-byte header and 47-byte AAD;
# Python seals a fixed plaintext with that AAD and compares the ciphertext and
# tag with a committed vector.
#
# H4.3 compiles the same core against OpenSSL AES-256-GCM and runs the whole
# seal/open path, including the zeroed storage padding. Python reproduces that
# seal independently and compares the complete record byte for byte. This is
# host reference crypto, not the mbedTLS device adapter and not a hardware
# result.
#
# Run from host/: ./check_m4_unwrap.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
SRC="$PROVDIR/m4_unwrap.c"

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
    -I../src -I"$PROVDIR/include" \
    -o build/m4_unwrap_probe m4_unwrap_probe.c \
    $SRC ../src/secure/rt_sec_format.c || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_unwrap_probe || exit 1

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }
blocked() { printf 'BLOCKED  %s\n' "$1"; fail=1; }

# The host record module must not reference a hardware, storage or crypto
# library symbol.
if nm build/m4_unwrap_probe 2>/dev/null | \
        grep -qE 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash|mbedtls|esp_hmac|esp_random'; then
    bad "host record binary has no hardware or storage symbol"
    nm build/m4_unwrap_probe | \
        grep -E 'esp_efuse|esp_ota|esp_partition|nvs_|esp_flash|mbedtls|esp_hmac|esp_random' >&2
else
    pass "host record binary has no hardware or storage symbol"
fi

# The record module must stay free of hardware headers and error codes.
if grep -nE 'esp_efuse|esp_err|esp_flash|esp_ota|esp_partition|nvs_|esp_system|mbedtls|esp_hmac|esp_random' \
        "$SRC" "$PROVDIR/include/m4_unwrap.h"; then
    bad "record module is hardware independent"
else
    pass "record module is hardware independent"
fi

# No write, protect, commit, burn or flash API anywhere in the component.
BANNED='esp_efuse_write_field_blob|esp_efuse_write_field_bit|esp_efuse_write_block|esp_efuse_batch_write_begin|esp_efuse_batch_write_commit|esp_efuse_set_key_dis_write|esp_efuse_set_key_dis_read|esp_efuse_set_write_protect|esp_efuse_set_read_protect|esp_efuse_update_secure_version|esp_efuse_utility_write|esp_efuse_utility_burn|esp_ota_set_boot_partition|esp_ota_mark_app_valid_cancel_rollback|nvs_set|nvs_commit|nvs_erase|esp_partition_write|esp_partition_erase|esp_flash_write|espefuse'

# Strip line comments: the OTA model documents the IDF functions it mirrors.
STRIPPED=build/m4_unwrap_stripped
rm -rf "$STRIPPED"
mkdir -p "$STRIPPED"
for f in $(find "$PROVDIR" -type f \( -name '*.c' -o -name '*.h' \)); do
    sed 's://.*$::' "$f" > "$STRIPPED/$(basename "$f")"
done

if grep -nE "$BANNED" "$STRIPPED"/*.c "$STRIPPED"/*.h ; then
    bad "no write, burn, OTA or storage API in the component"
else
    pass "no write, burn, OTA or storage API in the component"
fi

# The new sources and the plan must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$SRC" "$PROVDIR/include/m4_unwrap.h" \
        m4_unwrap_probe.c m4_unwrap_gcm_probe.c check_m4_unwrap.sh \
        ../docs/M4-I3-PLAN.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

# Known-answer cross-check. The probe prints the header and AAD bytes; Python
# reproduces the AES-256-GCM seal and compares a committed vector.
VECTOR=$(ASAN_OPTIONS=detect_leaks=0 ./build/m4_unwrap_probe --vector) || {
    bad "emit the known-answer header and AAD"
    VECTOR=""
}
HEADER_HEX=$(printf '%s\n' "$VECTOR" | sed -n 's/^header //p')
AAD_HEX=$(printf '%s\n' "$VECTOR" | sed -n 's/^aad //p')

if python3 - "$HEADER_HEX" "$AAD_HEX" <<'EOF'
import sys

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError:
    print("BLOCKED  python cryptography is unavailable")
    sys.exit(2)

header_hex, aad_hex = sys.argv[1], sys.argv[2]
domain = b"m4/d-unwrap-blob/v1"
expected_header = bytes.fromhex(
    "4d345542"          # magic M4UB
    "0001"              # format_version 1
    "0001"              # device_key_generation 1
    "01"                # key_algorithm RSA-3072 PKCS#8
    "00"                # flags 0
    "000102030405060708090a0b"  # nonce 00..0b
    "0000"              # reserved 0
    "00000040")         # ciphertext_len 64

if header_hex != expected_header.hex():
    print(f"FAIL  header mismatch: {header_hex}")
    sys.exit(1)
if aad_hex != (domain + expected_header).hex():
    print(f"FAIL  AAD mismatch: {aad_hex}")
    sys.exit(1)

key = bytes(range(32))
nonce = bytes(range(12))
plain = bytes(((i * 13 + 7) & 0xFF) for i in range(64))
expected_ct = bytes.fromhex(
    "4016f735fead9779e23d1e1d1259c5a7543276cafb637a4e072bbce36ee98d28"
    "a6a46f327429e79a7bb856dbcbd7755299ddf113f16e6608e07bd31f0bc3d8d4")
expected_tag = bytes.fromhex("8ddafc555eaff25a61d00481164fe20a")

sealed = AESGCM(key).encrypt(nonce, plain, domain + expected_header)
if sealed != expected_ct + expected_tag:
    print("FAIL  AES-256-GCM known-answer mismatch")
    sys.exit(1)

try:
    AESGCM(key).decrypt(nonce, sealed, (domain + expected_header)[:-1] + b"X")
except Exception:
    pass
else:
    print("FAIL  a tampered AAD was accepted")
    sys.exit(1)

print("PASS  header and AAD match the AES-256-GCM known-answer vector")
EOF
then
    pass "AES-256-GCM known-answer cross-check"
else
    rc=$?
    if [ "$rc" -eq 2 ]; then
        blocked "AES-256-GCM known-answer: python cryptography is unavailable"
    else
        bad "AES-256-GCM known-answer cross-check"
    fi
fi

# H4.3 full-record KAT. Compile the same core against a real AES-256-GCM
# implementation (OpenSSL) and run the whole seal/open path: header, AAD,
# ciphertext, tag and zeroed storage padding. Python then reproduces the seal
# independently and compares the complete record byte for byte. This is host
# reference crypto, not the mbedTLS device adapter and not a hardware result.
if printf '#include <openssl/evp.h>\nint main(void){return 0;}\n' | \
        "$CC" -x c - -lcrypto -o /dev/null >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    if "$CC" $SAN -O1 -std=gnu11 -Wall -Wextra -Werror \
            -I../src -I"$PROVDIR/include" \
            -o build/m4_unwrap_gcm_probe m4_unwrap_gcm_probe.c \
            $SRC ../src/secure/rt_sec_format.c -lcrypto; then
        GCM=$(ASAN_OPTIONS=detect_leaks=0 ./build/m4_unwrap_gcm_probe) || {
            bad "full-record AES-256-GCM seal/open round trip"
            GCM=""
        }
        if [ -n "$GCM" ]; then
            printf '%s\n' "$GCM" > build/m4_unwrap_gcm_vector.txt
            if python3 - build/m4_unwrap_gcm_vector.txt <<'EOF'
import sys

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError:
    print("BLOCKED  python cryptography is unavailable")
    sys.exit(2)

values = {}
with open(sys.argv[1], encoding="utf-8") as handle:
    lines = handle.read().splitlines()
for line in lines:
    key, _, value = line.partition(" ")
    if key and value:
        values[key] = value

try:
    header = bytes.fromhex(values["header"])
    aad = bytes.fromhex(values["aad"])
    record = bytes.fromhex(values["record"])
    plain = bytes.fromhex(values["plain"])
except (KeyError, ValueError):
    print("FAIL  the full-record vector is incomplete")
    sys.exit(1)

domain = b"m4/d-unwrap-blob/v1"
if len(header) != 28 or len(aad) != 47:
    print("FAIL  the header or AAD length is wrong")
    sys.exit(1)
if aad != domain + header:
    print("FAIL  the AAD is not the domain followed by the header")
    sys.exit(1)

expected_plain = bytes(((i * 13 + 7) & 0xFF) for i in range(64))
if plain != expected_plain:
    print("FAIL  the plaintext does not match the fixed pattern")
    sys.exit(1)

sealed = AESGCM(bytes(range(32))).encrypt(bytes(range(12)), plain, aad)
l_blob = 28 + len(plain) + 16
l_stored = (l_blob + 15) & ~15
expected = header + sealed + b"\x00" * (l_stored - l_blob)
if record != expected:
    print("FAIL  the C record differs from the independent AES-256-GCM seal")
    sys.exit(1)

print("PASS  the full record matches an independent AES-256-GCM seal")
EOF
            then
                pass "H4 software full-record AES-256-GCM KAT (OpenSSL reference)"
            else
                rc=$?
                if [ "$rc" -eq 2 ]; then
                    blocked "H4 full-record AES-256-GCM: python cryptography is unavailable"
                else
                    bad "H4 software full-record AES-256-GCM KAT"
                fi
            fi
        fi
    else
        bad "build the OpenSSL AES-256-GCM probe"
    fi
else
    blocked "H4 full-record AES-256-GCM: OpenSSL headers are unavailable"
fi

# H4 software KAT: the K_wrap derivation rule and its domain. The public H1
# qualification root is used as test material, so this is Class A functional
# verification, not a production-root or hardware result. The device derives
# K_wrap through esp_hmac_calculate and never prints the value; this check
# pins the host-side rule that the device adapter must implement.
PORT_HDR="$PROVDIR/../m4_unwrap_port/include/m4_unwrap_port.h"
if [ -f "$PORT_HDR" ] && python3 - "$PORT_HDR" <<'EOF'
import hashlib
import hmac
import re
import sys

header = open(sys.argv[1], encoding="utf-8").read()
match = re.search(r'#define\s+M4_UNWRAP_PORT_KWRAP_DOMAIN\s+"([^"]+)"', header)
if not match:
    print("FAIL  K_wrap domain literal is missing")
    sys.exit(1)
domain = match.group(1).encode("ascii")
if domain != b"m4/unwrap-key/v1":
    print("FAIL  K_wrap domain is not m4/unwrap-key/v1")
    sys.exit(1)

root = bytes(range(32))
kwrap = hmac.new(root, domain, hashlib.sha256).hexdigest()
expected = ("f070582075b00e5cf33bb6c1a84d7088"
            "2931192918937c002271b8342e3fa796")
if kwrap != expected:
    print(f"FAIL  K_wrap KAT mismatch: {kwrap}")
    sys.exit(1)

kstate = hmac.new(root, b"m4/provisioning-state/v1", hashlib.sha256).hexdigest()
if kwrap == kstate:
    print("FAIL  K_wrap and K_state are not domain-separated")
    sys.exit(1)
print("PASS  K_wrap derivation matches the pinned KAT and is domain-separated")
EOF
then
    pass "H4 software K_wrap derivation KAT (public test root)"
else
    bad "H4 software K_wrap derivation KAT"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 D_UNWRAP gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 D_UNWRAP gate PASS\n'
exit 0
