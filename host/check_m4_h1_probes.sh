#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H1 entropy and HMAC probe gate.
#
# Host only. This gate does not run on a board and does not write flash or
# eFuse. It keeps the two H1 probe applications and the committed H1 record
# consistent: the corrected runs statistic, the HMAC path, the recorded tag
# and the root-identity finding. A board result is still a board result; this
# gate only stops the sources and the record from drifting apart.
#
# Run from host/: ./check_m4_h1_probes.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
ENTROPY="$REPO/test_apps/m4_entropy_probe"
ENTROPY_MAIN="$ENTROPY/main/main.c"
ENTROPY_CMAKE="$ENTROPY/CMakeLists.txt"
ENTROPY_DEFAULTS="$ENTROPY/sdkconfig.defaults"
HMAC="$REPO/test_apps/m4_hmac_probe"
HMAC_MAIN="$HMAC/main/main.c"
HMAC_CMAKE="$HMAC/CMakeLists.txt"
HMAC_DEFAULTS="$HMAC/sdkconfig.defaults"
EVIDENCE="$REPO/logs/m4/h1"
RESULTS="$EVIDENCE/results.json"
ENTROPY_LOG="$EVIDENCE/entropy-probe.txt"
HMAC_LOG="$EVIDENCE/hmac-probe.txt"
RESTORE_LOG="$EVIDENCE/post-restore.txt"
VERIFY_TOOL="$REPO/tools/m4_h1_hmac_verify.py"
QUALIFICATION="$REPO/docs/M4-I3-HARDWARE-QUALIFICATION.md"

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
for path in "$ENTROPY_CMAKE" "$ENTROPY_MAIN" "$ENTROPY_DEFAULTS" \
            "$HMAC_CMAKE" "$HMAC_MAIN" "$HMAC_DEFAULTS" \
            "$RESULTS" "$ENTROPY_LOG" "$HMAC_LOG" "$RESTORE_LOG" "$VERIFY_TOOL"; do
    if [ -f "$path" ]; then
        pass "present: ${path#$REPO/}"
    else
        bad "missing: ${path#$REPO/}"
    fi
done

# ------------------------------------------------------- entropy statistic --
have "$ENTROPY_MAIN" "esp_fill_random" \
     "the entropy probe samples esp_fill_random"
have "$ENTROPY_MAIN" "double mean = (n + 1.0) / 2.0;" \
     "the entropy probe uses the fair-run mean (n+1)/2"
have "$ENTROPY_MAIN" "double var = (n - 1.0) / 4.0;" \
     "the entropy probe uses the fair-run variance (n-1)/4"
absent "$ENTROPY_MAIN" "(2.0 * n - 1.0) / 3.0" \
     "the conditional Wald-Wolfowitz mean is gone"
absent "$ENTROPY_MAIN" "(16.0 * n - 29.0) / 90.0" \
     "the conditional Wald-Wolfowitz variance is gone"

# ------------------------------------------------------------ HMAC probe ---
have "$HMAC_MAIN" "esp_hmac_calculate" \
     "the HMAC probe uses the HMAC peripheral"
have "$HMAC_MAIN" "HMAC_KEY2" "the HMAC probe names the qualification key"
have "$HMAC_MAIN" "HMAC_KEY0" \
     "the HMAC probe exercises the wrong-purpose refusal"
have "$HMAC_MAIN" "M4_STATE_FIELDS_BYTES" \
     "the HMAC probes the 96-byte field vector"
have "$HMAC_MAIN" "m4_state_record_encode" \
     "the HMAC probe uses the core's encoding"
have "$HMAC_MAIN" "m4/provisioning-state/v1" \
     "the HMAC probe uses the frozen state domain"

# --------------------------------------------------------- forbidden access --
absent "$ENTROPY_MAIN" "esp_efuse" "the entropy probe writes no eFuse"
absent "$HMAC_MAIN" "esp_efuse" "the HMAC probe writes no eFuse"
absent "$HMAC_MAIN" "nvs_" "the HMAC probe opens no NVS"
absent "$HMAC_MAIN" "esp_partition" "the HMAC probe touches no partition"
absent "$HMAC_MAIN" "esp_flash" "the HMAC probe touches no flash driver"
absent "$HMAC_MAIN" "esp_ota" "the HMAC probe touches no OTA state"

# --------------------------------------------------------------- the record --
if python3 - "$RESULTS" "$ENTROPY_LOG" "$HMAC_LOG" "$RESTORE_LOG" <<'PY'
import hashlib
import hmac
import json
import struct
import sys

results_path, entropy_path, hmac_path, restore_path = sys.argv[1:5]
with open(results_path, "r", encoding="ascii") as fh:
    doc = json.load(fh)

errors = []
def want(ok, message):
    if not ok:
        errors.append(message)

want(doc.get("schema") == "m4-i3-h1-hardware/v1", "schema")
want(doc.get("entropy", {}).get("verdict") == "PASS", "entropy verdict")
want(doc.get("hmac", {}).get("verdict") == "PASS", "hmac verdict")
want(doc.get("irreversible_operations") is False, "irreversible flag")

# Recompute the tag from the public qualification root and the documented
# 96-byte field vector. The record must agree with the primitive.
root = bytes(range(32))
domain = b"m4/provisioning-state/v1"
fields = (b"M4ST" + struct.pack("<HHHHIIIQ", 1, 1, 1, 0, 0, 0, 0, 7)
          + b"\x11" * 32 + b"\x00" * 32)
