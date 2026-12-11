#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Host gate for the M4-I3 factory manifest tool.
#
# Runs the in-memory self-test, builds and verifies a canonical
# m4-factory-manifest/v1 with throwaway RSA-3072 keys, and proves the
# rejection paths: unknown fields, overlapping allocations, a tampered
# signature, a mismatched pinned P_MFG digest and a missing signature.
#
# The throwaway keys live only in a temporary directory and are shredded on
# exit. No production key, board, eFuse or flash is touched.
#
# Run from host/: ./check_m4_factory.sh

set -u

TOOL=../tools/m4_factory.py
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$TOOL" self-test >"$TMP/self-test.log" 2>&1; then
    pass "factory manifest self-test"
else
    bad "factory manifest self-test"
    cat "$TMP/self-test.log"
fi
tail -n 1 "$TMP/self-test.log"

if python3 "$TOOL" fixtures --out "$TMP/fx" --test-keys >"$TMP/fixtures.log" 2>&1; then
    pass "fixtures and throwaway test keys generated"
else
    bad "fixtures and throwaway test keys generated"
    cat "$TMP/fixtures.log"
    exit 1
fi

# Build one manifest with every policy key role named.
if python3 "$TOOL" build \
        --out "$TMP/manifest" \
        --device-class m4-test-board \
        --created-unix 1700000000 \
        --chip-revision-min 0 \
        --chip-revision-max 2 \
        --flash-size 16777216 \
        --mac-oui 7ce8b1 \
        --efuse-allocation "$TMP/fx/efuse_allocation.json" \
        --partition-table "$TMP/fx/partitions.bin" \
        --p-root-pub "$TMP/fx/p_root_pub.pem" \
        --p-rel-pub "$TMP/fx/p_rel_pub.pem" \
        --p-mfg-key "$TMP/fx/TEST-ONLY-p_mfg_key.pem" \
        --key-algorithm D_UNWRAP=RSA-3072-OAEP-SHA256 \
        --key-algorithm D_SIGN=RSA-3072-PKCS1v15-SHA256-DS \
        --key-algorithm P_ROOT=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_REL=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_MFG=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_SB_ACTIVE=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_SB_STANDBY=RSA-3072-PKCS1v15-SHA256 \
        >"$TMP/build.log" 2>&1; then
    pass "build a signed factory manifest"
else
    bad "build a signed factory manifest"
    cat "$TMP/build.log"
fi

PMFG=$(sed -n 's/^p_mfg_sha256 //p' "$TMP/build.log")
if [ -n "$PMFG" ]; then
    pass "build prints the P_MFG fingerprint"
else
    bad "build prints the P_MFG fingerprint"
fi

if python3 "$TOOL" verify \
        --manifest "$TMP/manifest/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/verify.log" 2>&1; then
    pass "verify a signed manifest against the pinned P_MFG digest"
else
    bad "verify a signed manifest against the pinned P_MFG digest"
    cat "$TMP/verify.log"
fi

if [ -f "$TMP/manifest/manifest.canonical" ] && \
   [ -f "$TMP/manifest/manifest.sha256" ] && \
   [ -f "$TMP/manifest/manifest.sig" ]; then
    pass "canonical, digest and signature sidecars exist"
else
    bad "canonical, digest and signature sidecars exist"
fi

if [ "$(wc -c <"$TMP/manifest/manifest.sig")" -eq 384 ]; then
    pass "the detached P_MFG signature is 384 bytes"
else
    bad "the detached P_MFG signature is 384 bytes"
fi

# A re-sealed and re-signed manifest with an unknown field must still fail.
python3 - "$TOOL" "$TMP/fx/TEST-ONLY-p_mfg_key.pem" \
        "$TMP/manifest/manifest.json" "$TMP/unknown" <<'EOF' || fail=1
import importlib.util
import json
import pathlib
import sys

