#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Turn a raw UART capture into a validated machine-readable report.

The raw capture stays the primary evidence and is never modified. This module
extracts the numbers a comparison needs: firmware version, model identity and
hash, hardware, context, top-k, throughput, memory, cache conditions and the
correctness verdict. A report that cannot name the firmware or the model hash
is marked incomplete rather than silently published.

Schema (version 1):

    {
      "schema_version": 1,
      "report_type": "benchmark",
      "complete": true,
      "generated_by": {"tool": "bench_report.py", "version": "0.5.0"},
      "capture": {"path": ..., "sha256": ..., "kind": ..., "lines": N},
      "firmware": {"version": ..., "arduino_core": ..., "backend": ...},
      "hardware": {"board": ..., "cpu_mhz": ..., "psram_bytes": ...},
      "model": {"name": ..., "sha256": ..., "hash_source": ...,
                "architecture": "transformer", "quantization": "int8",
                "context_length": ..., "top_k": ...},
      "results": [ ... ],
      "memory": {"internal_sram": ..., "psram": ...},
      "cache": { ... } | null,
      "correctness": {"status": "PASS"|"FAIL"|"SKIPPED", "checks": [...]}
    }

    tools/model_tool.py benchmark --capture LOG --json report.json \\
        --model host/models/default.m8
    tools/bench_report.py --self-test
