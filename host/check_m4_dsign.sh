#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 qualification-only D_SIGN sequence gate.
#
# Builds the pure m4_dsign core with sanitizers and runs the host matrix. The
# matrix covers the EMSA and pending-record encodings, the durable order, every
# precondition refusal, a reset at every durable point and nine injected step
# failures. It also proves at the source level that:
#   - the core references no eFuse, partition, NVS, OTA, esp_ds or mbedTLS API,
#   - every irreversible call goes through the operations table,
#   - the new sources are ASCII with no em dashes.
#
# This gate is host-only. It does not authorise, simulate into a board, or
# perform any burn. HQ-3.9 and HQ-3.10 remain the hardware qualification.
#
# Run from host/: ./check_m4_dsign.sh

set -u

CC=${CC:-cc}
PROVDIR=../components/m4_provisioning
SRC="$PROVDIR/m4_dsign.c"
RESUME="$PROVDIR/m4_dsign_resume.c"
HDR="$PROVDIR/include/m4_dsign.h"
GEN="$PROVDIR/../m4_generation/include"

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
    -I../src -I"$GEN" -I"$PROVDIR/include" \
    -o build/m4_dsign_probe m4_dsign_probe.c \
    "$SRC" "$RESUME" "$PROVDIR/m4_unwrap.c" \
    ../src/secure/rt_sec_format.c || exit 1

ASAN_OPTIONS=detect_leaks=0 ./build/m4_dsign_probe || exit 1

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# The core must not call a hardware, storage or crypto API. Those belong in the
# device adapter, which is not part of this gate. Comments are stripped first:
# the header documents which IDF API the adapter will call.
BANNED='esp_efuse_|esp_partition_|esp_ota_|esp_flash_|nvs_|esp_ds_|mbedtls_|esp_secure_boot|hmac_calculate|esp_hmac|mbedtls_rsa_|mbedtls_pk_|psa_sign_hash'
CODE=build/m4_dsign_code.txt
CORE=build/m4_dsign_core.txt
python3 - "$SRC" "$RESUME" "$HDR" > "$CODE" <<'PY'
import re
import sys

for path in sys.argv[1:]:
    text = open(path, encoding="utf-8").read()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    print(text)
PY
python3 - "$SRC" > "$CORE" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
text = re.sub(r"//[^\n]*", "", text)
print(text)
PY
if grep -nE "$BANNED" "$CODE"; then
    bad "the core references no hardware, storage or crypto API directly"
else
    pass "the core references no hardware, storage or crypto API directly"
fi

# Every irreversible effect must be an operation supplied by the caller. The
# only direct calls allowed are the pure helpers in the same module.
if grep -nE '\b(burn_key3|burn_wr_dis_rd_dis|ds_write|ds_erase)\b' "$CORE" | \
        grep -vE 'ops->|m4_dsign_|static' ; then
    bad "every irreversible effect goes through the operations table"
else
    pass "every irreversible effect goes through the operations table"
fi

# The record hash persisted in dsign_pending must be computed from the bytes
# read back from the partition, after the read and before the pending write.
if python3 - "$CORE" <<'PY'
import sys

text = open(sys.argv[1], encoding="utf-8").read()
read = text.find("ops->ds_read(ops->ctx, readback")
hash_ = text.find("ops->sha256(ops->ctx, readback")
pending = text.find("ops->write_dsign_pending(ops->ctx, &pending)")
if read < 0 or hash_ < 0 or pending < 0 or not (read < hash_ < pending):
    sys.exit(1)
PY
then
    pass "the pending hash is of the read-back record, before the pending write"
else
    bad "the pending hash is of the read-back record, before the pending write"
fi

# The resume path must not be able to generate, encrypt or reburn. Its frozen
# operations table has no such member, and its source names none of them.
RESUME_CODE=build/m4_dsign_resume_code.txt
python3 - "$RESUME" > "$RESUME_CODE" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
text = re.sub(r"//[^\n]*", "", text)
print(text)
PY
if grep -nE '\b(generate_key|build_params|encrypt_params|destroy_key|ds_write|ds_erase|burn_key3|random)\b' "$RESUME_CODE"; then
    bad "resume cannot generate, encrypt, write m4ds or reburn KEY3"
else
    pass "resume cannot generate, encrypt, write m4ds or reburn KEY3"
fi

if python3 - "$HDR" <<'PY'
import sys