spec = importlib.util.spec_from_file_location("m4_factory", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

key = mod.load_private_key(pathlib.Path(sys.argv[2]))
document = json.loads(pathlib.Path(sys.argv[3]).read_text(encoding="ascii"))
document["unsupported_field"] = 1
sealed = mod.seal_manifest(document)
out = pathlib.Path(sys.argv[4])
out.mkdir(parents=True, exist_ok=True)
(out / "manifest.json").write_text(
    json.dumps(sealed, indent=2, sort_keys=True) + "\n", encoding="ascii")
(out / "manifest.sig").write_bytes(mod.sign_manifest(sealed, key))
EOF

if python3 "$TOOL" verify --manifest "$TMP/unknown/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/unknown.log" 2>&1; then
    bad "reject a re-signed manifest with an unknown field"
else
    pass "reject a re-signed manifest with an unknown field"
fi

# A re-sealed and re-signed manifest with overlapping eFuse bits must fail.
python3 - "$TOOL" "$TMP/fx/TEST-ONLY-p_mfg_key.pem" \
        "$TMP/manifest/manifest.json" "$TMP/overlap" <<'EOF' || fail=1
import importlib.util
import json
import pathlib
import sys

spec = importlib.util.spec_from_file_location("m4_factory", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

key = mod.load_private_key(pathlib.Path(sys.argv[2]))
document = json.loads(pathlib.Path(sys.argv[3]).read_text(encoding="ascii"))
entry = dict(document["efuse_allocation"][0])
entry["field"] = "P_SB_ACTIVE_OVERLAP"
entry["bit_start"] = 128
entry["bit_len"] = 128
document["efuse_allocation"].append(entry)
sealed = mod.seal_manifest(document)
out = pathlib.Path(sys.argv[4])
out.mkdir(parents=True, exist_ok=True)
(out / "manifest.json").write_text(
    json.dumps(sealed, indent=2, sort_keys=True) + "\n", encoding="ascii")
(out / "manifest.sig").write_bytes(mod.sign_manifest(sealed, key))
EOF

if python3 "$TOOL" verify --manifest "$TMP/overlap/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/overlap.log" 2>&1; then
    bad "reject a re-signed manifest with an overlapping allocation"
else
    pass "reject a re-signed manifest with an overlapping allocation"
fi

# A tampered signature must fail.
python3 - "$TMP/manifest/manifest.sig" "$TMP/manifest/bad.sig" <<'EOF' || fail=1
import pathlib
import sys

data = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
data[-1] ^= 0x01
pathlib.Path(sys.argv[2]).write_bytes(data)
EOF

if python3 "$TOOL" verify --manifest "$TMP/manifest/manifest.json" \
        --signature "$TMP/manifest/bad.sig" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/badsig.log" 2>&1; then
    bad "reject a tampered signature"
else
    pass "reject a tampered signature"
fi

# A mismatched pinned digest must fail even with a valid signature.
if python3 "$TOOL" verify --manifest "$TMP/manifest/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$(printf '00%.0s' $(seq 32))" \
        >"$TMP/pin.log" 2>&1; then
    bad "reject a mismatched pinned P_MFG digest"
else
    pass "reject a mismatched pinned P_MFG digest"
fi

# A tampered canonical sidecar must fail when it is present.
mkdir -p "$TMP/badcanon"
cp "$TMP/manifest/manifest.json" "$TMP/badcanon/manifest.json"
cp "$TMP/manifest/manifest.sig" "$TMP/badcanon/manifest.sig"
printf 'x' >>"$TMP/badcanon/manifest.canonical"
if python3 "$TOOL" verify --manifest "$TMP/badcanon/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/badcanon.log" 2>&1; then
    bad "reject a tampered canonical sidecar"
else
    pass "reject a tampered canonical sidecar"
fi

# A missing signature is BLOCKED, exit 2.
mkdir -p "$TMP/nosig"
cp "$TMP/manifest/manifest.json" "$TMP/nosig/manifest.json"
python3 "$TOOL" verify --manifest "$TMP/nosig/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" \
        --pinned-p-mfg-sha256 "$PMFG" >"$TMP/nosig.log" 2>&1
status=$?
if [ "$status" -eq 2 ]; then
    pass "a missing signature is BLOCKED with exit 2"
else
    bad "a missing signature is BLOCKED with exit 2 (got $status)"
fi

# A missing pinned digest is BLOCKED, exit 2.
python3 "$TOOL" verify --manifest "$TMP/manifest/manifest.json" \
        --p-mfg-pub "$TMP/fx/p_mfg_pub.pem" >"$TMP/nopin.log" 2>&1
status=$?
if [ "$status" -eq 2 ]; then
    pass "a missing pinned P_MFG digest is BLOCKED with exit 2"
else
    bad "a missing pinned P_MFG digest is BLOCKED with exit 2 (got $status)"
fi

# Build must refuse an allocation that conflicts before writing anything.
python3 - "$TMP/fx/efuse_allocation.json" "$TMP/bad-allocation.json" <<'EOF'
import json
import pathlib
import sys

entries = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="ascii"))
entry = dict(entries[0])
entry["field"] = "OVERLAP"
entry["bit_start"] = 200
entry["bit_len"] = 56
entries.append(entry)
pathlib.Path(sys.argv[2]).write_text(
    json.dumps(entries, indent=2, sort_keys=True) + "\n", encoding="ascii")
EOF

if python3 "$TOOL" build \
        --out "$TMP/should-not-exist" \
        --device-class m4-test-board \
        --created-unix 1700000000 \
        --chip-revision-min 0 \
        --chip-revision-max 2 \
        --flash-size 16777216 \
        --mac-oui 7ce8b1 \
        --efuse-allocation "$TMP/bad-allocation.json" \
        --partition-table "$TMP/fx/partitions.bin" \
        --p-root-pub "$TMP/fx/p_root_pub.pem" \
        --p-rel-pub "$TMP/fx/p_rel_pub.pem" \
        --p-mfg-key "$TMP/fx/TEST-ONLY-p_mfg_key.pem" \
        --key-algorithm D_UNWRAP=RSA-3072-OAEP-SHA256 \
        --key-algorithm D_SIGN=RSA-3072-PKCS1v15-SHA256-DS \
        --key-algorithm P_ROOT=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_REL=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_MFG=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_SB_ACTIVE=RSA-3072-PKCS1v15-SHA256 \
        --key-algorithm P_SB_STANDBY=RSA-3072-PKCS1v15-SHA256 \
        >"$TMP/badbuild.log" 2>&1; then
    bad "build refuses a conflicting allocation"
else
    pass "build refuses a conflicting allocation"
fi

if [ -e "$TMP/should-not-exist/manifest.json" ]; then
    bad "a refused build writes no manifest"
else
    pass "a refused build writes no manifest"
fi

# The tool, the gate and the interface note must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" ./check_m4_factory.sh \
        ../docs/M4-I3-DEVICE-PACKAGES.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

KEYPAT='BEGIN'' PRIVATE'' KEY'
if grep -n "$KEYPAT" "$TOOL" ./check_m4_factory.sh \
        ../docs/M4-I3-DEVICE-PACKAGES.md; then
    bad "no private key material in source or docs"
else
    pass "no private key material in source or docs"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 factory manifest gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 factory manifest gate PASS\n'
exit 0