"""

import hashlib
import json
import math
import pathlib
import re
import statistics
import sys

REPORT_SCHEMA = 1
TOOL_VERSION = "0.5.0"
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent


class ReportError(Exception):
    pass


# ---------------------------------------------------------------------------
# Capture parsing
# ---------------------------------------------------------------------------

def _kv(line):
    out = {}
    for token in line.split():
        if "=" in token:
            k, v = token.split("=", 1)
            out[k] = v
    return out


def _int(v, default=None):
    try:
        return int(v)
    except (TypeError, ValueError):
        return default


def _float(v, default=None):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def _kind(lines):
    for raw in lines:
        line = raw.strip()
        for marker, kind in (
            ("KV_BENCH", "kv_bench"),
            ("ENERGY", "energy"),
            ("MEM_BENCH", "mem_bench"),
            ("STORAGE", "storage_backend"),
            ("MOE_GEN", "moe_generalisation"),
            ("MOE_POLICY", "moe_policy"),
            ("LIFECYCLE", "lifecycle"),
            ("MEM_PLAN", "mem_plan"),
            ("NO_PSRAM", "no_psram"),
            ("LLM_RUNTIME_PROBE", "companion"),
        ):
            if marker in line:
                return kind
    return "unknown"


def _common(lines):
    info = {"firmware": {}, "hardware": {}, "model": {}}
    checks = []
    for raw in lines:
        line = raw.strip()
        if line.startswith("arduino_core="):
            kv = _kv(line)
            info["firmware"]["arduino_core"] = kv.get("arduino_core")
            if "cpu_mhz" in kv:
                info["hardware"]["cpu_mhz"] = _int(kv["cpu_mhz"])
        if line.startswith("DOT_S8_BACKEND="):
            info["firmware"]["backend"] = line.split("=", 1)[1]
        if line.startswith("cpu_mhz=") or " cpu_mhz=" in line:
            kv = _kv(line)
            if "cpu_mhz" in kv:
                info["hardware"]["cpu_mhz"] = _int(kv["cpu_mhz"])
        if line.startswith("[LlmRuntime] ready:"):
            m = re.search(r"psram=(\d+)", line)
            if m:
                info["hardware"]["psram_bytes"] = int(m.group(1))
        if line.startswith("blob ok:"):
            m = re.search(r'name="([^"]*)"', line)
            if m:
                info["model"]["name"] = m.group(1)
            m = re.search(r"build=\"([^\"]*)\"", line)
            if m:
                info["model"]["build"] = m.group(1)
        if line.startswith("  cfg dim=") or line.startswith("KV geometry "):
            kv = _kv(line.replace("KV geometry ", ""))
            for key in ("dim", "hidden", "layers", "heads", "vocab", "seq", "ctx"):
                if key in kv:
                    info["model"][key] = _int(kv[key])
            if "kv" in kv:
                info["model"]["kv_heads"] = _int(kv["kv"])
        if line.startswith("KV model="):
            info["model"]["path"] = line.split("=", 1)[1]
        if line.startswith("PASS "):
            checks.append({"check": line[5:], "ok": True})
        if line.startswith("FAIL "):
            checks.append({"check": line[5:], "ok": False})
    return info, checks


def parse_kv(lines, info, checks):
    results = []
    for raw in lines:
        line = raw.strip()
        if not line.startswith("KV ctx="):
            continue
        kv = _kv(line)
        ctx = _int(kv.get("ctx"))
        if "decode" in line and "tok_s" in kv:
            results.append({
                "name": "decode",
                "context": ctx,
                "tokens": _int(kv.get("tokens")),
                "us": _int(kv.get("us")),
                "per_token_us": _int(kv.get("per_token_us")),
                "tokens_per_second": _float(kv.get("tok_s")),
            })
        elif "prefix" in line and "ttft_us" in kv:
            results.append({
                "name": "prefix",
                "context": ctx,
                "reuse": _int(kv.get("reuse")),
                "ttft_us": _int(kv.get("ttft_us")),
                "top1_match": _int(kv.get("top1_match")),
            })
        elif "capacity" in kv:
            results.append({
                "name": "geometry",
                "context": ctx,
                "capacity": _int(kv.get("capacity")),
                "fp32_bytes": _int(kv.get("fp32")),
                "int8_bytes": _int(kv.get("int8")),
                "hot_bytes": _int(kv.get("hot")),
                "rope_bytes": _int(kv.get("rope")),
                "scratch_bytes": _int(kv.get("scratch")),
                "total_bytes": _int(kv.get("total")),
            })
    return results


def parse_companion(lines, info, checks):
    results = []
    cache = None
    for raw in lines:
        line = raw.strip()
        m = re.match(r"^(t\w+) topK=(\d+) us=(\d+) tok_s=([0-9.]+)", line)
        if m:
            results.append({
                "name": m.group(1),
                "top_k": int(m.group(2)),
                "us": int(m.group(3)),
                "tokens_per_second": float(m.group(4)),
            })
            continue
        if line.startswith("PLAN "):
            kv = _kv(line)
            results.append({
                "name": "plan:" + kv.get("name", "?"),
                "ok": _int(kv.get("ok")),
                "kv_bytes": _int(kv.get("kv")),
                "sidecar_bytes": _int(kv.get("sidecar")),
                "cache_bytes": _int(kv.get("cache")),
                "slots": _int(kv.get("slots")),
                "staging_bytes": _int(kv.get("staging")),
                "psram_load": _int(kv.get("psram_load")),
                "psram_free": _int(kv.get("psram_free")),
            })
            continue
        if line.startswith("STATS "):
            parts = line.split()
            kv = _kv(line)
            arm = parts[1] if len(parts) > 1 else "stats"
            results.append({
                "name": arm,
                "top_k": _int(kv.get("k")),
                "experts": _int(kv.get("experts")),
                "enabled_layers": _int(kv.get("enabled")),
                "requests": _int(kv.get("req")),
                "hits": _int(kv.get("hits")),
                "misses": _int(kv.get("misses")),
                "hit_rate": _float(kv.get("rate")),
                "evictions": _int(kv.get("evict")),
                "fetch_bytes": _int(kv.get("bytes")),
                "read_us": _int(kv.get("us")),
            })
            cache = {
                "arm": arm,
                "source": _int(kv.get("source")),
                "policy": _int(kv.get("policy")),
                "slots": _int(kv.get("slots")),
                "capacity_bytes": _int(kv.get("cap")),
                "requests": _int(kv.get("req")),
                "hits": _int(kv.get("hits")),
                "misses": _int(kv.get("misses")),
                "hit_rate": _float(kv.get("rate")),
                "evictions": _int(kv.get("evict")),
                "fetch_bytes": _int(kv.get("bytes")),
                "read_us": _int(kv.get("us")),
                "io_errors": _int(kv.get("io_err")),
            }
        m = re.match(r"^MOE_GEN checks=(\d+) fails=(\d+)", line)
        if m:
            checks.append({"check": f"MoE generalisation {m.group(1)} checks",
                           "ok": int(m.group(2)) == 0})
        m = re.match(r"^CHECK (\S+)=(MATCH|MISMATCH)", line)
        if m:
            checks.append({"check": m.group(1), "ok": m.group(2) == "MATCH"})
        m = re.match(r"^(\S+)_vs_frozen=(MATCH|MISMATCH)", line)
        if m:
            checks.append({"check": m.group(1) + " vs frozen",
                           "ok": m.group(2) == "MATCH"})
    return results, cache


def parse_storage_backend(lines, info, checks):
    results = []
    for raw in lines:
        line = raw.strip()
        for marker, name in (("IMAGE ", "image"), ("PART ", "partition"),
                             ("INSTALL ", "install"), ("MAPWIN ", "map_window"),
                             ("MAPSETUP ", "map_setup")):
            if line.startswith(marker):
                kv = _kv(line)
                entry = {"name": name}
                for key, value in kv.items():
                    entry[key] = _int(value) if value.lstrip("-").isdigit() else value
                results.append(entry)
                if name == "install" and entry.get("readback") == 1:
                    checks.append({"check": "partition readback", "ok": True})
                if name in ("map_window", "map_setup") and entry.get("ok") == 1:
                    checks.append({"check": f"{name} {entry.get('bytes', '')}".strip(),
                                   "ok": True})
                break
        if line.startswith("MEM "):
            kv = _kv(line)
            info.setdefault("memory_samples", []).append({
                "phase": line.split()[1],
                **{k: _int(v) for k, v in kv.items()},
            })
    return results


def parse_mem_bench(lines, info, checks):
    groups = {}
    for raw in lines:
        line = raw.strip()
        if not line.startswith("S "):
            continue
        parts = line.split()
        if len(parts) != 7:
            continue
        _, backend, pattern, size, alignment, phase, us = parts
        try:
            key = (backend, pattern, int(size), alignment, phase)
            groups.setdefault(key, []).append(int(us))
        except ValueError:
            continue
    results = []
    for key in sorted(groups):
        samples = sorted(groups[key])
        n = len(samples)
        median = samples[max(0, math.ceil(0.50 * n) - 1)]
        p95 = samples[max(0, math.ceil(0.95 * n) - 1)]
        results.append({
            "name": "storage",
            "backend": key[0],
            "pattern": key[1],
            "bytes": key[2],
            "align": key[3],
            "pass": key[4],
            "samples": n,
            "median_us": median,
            "p95_us": p95,
            "max_us": samples[-1],
            "median_mb_s": (key[2] / median) if median else 0.0,
        })
    for raw in lines:
        line = raw.strip()
        if line.startswith("MEM "):
            kv = _kv(line)
            info.setdefault("memory_samples", []).append({
                "phase": line.split()[1],
                **{k: _int(v) for k, v in kv.items() if k != "phase"},
            })
    return results


def parse_energy(lines, info, checks):
    results = []
    for raw in lines:
        line = raw.strip()
        if line.startswith("ENERGY result "):
            kv = _kv(line)
            results.append({
                "name": "energy",
                "generated": _int(kv.get("generated")),
                "prompt_tokens": _int(kv.get("prompt_tokens")),
                "ttft_us": _int(kv.get("ttft_us")),
                "decode_us": _int(kv.get("decode_us")),
                "total_us": _int(kv.get("total_us")),
                "tokens_per_second": _float(kv.get("tok_s")),
            })
        if line.startswith("ENERGY note="):
            info.setdefault("energy", {})["note"] = line.split("=", 1)[1]
            if "not_measured" in line:
                info["energy"]["measured"] = False
        m = re.match(r"^ENERGY pass=(\d+)", line)
        if m:
            checks.append({"check": "energy harness pass", "ok": int(m.group(1)) == 1})
    return results


def parse_mem_plan(lines, info, checks):
    results = []
    for raw in lines:
        line = raw.strip()
        if line.startswith("PLAN "):
            kv = _kv(line)
            results.append({
                "name": "plan:" + kv.get("name", "?"),
                "status": kv.get("status"),
                "error": _int(kv.get("err")),
                "internal_load": _int(kv.get("int_load")),
                "psram_load": _int(kv.get("psram_load")),
                "switch_internal": _int(kv.get("switch_i")),
                "switch_psram": _int(kv.get("switch_p")),
                "largest_internal": _int(kv.get("largest_i")),
                "largest_psram": _int(kv.get("largest_p")),
                "free_internal": _int(kv.get("free_i")),
                "free_psram": _int(kv.get("free_p")),
                "failed": kv.get("failed"),
            })
    return results


def parse_lifecycle(lines, info, checks):
    results = []
    for raw in lines:
        line = raw.strip()
        if line.startswith("STEP "):
            parts = line.split()
            ok = len(parts) > 2 and parts[2] == "ok"
            results.append({"name": "step:" + parts[1], "ok": ok})
            checks.append({"check": "lifecycle " + parts[1], "ok": ok})
    return results


def _firmware_version(explicit):
    if explicit:
        return explicit
    props = ROOT / "library.properties"
    if props.exists():
        for line in props.read_text().splitlines():
            if line.startswith("version="):
                return line.split("=", 1)[1].strip()
    return None


def _resolve_model(model_path, model_dir, name, model_name=None):
    if model_path:
        path = pathlib.Path(model_path)
    elif model_dir and name:
        path = pathlib.Path(model_dir) / f"{name}.m8"
        if not path.exists():
            path = pathlib.Path(model_dir) / "default.m8"
    else:
        path = None
    if not path or not path.exists():
        return None
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    manifest = path.with_suffix(".manifest.json")
    model_id = model_name or name
    if manifest.exists() and not model_name:
        try:
            doc = json.loads(manifest.read_text())
            model_id = doc.get("id", name)
            declared = doc.get("container", {}).get("sha256")
            if declared and declared != digest:
                raise ReportError(f"model hash does not match its manifest: {path}")
        except json.JSONDecodeError:
            pass
    return {"name": model_id, "sha256": digest, "hash_source": str(path)}


def from_capture(capture, board="esp32s3", firmware=None, model_path=None,
                 model_dir=None, model_name=None):
    capture = pathlib.Path(capture)
    raw = capture.read_bytes()
    text = raw.decode("utf-8", errors="replace")
    lines = text.splitlines()
    kind = _kind(lines)
    info, checks = _common(lines)
    cache = None

    if kind == "kv_bench":
        results = parse_kv(lines, info, checks)
    elif kind in ("moe_policy", "moe_generalisation", "companion"):
        results, cache = parse_companion(lines, info, checks)
    elif kind == "storage_backend":
        results = parse_storage_backend(lines, info, checks)
    elif kind == "mem_bench":
        results = parse_mem_bench(lines, info, checks)
    elif kind == "energy":
        results = parse_energy(lines, info, checks)
    elif kind == "mem_plan":
        results = parse_mem_plan(lines, info, checks)
    elif kind == "lifecycle":
        results = parse_lifecycle(lines, info, checks)
    else:
        results = []

    model = _resolve_model(model_path, model_dir, info["model"].get("name"),
                           model_name)
    model_info = dict(info["model"])
    if model:
        model_info.update(model)
    else:
        model_info.setdefault("sha256", None)
        model_info.setdefault("hash_source", "unavailable")

    fw_version = _firmware_version(firmware)
    top_k = 1
    for r in results:
        if isinstance(r, dict) and r.get("top_k"):
            top_k = r["top_k"]
            break

    failed = [c for c in checks if not c["ok"]]
    status = "SKIPPED" if not checks else ("PASS" if not failed else "FAIL")

    primary_tps = None
    for r in results:
        if isinstance(r, dict) and r.get("tokens_per_second") is not None:
            primary_tps = r["tokens_per_second"]
            break

    memory = {"internal_sram": None, "psram": None}
    for sample in info.get("memory_samples", []):
        if sample.get("phase") == "after_install":
            memory["internal_sram"] = sample.get("int_free")
            memory["psram"] = sample.get("psram_free")

    report = {
        "schema_version": REPORT_SCHEMA,
        "report_type": "benchmark",
        "complete": bool(fw_version and model_info.get("sha256")),
        "generated_by": {"tool": "bench_report.py", "version": TOOL_VERSION},
        "capture": {
            "path": str(capture),
            "sha256": hashlib.sha256(raw).hexdigest(),
            "kind": kind,
            "lines": len(lines),
        },
        "firmware": {
            "version": fw_version,
            "arduino_core": info["firmware"].get("arduino_core"),
            "backend": info["firmware"].get("backend"),
        },
        "hardware": {
            "board": board,
            "cpu_mhz": info["hardware"].get("cpu_mhz"),
            "psram_bytes": info["hardware"].get("psram_bytes"),
        },
        "model": {
            "name": model_info.get("name"),
            "sha256": model_info.get("sha256"),
            "hash_source": model_info.get("hash_source"),
            "build": model_info.get("build"),
            "architecture": "transformer",
            "quantization": "int8",
            "context_length": model_info.get("ctx"),
            "top_k": top_k,
        },
        "results": results,
        "memory": memory,
        "cache": cache,
        "correctness": {"status": status, "checks": checks},
        "tokens_per_second": primary_tps,
    }
    if info.get("energy"):
        report["energy"] = info["energy"]
    return report


# ---------------------------------------------------------------------------
# Validation
# ---------------------------------------------------------------------------

HEX64 = re.compile(r"^[0-9a-f]{64}$")


def validate(report):
    """Check the schema and the required evidence. Returns the report."""
    if not isinstance(report, dict):
        raise ReportError("report must be a JSON object")
    if report.get("schema_version") != REPORT_SCHEMA:
        raise ReportError(f"schema_version must be {REPORT_SCHEMA}")
    if report.get("report_type") != "benchmark":
        raise ReportError("report_type must be 'benchmark'")
    fw = report.get("firmware") or {}
    if not fw.get("version"):
        raise ReportError("firmware.version is required")
    model = report.get("model") or {}
    if not model.get("name"):
        raise ReportError("model.name is required")
    digest = model.get("sha256")
    if digest is not None and not HEX64.match(str(digest)):
        raise ReportError("model.sha256 must be 64 lowercase hex characters")
    if digest is None and report.get("complete"):
        raise ReportError("complete report must name the model hash")
    if model.get("architecture") not in ("transformer",):
        raise ReportError("model.architecture must be 'transformer'")
    if model.get("quantization") not in ("int8",):
        raise ReportError("model.quantization must be 'int8'")
    correctness = report.get("correctness") or {}
    if correctness.get("status") not in ("PASS", "FAIL", "SKIPPED"):
        raise ReportError("correctness.status must be PASS, FAIL or SKIPPED")
    if not isinstance(report.get("results"), list):
        raise ReportError("results must be a list")
    if not isinstance(report.get("complete"), bool):
        raise ReportError("complete must be a boolean")
    for r in report["results"]:
        if not isinstance(r, dict) or not r.get("name"):
            raise ReportError("every result needs a name")
    tps = report.get("tokens_per_second")
    if tps is not None and not isinstance(tps, (int, float)):
        raise ReportError("tokens_per_second must be a number or null")
    return report


# ---------------------------------------------------------------------------
# Self-test
# ---------------------------------------------------------------------------

def self_test():
    sample = """\
