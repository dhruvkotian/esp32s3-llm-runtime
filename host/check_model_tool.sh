#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Cross-check the PC model tool against the firmware parser.
#
# The Python inspector is allowed to be convenient, but it must not disagree
# with rt_model_inspect() about whether a model is supported. This gate runs
# both on the same fixtures, then exercises verify, convert, deploy and the
# benchmark report.
#
# Run from host/: ./check_model_tool.sh

set -u

PROBE=./build/inspect_json
TOOL=../tools/model_tool.py
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ ! -x "$PROBE" ]; then
    echo "build $PROBE first (make check-model-tool)" >&2
    exit 1
fi

fail=0
pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=1; }

# --- the envelope constants must be the firmware's -------------------------
python3 - "$TOOL" ../src/core/llm.h <<'EOF' || fail=1
import re, sys
import importlib.util
tool_path, header = sys.argv[1], sys.argv[2]
spec = importlib.util.spec_from_file_location("model_tool", tool_path)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
text = open(header).read()
want = {
    "dim": ("LLM_ENV_DIM_MIN", "LLM_ENV_DIM_MAX"),
    "hidden": ("LLM_ENV_HIDDEN_MIN", "LLM_ENV_HIDDEN_MAX"),
    "layers": ("LLM_ENV_LAYERS_MIN", "LLM_ENV_LAYERS_MAX"),
    "heads": ("LLM_ENV_HEADS_MIN", "LLM_ENV_HEADS_MAX"),
    "kv_heads": ("LLM_ENV_KV_HEADS_MIN", "LLM_ENV_KV_HEADS_MAX"),
    "head_size": ("LLM_ENV_HEAD_SIZE_MIN", "LLM_ENV_HEAD_SIZE_MAX"),
    "vocab": ("LLM_ENV_VOCAB_MIN", "LLM_ENV_VOCAB_MAX"),
    "seq": ("LLM_ENV_SEQ_MIN", "LLM_ENV_SEQ_MAX"),
}
bad = 0
for key, (lo_name, hi_name) in want.items():
    lo = int(re.search(rf"#define\s+{lo_name}\s+(\d+)", text).group(1))
    hi = int(re.search(rf"#define\s+{hi_name}\s+(\d+)", text).group(1))
    if mod.ENVELOPE[key] != (lo, hi):
        print(f"FAIL  envelope {key}: tool={mod.ENVELOPE[key]} header=({lo}, {hi})")
        bad = 1
if not bad:
    print("PASS  tool envelope matches src/core/llm.h")
sys.exit(bad)
EOF

# --- geometry rules match the firmware's shape check ----------------------
python3 - "$TOOL" <<'EOF' || fail=1
import importlib.util
import sys

