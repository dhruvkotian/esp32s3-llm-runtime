#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Secure-profile build record successor.
#
# The frozen scripts/build_record.sh was reviewed and signed for the Phase 1
# package. It embeds the disarmed structural checker, which is correct for a
# disarmed build and is expected to report armed-macro and Candidate A offset
# differences on a secure build. Those differences are by design, not defects,
# but they must not be recorded as unexplained failures.
#
# This wrapper keeps the frozen record generator and its configuration checks,
# then replaces only the structural_check section with the secure-profile
# checker. The record is written only if the secure checker passes with zero
# failures. The frozen script is not modified.
#
# Usage: scripts/build_record_secure.sh [build-dir] [output-file]
#
# Environment, same as the frozen script:
#   BUILD_RECORD_DEFAULTS, BUILD_RECORD_OVERLAY, BUILD_RECORD_EFFECTIVE,
#   BUILD_RECORD_EXPECT, BUILD_RECORD_CONFIG_JSON
# Additional:
#   M4_SECURE_EXPECTATIONS  secure option expectations
#                           (default: scripts/secure_config_expectations.txt)

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${1:-"$APP_DIR/build-secure"}
OUT=${2:-"$APP_DIR/artifacts/build-record-secure.txt"}
case "$BUILD_DIR" in
    /*) ;;
    *) BUILD_DIR="$APP_DIR/$BUILD_DIR" ;;
esac
case "$OUT" in
    /*) ;;
    *) OUT="$APP_DIR/$OUT" ;;
esac

FROZEN="$APP_DIR/scripts/build_record.sh"
CHECKER="$APP_DIR/scripts/structural_check_secure.sh"
EXPECTATIONS=${M4_SECURE_EXPECTATIONS:-${BUILD_RECORD_EXPECT:-"$APP_DIR/scripts/secure_config_expectations.txt"}}

if [ ! -x "$FROZEN" ]; then
    echo "ERROR: frozen record generator is missing: $FROZEN" >&2
    exit 2
fi
if [ ! -x "$CHECKER" ]; then
    echo "ERROR: secure structural checker is missing: $CHECKER" >&2
    exit 2
fi

if [ -z "${BUILD_RECORD_CONFIG_JSON:-}" ]; then
    BUILD_RECORD_CONFIG_JSON="${OUT%.*}.config.json"
    export BUILD_RECORD_CONFIG_JSON
fi

TMP_RECORD=$(mktemp) || exit 2
TMP_CHECK=$(mktemp) || exit 2
TMP_LOG=$(mktemp) || exit 2
cleanup() {
    rm -f "$TMP_RECORD" "$TMP_CHECK" "$TMP_LOG"
}
trap cleanup EXIT

mkdir -p "$(dirname "$OUT")"

# Run the frozen generator. It writes the record text and the configuration
# JSON, and it fails on a missing overlay, a short bootloader margin, or a
# bootloader header without the read-protection option.
if ! BUILD_RECORD_SECURE=1 \
    "$FROZEN" "$BUILD_DIR" "$TMP_RECORD" >"$TMP_LOG" 2>&1; then
    cat "$TMP_LOG" >&2
    rm -f "$BUILD_RECORD_CONFIG_JSON"
    echo "ERROR: the frozen record generator failed; no record written" >&2
    exit 2
fi

# Run the secure profile checker independently. Its result is authoritative for
# a secure build.
M4_SECURE_EXPECTATIONS="$EXPECTATIONS" \
    "$CHECKER" "$BUILD_DIR" >"$TMP_CHECK" 2>&1
CHECK_RC=$?
sed 's/^/  /' "$TMP_CHECK"

if [ "$CHECK_RC" -ne 0 ]; then
    rm -f "$BUILD_RECORD_CONFIG_JSON"
    echo "ERROR: secure structural checks failed; no record written" >&2
    exit 2
fi

# Replace only the structural_check section. Everything else in the record is
# produced by the frozen generator.
if ! awk -v checkfile="$TMP_CHECK" '
    $0 == "structural_check" {
        print
        while ((getline line < checkfile) > 0) {
            print "  " line
        }
        close(checkfile)
        skipping = 1
        next
    }
    skipping && $0 == "end_of_record" {
        skipping = 0
        print
        next
    }
    skipping { next }
    { print }
' "$TMP_RECORD" > "$OUT"; then
    rm -f "$OUT" "$BUILD_RECORD_CONFIG_JSON"
    echo "ERROR: could not write the secure record" >&2
    exit 2
fi

if ! grep -q 'STRUCTURAL CHECK (SECURE): PASS' "$OUT"; then
    rm -f "$OUT" "$BUILD_RECORD_CONFIG_JSON"
    echo "ERROR: the secure structural result is missing from the record" >&2
    exit 2
fi

echo "secure build record written to $OUT"