KV_BENCH ready
arduino_core=3.3.12 cpu_mhz=240 backend=XTENSA_PIE_ASM
KV model=/sdcard/models/default.m8
KV geometry dim=64 hidden=172 layers=5 heads=8 kv=4 vocab=512 seq=512 ctx=512
PASS  decode runs
KV ctx=64 decode tokens=16 us=64157 per_token_us=4009 tok_s=249
KV ctx=64 prefix identical reuse=47 ttft_us=3823 top1_match=1
blob ok: 290816 B, name="stories260k-q8" build="packer1"
"""
    path = pathlib.Path("/tmp/bench_report_selftest.log")
    path.write_text(sample)
    report = from_capture(path, firmware="0.5.0")
    validate(report)
    assert report["capture"]["kind"] == "kv_bench"
    assert report["firmware"]["version"] == "0.5.0"
    assert report["correctness"]["status"] == "PASS"
    assert report["tokens_per_second"] == 249.0
    assert report["model"]["name"] == "stories260k-q8"
    # A complete report must carry a hash; this fixture has no local model.
    assert report["complete"] is False
    report["complete"] = True
    try:
        validate(report)
    except ReportError:
        pass
    else:
        raise AssertionError("validate accepted a complete report without a hash")
    path.unlink()
    print("bench report self-test passed")
    return 0


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "--self-test":
        return self_test()
    import argparse
    ap = argparse.ArgumentParser(description="raw capture to JSON report")
    ap.add_argument("--capture")
    ap.add_argument("--json", default="-")
    ap.add_argument("--board", default="esp32s3")
    ap.add_argument("--firmware")
    ap.add_argument("--model", help="local .m8 used for the hash")
    ap.add_argument("--model-dir", help="directory to resolve the model name")
    ap.add_argument("--model-name", help="override the reported model name")
    ap.add_argument("--allow-incomplete", action="store_true")
    ap.add_argument("--validate", metavar="REPORT",
                    help="validate an existing report file instead of parsing a capture")
    args = ap.parse_args(argv)
    if args.validate:
        try:
            doc = json.loads(pathlib.Path(args.validate).read_text())
            validate(doc)
        except (ReportError, json.JSONDecodeError, FileNotFoundError) as e:
            print(f"error: {args.validate}: {e}", file=sys.stderr)
            return 1
        print(f"PASS  {args.validate} is a valid schema {REPORT_SCHEMA} report")
        return 0
    if not args.capture:
        ap.error("--capture or --validate is required")
    try:
        report = from_capture(args.capture, args.board, args.firmware,
                              args.model, args.model_dir, args.model_name)
        validate(report)
    except (ReportError, FileNotFoundError) as e:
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


if __name__ == "__main__":
    sys.exit(main())
