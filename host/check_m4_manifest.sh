#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Host gate for the M4-I3 provisioning manifest tool.
#
# Runs the tool's self-test, exercises the build/verify round trip, proves a
# policy-invalid manifest is rejected even after it is re-sealed, checks the
# migrated generation block per design revision 2, and checks that the tool and
# the M4-I3 notes are ASCII with no em dashes.
#
# Run from host/: ./check_m4_manifest.sh

set -u

TOOL=../tools/m4_manifest.py
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$TOOL" self-test >"$TMP/self-test.log" 2>&1; then
    pass "manifest self-test"
else
    bad "manifest self-test"
    cat "$TMP/self-test.log"
fi
tail -n 1 "$TMP/self-test.log"

python3 "$TOOL" fixtures --out "$TMP/fx" >/dev/null || {
    bad "generate fixtures"
    exit 1
}
pass "fixtures generated"

if python3 "$TOOL" build \
        --out "$TMP/manifest" \
        --device-class m4-test-board \
        --device-mac 3c:dc:75:6f:09:ac \
        --station-id station-test \
        --efuse-summary "$(printf '11%.0s' $(seq 32))" \
        --g-hw 0 \
        --model-version 1024 \
        --secure-boot-active-digest "$(printf '22%.0s' $(seq 32))" \
        --secure-boot-standby-digest "$(printf '33%.0s' $(seq 32))" \
        --d-unwrap-pub "$TMP/fx/d_unwrap_pub.pem" \
        --d-id-pub "$TMP/fx/d_id_pub.pem" \
        --blob "$TMP/fx/blob.bin" \
        --provisioned-unix 1700000000 >"$TMP/build.log" 2>&1; then
    pass "build manifest"
else
    bad "build manifest"
    cat "$TMP/build.log"
fi

if python3 "$TOOL" verify \
        --manifest "$TMP/manifest/manifest.json" \
        --blob "$TMP/fx/blob.bin" \
        --d-unwrap-pub "$TMP/fx/d_unwrap_pub.pem" \
        --d-id-pub "$TMP/fx/d_id_pub.pem" >"$TMP/verify.log" 2>&1; then
    pass "verify manifest against the artifacts"
else
    bad "verify manifest against the artifacts"
    cat "$TMP/verify.log"
fi

if [ -f "$TMP/manifest/manifest.sha256" ] && \
   [ -f "$TMP/manifest/manifest.canonical" ]; then
    pass "canonical and digest sidecars exist"
else
    bad "canonical and digest sidecars exist"
fi

# The factory case is G_hw=0 with a generation-1 model. The legacy fields must
# be absent and the derived fields must match the model version.
if python3 - "$TMP/manifest/manifest.json" <<'EOF'
import json
import pathlib
import sys

g = json.loads(pathlib.Path(sys.argv[1]).read_text())["generation"]
assert g["security_generation"] == 0
assert g["release_record_generation"] == 1
assert g["min_security_generation"] == 1
assert g["model_floor"] == 1024
assert g["model_version_min"] == 1024
assert g["model_version_max"] == 2047
assert g["terminal"] is False
assert "floor" not in g and "release_key_generation" not in g
EOF
then
    pass "migrated factory generation block"
else
    bad "migrated factory generation block"
fi

# A re-sealed manifest with a legacy generation field must still be rejected.
cp "$TMP/manifest/manifest.json" "$TMP/legacy.json"
python3 - "$TOOL" "$TMP/legacy.json" <<'EOF' || fail=1
import importlib.util
import json
import pathlib
import sys

spec = importlib.util.spec_from_file_location("m4_manifest", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

path = pathlib.Path(sys.argv[2])
document = json.loads(path.read_text())
document["generation"]["floor"] = document["generation"]["model_floor"]
document = mod.seal_manifest(document)
path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n")
EOF

if python3 "$TOOL" verify --manifest "$TMP/legacy.json" \
        >"$TMP/legacy.log" 2>&1; then
    bad "reject a re-sealed legacy generation block"
else
    pass "reject a re-sealed legacy generation block"
fi

# A mismatched blob file must be rejected.
python3 - "$TMP/fx/blob.bin" "$TMP/fx/bad_blob.bin" <<'EOF' || fail=1
import pathlib
import sys

data = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
data[0] = ord("X")
pathlib.Path(sys.argv[2]).write_bytes(data)
EOF

if python3 "$TOOL" verify \
        --manifest "$TMP/manifest/manifest.json" \
        --blob "$TMP/fx/bad_blob.bin" >"$TMP/badblob.log" 2>&1; then
    bad "reject a blob with the wrong magic"
else
    pass "reject a blob with the wrong magic"
fi

# Re-seal a policy-invalid manifest. Verification must reject the policy, not
# only the hash.
python3 - "$TOOL" "$TMP/manifest/manifest.json" <<'EOF' || fail=1
import importlib.util
import json
import pathlib
import sys

spec = importlib.util.spec_from_file_location("m4_manifest", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

path = pathlib.Path(sys.argv[2])
document = json.loads(path.read_text())
document["model_version"] = 1023  # below the factory model floor
document = mod.seal_manifest(document)
path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n")
EOF

if python3 "$TOOL" verify --manifest "$TMP/manifest/manifest.json" \
        >"$TMP/tamper.log" 2>&1; then
    bad "reject a re-sealed model below 1024"
else
    pass "reject a re-sealed model below 1024"
fi

# The tool and the M4-I3 notes must be ASCII and free of em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" ../docs/M4-I3-OTA-COMPATIBILITY.md \
        ../docs/M4-I3-DEVICE-PACKAGES.md ../docs/M4-I3-PLAN.md \
        ../docs/M4-PROVISIONING.md; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 manifest gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 manifest gate PASS\n'
exit 0
