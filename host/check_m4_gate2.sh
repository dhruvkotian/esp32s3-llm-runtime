#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 Gate 2 evidence gate.
#
# Runs the Gate 2 evidence runner (HQ-2.1 to HQ-2.7) into build/, then checks
# the record itself: every required test is present, every verdict is PASS,
# every log hash matches its file, every artifact hash is a real SHA-256, the
# runner and gate wrapper are hashed, and the HQ-2.4 ordering evidence exists.
#
# It also mutates copies of the record and proves the verifier rejects a
# missing test, a changed artifact hash, a changed verdict and a missing runner
# hash. A summary that says seven tests passed without these checks is not
# evidence.
#
# This gate is host-only. It must not open a serial device or touch an eFuse.
#
# Run from host/: ./check_m4_gate2.sh

set -u

RUNNER=../tools/m4_gate2_runner.py
PROBE=m4_hq21_probe.c
ORDERING=../tools/m4_hq24.py
OUT=build/m4_gate2/current
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# 1. Run the runner on the current worktree.
if python3 "$RUNNER" --allow-dirty --out "$OUT" >"$TMP/run.log" 2>&1; then
    pass "Gate 2 runner exits zero"
else
    bad "Gate 2 runner exits zero"
    cat "$TMP/run.log"
fi

if [ -f "$OUT/run.json" ]; then
    pass "Gate 2 record exists"
else
    bad "Gate 2 record exists"
    printf '\nM4-I3 Gate 2 evidence gate FAIL\n'
    exit 1
fi

# 2. Structural and hash checks.
if python3 - "$OUT/run.json" <<'EOF'
import hashlib
import json
import pathlib
import sys

record_path = pathlib.Path(sys.argv[1])
base = record_path.parent
record = json.loads(record_path.read_text())
errors = []

EXPECTED = {
    "HQ-2.1": "Software HMAC-SHA256 KAT",
    "HQ-2.2": "D_UNWRAP seal and unseal",
    "HQ-2.3": "RSA software profile",
    "HQ-2.4": "Package authentication ordering",
    "HQ-2.5": "Device identity, software",
    "HQ-2.6": "State and generation records",
    "HQ-2.7": "Raw SECURE_VERSION",
}


def digest_ok(value):
    return isinstance(value, str) and len(value) == 64 and all(
        c in "0123456789abcdef" for c in value)


if record.get("schema") != "m4-gate2-evidence/v1":
    errors.append(f"schema is {record.get('schema')}")
if record.get("overall") != "PASS":
    errors.append(f"overall is {record.get('overall')}")
if record.get("failures") != 0:
    errors.append(f"failures is {record.get('failures')}")
if record.get("blocked") != 0:
    errors.append(f"blocked is {record.get('blocked')}")
if not record.get("commit"):
    errors.append("commit is absent")
if record.get("missing_dependencies"):
    errors.append("missing dependencies are recorded")
if not record.get("toolchain", {}).get("cc"):
    errors.append("toolchain has no compiler")

tests = {item.get("id"): item for item in record.get("tests", [])}
if set(tests) != set(EXPECTED):
    errors.append(f"test ids are {sorted(tests)}")

for test_id, name in EXPECTED.items():
    item = tests.get(test_id)
    if item is None:
        continue
    if item.get("name") != name:
        errors.append(f"{test_id}: name is {item.get('name')}")
    if item.get("verdict") != "PASS":
        errors.append(f"{test_id}: verdict is {item.get('verdict')}")
    if item.get("missing_markers"):
        errors.append(f"{test_id}: missing markers {item['missing_markers']}")
    if item.get("missing_artifacts"):
        errors.append(f"{test_id}: missing artifacts {item['missing_artifacts']}")
    if not item.get("commands"):
        errors.append(f"{test_id}: no command recorded")
    artifacts = item.get("artifacts") or {}
    if len(artifacts) < 2:
        errors.append(f"{test_id}: too few artifacts")
    for path, value in artifacts.items():
        if not digest_ok(value):
            errors.append(f"{test_id}: bad artifact hash for {path}")
    log = base / item.get("log", "")
    if not log.is_file():
        errors.append(f"{test_id}: log is absent")
    else:
        actual = hashlib.sha256(log.read_bytes()).hexdigest()
        if actual != item.get("log_sha256"):
            errors.append(f"{test_id}: log hash does not match")
    if test_id == "HQ-2.4":
        extra = item.get("extra_evidence")
        extra_path = base / extra.get("path", "") if extra else None
        if not extra or not extra_path.is_file():
            errors.append("HQ-2.4: ordering evidence is absent")
        elif not digest_ok(extra.get("sha256")):
            errors.append("HQ-2.4: ordering evidence hash is malformed")
        else:
            if hashlib.sha256(extra_path.read_bytes()).hexdigest() != extra["sha256"]:
                errors.append("HQ-2.4: ordering evidence hash does not match")

runner = record.get("runner_artifacts") or {}
for path in ("tools/m4_gate2_runner.py", "host/check_m4_gate2.sh"):
    if not digest_ok(runner.get(path)):
        errors.append(f"runner artifact missing: {path}")

if errors:
    for error in errors:
        print(f"  {error}")
    sys.exit(1)
EOF
then
    pass "record schema, seven tests, verdicts, log hashes and artifacts"
else
    bad "record schema, seven tests, verdicts, log hashes and artifacts"
fi

