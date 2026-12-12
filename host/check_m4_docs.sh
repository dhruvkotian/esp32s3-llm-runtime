#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 documentation consistency gate.
#
# Checks the device-package interface specification, the hardware qualification
# procedure and the replica-image decision. It does not execute hardware and
# does not modify the frozen design or the tag.
#
# Run from host/: ./check_m4_docs.sh

set -u

DOCS=../docs
PACKAGES="$DOCS/M4-I3-DEVICE-PACKAGES.md"
QUALIFICATION="$DOCS/M4-I3-HARDWARE-QUALIFICATION.md"
REPLICA="$DOCS/M4-I3-REPLICA-IMAGE.md"
DSIGN="$DOCS/M4-I3-DSIGN-SEQUENCE.md"
PLAN="$DOCS/M4-I3-PLAN.md"
SWPLAN="$DOCS/M4-I3-H4-H5-SOFTWARE-PLAN.md"
H3A_PACK="$DOCS/M4-I3-H3A-RUN-PACK.md"
H3B_PACK="$DOCS/M4-I3-H3B-RUN-PACK.md"
EVALUATION="$DOCS/M4-I3-EVALUATION.md"
READINESS="$DOCS/M4-I3-GATE3-READINESS.md"
MATRIX="$DOCS/M4-I3-EFUSE-CHANGE-MATRIX.md"
POLICY="$DOCS/M4-I3-FAILURE-POLICY.md"
FROZEN="$DOCS/M4-PROVISIONING.md"
TAG=m4-design-baseline-v1
TAG_SHA=d98aaa5c935afee98a5bbd712673bf458e6d2c05
# SHA-256 of docs/M4-PROVISIONING.md at the frozen tag. The public snapshot
# clone is shallow and does not carry the tag, so the revision-1 bytes are
# pinned here as the reference that every clone can enforce.
V1_SHA256=4018b560dbf571d890976ae2e8dae482885bd6cd568c177c30eddea6bcd70d15

TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

for f in "$PACKAGES" "$QUALIFICATION" "$REPLICA" "$DSIGN" "$PLAN" \
         "$SWPLAN" "$H3A_PACK" "$H3B_PACK" "$EVALUATION" "$READINESS" \
         "$MATRIX" "$POLICY" "$FROZEN"; do
    if [ -f "$f" ]; then
        pass "doc exists: $(basename "$f")"
    else
        bad "doc exists: $(basename "$f")"
    fi
done

# The new documents and the amended design must be ASCII with no em dashes.
if LC_ALL=C grep -nP '[^\x00-\x7F]' \
        "$PACKAGES" "$QUALIFICATION" "$REPLICA" "$DSIGN" "$PLAN" \
        "$SWPLAN" "$H3A_PACK" "$H3B_PACK" "$EVALUATION" "$READINESS" \
        "$MATRIX" "$POLICY" "$FROZEN"; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

# Every device-package interface must be named in the summary.
for interface in "Factory manifest" "Provisioning record" \
                 "D_UNWRAP\` package" "D_SIGN\` package" \
                 "Release authorization" "Device state" "OTA package"; do
    if grep -q "$interface" "$PACKAGES"; then
        pass "interface documented: $interface"
    else
        bad "interface documented: $interface"
    fi
done

# Each interface must state the six contract properties.
for property in "Canonical encoding" "Version" "Maximum length" \
                "Authentication" "Error handling" "Power-loss"; do
    if grep -qi "$property" "$PACKAGES"; then
        pass "contract property present: $property"
    else
        bad "contract property present: $property"
    fi
done

# The four qualification gates and the explicit verdict vocabulary.
for gate in "Gate 1: pre-burn" "Gate 2: cryptographic" \
            "Gate 3: disposable-board" "Gate 4: lifecycle"; do
    if grep -q "$gate" "$QUALIFICATION"; then
        pass "qualification gate present: $gate"
    else
        bad "qualification gate present: $gate"
    fi
done

for verdict in "PASS" "FAIL" "BLOCKED" "SKIPPED"; do
    if grep -q "$verdict" "$QUALIFICATION"; then
        pass "verdict documented: $verdict"
    else
        bad "verdict documented: $verdict"
    fi
done

# The named replica gates must exist in both notes.
if grep -q 'HQ-3\.4' "$QUALIFICATION" && grep -q 'HQ-3\.4' "$REPLICA"; then
    pass "replica gate HQ-3.4 is cross-referenced"
else
    bad "replica gate HQ-3.4 is cross-referenced"
fi
if grep -q 'HQ-4\.6' "$QUALIFICATION" && grep -q 'HQ-4\.6' "$REPLICA"; then
    pass "replica lifecycle check HQ-4.6 is cross-referenced"
else
    bad "replica lifecycle check HQ-4.6 is cross-referenced"
