#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Regenerate SOURCES.sha256 and provenance/core-vs-798a075.patch.
#
# Run from the repository root. The base tree is read from the research repo
# with `git show`, so no working copy is touched.
#
#   BASE_REPO=../esp32s3-inference ./provenance/regen.sh
#
# Only files listed in SOURCES.base.sha256 are diffed; runtime-only additions
# are listed in EXTRA below and appear in the patch as new files.

set -eu

BASE_REPO=${BASE_REPO:-../esp32s3-inference}
BASE_COMMIT=${BASE_COMMIT:-798a07570498ab69adb54d3755ef13ebd32dfbba}
PATCH=provenance/core-vs-798a075.patch

# Core files with a counterpart at BASE_COMMIT.
BASE_FILES=$(awk '{print $2}' SOURCES.base.sha256)
# Core files added by this repository, with no base counterpart.
EXTRA="src/core/dot_s8_backend.h src/core/kv_cache.h src/core/kv_cache.c"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT INT TERM

: >"$PATCH"
for f in $BASE_FILES; do
    rel=${f#src/core/}
    git -C "$BASE_REPO" show "$BASE_COMMIT:firmware/main/$rel" >"$TMP/base"
    if ! cmp -s "$TMP/base" "$f"; then
        diff -u --label "a/$f" --label "b/$f" "$TMP/base" "$f" >>"$PATCH" || true
    fi
done
for f in $EXTRA; do
    diff -u --label /dev/null --label "b/$f" /dev/null "$f" >>"$PATCH" || true
done

# shellcheck disable=SC2086
sha256sum $BASE_FILES $EXTRA >SOURCES.sha256

printf 'regenerated %s (%d hunks) and SOURCES.sha256\n' \
    "$PATCH" "$(grep -c '^@@' "$PATCH")"
