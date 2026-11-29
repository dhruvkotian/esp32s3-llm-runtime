#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Manifest and inspect regression test.
#
# Uses a synthetic container from make_test_model.py, so it runs in CI without
# the research weights or a board. Every case asserts a specific error code;
# "it failed" is not enough when the point is to tell corrupt, unsupported,
# too-new and bad-manifest apart.
#
# Run from host/: ./check_manifest.sh

set -u

CC=${CC:-cc}
PROBE=./build/manifest_probe
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ ! -x "$PROBE" ]; then
    echo "build $PROBE first (make check-manifest)" >&2
    exit 1
fi

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }
LAST=""

gen() { # $1 = stem, $2 = "moe" to include a sidecar
    python3 make_test_model.py "$TMP/$1.m8" "$TMP/$1.moe" >/dev/null
    if [ "${2:-}" = "moe" ]; then
        python3 ../tools/m8_manifest.py --model "$TMP/$1.m8" \
            --moe "$TMP/$1.moe" --id test-model --name "Test Model" \
            --license-weights CC0-1.0 --license-tokenizer CC0-1.0 >/dev/null
    else
        rm -f "$TMP/$1.moe"
        python3 ../tools/m8_manifest.py --model "$TMP/$1.m8" \
            --id test-model --name "Test Model" \
            --license-weights CC0-1.0 --license-tokenizer CC0-1.0 >/dev/null
    fi
}

fresh() { # $1 = new stem, $2 = source stem
    cp "$TMP/$2.m8" "$TMP/$1.m8"
    if [ -f "$TMP/$2.manifest.json" ]; then
        cp "$TMP/$2.manifest.json" "$TMP/$1.manifest.json"
    fi
    if [ -f "$TMP/$2.moe" ]; then
        cp "$TMP/$2.moe" "$TMP/$1.moe"
        # The manifest names its sidecar, so keep the copy self-consistent.
        if grep -q '"moe"' "$TMP/$1.manifest.json" 2>/dev/null; then
            jset "$TMP/$1.manifest.json" moe.file "\"$1.moe\""
        fi
    fi
}

run() { # $1 = description, $2 = expected rc, rest = probe args
    desc=$1
    want=$2
    shift 2
    LAST=$("$PROBE" "$@" 2>/dev/null)
    rc=$(printf '%s\n' "$LAST" | sed -n 's/^rc=//p')
    if [ "$rc" = "$want" ]; then
        pass "$desc"
    else
        bad "$desc (rc=$rc want=$want)"
        printf '%s\n' "$LAST" | sed 's/^/      /'
    fi
}

kv() { # $1 = description, $2 = key, $3 = value
    got=$(printf '%s\n' "$LAST" | sed -n "s/^$2=//p")
    if [ "$got" = "$3" ]; then
        pass "$1"
    else
        bad "$1 ($2=$got want=$3)"
    fi
}

jset() { # $1 file, $2 dotted key, $3 JSON value
    python3 - "$1" "$2" "$3" <<'EOF'
import json, sys
path, key, value = sys.argv[1], sys.argv[2], sys.argv[3]
with open(path) as f:
    doc = json.load(f)
cur = doc
parts = key.split(".")
for p in parts[:-1]:
    cur = cur[p]
cur[parts[-1]] = json.loads(value)
with open(path, "w") as f:
    json.dump(doc, f, indent=2)
    f.write("\n")
EOF
}

genv3() { # $1 = stem
    python3 make_test_model.py "$TMP/$1.m8" "$TMP/$1.moe" \
        --moe-version 3 --moe-experts 4 >/dev/null
    python3 ../tools/m8_manifest.py --model "$TMP/$1.m8" \
        --moe "$TMP/$1.moe" --id test-model --name "Test Model" \
        --license-weights CC0-1.0 --license-tokenizer CC0-1.0 >/dev/null
}

gen base
gen pair moe
genv3 v3

# --- happy paths ----------------------------------------------------------
run "valid manifest, header only" 0 inspect "$TMP/base.m8"
kv  "  manifest is reported present" manifest 1
kv  "  id comes from the manifest" id test-model
kv  "  features include top1" features 0x2

run "valid manifest, full hash" 0 inspect "$TMP/base.m8" h
kv  "  hash was checked" hash_checked 1

fresh legacy base
rm -f "$TMP/legacy.manifest.json"
run "model without a manifest still inspects" 0 inspect "$TMP/legacy.m8"
kv  "  legacy model is not described" manifest 0

run "find by id" 0 find "$TMP" test-model
kv  "  find returns the manifest id" id test-model
run "find an unknown id" -110 find "$TMP" no-such-model