fi

# The replica decision must be exact-generation, not higher-SV.
if grep -q 'exactly' "$REPLICA" && \
   grep -q 'update_anti_rollback' "$REPLICA"; then
    pass "replica note states the exact-generation counter rule"
else
    bad "replica note states the exact-generation counter rule"
fi

# The D_SIGN creation decision must be cross-referenced, and the factory
# manifest must be signed by the manufacturing authority, not the release key.
if grep -q 'M4-I3-DSIGN-SEQUENCE.md' "$PACKAGES" && \
   grep -q 'Option A' "$DSIGN"; then
    pass "the D_SIGN creation sequence is cross-referenced"
else
    bad "the D_SIGN creation sequence is cross-referenced"
fi

if grep -q 'P_MFG' "$PACKAGES" && \
   ! grep -q 'Factory manifest.*P_REL signature' "$PACKAGES"; then
    pass "the factory manifest uses P_MFG, not P_REL"
else
    bad "the factory manifest uses P_MFG, not P_REL"
fi

# The release-generation vocabulary is fixed.
for term in "release_record_generation" "chain_generation" \
            "min_security_generation" "G_hw" "G_target"; do
    if grep -q "$term" "$PACKAGES"; then
        pass "release-generation term present: $term"
    else
        bad "release-generation term present: $term"
    fi
done

# Hardware crypto belongs to Gate 3, not the software-only Gate 2.
for check in "HQ-3.9" "HQ-3.10"; do
    if grep -q "$check" "$QUALIFICATION"; then
        pass "hardware crypto gate present: $check"
    else
        bad "hardware crypto gate present: $check"
    fi
done

# The model package stays revision 2; no new revision is introduced.
if grep -q 'MODEL-PACKAGE-FORMAT.md' "$PACKAGES" && \
   grep -q 'revision 2' "$PACKAGES"; then
    pass "the interface spec references revision 2"
else
    bad "the interface spec references revision 2"
fi
if grep -qiE 'model-package format revision [3-9]|package format version [3-9]' \
        "$PACKAGES" "$QUALIFICATION" "$REPLICA"; then
    bad "no new model-package revision is introduced"
else
    pass "no new model-package revision is introduced"
fi

# The evaluation plan must keep the claim boundary and the execution order.
for term in "Protection scope" "Out of scope" "Baseline A" "Baseline B" \
            "Baseline C" "HQ-2.1" "HQ-4.10" "BLOCKED"; do
    if grep -q "$term" "$EVALUATION"; then
        pass "evaluation term present: $term"
    else
        bad "evaluation term present: $term"
    fi
done

if grep -q 'does not imply extraction resistance' "$EVALUATION" && \
   grep -q 'a host gate is hardware qualification' "$EVALUATION"; then
    pass "the evaluation plan keeps the claim boundary explicit"
else
    bad "the evaluation plan keeps the claim boundary explicit"
fi

if grep -q 'factory tool is last' "$EVALUATION" && \
   grep -q 'HQ-4.14' "$EVALUATION"; then
    pass "the evaluation plan orders model loading before the factory tool"
else
    bad "the evaluation plan orders model loading before the factory tool"
fi

# Gate 4 must include the model-loading and cost tests, not only OTA lifecycle.
for term in "Gate 4A" "Gate 4B" "Gate 4C" "HQ-4.10" "HQ-4.11" \
            "HQ-4.12" "HQ-4.13" "HQ-4.14"; do
    if grep -q "$term" "$QUALIFICATION"; then
        pass "qualification term present: $term"
    else
        bad "qualification term present: $term"
    fi
done

# Gate 2 must name its real probes and keep the ordering and wipe limits.
for term in "tools/m4_gate2_runner.py" "host/m4_hq21_probe.c" \
            "tools/m4_hq24.py" "check-m4-gate2" "RFC 4231" \
            "signature, then DEK unwrap, then tag check" \
            "temporaries, registers or stack copies"; do
    if grep -q "$term" "$QUALIFICATION"; then
        pass "Gate 2 term present: $term"
    else
        bad "Gate 2 term present: $term"
    fi
done

# The evaluation plan must not call the host record a hardware result.
if grep -q 'Gate 2 pass is a host result only' "$EVALUATION" && \
   grep -q 'does not prove the HMAC peripheral' "$EVALUATION"; then
    pass "the evaluation plan limits the Gate 2 claim"
else
    bad "the evaluation plan limits the Gate 2 claim"
fi

# A hash record is consistency evidence, not third-party attestation. The
# plaintext boundary must separate a temporary decrypt from a release.
for term in "not independent third-party attestation" \
            "Temporary plaintext inside a cryptographic operation"; do
    if grep -q "$term" "$EVALUATION"; then
        pass "evidence boundary term present: $term"
    else
        bad "evidence boundary term present: $term"
    fi
