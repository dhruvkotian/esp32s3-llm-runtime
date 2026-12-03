#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Convert, inspect, verify, deploy and benchmark ESP32-S3 runtime models.

This is the v0.5.0 developer tool. It works on the existing `.m8` container
and `MOE1` sidecar; it does not add a new model format or arbitrary framework
support.

    tools/model_tool.py inspect models/synthetic48-q8.m8
    tools/model_tool.py inspect models/synthetic48-q8.m8 --json
    tools/model_tool.py verify models/synthetic48-q8.m8
    tools/model_tool.py convert --model models/synthetic48-q8.m8 --out build/bundle
    tools/model_tool.py deploy --target sd --dest /media/card/models \\
        --model models/synthetic48-q8.m8
    tools/model_tool.py deploy --target flash --moe build/moe.bin \\
        --out build/weights.img --partition-size 10354688
    tools/model_tool.py benchmark --capture logs/hw/kv_bench_v040.log \\
        --json build/kv.json

The Python parser and the firmware parser are cross-checked in CI by
`host/check_model_tool.sh`, which runs `host/build/inspect_json` (the real
`rt_model_inspect()`) on the same fixtures and compares the verdict.
"""

import argparse
import hashlib
import json
import pathlib
import shutil
import struct
import sys
import tempfile
import types
import zlib

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import m8_manifest as m8m  # noqa: E402

TOOL_NAME = "model_tool.py"
TOOL_VERSION = "0.5.0"
REPORT_SCHEMA = 1

# Mirrors src/core/llm.h (LLM_ENV_*) and rt_envelope.c. host/check_model_tool.sh
# asserts these constants still match the header, so a drift fails CI.
ENVELOPE = {
    "dim": (8, 4096),
    "hidden": (16, 16384),
    "layers": (1, 32),
    "heads": (1, 64),
    "kv_heads": (1, 64),
    "head_size": (1, 256),
    "vocab": (259, 65535),
    "seq": (1, 8192),
}

# Published build constants (src/core/bench_cfg.h, docs/ALLOCATIONS.md).
TARGET_PTR_BYTES = 4
WORKER_STACK_BYTES = 4096
MOE_TRACE_BYTES = 4096 * 116
MOE_PART_PREFIX = 16

FEATURE_BITS = {"moe": 1, "top1": 2, "top2": 4, "streaming": 8, "prefix_kv": 16}
SUPPORTED_FEATURE_BITS = 1 | 2 | 4


class ToolError(Exception):
    pass


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------

def align(n, a):
    return (n + a - 1) // a * a


def s16(n):
    return align(n, 16)


def sha256_bytes(blob):
    return hashlib.sha256(blob).hexdigest()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def manifest_path_for(model_path):
    return pathlib.Path(model_path).with_suffix(".manifest.json")


def load_manifest(path):
    try:
        doc = json.loads(pathlib.Path(path).read_text())
    except FileNotFoundError:
        raise ToolError(f"manifest not found: {path}")
    except json.JSONDecodeError as e:
        raise ToolError(f"manifest is not JSON: {path}: {e}")
    if doc.get("manifest_version") != 1:
        raise ToolError(f"unsupported manifest schema: {doc.get('manifest_version')}")
    return doc


def feature_names(bits):
    return [name for name, bit in FEATURE_BITS.items() if bits & bit]


def feature_bits(names):
    bits = 0
    for name in names or []:
        if name not in FEATURE_BITS:
            raise ToolError(f"unknown feature: {name}")
        bits |= FEATURE_BITS[name]
    return bits


def runtime_tuple(text):
    parts = (text or "0.0.0").split(".")
    if len(parts) != 3:
        raise ToolError(f"runtime_min must be maj.min.patch: {text}")
    return tuple(int(p) for p in parts)


# ---------------------------------------------------------------------------
# Shape and geometry
# ---------------------------------------------------------------------------

def shape_check(m8):
    """Mirror llm_check_shape(). Returns (ok, reason)."""
    dim, hidden = m8["dim"], m8["hidden"]
    layers, heads = m8["layers"], m8["heads"]
    kv_heads, vocab, seq = m8["kv_heads"], m8["vocab"], m8["seq"]
    ctx = m8["ctx"]

    def outside(name, value):
        lo, hi = ENVELOPE[name]
        return value < lo or value > hi

    if outside("dim", dim):
        return False, "dim outside 8..4096"
    if dim & 1:
        return False, "dim must be even for the rotary pairs"
    if outside("hidden", hidden):
        return False, "hidden outside 16..16384"
    if outside("layers", layers):
        return False, "layers outside 1..32"
    if outside("heads", heads):
        return False, "heads outside 1..64"
    if outside("kv_heads", kv_heads):
        return False, "kv_heads outside 1..64"
    if heads % kv_heads != 0:
        return False, "heads must be a multiple of kv_heads"
    if dim % heads != 0:
        return False, "dim must be a multiple of heads"
    head_size = dim // heads
    if outside("head_size", head_size):
        return False, "head_size outside 1..256"
    if head_size & 1:
        return False, "head_size must be even for the rotary pairs"
    if head_size == 8 and kv_heads > 1 and kv_heads & 1:
        return False, "head_size 8 needs one or an even number of kv_heads"
    if outside("vocab", vocab):
        return False, "vocab outside 259..65535 (the tokenizer needs 259 byte tokens)"
    if outside("seq", seq):
        return False, "seq outside 1..8192"
    effective = ctx if 0 < ctx < seq else seq
    if effective < 1:
        return False, "ctx must be positive"
    return True, ""


def kv_kernel(m8):
    head_size = m8["dim"] // m8["heads"]
    if head_size not in (8, 16, 32):
        return "fp32"
    # The packed 8-wide form needs an even KV-head count unless there is a
    # single KV head, which uses the narrow dot.
    if head_size == 8 and m8["kv_heads"] != 1 and m8["kv_heads"] & 1:
        return "fp32"
    return "int8"


def kv_bytes(m8, ctx=None):
    """The manifest's kv figure, matching rt_manifest.c cross_check().

    This is the int8 K/V cache plus its scales. The fp32 caches in
    docs/ALLOCATIONS.md rows 9 and 10 are allocated too, but the manifest's
    `memory.kv_bytes` is defined as this form and the firmware derives the
    same number.
    """
    dim, layers = m8["dim"], m8["layers"]
    heads, kv_heads = m8["heads"], m8["kv_heads"]
    c = m8["ctx"] if ctx is None else ctx
    kv_dim = dim * kv_heads // heads
    return 2 * layers * c * kv_dim + 2 * layers * c * kv_heads * 4


# ---------------------------------------------------------------------------
# Memory estimate
# ---------------------------------------------------------------------------

def memory_estimate(m8, moe=None, ctx=None):
    """Approximate the documented allocation inventory for one model.

    The device planner is authoritative because it compares these requests
    with the live heaps. This estimate exists so a developer can see the
    requirement before inserting a card. It follows docs/ALLOCATIONS.md and
    reports the int8 placement as a range: the whole slab internal (preferred)
    or only the non-embedding matrices internal (the fallback the published
    stories260k build actually takes).
    """
    D, H, L = m8["dim"], m8["hidden"], m8["layers"]
    Nh, Nkv, V = m8["heads"], m8["kv_heads"], m8["vocab"]
    seq = m8["seq"]
    C = ctx if ctx and 0 < ctx < seq else seq
    hs = D // Nh
    kv = Nkv * hs

    internal = {
        "x": D * 4, "xb": D * 4, "xb2": D * 4, "qbuf": D * 4,
        "hb": H * 4, "hb2": H * 4,
        "att": C * 4, "logits": V * 4,
        "ktmp": kv * 4, "vtmp": kv * 4,
        "kdeq": hs * 4, "vdeq": hs * 4,
        "qpad": Nh * 16, "qscale": Nh * 4,
        "a8": align(C, 16), "att2": C * 4, "a8_2": align(C, 16),
        "khot": L * Nkv * 16 * hs * 4,
        "vhot": L * Nkv * 16 * hs * 4,
        "qx": align(max(s16(H), s16(D)), 16),
        "worker_stack": WORKER_STACK_BYTES,
        "tokenizer_vocab": V * TARGET_PTR_BYTES,
        "tokenizer_scores": V * 4,
        "tokenizer_pool": m8["tok_bytes"] + V + 1,
    }
    psram = {
        "key_cache": L * C * kv * 4,
        "value_cache": L * C * kv * 4,
        "key_q": align(L * C * kv, 16),
        "value_q": align(L * C * kv, 16),
        "key_scale": L * C * Nkv * 4,
        "value_scale": L * C * Nkv * 4,
        "rope_cos": C * (D // 2) * 4,
        "rope_sin": C * (D // 2) * 4,
        "model_blob": m8["file_bytes"],
        "rms_norms": m8["norm_bytes"],
    }

    int8_total = m8["q_bytes"] + m8["scale_bytes"]
    tok_emb_total = V * s16(D) + V * 4
    other_int8 = int8_total - tok_emb_total

    moe_internal = 0
    moe_psram = 0
    moe_detail = None
    if moe:
        sD, sH = s16(D), s16(H)
        dense = (2 * L * H * sD + L * D * sH + 2 * L * H * 4 + L * D * 4)
        moe_internal = 2 * D * 4  # buf0 + buf1; the small context struct is omitted
        moe_psram = MOE_TRACE_BYTES + dense
        moe_detail = {
            "experts": moe["experts"],
            "expert_bytes": moe.get("expert_bytes", 0),
            "router_bytes": moe.get("router_bytes", 0),
            "trace_bytes": MOE_TRACE_BYTES,
            "dense_backup_bytes": dense,
        }

    state_internal = sum(internal.values())
    state_psram = sum(psram.values())

    return {
        "basis": "docs/ALLOCATIONS.md; device planner is authoritative",
        "context": C,
        "storage_bytes": m8["file_bytes"] + (moe["file_bytes"] if moe else 0),
        "weights_bytes": m8["q_bytes"] + m8["scale_bytes"],
        "norm_bytes": m8["norm_bytes"],
        "kv_bytes": kv_bytes(m8, C),
        "tokenizer_bytes": m8["tok_bytes"],
        "int8_bytes": int8_total,
        "int8_embedding_bytes": tok_emb_total,
        "int8_other_bytes": other_int8,
        "internal_min_bytes": state_internal + other_int8 + moe_internal,
        "internal_max_bytes": state_internal + int8_total + moe_internal,
        "psram_min_bytes": state_psram + tok_emb_total + moe_psram,
        "psram_max_bytes": state_psram + int8_total + moe_psram,
        "detail": {"internal": internal, "psram": psram, "moe": moe_detail},
        "note": "internal_min puts the embedding in PSRAM (the published "
                "fallback); internal_max assumes one contiguous internal slab. "
                "Call requiredMemory() on the target for the exact verdict.",
    }


# ---------------------------------------------------------------------------
# Inspection
# ---------------------------------------------------------------------------

def inspect_model(model_path, verify_hash=False, ctx=None):
    model_path = pathlib.Path(model_path)
    m8 = m8m.parse_m8(model_path, do_hash=verify_hash)
    mpath = manifest_path_for(model_path)
    manifest = load_manifest(mpath) if mpath.exists() else None

    moe = None
    moe_path = None
    if manifest and manifest.get("moe"):
        moe_path = mpath.parent / manifest["moe"]["file"]
        if not moe_path.exists():
            raise ToolError(f"manifest declares a sidecar that is missing: {moe_path}")
        moe = m8m.parse_moe(moe_path, do_hash=verify_hash)

    ok, reason = shape_check(m8)
    features = manifest.get("features", []) if manifest else []
    feature_bit_set = feature_bits(features) if manifest else 0
    unsupported = feature_bit_set & ~SUPPORTED_FEATURE_BITS

    # The manifest must not contradict the container. This is the same
    # cross-check the firmware runs in rt_model_inspect().
    reasons = []
    if not ok:
        reasons.append(reason)
    if unsupported:
        reasons.append("manifest requires an unsupported feature: "
                       + ", ".join(feature_names(unsupported)))
    if manifest:
        cfg = manifest.get("config", {})
        for key in ("dim", "hidden", "layers", "heads", "kv_heads", "vocab",
                    "seq", "ctx"):
            if key in cfg and cfg[key] != m8[key]:
                reasons.append(f"manifest config.{key}={cfg[key]} but container says {m8[key]}")
        if manifest.get("container", {}).get("bytes") not in (None, m8["file_bytes"]):
            reasons.append("manifest container.bytes does not match the container")
        tok = manifest.get("tokenizer", {})
        if tok.get("crc32") is not None:
            want = int(tok["crc32"], 0) if isinstance(tok["crc32"], str) else tok["crc32"]
            if want != m8["tokenizer_crc"]:
                reasons.append("manifest tokenizer.crc32 does not match the container")
        rmin = manifest.get("runtime_min")
        if rmin:
            if runtime_tuple(rmin) > (0, 5, 0):
                reasons.append(f"runtime_min {rmin} is newer than this runtime (0.5.0)")
        if manifest.get("moe"):
            if not moe:
                reasons.append("manifest declares a sidecar that could not be read")
            else:
                if moe["dim"] != m8["dim"] or moe["layers"] != m8["layers"]:
                    reasons.append("sidecar geometry does not match the container")
                if manifest["moe"].get("experts") not in (None, moe["experts"]):
                    reasons.append("manifest moe.experts does not match the sidecar")

    integrity = "unchecked"
    if verify_hash:
        if manifest and manifest.get("container", {}).get("sha256"):
            integrity = ("match" if manifest["container"]["sha256"] == m8["sha256"]
                         else "mismatch")
        else:
            integrity = "no-declared-hash"
        if integrity == "match" and moe and manifest.get("moe", {}).get("sha256"):
            if manifest["moe"]["sha256"] != moe["sha256"]:
                integrity = "mismatch"
        if integrity == "mismatch":
            reasons.append("declared SHA-256 does not match the bytes on disk")

    status = "SUPPORTED" if not reasons else "UNSUPPORTED"
    report = {
        "schema_version": REPORT_SCHEMA,
        "tool": {"name": TOOL_NAME, "version": TOOL_VERSION},
        "model": {
            "path": str(model_path),
            "manifest_path": str(mpath) if manifest else None,
            "id": manifest.get("id") if manifest else model_path.stem,
            "name": manifest.get("name") if manifest else m8["name"],
            "container": {
                "format": "m8",
                "version": m8["version"],
                "bytes": m8["file_bytes"],
                "sha256": m8["sha256"] if verify_hash else None,
            },
            "architecture": "transformer",
            "dense": moe is None,
            "moe": moe is not None,
            "geometry": {
                "dim": m8["dim"], "hidden": m8["hidden"],
                "layers": m8["layers"], "heads": m8["heads"],
                "kv_heads": m8["kv_heads"], "vocab": m8["vocab"],
                "seq": m8["seq"], "ctx": m8["ctx"],
            },
            "quantization": {"weights": "int8", "kv": kv_kernel(m8)},
            "tokenizer": {
                "source": "embedded",
                "bytes": m8["tok_bytes"],
                "crc32": f"0x{m8['tokenizer_crc']:08x}",
            },
            "context": {
                "seq": m8["seq"], "ctx": m8["ctx"],
                "effective": ctx if ctx and 0 < ctx < m8["seq"] else m8["seq"],
            },
            "tensors": {
                "q_bytes": m8["q_bytes"],
                "scale_bytes": m8["scale_bytes"],
                "norm_bytes": m8["norm_bytes"],
            },
            "features": features,
            "runtime_min": manifest.get("runtime_min") if manifest else None,
            "licenses": manifest.get("licenses") if manifest else None,
        },
        "sidecar": None if moe is None else {
            "path": str(moe_path),
            "format": "moe1",
            "version": moe["version"],
            "bytes": moe["file_bytes"],
            "sha256": moe["sha256"] if verify_hash else None,
            "experts": moe["experts"],
            "layer_mask": f"0x{moe['layer_mask']:08x}",
            "name": moe["name"],
        },
        "memory": memory_estimate(m8, moe, ctx),
        "compatibility": {
            "status": status,
            "reason": "; ".join(reasons),
            "shape_supported": ok,
            "manifest_present": manifest is not None,
            "integrity": integrity,
            "authenticity": "none (SHA-256 is integrity, not a signature)",
        },
    }
    return report


def human_inspect(r):
    m = r["model"]
    g = m["geometry"]
    mem = r["memory"]
    out = []
    out.append(f"Model:         {m['id']}")
    out.append(f"Name:          {m['name']}")
    out.append(f"Container:     {m['path']} ({m['container']['bytes']} B, "
               f"m8 v{m['container']['version']})")
    out.append(f"Manifest:      {m['manifest_path'] or 'none (legacy model)'}")
    out.append(f"Architecture:  {m['architecture']}, "
               + ("MoE" if m["moe"] else "dense"))
    out.append(f"Geometry:      dim={g['dim']} hidden={g['hidden']} "
               f"layers={g['layers']} heads={g['heads']} "
               f"kv_heads={g['kv_heads']} vocab={g['vocab']} "
               f"seq={g['seq']} ctx={g['ctx']}")
    out.append(f"Quantisation:  weights {m['quantization']['weights']}, "
               f"kv {m['quantization']['kv']}")
    out.append(f"Tokenizer:     {m['tokenizer']['source']}, "
               f"{m['tokenizer']['bytes']} B, crc32 {m['tokenizer']['crc32']}")
    if r["sidecar"]:
        s = r["sidecar"]
        out.append(f"Sidecar:       {s['path']} (MOE1 v{s['version']}, "
                   f"{s['bytes']} B, {s['experts']} experts, "
                   f"mask {s['layer_mask']})")
    out.append(f"Storage:       {mem['storage_bytes']} B")
    out.append(f"Memory:        weights {mem['weights_bytes']} B, "
               f"kv {mem['kv_bytes']} B, tokenizer {mem['tokenizer_bytes']} B")
    out.append(f"               internal ~{mem['internal_min_bytes']}.."
               f"{mem['internal_max_bytes']} B, psram ~"
               f"{mem['psram_min_bytes']}..{mem['psram_max_bytes']} B")
    out.append(f"Compatibility: {r['compatibility']['status']}")
    if r["compatibility"]["reason"]:
        out.append(f"Reason:        {r['compatibility']['reason']}")
    out.append(f"Integrity:     {r['compatibility']['integrity']}")
    out.append(f"Authenticity:  {r['compatibility']['authenticity']}")
    return "\n".join(out)


# ---------------------------------------------------------------------------
# Verification
# ---------------------------------------------------------------------------

def verify_model(model_path, moe_path=None, verify_hash=True, allow_legacy=False):
    model_path = pathlib.Path(model_path)
    checks = []

    def check(name, ok, detail=""):
        checks.append({"check": name, "ok": bool(ok), "detail": detail})
        return ok

    try:
        m8 = m8m.parse_m8(model_path, do_hash=verify_hash)
        check("container magic, version and header CRC", True)
    except m8m.FormatError as e:
        check("container magic, version and header CRC", False, str(e))
        return checks

    ok, reason = shape_check(m8)
    check("shape is inside the runtime envelope", ok, reason)

    mpath = manifest_path_for(model_path)
    if not mpath.exists():
        check("manifest present", allow_legacy,
              "legacy model: no manifest" if allow_legacy else "manifest not found")
        return checks
    try:
        manifest = load_manifest(mpath)
        check("manifest parses as schema v1", True)
    except ToolError as e:
        check("manifest parses as schema v1", False, str(e))
        return checks

    moe = None
    if manifest.get("moe"):
        declared = mpath.parent / manifest["moe"]["file"]
        actual = pathlib.Path(moe_path) if moe_path else declared
        try:
            moe = m8m.parse_moe(actual, do_hash=verify_hash)
            check("sidecar parses and its header CRC matches", True, str(actual))
        except (m8m.FormatError, FileNotFoundError) as e:
            check("sidecar parses and its header CRC matches", False, str(e))
            return checks
        if moe_path:
            check("sidecar path matches the manifest", actual.name == declared.name,
                  f"{actual.name} vs {declared.name}")

    # Re-derive the derived manifest facts from the bytes.
    ns = types.SimpleNamespace(
        model=str(model_path),
        moe=str(moe_path) if moe_path else (str(mpath.parent / manifest["moe"]["file"])
                                            if manifest.get("moe") else None),
        id=manifest.get("id"),
        name=manifest.get("name"),
        runtime_min=manifest.get("runtime_min", "0.1.0"),
        license_runtime=manifest.get("licenses", {}).get("runtime", "GPL-3.0-only"),
        license_weights=manifest.get("licenses", {}).get("weights", "unspecified"),
        license_tokenizer=manifest.get("licenses", {}).get("tokenizer", "unspecified"),
        features=",".join(manifest.get("features", [])) or None,
    )
    try:
        derived = m8m.build_manifest(ns)
    except (m8m.FormatError, FileNotFoundError) as e:
        check("manifest facts re-derive from the container", False, str(e))
        return checks

    for key in ("container", "config", "tokenizer", "memory"):
        check(f"manifest {key} matches the container",
              manifest.get(key) == derived.get(key),
              "" if manifest.get(key) == derived.get(key)
              else f"disk={manifest.get(key)!r} derived={derived.get(key)!r}")
    check("manifest features match the derived set",
          set(manifest.get("features", [])) == set(derived.get("features", [])))
    if manifest.get("moe") and derived.get("moe"):
        disk_moe = dict(manifest["moe"])
        disk_moe.pop("file", None)
        want_moe = dict(derived["moe"])
        want_moe.pop("file", None)
        check("manifest moe facts match the sidecar", disk_moe == want_moe,
              "" if disk_moe == want_moe else f"disk={disk_moe!r} derived={want_moe!r}")

    if verify_hash:
        check("container SHA-256 matches the manifest",
              manifest.get("container", {}).get("sha256") == m8["sha256"])
        if moe:
            check("sidecar SHA-256 matches the manifest",
                  manifest.get("moe", {}).get("sha256") == moe["sha256"])
    else:
        check("container SHA-256 matches the manifest", True, "skipped (--no-hash)")

    # The manifest's declared kv figure is derived, not measured.
    want_kv = kv_bytes(m8)
    got_kv = manifest.get("memory", {}).get("kv_bytes")
    check("manifest memory.kv_bytes matches the geometry", got_kv == want_kv,
          "" if got_kv == want_kv else f"manifest={got_kv} derived={want_kv}")

    if moe:
        check("sidecar geometry matches the container",
              moe["dim"] == m8["dim"] and moe["layers"] == m8["layers"])
        check("manifest expert count matches the sidecar",
              manifest["moe"].get("experts") == moe["experts"])
    return checks


# ---------------------------------------------------------------------------
# Conversion
# ---------------------------------------------------------------------------

def write_checksums(directory, names):
    lines = []
    for name in names:
        p = pathlib.Path(directory) / name
        lines.append(f"{sha256_file(p)}  {name}")
    (pathlib.Path(directory) / "SHA256SUMS").write_text("\n".join(lines) + "\n")
    return lines


def build_manifest_for(model_path, moe_path, model_id, name, license_weights,
                       license_tokenizer, runtime_min, features=None):
    ns = types.SimpleNamespace(
        model=str(model_path), moe=str(moe_path) if moe_path else None,
        id=model_id, name=name, runtime_min=runtime_min,
        license_runtime="GPL-3.0-only",
        license_weights=license_weights, license_tokenizer=license_tokenizer,
        features=features,
    )
    manifest = m8m.build_manifest(ns)
    if moe_path:
        manifest["moe"]["file"] = pathlib.Path(moe_path).name
    return manifest


def bundle_convert(model_path, moe_path, out_dir, model_id, name,
                   license_weights, license_tokenizer, runtime_min,
                   features=None):
    model_path = pathlib.Path(model_path)
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    m8 = m8m.parse_m8(model_path)
    ok, reason = shape_check(m8)
    if not ok:
        raise ToolError(f"container is outside the runtime envelope: {reason}")

    # An existing manifest names its sidecar. Carry it into the bundle unless
    # the caller passed an explicit --moe.
    if moe_path is None:
        existing = manifest_path_for(model_path)
        if existing.exists():
            try:
                doc = load_manifest(existing)
            except ToolError:
                doc = None
            if doc and doc.get("moe"):
                candidate = existing.parent / doc["moe"]["file"]
                if candidate.exists():
                    moe_path = candidate

    manifest = build_manifest_for(
        model_path, moe_path, model_id, name, license_weights,
        license_tokenizer, runtime_min, features)
    model_id = manifest["id"]

    model_out = out_dir / f"{model_id}.m8"
    if model_path.resolve() != model_out.resolve():
        shutil.copyfile(model_path, model_out)
    names = [model_out.name]

    if moe_path:
        moe = m8m.parse_moe(pathlib.Path(moe_path))
        if moe["dim"] != m8["dim"] or moe["layers"] != m8["layers"]:
            raise ToolError("sidecar geometry does not match the container")
        moe_out = out_dir / f"{model_id}.moe"
        if pathlib.Path(moe_path).resolve() != moe_out.resolve():
            shutil.copyfile(moe_path, moe_out)
        manifest["moe"]["file"] = moe_out.name
        manifest["moe"]["sha256"] = moe["sha256"]
        manifest["moe"]["bytes"] = moe["file_bytes"]
        names.append(moe_out.name)

    manifest_out = out_dir / f"{model_id}.manifest.json"
    manifest_out.write_text(json.dumps(manifest, indent=2) + "\n")
    names.append(manifest_out.name)
    sums = write_checksums(out_dir, names)
    return out_dir, manifest, sums


def checkpoint_convert(checkpoint, tokenizer, out_path, name, build_id,
                       license_weights, license_tokenizer, runtime_min,
                       model_id=None, features=None):
    try:
        import pack_m8
    except ImportError as e:
        raise ToolError(f"checkpoint conversion needs numpy: {e}")
    cp = pack_m8.load_checkpoint(pathlib.Path(checkpoint))
    m8 = {
        "dim": cp.dim, "hidden": cp.hidden, "layers": cp.layers,
        "heads": cp.heads, "kv_heads": cp.kv_heads, "vocab": cp.vocab,
        "seq": cp.seq, "ctx": cp.seq,
    }
    ok, reason = shape_check(m8)
    if not ok:
        raise ToolError(f"checkpoint is outside the runtime envelope: {reason}")
    tok = pathlib.Path(tokenizer).read_bytes()
    blob = pack_m8.pack(cp, tok, name or pathlib.Path(checkpoint).stem,
                        build_id or "", None)
    out_path = pathlib.Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    return out_path


# ---------------------------------------------------------------------------
# Deployment
# ---------------------------------------------------------------------------

def deploy_sd(model_path, dest_dir, moe_path=None):
    model_path = pathlib.Path(model_path)
    dest = pathlib.Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)
    mpath = manifest_path_for(model_path)
    pairs = [(model_path, dest / model_path.name)]

    if mpath.exists():
        manifest = load_manifest(mpath)
        pairs.append((mpath, dest / mpath.name))
        if manifest.get("moe"):
            sidecar = pathlib.Path(moe_path) if moe_path else mpath.parent / manifest["moe"]["file"]
            if not sidecar.exists():
                raise ToolError(f"declared sidecar is missing: {sidecar}")
            pairs.append((sidecar, dest / manifest["moe"]["file"]))
    elif moe_path:
        pairs.append((pathlib.Path(moe_path), dest / pathlib.Path(moe_path).name))

    for src, dst in pairs:
        shutil.copyfile(src, dst)
    # Verify the copies byte for byte. A deploy that silently truncated is the
    # failure mode this check exists for.
    for src, dst in pairs:
        if sha256_file(src) != sha256_file(dst):
            raise ToolError(f"copy verification failed: {dst}")
    return [dst for _, dst in pairs]


def deploy_flash(moe_path, out_path, partition_size=None):
    moe_path = pathlib.Path(moe_path)
    blob = moe_path.read_bytes()
    m8m.parse_moe(moe_path)  # structural check before writing
    if len(blob) + MOE_PART_PREFIX > 0xFFFFFFFF:
        raise ToolError("sidecar is too large for the partition prefix")
    prefix = struct.pack("<I", len(blob)) + b"\0" * (MOE_PART_PREFIX - 4)
    image = prefix + blob
    if partition_size is not None and len(image) > partition_size:
        raise ToolError(f"image is {len(image)} B, partition is {partition_size} B")
    out_path = pathlib.Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)
    return out_path, len(image), (partition_size - len(image)
                                  if partition_size is not None else None)


# ---------------------------------------------------------------------------
# Command line
# ---------------------------------------------------------------------------

def cmd_inspect(args):
    try:
        report = inspect_model(args.model, verify_hash=args.verify_hash,
                               ctx=args.context)
    except (m8m.FormatError, ToolError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    if args.firmware_probe:
        import subprocess
        proc = subprocess.run([args.firmware_probe, str(args.model),
                               "h" if args.verify_hash else ""],
                              capture_output=True, text=True)
        try:
            fw = json.loads(proc.stdout)
        except json.JSONDecodeError:
            print(f"error: firmware probe did not return JSON: {proc.stderr}",
                  file=sys.stderr)
            return 1
        report["firmware"] = fw
        diffs = []
        # rt_model_inspect() returns RT_OK for a valid model whose shape is
        # outside the envelope: inspect succeeded, the build cannot run it.
        # So a nonzero rc must downgrade the Python verdict, but a zero rc
        # does not by itself imply SUPPORTED.
        if fw.get("rc") != 0 and report["compatibility"]["status"] == "SUPPORTED":
            diffs.append(f"firmware rc={fw.get('rc')} but the tool says SUPPORTED")
        if fw.get("shape_supported") != report["compatibility"]["shape_supported"]:
            diffs.append("shape_supported")
        if fw.get("manifest_present") != report["compatibility"]["manifest_present"]:
            diffs.append("manifest_present")
        fw_shape = fw.get("shape", {})
        for key in ("dim", "hidden", "layers", "heads", "kv_heads", "vocab",
                    "seq", "ctx"):
            if key in fw_shape and fw_shape[key] != report["model"]["geometry"][key]:
                diffs.append(f"geometry.{key}")
        report["cross_check"] = {"agree": not diffs, "differences": diffs}
        if diffs:
            print("error: firmware cross-check disagrees: " + ", ".join(diffs),
                  file=sys.stderr)
            return 1

    if args.json:
        text = json.dumps(report, indent=2) + "\n"
        if args.json == "-":
            sys.stdout.write(text)
        else:
            pathlib.Path(args.json).write_text(text)
            print(f"wrote {args.json}")
    else:
        print(human_inspect(report))
    return 0


def cmd_verify(args):
    checks = verify_model(args.model, args.moe, not args.no_hash,
                          args.allow_legacy)
    failed = [c for c in checks if not c["ok"]]
    if args.json:
        doc = {"schema_version": REPORT_SCHEMA,
               "tool": {"name": TOOL_NAME, "version": TOOL_VERSION},
               "model": str(args.model), "ok": not failed, "checks": checks}
        text = json.dumps(doc, indent=2) + "\n"
        if args.json == "-":
            sys.stdout.write(text)
        else:
            pathlib.Path(args.json).write_text(text)
            print(f"wrote {args.json}")
    else:
        for c in checks:
            mark = "PASS" if c["ok"] else "FAIL"
            line = f"{mark}  {c['check']}"
            if c["detail"]:
                line += f" ({c['detail']})"
            print(line)
        print()
        print(f"{len(checks) - len(failed)}/{len(checks)} checks passed")
    return 0 if not failed else 1


def cmd_convert(args):
    try:
        if args.checkpoint:
            if not args.tokenizer:
                raise ToolError("--checkpoint requires --tokenizer")
            out = pathlib.Path(args.out)
            if out.suffix == ".m8":
                model = checkpoint_convert(
                    args.checkpoint, args.tokenizer, out, args.name,
                    args.build_id, args.license_weights, args.license_tokenizer,
                    args.runtime_min, args.id, args.features)
                manifest = build_manifest_for(
                    model, None, args.id, args.name, args.license_weights,
                    args.license_tokenizer, args.runtime_min, args.features)
                mpath = model.with_suffix(".manifest.json")
                mpath.write_text(json.dumps(manifest, indent=2) + "\n")
                print(f"wrote {model}")
                print(f"wrote {mpath}")
                return 0
            with tempfile.TemporaryDirectory() as td:
                tmp = pathlib.Path(td) / "checkpoint.m8"
                checkpoint_convert(
                    args.checkpoint, args.tokenizer, tmp, args.name,
                    args.build_id, args.license_weights, args.license_tokenizer,
                    args.runtime_min, args.id, args.features)
                out_dir, manifest, sums = bundle_convert(
                    tmp, None, out, args.id, args.name, args.license_weights,
                    args.license_tokenizer, args.runtime_min, args.features)
        else:
            if not args.model:
                raise ToolError("convert needs --model or --checkpoint")
            out_dir, manifest, sums = bundle_convert(
                args.model, args.moe, args.out, args.id, args.name,
                args.license_weights, args.license_tokenizer, args.runtime_min,
                args.features)
    except (m8m.FormatError, ToolError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"wrote bundle {out_dir} (id {manifest['id']})")
    for line in sums:
        print(f"  {line}")
    return 0


def cmd_deploy(args):
    try:
        if args.target == "sd":
            copied = deploy_sd(args.model, args.dest, args.moe)
            for p in copied:
                print(f"deployed {p}")
        else:
            image, size, headroom = deploy_flash(args.moe, args.out,
                                                 args.partition_size)
            print(f"wrote {image} ({size} B)")
            if headroom is not None:
                print(f"partition headroom {headroom} B")
    except (m8m.FormatError, ToolError, FileNotFoundError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


def cmd_benchmark(args):
    import bench_report
    try:
        report = bench_report.from_capture(
            args.capture, board=args.board, firmware=args.firmware,
            model_path=args.model, model_dir=args.model_dir,
            model_name=args.model_name)
        report = bench_report.validate(report)
    except (bench_report.ReportError, FileNotFoundError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    if not report["complete"] and not args.allow_incomplete:
        print("error: report is incomplete (no model hash); pass --model or "
              "--allow-incomplete", file=sys.stderr)
        return 1
    text = json.dumps(report, indent=2) + "\n"
    if args.json == "-":
        sys.stdout.write(text)
    else:
        pathlib.Path(args.json).write_text(text)
        print(f"wrote {args.json}")
    return 0


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)

    ins = sub.add_parser("inspect", help="describe a model and its requirements")
    ins.add_argument("model")
    ins.add_argument("--json", nargs="?", const="-",
                     help="write JSON to this path, or - for stdout")
    ins.add_argument("--verify-hash", action="store_true",
                     help="hash the whole container and sidecar")
    ins.add_argument("--context", type=int,
                     help="plan for this context instead of the model ctx")
    ins.add_argument("--firmware-probe",
                     help="cross-check against host/build/inspect_json")
    ins.set_defaults(func=cmd_inspect)

    ver = sub.add_parser("verify", help="validate the files and their hashes")
    ver.add_argument("model")
    ver.add_argument("--moe", help="explicit sidecar path")
    ver.add_argument("--no-hash", action="store_true",
                     help="skip the whole-file SHA-256 comparison")
    ver.add_argument("--allow-legacy", action="store_true",
                     help="accept a model without a manifest")
    ver.add_argument("--json", nargs="?", const="-")
    ver.set_defaults(func=cmd_verify)

    con = sub.add_parser("convert", help="build a versioned model bundle")
    con.add_argument("--model", help="existing .m8 container")
    con.add_argument("--moe", help="existing MOE1 sidecar")
    con.add_argument("--checkpoint", help="llama2.c v0 fp32 checkpoint")
    con.add_argument("--tokenizer", help="tokenizer blob for --checkpoint")
    con.add_argument("--out", required=True,
                     help="bundle directory, or .m8 path for a bare container")
    con.add_argument("--id")
    con.add_argument("--name")
    con.add_argument("--build-id", default="")
    con.add_argument("--runtime-min", default="0.1.0")
    con.add_argument("--license-weights", default="unspecified")
    con.add_argument("--license-tokenizer", default="unspecified")
    con.add_argument("--features")
    con.set_defaults(func=cmd_convert)

    dep = sub.add_parser("deploy", help="copy a model to SD or build a partition image")
    dep.add_argument("--target", choices=("sd", "flash"), required=True)
    dep.add_argument("--model")
    dep.add_argument("--moe")
    dep.add_argument("--dest", help="SD staging directory")
    dep.add_argument("--out", help="partition image path")
    dep.add_argument("--partition-size", type=lambda v: int(v, 0),
                     help="partition size in bytes, for the headroom check")
    dep.set_defaults(func=cmd_deploy)

    ben = sub.add_parser("benchmark", help="turn a raw UART capture into JSON")
    ben.add_argument("--capture", required=True)
    ben.add_argument("--json", default="-")
    ben.add_argument("--board", default="esp32s3")
    ben.add_argument("--firmware")
    ben.add_argument("--model", help="local .m8 used for the model hash")
    ben.add_argument("--model-dir", help="directory to resolve the model name")
    ben.add_argument("--model-name", help="override the reported model name")
    ben.add_argument("--allow-incomplete", action="store_true")
    ben.set_defaults(func=cmd_benchmark)

    return ap


def main(argv=None):
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.command == "deploy":
        if args.target == "sd" and not (args.model and args.dest):
            ap.error("deploy --target sd needs --model and --dest")
        if args.target == "flash" and not (args.moe and args.out):
            ap.error("deploy --target flash needs --moe and --out")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
