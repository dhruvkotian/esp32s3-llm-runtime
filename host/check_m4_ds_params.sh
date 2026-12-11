#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 DS parameter conversion gate.
#
# Builds the pure m4_ds_params core with sanitizers and compares it
# byte-for-byte against two vectors generated from the pinned Espressif
# reference (espressif/esp_secure_cert_mgr@59cb5cc,
# tools/esp_secure_cert/configure_ds.py, calculate_rsa_ds_params).
#
# It also proves at the source level that the core references no eFuse,
# partition, NVS, OTA, esp_ds, mbedTLS or ESP-IDF error API, and that the new
# sources are ASCII with no em dashes.
#
# This gate is host-only. It does not touch a board, a key slot or the DS
# peripheral. Hardware agreement of esp_ds_encrypt_params() and esp_ds_sign()
# is HQ-3.10.
#
# Run from host/: ./check_m4_ds_params.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
SRC="$PROVDIR/m4_ds_params.c"
HDR="$PROVDIR/include/m4_ds_params.h"
PROBE=m4_ds_params_probe.c
VECTOR=m4_ds_params_vector.h
REF=../tools/m4_ds_params_ref.py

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
    -o build/m4_ds_params_probe "$PROBE" "$SRC" \
    ../src/secure/rt_sec_format.c || exit 1

failed=0
output=$(./build/m4_ds_params_probe) || failed=1
printf '%s\n' "$output"

if [ "$failed" -ne 0 ] || ! printf '%s\n' "$output" | \
   grep -qE '^[0-9]+ checks, 0 failure\(s\)$'; then
    echo "FAIL  the host matrix reported a failure"
    exit 1
fi

if ! python3 "$REF" --check; then
    echo "FAIL  the committed vector does not match the pinned reference"
    exit 1
fi

# The recorded reference run must name the pinned commit and carry the same
# operand digest as the fixtures. It is consistency evidence, not a witness.
if ! python3 - ../logs/m4/gate3-readiness/ds-params <<'PY'
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
record = json.loads((root / "reference-run.json").read_text())
if record.get("reference", {}).get("commit") != \
        "59cb5cce6c63424735393fbbe867b978a69d8cad":
    raise SystemExit("the recorded reference commit is not the pinned one")
vectors = {row["fixture"]: row for row in record.get("vectors", [])}
for name in ("rsa3072.json", "boundary4096.json"):
    fixture = json.loads((root / name).read_text())
    row = vectors.get(name)
    if row is None:
        raise SystemExit(f"the record has no row for {name}")
    if row["operand_sha256"] != fixture["expected"]["operand_sha256"]:
        raise SystemExit(f"the record operand digest differs for {name}")
PY
then
    echo "FAIL  the recorded reference run is not consistent with the fixtures"
    exit 1
fi
echo "PASS  the recorded reference run names the pinned commit and matches"

# The core must stay pure. It may include only its own header and the C
# standard library. Comments are stripped first: the header documents which
# IDF API the device adapter will call.
BANNED='esp_efuse_|esp_partition_|esp_ota_|esp_flash_|nvs_|esp_ds_|mbedtls_|esp_secure_boot|hmac_calculate|esp_hmac|esp_err'
CODE=build/m4_ds_params_code.txt
python3 - "$SRC" "$HDR" > "$CODE" <<'PY'
import re
import sys

for path in sys.argv[1:]:
    text = open(path, encoding="utf-8").read()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    print(text)
PY
if grep -nE "$BANNED" "$CODE"; then
    echo "FAIL  the core references a hardware, storage, OTA or crypto API"
    exit 1
fi
echo "PASS  the core references no hardware, storage, OTA or crypto API"

for file in "$SRC" "$HDR" "$PROBE" "$VECTOR" "$REF" \
            ../tools/m4_ds_params_reference_run.py \
            ../logs/m4/gate3-readiness/ds-params/*.json \
            ../logs/m4/gate3-readiness/ds-params/README.md; do
    if LC_ALL=C grep -nP '[^\x00-\x7F]' "$file"; then
        echo "FAIL  $file is not ASCII"
        exit 1
    fi
done
echo "PASS  the conversion sources and vectors are ASCII"

checks=$(printf '%s\n' "$output" | grep -oE '^[0-9]+ checks' | grep -oE '^[0-9]+')
echo "PASS  M4-I3 DS parameter gate ($checks checks, host only, no board)"