done

# Gate 3 must not start before the readiness review. The qualification
# procedure and the readiness document must agree.
if grep -q 'M4-I3-GATE3-READINESS.md' "$QUALIFICATION" && \
   grep -q 'Decision: NOT READY' "$READINESS"; then
    pass "Gate 3 is gated by the readiness review"
else
    bad "Gate 3 is gated by the readiness review"
fi

if grep -q 'check-m4-gate3-readiness' "$QUALIFICATION"; then
    pass "the qualification procedure names the readiness gate"
else
    bad "the qualification procedure names the readiness gate"
fi

# PREPARED is progress, not credit. The three statuses must be defined and the
# two derived artifacts must be named from the readiness review.
for term in "PREPARED" "Counts toward" \
            "M4-I3-EFUSE-CHANGE-MATRIX.md" "M4-I3-FAILURE-POLICY.md"; do
    if grep -q "$term" "$READINESS"; then
        pass "readiness status term present: $term"
    else
        bad "readiness status term present: $term"
    fi
done

if grep -q 'reusable only on success' "$POLICY"; then
    pass "the failure policy separates success from a terminal outcome"
else
    bad "the failure policy separates success from a terminal outcome"
fi

if grep -q 'efuse-change-matrix.json' "$MATRIX" && \
   grep -q 'failure-policy.json' "$POLICY" && \
   grep -q 'test-keys/custody.json' "$READINESS"; then
    pass "the prepared artifacts are named from their review documents"
else
    bad "the prepared artifacts are named from their review documents"
fi

if grep -q 'device-generated' "$READINESS" && \
   grep -q 'production_key' "../logs/m4/gate3-readiness/test-keys/custody.json"; then
    pass "the test key custody record is test-only"
else
    bad "the test key custody record is test-only"
fi

if grep -q 'section 13.4' "$MATRIX" && grep -q 'section 13.6' "$POLICY"; then
    pass "the derived artifacts cite the frozen design"
else
    bad "the derived artifacts cite the frozen design"
fi

# The annotated tag must not move when this clone carries it. The public
# snapshot clone does not, so the tag is an extra check rather than the only
# reference for revision 1.
TAG_PRESENT=0
if git -C .. rev-parse "$TAG^{}" 2>/dev/null | grep -q "^$TAG_SHA$"; then
    pass "the frozen tag is unchanged"
    TAG_PRESENT=1
else
    printf 'SKIP  the frozen tag is not present in this clone\n'
fi

# Revision 1 must be preserved byte-for-byte. Strip the revision banner and the
# appended amendment, then compare with the pinned revision-1 SHA-256. The pin
# is the hash of the tagged file, so a shallow, tagless clone enforces the same
# invariant. A rewrite of revision 1 fails even though the tag itself is
# unchanged.
FROZEN_V1="$TMP/frozen-v1.md"
CURRENT_V1="$TMP/current-v1.md"
awk '
    /<!-- design-revision-2-start -->/ { skip = 1; next }
    /<!-- design-revision-2-end -->/   { skip = 0; next }
    /<!-- design-amendment-a1-start -->/ { exit }
    !skip { print }
' "$FROZEN" >"$CURRENT_V1"
if [ "$(sha256sum "$CURRENT_V1" | cut -d' ' -f1)" = "$V1_SHA256" ]; then
    pass "revision 1 matches the pinned bytes"
else
    bad "revision 1 matches the pinned bytes"
fi

if [ "$TAG_PRESENT" -eq 1 ]; then
    if git -C .. show "$TAG^{}:docs/M4-PROVISIONING.md" >"$FROZEN_V1" 2>/dev/null; then
        if [ "$(sha256sum "$FROZEN_V1" | cut -d' ' -f1)" = "$V1_SHA256" ]; then
            pass "the tagged revision 1 matches the pinned bytes"
        else
            bad "the tagged revision 1 matches the pinned bytes"
        fi
    else
        bad "the tagged revision 1 can be read"
    fi
fi

# The additive revision 2 must carry the adopted sequence and the new gate.
for term in "## 13. Amendment A1" "ALLOW_EFUSE_RD_DIS" "dsign_pending" \
            "dsign_fault" "WR_DIS.RD_DIS" "HQ-3.11" "no in-field"; do
    if grep -q "$term" "$FROZEN"; then
        pass "revision 2 term present: $term"
    else
        bad "revision 2 term present: $term"
    fi
done

if grep -q 'ADOPTED by design revision 2' "$DSIGN"; then
    pass "the D_SIGN decision is adopted by revision 2"
else
    bad "the D_SIGN decision is adopted by revision 2"
fi

if grep -q 'HQ-3.11' "$QUALIFICATION" && \
   grep -q 'design revision 2' "$QUALIFICATION"; then
    pass "the qualification procedure carries the revision 2 gate"