# 3. The four HQ-2.1 properties must be named in its transcript.
if grep -q "K_wrap derivation" "$OUT/HQ-2.1.log" && \
   grep -q "K_floor derivation" "$OUT/HQ-2.1.log" && \
   grep -q "K_state derivation" "$OUT/HQ-2.1.log" && \
   grep -q "domain separation" "$OUT/HQ-2.1.log" && \
   grep -q "explicit key buffer wipe" "$OUT/HQ-2.1.log"; then
    pass "HQ-2.1 transcript names all three derivations and the wipe"
else
    bad "HQ-2.1 transcript names all three derivations and the wipe"
fi

# 4. HQ-2.1 must be real HMAC, not the toy keyed digest. The probe builds the
#    ipad/opad construction; the generation probe is not claimed by HQ-2.1.
if grep -q "0x36" "$PROBE" && grep -q "0x5c" "$PROBE" && \
   grep -q "HMAC_BLOCK_BYTES" "$PROBE"; then
    pass "HQ-2.1 probe implements the HMAC ipad/opad construction"
else
    bad "HQ-2.1 probe implements the HMAC ipad/opad construction"
fi

if python3 - "$OUT/run.json" <<'EOF'
import json
import pathlib
import sys

record = json.loads(pathlib.Path(sys.argv[1]).read_text())
items = {item["id"]: item for item in record.get("tests", [])}
claimed = set(items.get("HQ-2.1", {}).get("artifacts", {}))
sys.exit(1 if "host/m4_generation_probe.c" in claimed else 0)
EOF
then
    pass "HQ-2.1 does not claim the toy generation probe"
else
    bad "HQ-2.1 does not claim the toy generation probe"
fi

# 5. The ordering fixture must assert both requirements separately.
if grep -q "signature is verified before DEK unwrap" "$OUT/HQ-2.4.log" && \
   grep -q "a tag check precedes plaintext release" "$OUT/HQ-2.4.log" && \
   grep -q "no plaintext is released on failure" "$OUT/HQ-2.4.log" && \
   grep -q "late ciphertext after earlier tiles: no plaintext is returned to the caller" \
       "$OUT/HQ-2.4.log"; then
    pass "HQ-2.4 separates unauthorised unwrap from unauthenticated release"
else
    bad "HQ-2.4 separates unauthorised unwrap from unauthenticated release"
fi

# The device loader must wipe plaintext appended before a late failure.
if grep -q "wipe(out->buf + start, out->len - start)" ../src/secure/rt_sec_load.c; then
    pass "the device loader wipes plaintext appended before a late failure"
else
    bad "the device loader wipes plaintext appended before a late failure"
fi

# 6. Negative fixtures: the verifier must reject a damaged record.
if python3 - "$OUT/run.json" <<'PY'
import copy
import contextlib
import importlib.util
import io
import json
import pathlib
import sys

clean_path = pathlib.Path(sys.argv[1])
clean = json.loads(clean_path.read_text())

spec = importlib.util.spec_from_file_location(
    "gate2_runner", pathlib.Path("../tools/m4_gate2_runner.py"))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def rejects(name, *, tests=None, overall="PASS", runner=None, baseline=None):
    path = baseline if baseline is not None else clean_path
    sink = io.StringIO()
    with contextlib.redirect_stdout(sink):
        rc = module.compare_baseline(
            path,
            clean["tests"] if tests is None else tests,
            overall,
            clean["runner_artifacts"] if runner is None else runner,
        )
    if rc == 0:
        print(f"  accepted a damaged record: {name}")
        return False
    return True


def without(test_id):
    return [t for t in copy.deepcopy(clean["tests"]) if t["id"] != test_id]


def mutated(path, mutate):
    record = copy.deepcopy(clean)
    mutate(record)
    out = clean_path.with_name("mutated-" + path + ".json")
    out.write_text(json.dumps(record))
    return out


def bad_schema(record):
    record["schema"] = "m4-gate2-evidence/v0"


def bad_overall(record):
    record["overall"] = "FAIL"


fail_verdict = copy.deepcopy(clean["tests"])
fail_verdict[0]["verdict"] = "FAIL"

bad_hash = copy.deepcopy(clean["tests"])
bad_hash[0]["artifacts"]["host/m4_hq21_probe.c"] = "0" * 64

bad_runner = dict(clean["runner_artifacts"])
bad_runner["host/check_m4_gate2.sh"] = "0" * 64

cases = [
    rejects("missing test", tests=without("HQ-2.7")),
    rejects("changed verdict", tests=fail_verdict),
    rejects("changed artifact hash", tests=bad_hash),
    rejects("changed runner hash", runner=bad_runner),
    rejects("wrong schema",
            baseline=mutated("schema", bad_schema)),
    rejects("changed overall",
            baseline=mutated("overall", bad_overall),
            overall="PASS"),
]
sys.exit(0 if all(cases) else 1)
PY
then
    pass "the verifier rejects missing, changed and mislabelled records"
else
    bad "the verifier rejects missing, changed and mislabelled records"
fi

# 7. Host-only proof: no serial device, flash tool or eFuse API.
if grep -nE 'esp_efuse|espefuse|esptool|/dev/tty|idf\.py' \
        "$RUNNER" "$PROBE" "$ORDERING"; then
    bad "Gate 2 sources are host-only with no device or eFuse access"
else
    pass "Gate 2 sources are host-only with no device or eFuse access"
fi

# 8. ASCII only, no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' "$RUNNER" "$PROBE" "$ORDERING"; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -eq 0 ]; then
    printf '\nM4-I3 Gate 2 evidence gate PASS\n'
else
    printf '\nM4-I3 Gate 2 evidence gate FAIL\n'
fi
exit "$fail"