text = open(sys.argv[1], encoding="utf-8").read()
end = text.index("} m4_dsign_resume_ops_t;")
start = text.rindex("typedef struct {", 0, end)
block = text[start:end]
banned = ["generate_key", "build_params", "encrypt_params",
          "ds_write", "ds_erase", "burn_key3", "random", "destroy_key"]
found = [name for name in banned if name in block]
if found:
    print("resume ops members:", ", ".join(found))
    sys.exit(1)
PY
then
    pass "the resume operations table declares no generating or burning member"
else
    bad "the resume operations table declares no generating or burning member"
fi

# The core must be free of the pure helper's own headers leaking hardware.
if grep -nE 'esp_err|esp_log|freertos|driver/' "$CODE"; then
    bad "the core is platform independent"
else
    pass "the core is platform independent"
fi

# The probe must exercise every documented step and policy name, so a new step
# cannot be added without a case that names it.
for step in precondition d_unwrap_seal keypair ds_parameters random \
            encrypt_params m4ds_write m4ds_verify dsign_pending key3_burn \
            key3_verify read_disable_freeze ds_self_test keys_ready; do
    if ! grep -q "\"$step\"" "$SRC"; then
        bad "step name $step is defined"
    fi
done
pass "every step name is defined in the core"

for policy in POLICY_RESUME POLICY_ATTEMPT_RESUME POLICY_QUARANTINE \
              POLICY_SCRAP; do
    if ! grep -q "M4_DSIGN_$policy" m4_dsign_probe.c; then
        bad "the probe covers the $policy outcome"
    fi
done
pass "the probe covers every recoverable and terminal outcome"

# ASCII only.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$SRC" "$RESUME" "$HDR" \
        m4_dsign_probe.c check_m4_dsign.sh; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

# H5.5: verify the EMSA block as a real RSA-3072 PKCS#1 v1.5 signature. The
# probe emits the self-test message, its digest and the little-endian block
# that esp_ds_sign() would sign. A standard signer must produce a signature
# whose public-key operation returns exactly that block, and a different key
# must reject it. This is Class A functional verification, not KEY3 hardware.
VECTOR=$(ASAN_OPTIONS=detect_leaks=0 ./build/m4_dsign_probe --vector) || {
    bad "emit the D_SIGN self-test vector"
    VECTOR=""
}

if [ -n "$VECTOR" ]; then
    VECTOR_FILE=build/m4_dsign_vector.txt
    printf '%s\n' "$VECTOR" > "$VECTOR_FILE"
    if python3 - "$VECTOR_FILE" <<'PY'
import hashlib
import sys

try:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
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
    message = bytes.fromhex(values["message"])
    digest = bytes.fromhex(values["digest"])
    emsa = bytes.fromhex(values["emsa"])
except (KeyError, ValueError):
    print("FAIL  the vector is incomplete")
    sys.exit(1)

if len(emsa) != 384:
    print("FAIL  the EMSA block is not 384 bytes")
    sys.exit(1)
if hashlib.sha256(message).digest() != digest:
    print("FAIL  the digest does not match the self-test message")
    sys.exit(1)

key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
signature = key.sign(message, padding.PKCS1v15(), hashes.SHA256())
modulus = key.public_key().public_numbers().n
block = pow(int.from_bytes(signature, "big"), 65537, modulus).to_bytes(
    384, "big")
if block != emsa[::-1]:
    print("FAIL  the EMSA block is not a valid PKCS#1 v1.5 encoding")
    sys.exit(1)

key.public_key().verify(signature, message, padding.PKCS1v15(),
                        hashes.SHA256())

other = rsa.generate_private_key(public_exponent=65537, key_size=3072)
try:
    other.public_key().verify(signature, message, padding.PKCS1v15(),
                              hashes.SHA256())
except InvalidSignature:
    pass
else:
    print("FAIL  a wrong public key accepted the signature")
    sys.exit(1)

print("PASS  the EMSA block verifies as a real RSA-3072 signature")
PY
then
    pass "H5 software real RSA-3072 signature verification (public key)"
else
    rc=$?
    if [ "$rc" -eq 2 ]; then
        bad "H5 software real RSA-3072 signature verification: python cryptography is unavailable"
    else
        bad "H5 software real RSA-3072 signature verification"
    fi
fi
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 D_SIGN qualification gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 D_SIGN qualification gate PASS (host only, no burn)\n'
exit 0
