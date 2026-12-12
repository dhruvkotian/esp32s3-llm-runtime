#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 H3-A pre-boot otadata capture gate.
#
# Host only. Runs the decoder self-test over the six case images and proves the
# tool has no write path: it never writes flash, never calls an OTA state API
# and leaves the chip in download mode after a read. Staging a case image is a
# separate, authorised operation and is not implemented here.
#
# Run from host/: ./check_m4_otadata_capture.sh

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
TOOL="$REPO/tools/m4_otadata_capture.py"

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

if python3 "$TOOL" selftest; then
    pass "the otadata decoder passes the six-case self-test"
else
    bad "the otadata decoder self-test"
fi

# No write path and no OTA state transition anywhere in the tool.
if grep -nE 'write_flash|esp_ota_begin|esp_ota_write|esp_ota_end|esp_ota_set_boot_partition|esp_ota_mark_app_valid|esp_partition_write|esp_partition_erase|esp_efuse_|nvs_set|nvs_commit' \
        "$TOOL"; then
    bad "the capture tool has no write or OTA state path"
else
    pass "the capture tool has no write or OTA state path"
fi

# A read must leave the chip in download mode so no application boot can
# normalise the sectors before the operator decides what to do.
if grep -Fq -- '"--after", "no_reset"' "$TOOL" && \
   grep -Fq -- '"read_flash"' "$TOOL"; then
    pass "a read uses read_flash and leaves the chip in download mode"
else
    bad "a read uses read_flash and leaves the chip in download mode"
fi

# The offset must be discovered from the live table, not assumed. The IDF
# default (0xE000) is wrong for the H3 test layout (0x15000), and a factory
# image has no otadata partition at all.
if grep -Fq 'find_otadata' "$TOOL" && \
   grep -Fq 'args.offset is None' "$TOOL"; then
    pass "a read discovers the data/ota partition instead of assuming an offset"
else
    bad "a read discovers the data/ota partition instead of assuming an offset"
fi

if grep -Fq 'DEFAULT_OFFSET' "$TOOL"; then
    bad "the tool carries no hardcoded default otadata offset"
else
    pass "the tool carries no hardcoded default otadata offset"
fi

if LC_ALL=C grep -nP '[^\x00-\x7F]' "$TOOL" check_m4_otadata_capture.sh; then
    bad "ASCII only, no em dashes"
else
    pass "ASCII only, no em dashes"
fi

if [ "$fail" -ne 0 ]; then
    printf '\nM4-I3 H3-A capture gate FAIL\n'
    exit 1
fi

printf '\nM4-I3 H3-A capture gate PASS (read-only, no board)\n'
exit 0