spec = importlib.util.spec_from_file_location("model_tool", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

def shape(dim, heads, kv_heads, hidden=16, layers=1, vocab=259, seq=64, ctx=64):
    return {
        "dim": dim, "hidden": hidden, "layers": layers, "heads": heads,
        "kv_heads": kv_heads, "vocab": vocab, "seq": seq, "ctx": ctx,
    }

bad = 0
# The int8 K/V path covers head sizes 8, 16 and 32.
for dim, heads, kv in ((8, 1, 1), (64, 4, 2), (64, 2, 1)):
    ok, why = mod.shape_check(shape(dim, heads, kv))
    if not ok:
        print(f"FAIL  shape {dim}/{heads}/{kv} refused: {why}")
        bad = 1
    if mod.kv_kernel(shape(dim, heads, kv)) != "int8":
        print(f"FAIL  shape {dim}/{heads}/{kv} did not select int8 KV")
        bad = 1
# A packed 8-wide record holds two KV heads, so three cannot be addressed.
ok, why = mod.shape_check(shape(48, 6, 3))
if ok or "even number of kv_heads" not in why:
    print(f"FAIL  head_size 8 with three KV heads: ok={ok} why={why!r}")
    bad = 1
if mod.kv_kernel(shape(48, 6, 3)) != "fp32":
    print("FAIL  an unaddressable 8-wide layout did not fall back")
    bad = 1
# An odd head size cannot be paired for the rotary table.
ok, why = mod.shape_check(shape(56, 8, 2))
if ok or "head_size must be even" not in why:
    print(f"FAIL  odd head_size accepted: ok={ok} why={why!r}")
    bad = 1
# An unsupported head size keeps int8 weights and selects fp32 K/V.
ok, _ = mod.shape_check(shape(48, 4, 2))
if not ok or mod.kv_kernel(shape(48, 4, 2)) != "fp32":
    print("FAIL  head_size 12 should be accepted with fp32 KV")
    bad = 1
if not bad:
    print("PASS  tool geometry rules match the firmware")
sys.exit(bad)
EOF

# --- fixtures --------------------------------------------------------------
gen() { # $1 = stem, $2 = extra make_test_model args
    python3 make_test_model.py "$TMP/$1.m8" "$TMP/$1.moe" $2 >/dev/null
    python3 ../tools/m8_manifest.py --model "$TMP/$1.m8" --moe "$TMP/$1.moe" \
        --id "$1" --name "Fixture $1" \
        --license-weights CC0-1.0 --license-tokenizer CC0-1.0 >/dev/null
}

gen dense ""
gen pair "--moe-version 3 --moe-experts 4 --moe-pattern 3 --pattern 2"
gen deep "--layers 33"

fresh() { # $1 = new stem, $2 = source stem
    cp "$TMP/$2.m8" "$TMP/$1.m8"
    cp "$TMP/$2.manifest.json" "$TMP/$1.manifest.json"
    if [ -f "$TMP/$2.moe" ]; then
        cp "$TMP/$2.moe" "$TMP/$1.moe"
        python3 - "$TMP/$1.manifest.json" "$1.moe" <<'EOF'
import json, sys
p, name = sys.argv[1], sys.argv[2]
d = json.load(open(p))
if d.get("moe"):
    d["moe"]["file"] = name
json.dump(d, open(p, "w"), indent=2)
open(p, "a").write("\n")
EOF
    fi
}

fresh legacy dense
rm -f "$TMP/legacy.manifest.json"
fresh tamper dense
python3 - "$TMP/tamper.m8" <<'EOF'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
b[4096 + 8] ^= 0xFF
open(p, "wb").write(b)
EOF
fresh badcfg dense
python3 - "$TMP/badcfg.manifest.json" <<'EOF'
import json, sys
p = sys.argv[1]
d = json.load(open(p))
d["config"]["dim"] = 64
json.dump(d, open(p, "w"), indent=2)
open(p, "a").write("\n")
EOF

# --- firmware cross-check --------------------------------------------------
cross() { # $1 = stem, $2 = extra tool args
    if python3 "$TOOL" inspect "$TMP/$1.m8" --json - --firmware-probe "$PROBE" $2 \
            >/dev/null 2>"$TMP/err"; then
        pass "tool and firmware agree: $1"
    else
        bad "tool and firmware agree: $1"
        sed 's/^/      /' "$TMP/err"
    fi
}

cross dense ""
cross pair ""
cross deep ""
cross legacy ""
cross tamper ""
cross tamper "--verify-hash"
cross badcfg ""

# --- inspect reports the expected verdict ----------------------------------
check_status() { # $1 = stem, $2 = expected status, $3 = extra args
    got=$(python3 "$TOOL" inspect "$TMP/$1.m8" --json - $3 2>/dev/null \
        | python3 -c 'import json,sys; print(json.load(sys.stdin)["compatibility"]["status"])')
    if [ "$got" = "$2" ]; then
        pass "inspect $1 is $2"
    else
        bad "inspect $1 is $got, want $2"
    fi
}

check_status dense SUPPORTED ""
check_status deep UNSUPPORTED ""
check_status legacy SUPPORTED ""
check_status badcfg UNSUPPORTED ""
check_status tamper UNSUPPORTED "--verify-hash"

# The memory estimate must be an ordered range, not a single invented number.
python3 - "$TOOL" "$TMP/pair.m8" <<'EOF' || fail=1
import importlib.util, sys
spec = importlib.util.spec_from_file_location("model_tool", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
r = mod.inspect_model(sys.argv[2])
m = r["memory"]
assert m["internal_min_bytes"] <= m["internal_max_bytes"], m
assert m["psram_min_bytes"] <= m["psram_max_bytes"], m
assert m["int8_embedding_bytes"] + m["int8_other_bytes"] == m["int8_bytes"], m
print("PASS  memory estimate is an ordered range")
EOF

# --- verify ----------------------------------------------------------------
if python3 "$TOOL" verify "$TMP/dense.m8" >/dev/null 2>&1; then
    pass "verify accepts a valid model"
else
    bad "verify accepts a valid model"
fi
if python3 "$TOOL" verify "$TMP/tamper.m8" >/dev/null 2>&1; then
    bad "verify rejects a tampered model"
else
    pass "verify rejects a tampered model"
fi
if python3 "$TOOL" verify "$TMP/legacy.m8" --allow-legacy >/dev/null 2>&1; then
    pass "verify --allow-legacy accepts a manifest-free model"
else
    bad "verify --allow-legacy accepts a manifest-free model"
fi

# --- convert ---------------------------------------------------------------
if python3 "$TOOL" convert --model "$TMP/pair.m8" --out "$TMP/bundle" \
        --id fixture-pair --name "Fixture Pair" \
        --license-weights CC0-1.0 --license-tokenizer CC0-1.0 \
        >/dev/null 2>&1; then
    pass "convert builds a bundle"
else
    bad "convert builds a bundle"
fi
if python3 "$TOOL" verify "$TMP/bundle/fixture-pair.m8" >/dev/null 2>&1; then
    pass "the bundle verifies"
else
    bad "the bundle verifies"
fi
if [ -f "$TMP/bundle/SHA256SUMS" ] && [ -f "$TMP/bundle/fixture-pair.moe" ]; then
    pass "the bundle carries the sidecar and checksums"
else
    bad "the bundle carries the sidecar and checksums"
fi

# --- deploy ----------------------------------------------------------------
if python3 "$TOOL" deploy --target sd --dest "$TMP/card/models" \
        --model "$TMP/bundle/fixture-pair.m8" >/dev/null 2>&1; then
    if cmp -s "$TMP/bundle/fixture-pair.m8" "$TMP/card/models/fixture-pair.m8" \
       && cmp -s "$TMP/bundle/fixture-pair.moe" "$TMP/card/models/fixture-pair.moe"; then
        pass "deploy --target sd copies byte-identical files"
    else
        bad "deploy --target sd copies byte-identical files"
    fi
else
    bad "deploy --target sd completes"
fi

if python3 "$TOOL" deploy --target flash --moe "$TMP/pair.moe" \
        --out "$TMP/weights.img" --partition-size 1048576 >/dev/null 2>&1; then
    python3 - "$TMP/pair.moe" "$TMP/weights.img" <<'EOF' || fail=1
import struct, sys
moe = open(sys.argv[1], "rb").read()
img = open(sys.argv[2], "rb").read()
assert len(img) == 16 + len(moe), (len(img), len(moe))
assert struct.unpack_from("<I", img, 0)[0] == len(moe)
assert img[4:16] == b"\0" * 12
assert img[16:] == moe
print("PASS  deploy --target flash writes the 16-byte prefix and the sidecar")
EOF
else
    bad "deploy --target flash completes"
fi

# --- benchmark report ------------------------------------------------------
if python3 ../tools/bench_report.py --self-test >/dev/null 2>&1; then
    pass "bench report self-test"
else
    bad "bench report self-test"
fi

# A fixture capture, not evidence: it exercises the parser and the hash
# resolution against the committed redistributable model, so the gate does not
# need host/models/default.m8 (which is a local research artifact).
cat > "$TMP/kv_fixture.log" <<'EOF'
KV_BENCH ready
arduino_core=3.3.12 cpu_mhz=240
KV model=/sdcard/models/synthetic48-q8.m8
KV geometry dim=48 hidden=128 layers=4 heads=4 kv=2 vocab=512 seq=256 ctx=256
PASS  decode runs
KV ctx=64 decode tokens=16 us=64157 per_token_us=4009 tok_s=249
EOF

if python3 "$TOOL" benchmark --capture "$TMP/kv_fixture.log" \
        --model ../models/synthetic48-q8.m8 --firmware 0.5.0 \
        --json "$TMP/kv.json" >/dev/null 2>&1; then
    python3 - "$TMP/kv.json" ../models/synthetic48-q8.manifest.json <<'EOF' || fail=1
import json, sys
r = json.load(open(sys.argv[1]))
m = json.load(open(sys.argv[2]))
assert r["schema_version"] == 1
assert r["complete"] is True
assert r["firmware"]["version"] == "0.5.0"
assert r["model"]["sha256"] == m["container"]["sha256"], (r["model"]["sha256"], m["container"]["sha256"])
assert r["model"]["name"] == m["id"]
assert r["correctness"]["status"] == "PASS"
assert isinstance(r["results"], list) and r["results"]
print("PASS  benchmark emits a complete validated report")
EOF
else
    bad "benchmark emits a report"
fi

echo
if [ "$fail" -eq 0 ]; then
    echo "all model tool checks passed"
else
    echo "model tool checks failed"
fi
exit "$fail"
