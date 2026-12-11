#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning-record sidecar gate.
#
# Host only. Builds a record with an ephemeral RSA-3072 test key, verifies the
# sidecar set, and proves that the verifier rejects tampered bodies, a wrong
# key, a moved pin and a bad signature. No production key, no board and no
# irreversible operation is involved.
#
# Run from host/: ./check_m4_record.sh

set -u

TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 ../tools/m4_provisioning_record.py self-test; then
    pass "the provisioning-record negative fixtures pass"
else
    bad "the provisioning-record negative fixtures pass"
fi

if python3 ../tools/m4_identity.py self-test >/dev/null; then
    pass "the identity signature fixture still passes"
else
    bad "the identity signature fixture still passes"
fi

if python3 - "$TMP" <<'PY'
import json
import pathlib
import sys

sys.path.insert(0, "../tools")
import m4_manifest as mm

try:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
except ImportError:
    raise SystemExit("BLOCKED: python cryptography is unavailable")

root = pathlib.Path(sys.argv[1])
key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
(root / "p_rel.pem").write_text(key.private_bytes(
    serialization.Encoding.PEM,
    serialization.PrivateFormat.PKCS8,
    serialization.NoEncryption()).decode("ascii"))
(root / "p_rel_pub.pem").write_text(key.public_key().public_bytes(
    serialization.Encoding.PEM,
    serialization.PublicFormat.SubjectPublicKeyInfo).decode("ascii"))
body = mm.make_test_body(mm.make_test_blob())
(root / "body.json").write_text(json.dumps(body, indent=2, sort_keys=True))
PY
then
    pass "the CLI round-trip fixture is prepared"
else
    bad "the CLI round-trip fixture is prepared"
fi

if python3 ../tools/m4_provisioning_record.py build \
        --manifest "$TMP/body.json" --out "$TMP/record" \
        --p-rel-key "$TMP/p_rel.pem" >/dev/null; then
    pass "the sidecar writer signs a valid body"
else
    bad "the sidecar writer signs a valid body"
fi

p_rel_sha=$(python3 ../tools/m4_provisioning_record.py fingerprint \
    --p-rel-pub "$TMP/p_rel_pub.pem" 2>/dev/null || true)
if [ -n "$p_rel_sha" ] && python3 ../tools/m4_provisioning_record.py verify \
        --record "$TMP/record" --p-rel-pub "$TMP/p_rel_pub.pem" \
        --p-rel-sha256 "$p_rel_sha" >/dev/null; then
    pass "the verifier accepts the writer output with the pinned P_REL digest"
else
    bad "the verifier accepts the writer output with the pinned P_REL digest"
fi

if python3 ../tools/m4_provisioning_record.py verify \
        --record "$TMP/record" --p-rel-pub "$TMP/p_rel_pub.pem" \
        --p-rel-sha256 "00" >/dev/null 2>&1; then
    bad "the verifier rejects a malformed pin"
else
    pass "the verifier rejects a malformed pin"
fi

cp -a "$TMP/record" "$TMP/record-tampered"
python3 - "$TMP/record-tampered/manifest.sig" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
data = bytearray(path.read_bytes())
data[0] ^= 0x01
path.write_bytes(bytes(data))
PY
if python3 ../tools/m4_provisioning_record.py verify \
        --record "$TMP/record-tampered" --p-rel-pub "$TMP/p_rel_pub.pem" \
        >/dev/null 2>&1; then
    bad "the verifier rejects a tampered signature"
else
    pass "the verifier rejects a tampered signature"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' ../tools/m4_provisioning_record.py \
        ../tools/m4_identity.py; then
    bad "the sidecar tooling is ASCII only"
else
    pass "the sidecar tooling is ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' ../tools/m4_provisioning_record.py; then
    bad "the sidecar tooling carries no private key material"
else
    pass "the sidecar tooling carries no private key material"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 provisioning-record sidecar gate PASS\n'
else
    printf '\nM4-I3 provisioning-record sidecar gate FAIL\n'
fi
exit "$fail"
