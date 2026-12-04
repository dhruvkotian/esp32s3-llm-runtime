#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The runtime API version must have exactly one value.
#
# src/rt_version.h is what the code compares against a manifest's runtime_min.
# library.properties is what the Arduino tooling and the release tag use. If
# they drift, a model can be accepted by a runtime that does not admit to
# being that new.
#
# Run from host/: ./check_version.sh

set -u

PROPS=../library.properties
HDR=../src/rt_version.h
PLATFORMIO=../library.json
IDF_MANIFEST=../idf_component.yml

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

prop=$(sed -n 's/^version=//p' "$PROPS" | tr -d ' \r')
str=$(sed -n 's/^#define RT_VERSION_STRING "\(.*\)"/\1/p' "$HDR" | tr -d ' \r')
maj=$(sed -n 's/^#define RT_VERSION_MAJOR \([0-9]*\)/\1/p' "$HDR")
min=$(sed -n 's/^#define RT_VERSION_MINOR \([0-9]*\)/\1/p' "$HDR")
pat=$(sed -n 's/^#define RT_VERSION_PATCH \([0-9]*\)/\1/p' "$HDR")

if [ -z "$prop" ] || [ -z "$str" ]; then
    bad "could not read a version from $PROPS or $HDR"
else
    if [ "$prop" = "$str" ]; then
        pass "library.properties and RT_VERSION_STRING agree ($prop)"
    else
        bad "library.properties=$prop, RT_VERSION_STRING=$str"
    fi
    if [ "$str" = "$maj.$min.$pat" ]; then
        pass "version components agree with the string"
    else
        bad "components are $maj.$min.$pat, string is $str"
    fi
fi

# PlatformIO reads library.json, which carries its own copy of the version.
if [ -f "$PLATFORMIO" ]; then
    pio=$(sed -n 's/^  "version": "\([^"]*\)".*/\1/p' "$PLATFORMIO")
    if [ -z "$pio" ]; then
        bad "could not read version from $PLATFORMIO"
    elif [ "$pio" = "$prop" ]; then
        pass "library.json and library.properties agree ($pio)"
    else
        bad "library.json=$pio, library.properties=$prop"
    fi
fi

# The ESP-IDF Component Manager publishes the same version from its manifest.
if [ -f "$IDF_MANIFEST" ]; then
    idf=$(sed -n 's/^version:[[:space:]]*//p' "$IDF_MANIFEST" | head -n 1 | tr -d ' \r')
    if [ -z "$idf" ]; then
        bad "could not read version from $IDF_MANIFEST"
    elif [ "$idf" = "$prop" ]; then
        pass "idf_component.yml and library.properties agree ($idf)"
    else
        bad "idf_component.yml=$idf, library.properties=$prop"
    fi
else
    bad "missing $IDF_MANIFEST"
fi

echo
if [ "$fail" -eq 0 ]; then
    echo "all version checks passed"
else
    echo "version checks failed"
fi
exit "$fail"