else
    bad "the qualification procedure carries the revision 2 gate"
fi

# The host gate counts recorded in the qualification section must match the
# committed gates. If a gate count changes, update the record and this check in
# the same commit, so the number cannot drift away from the gate output.
for row in "D_UNWRAP | 94 checks" "D_SIGN | 84 checks" \
           "DS parameter | 51 checks" "H3-A otadata capture | 15 checks" \
           "H3-B matrix preparation | 17 checks" \
           "H3 evidence validation | 33 checks"; do
    if grep -Fq "$row" "$QUALIFICATION"; then
        pass "recorded host gate count: $row"
    else
        bad "recorded host gate count: $row"
    fi
done

if grep -Fq 'H4.3 | AES-256-GCM encrypt/decrypt KAT | A | `PASS`' "$SWPLAN"; then
    pass "the H4.3 full-record KAT is recorded as PASS"
else
    bad "the H4.3 full-record KAT is recorded as PASS"
fi

# The two outstanding H3 runs must each have a preparation pack that states it
# authorises nothing and covers the full case set. A future edit that drops the
# authorisation warning or a case fails here.
if grep -Fq 'PREPARATION ONLY. NOT AUTHORISED TO EXECUTE.' "$H3A_PACK" && \
   grep -Fq 'does not authorise a flash write' "$H3A_PACK"; then
    pass "the H3-A run pack is preparation only and authorises nothing"
else
    bad "the H3-A run pack is preparation only and authorises nothing"
fi

for case in 'erased' 'valid sequence' 'PENDING_VERIFY' 'invalid CRC' \
            'both slots populated' 'conflicting metadata'; do
    if grep -Fqi "$case" "$H3A_PACK"; then
        pass "H3-A run pack covers: $case"
    else
        bad "H3-A run pack covers: $case"
    fi
done

if grep -Fq 'no-otadata-partition' "$H3A_PACK" && \
   grep -Fq 'Do not run on Board A' "$H3A_PACK"; then
    pass "the H3-A run pack records the Board A layout blocker"
else
    bad "the H3-A run pack records the Board A layout blocker"
fi

if grep -Fq 'PREPARATION ONLY. NOT AUTHORISED TO EXECUTE. NO BURN.' "$H3B_PACK" && \
   grep -Fq 'does not authorise a key ceremony' "$H3B_PACK"; then
    pass "the H3-B run pack is preparation only and authorises no burn"
else
    bad "the H3-B run pack is preparation only and authorises no burn"
fi

for variant in 'control.bin' 'modified.bin' 'wrong-key.bin' \
               'invalid-block.bin'; do
    if grep -Fq "$variant" "$H3B_PACK"; then
        pass "H3-B run pack covers: $variant"
    else
        bad "H3-B run pack covers: $variant"
    fi
done

if grep -Fq 'espefuse.py --port /dev/ttyACM0 summary' "$H3B_PACK" && \
   grep -Fq 'Destruction attestation' "$H3B_PACK"; then
    pass "the H3-B run pack records read-only eFuse checks and key destruction"
else
    bad "the H3-B run pack records read-only eFuse checks and key destruction"
fi

# A preparation pack must never embed key material or a board MAC. This is a
# cheap structural guard, not a substitute for review.
if grep -nEi 'BEGIN [A-Z ]*PRIVATE KEY|[0-9a-f]{2}(:[0-9a-f]{2}){5}' "$H3A_PACK" "$H3B_PACK"; then
    bad "a run pack embeds key material or a board MAC"
else
    pass "the run packs embed no key material and no board MAC"
fi

if grep -Fq 'M4-I3-H3A-RUN-PACK.md' "$QUALIFICATION" && \
   grep -Fq 'M4-I3-H3B-RUN-PACK.md' "$QUALIFICATION"; then
    pass "the qualification record points at both H3 preparation packs"
else
    bad "the qualification record points at both H3 preparation packs"
fi

# The run packs must name the schemas and the validator that a completed pack
# is checked with, or an operator cannot produce a pack that passes.
if grep -Fq 'm4-h3a-preboot-evidence/v1' "$H3A_PACK" && \
   grep -Fq 'm4_h3_evidence_check.py check' "$H3A_PACK"; then
    pass "the H3-A run pack names its schema and validator"
else
    bad "the H3-A run pack names its schema and validator"
fi

if grep -Fq 'm4-h3b-signature-evidence/v1' "$H3B_PACK" && \
   grep -Fq 'm4_h3_evidence_check.py check' "$H3B_PACK"; then
    pass "the H3-B run pack names its schema and validator"
else
    bad "the H3-B run pack names its schema and validator"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 documentation gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 documentation gate PASS\n'
exit 0