kstate = hmac.new(root, domain, hashlib.sha256).digest()
tag = hmac.new(kstate, fields, hashlib.sha256).hexdigest()
alt = hmac.new(
    hmac.new(root, b"m4/provisioning-state/v2", hashlib.sha256).digest(),
    fields, hashlib.sha256).hexdigest()

hm = doc.get("hmac", {})
want(len(fields) == 96, "field length")
want(hm.get("fields_sha256") == hashlib.sha256(fields).hexdigest(),
     "fields hash")
want(hm.get("k_state") == kstate.hex(), "K_state")
want(hm.get("device_tag") == tag, "device tag")
want(tag != alt, "domain separation")
want(hm.get("station_recompute") == "PASS", "station recompute")
want(hm.get("burned_root_sha256") == hashlib.sha256(root).hexdigest(),
     "burned root hash")

finding = doc.get("root_identity_finding", {})
want(finding.get("matches_burned_root") is False, "root mismatch flag")
want(finding.get("custody_d_root_tag") != tag, "custody tag differs")
want("BLOCKED" in finding.get("consequence", ""), "H4 stays blocked")

# The H1 evidence keeps its permanent classification and is never promoted to
# an H4 production-root result.
want(doc.get("classification") == "H1_HMAC_QUALIFICATION_ROOT_PASS",
     "H1 classification")
want(doc.get("not_classification") == "H4_PRODUCTION_D_ROOT_PASS",
     "H1 is not H4 production-root evidence")
cap = doc.get("h4_board_a_capability", {})
want(cap.get("hardware_hmac_operation") == "PASS", "H4 hmac capability")
want(cap.get("k_state_derivation") == "PASS", "H4 K_state capability")
want(cap.get("domain_separation") == "PASS", "H4 domain capability")
want(cap.get("production_d_root_confidentiality") == "NOT DEMONSTRATED",
     "H4 production root confidentiality")
want(cap.get("production_k_wrap_derivation") == "BLOCKED",
     "H4 production K_wrap")
want(cap.get("production_identity_acceptance") == "BLOCKED",
     "H4 production identity")

# The recorded transcript hashes must match the files that are committed.
for key, path in (("entropy_probe", entropy_path),
                  ("hmac_probe", hmac_path)):
    entry = doc.get("firmware", {}).get(key, {})
    with open(path, "rb") as fh:
        digest = hashlib.sha256(fh.read()).hexdigest()
    want(entry.get("transcript_sha256") == digest, key + " transcript hash")

with open(restore_path, "rb") as fh:
    restore_digest = hashlib.sha256(fh.read()).hexdigest()
restore = doc.get("restore", {})
want(restore.get("performed") is True, "restore performed")
want(restore.get("transcript_sha256") == restore_digest,
     "restore transcript hash")
want(restore.get("boot_project_after_restore") == "m4_dsign_qualification",
     "restored project")

if errors:
    for error in errors:
        print("record mismatch: " + error)
    sys.exit(1)
print("record and station recompute agree")
PY
then
    pass "the committed record matches the station recompute"
else
    bad "the committed record matches the station recompute"
fi

# ---------------------------------------------------------- station verifier --
if python3 "$VERIFY_TOOL" --kat-root --transcript "$HMAC_LOG" \
        | grep -q '^H1-VERIFY:      PASS$'; then
    pass "the station verifier reproduces the recorded tag"
else
    bad "the station verifier reproduces the recorded tag"
fi

# --------------------------------------------------------------- docs link --
have "$QUALIFICATION" "### 7.1 H1 result on Board A" \
     "the qualification procedure records the H1 result"
have "$QUALIFICATION" "H1_HMAC_QUALIFICATION_ROOT_PASS" \
     "the qualification procedure names the H1 classification"
have "$QUALIFICATION" "H4_PRODUCTION_D_ROOT_PASS" \
     "the qualification procedure distinguishes H4 production-root evidence"
have "$QUALIFICATION" "#### 7.1.1 H4 capability on Board A" \
     "the qualification procedure records the Board A H4 capability split"
have "$QUALIFICATION" "Production \`D_ROOT\` confidentiality" \
     "the qualification procedure records production-root confidentiality"
have "$QUALIFICATION" "d_root.bin" \
     "the qualification procedure names the custody-root mismatch"

# ----------------------------------------------------------------- hygiene --
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$ENTROPY_MAIN" "$ENTROPY_CMAKE" \
        "$ENTROPY_DEFAULTS" "$HMAC_MAIN" "$HMAC_CMAKE" "$HMAC_DEFAULTS" \
        "$RESULTS" "$ENTROPY_LOG" "$HMAC_LOG" "$RESTORE_LOG" "$VERIFY_TOOL"; then
    bad "the H1 sources and record are ASCII only"
else
    pass "the H1 sources and record are ASCII only"
fi

if grep -q 'BEGIN .*PRIVATE KEY' "$RESULTS" "$ENTROPY_LOG" "$HMAC_LOG" \
        "$VERIFY_TOOL"; then
    bad "the H1 record carries no private key material"
else
    pass "the H1 record carries no private key material"
fi

# Public evidence does not need the board MAC. Keep it out unless a procedure
# explicitly requires it.
if grep -nEi '([0-9a-f]{2}:){5}[0-9a-f]{2}' "$RESULTS" "$ENTROPY_LOG" \
        "$HMAC_LOG" "$RESTORE_LOG" "$EVIDENCE/efuse-readonly.txt" \
        "$EVIDENCE/README.md"; then
    bad "the public H1 record redacts the board MAC"
else
    pass "the public H1 record redacts the board MAC"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 H1 probe gate PASS (host only, no board, no flash write)\n'
else
    printf '\nM4-I3 H1 probe gate FAIL\n'
fi
exit "$fail"
