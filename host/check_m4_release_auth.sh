#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 release authorization gate.
#
# Host only. Builds an M4RC chain and a release record with ephemeral RSA-3072
# test keys, then proves that the verifier rejects a wrong root, a moved pin,
# a mismatched generation, a tampered signature and a package mismatch. No
# production key, no model package write and no board is involved.
#
# Run from host/: ./check_m4_release_auth.sh

set -u

TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 ../tools/m4_release_auth.py self-test; then
    pass "the release-authorization negative fixtures pass"
else
    bad "the release-authorization negative fixtures pass"
fi

if python3 - "$TMP" <<'PY'
import pathlib
import sys

try:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
except ImportError:
    raise SystemExit("BLOCKED: python cryptography is unavailable")

root = pathlib.Path(sys.argv[1])
for name in ("p_root", "p_rel"):
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    (root / f"{name}.pem").write_text(key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption()).decode("ascii"))
    (root / f"{name}_pub.pem").write_text(key.public_key().public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo).decode("ascii"))
PY
then
    pass "the ephemeral RSA-3072 fixture keys are prepared"
else
    bad "the ephemeral RSA-3072 fixture keys are prepared"
fi

if python3 ../tools/m4_release_auth.py chain-build \
        --generation 1 --p-rel-pub "$TMP/p_rel_pub.pem" \
        --p-root-key "$TMP/p_root.pem" --out "$TMP/chain.bin" >/dev/null; then
    pass "the chain writer signs the P_REL key"
else
    bad "the chain writer signs the P_REL key"
fi

p_root_sha=$(python3 - "$TMP/p_root_pub.pem" <<'PY' 2>/dev/null || true
import hashlib
import pathlib
import sys

from cryptography.hazmat.primitives import serialization

key = serialization.load_pem_public_key(
    pathlib.Path(sys.argv[1]).read_bytes())
der = key.public_bytes(
    serialization.Encoding.DER,
    serialization.PublicFormat.SubjectPublicKeyInfo)
print(hashlib.sha256(der).hexdigest())
PY
)

if [ -n "$p_root_sha" ] && python3 ../tools/m4_release_auth.py chain-verify \
        --chain "$TMP/chain.bin" --p-root-pub "$TMP/p_root_pub.pem" \
        --p-root-sha256 "$p_root_sha" >/dev/null; then
    pass "the chain verifier accepts the writer output with the pinned root"
else
    bad "the chain verifier accepts the writer output with the pinned root"
fi

if python3 ../tools/m4_release_auth.py chain-verify \
        --chain "$TMP/chain.bin" --p-root-pub "$TMP/p_root_pub.pem" \
        --p-root-sha256 "00" >/dev/null 2>&1; then
    bad "the chain verifier rejects a malformed root pin"
else
    pass "the chain verifier rejects a malformed root pin"
fi

if python3 ../tools/m4_release_auth.py record-build \
        --model-id vector-model --model-version 1500 \
        --package-root "$(printf 'ab%.0s' $(seq 32))" \
        --p-rel-key "$TMP/p_rel.pem" --out "$TMP/record" >/dev/null; then
    pass "the record writer signs a generation-1 release"
else
    bad "the record writer signs a generation-1 release"
fi

if python3 ../tools/m4_release_auth.py record-verify \
        --record "$TMP/record" --p-rel-pub "$TMP/p_rel_pub.pem" \
        --chain "$TMP/chain.bin" --p-root-pub "$TMP/p_root_pub.pem" \
        --g-hw 0 --expect-model-id vector-model \
        --expect-model-version 1500 \
        --expect-package-root "$(printf 'ab%.0s' $(seq 32))" >/dev/null; then
    pass "the release verifier accepts a G=0 to G=1 advance"
else
    bad "the release verifier accepts a G=0 to G=1 advance"
fi

if python3 ../tools/m4_release_auth.py record-verify \
        --record "$TMP/record" --p-rel-pub "$TMP/p_rel_pub.pem" \
        --chain "$TMP/chain.bin" --p-root-pub "$TMP/p_root_pub.pem" \
        --g-hw 2 >/dev/null 2>&1; then
    bad "the release verifier rejects a revoked generation"
else
    pass "the release verifier rejects a revoked generation"
fi

if python3 ../tools/m4_release_auth.py record-verify \
        --record "$TMP/record" --p-rel-pub "$TMP/p_rel_pub.pem" \
        --chain "$TMP/chain.bin" --p-root-pub "$TMP/p_root_pub.pem" \
        --g-hw 0 --expect-model-id other-model >/dev/null 2>&1; then
    bad "the release verifier rejects a model id mismatch"
else
    pass "the release verifier rejects a model id mismatch"
fi

cp -a "$TMP/chain.bin" "$TMP/chain-tampered.bin"
python3 - "$TMP/chain-tampered.bin" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
data = bytearray(path.read_bytes())
data[-1] ^= 0x01
path.write_bytes(bytes(data))
PY
if python3 ../tools/m4_release_auth.py chain-verify \
        --chain "$TMP/chain-tampered.bin" \
        --p-root-pub "$TMP/p_root_pub.pem" >/dev/null 2>&1; then
    bad "the chain verifier rejects a tampered signature"
else
    pass "the chain verifier rejects a tampered signature"
fi

cp -a "$TMP/record" "$TMP/record-tampered"
python3 - "$TMP/record-tampered/release-record.sig" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
data = bytearray(path.read_bytes())
data[0] ^= 0x01
path.write_bytes(bytes(data))
PY
if python3 ../tools/m4_release_auth.py record-verify \
        --record "$TMP/record-tampered" \
        --p-rel-pub "$TMP/p_rel_pub.pem" >/dev/null 2>&1; then
    bad "the release verifier rejects a tampered signature"
else
    pass "the release verifier rejects a tampered signature"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' ../tools/m4_release_auth.py; then
    bad "the release-authorization tooling is ASCII only"
else
    pass "the release-authorization tooling is ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' ../tools/m4_release_auth.py; then
    bad "the release-authorization tooling carries no private key material"
else
    pass "the release-authorization tooling carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 release authorization gate PASS\n'
else
    printf '\nM4-I3 release authorization gate FAIL\n'
fi
exit "$fail"