run "valid sidecar" 0 inspect "$TMP/pair.m8" h
kv  "  sidecar is reported" moe 1
kv  "  sidecar geometry: experts" moe_experts 2
kv  "  sidecar geometry: header" moe_header_bytes 4096
kv  "  sidecar geometry: router" moe_router_bytes 64
kv  "  sidecar geometry: expert block" moe_expert_bytes 800

run "version 3 sidecar" 0 inspect "$TMP/v3.m8" h
kv  "  version 3 sidecar is reported" moe 1
kv  "  version 3 hash was checked" hash_checked 1
kv  "  version 3 geometry: experts" moe_experts 4
kv  "  version 3 geometry: expert block" moe_expert_bytes 800

# --- integrity ------------------------------------------------------------
fresh tamper base
# Flip a weight byte, not a tokenizer byte: the tokenizer CRC is checked
# even without RT_INSPECT_HASH, so only the weights exercise the hash path.
python3 - "$TMP/tamper.m8" <<'EOF'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
b[4096 + 16] ^= 0xFF
open(p, "wb").write(b)
EOF
run "payload tamper is invisible to a header-only inspect" 0 \
    inspect "$TMP/tamper.m8"
run "payload tamper is caught by the full hash" -109 \
    inspect "$TMP/tamper.m8" h

fresh badcrc base
python3 - "$TMP/badcrc.m8" <<'EOF'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
b[20] ^= 0xFF
open(p, "wb").write(b)
EOF
run "header CRC tamper is corrupt" -106 inspect "$TMP/badcrc.m8"

fresh tok base
jset "$TMP/tok.manifest.json" tokenizer.crc32 '"0xdeadbeef"'
run "tokenizer CRC mismatch is corrupt" -106 inspect "$TMP/tok.m8"

fresh size base
jset "$TMP/size.manifest.json" container.bytes 1234
run "container size mismatch is corrupt" -106 inspect "$TMP/size.m8"

# --- schema and compatibility --------------------------------------------
fresh dim base
jset "$TMP/dim.manifest.json" config.dim 64
run "config mismatch is a bad manifest" -108 inspect "$TMP/dim.m8"

fresh quant base
jset "$TMP/quant.manifest.json" config.weights '"f32"'
run "unsupported quantisation" -102 inspect "$TMP/quant.m8"

fresh newrt base
jset "$TMP/newrt.manifest.json" runtime_min '"9.0.0"'
run "runtime_min newer than this runtime" -107 inspect "$TMP/newrt.m8"

fresh schema base
jset "$TMP/schema.manifest.json" manifest_version 2
run "newer manifest schema" -107 inspect "$TMP/schema.m8"

fresh unknown base
jset "$TMP/unknown.manifest.json" surprise 1
run "unknown key is rejected" -108 inspect "$TMP/unknown.m8"

fresh dup base
python3 - "$TMP/dup.manifest.json" <<'EOF'
import sys
p = sys.argv[1]
s = open(p).read().rstrip()
assert s.endswith("}")
open(p, "w").write(s[:-1] + ',\n  "id": "duplicate"\n}\n')
EOF
run "duplicate key is rejected" -108 inspect "$TMP/dup.m8"

fresh comma base
python3 - "$TMP/comma.manifest.json" <<'EOF'
import sys
p = sys.argv[1]
s = open(p).read().rstrip()
assert s.endswith("}")
open(p, "w").write(s[:-1] + ",\n}\n")
EOF
run "trailing comma is rejected" -108 inspect "$TMP/comma.m8"

fresh feature base
jset "$TMP/feature.manifest.json" features '["moe","warp"]'
run "unknown feature is unsupported" -102 inspect "$TMP/feature.m8"

fresh streaming base
jset "$TMP/streaming.manifest.json" features '["streaming"]'
run "declared but unimplemented feature" -102 inspect "$TMP/streaming.m8"

# --- sidecar --------------------------------------------------------------
fresh nomoe pair
rm -f "$TMP/nomoe.moe"
run "declared sidecar is missing" -104 inspect "$TMP/nomoe.m8"

fresh moehash pair
python3 - "$TMP/moehash.moe" <<'EOF'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
b[-1] ^= 0xFF
open(p, "wb").write(b)
EOF
run "sidecar tamper is caught by the full hash" -109 inspect "$TMP/moehash.m8" h

fresh moeexp pair
jset "$TMP/moeexp.manifest.json" moe.experts 3
run "sidecar expert count mismatch" -108 inspect "$TMP/moeexp.m8"

echo
if [ "$fail" -eq 0 ]; then
    echo "all manifest checks passed"
else
    echo "manifest checks failed"
fi
exit "$fail"
