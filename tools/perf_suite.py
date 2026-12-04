#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""P4.1 performance record pipeline.

The board programs print one ``PERF`` block per run. This tool aggregates a
set of captures into a committed record with median, minimum, maximum and
spread for every metric, validates the manifest and the records, and compares
a candidate record with a baseline under the regression rule in the manifest.

It never invents a number. A record is incomplete when the required runs or the
required metrics are missing.

    tools/perf_suite.py aggregate --manifest benchmarks/performance/manifest.json \\
        --config stories260k-dense-arduino --capture logs/perf/run1.log \\
        --capture logs/perf/run2.log --out benchmarks/performance/records/...json

    tools/perf_suite.py validate --manifest benchmarks/performance/manifest.json
    tools/perf_suite.py compare --manifest benchmarks/performance/manifest.json \\
        --baseline old.json --candidate new.json
    tools/perf_suite.py freeze --manifest benchmarks/performance/manifest.json
    tools/perf_suite.py check-freeze --manifest benchmarks/performance/manifest.json
    tools/perf_suite.py self-test
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import pathlib
import re
import sys
import tempfile

SCHEMA_VERSION = 1
RECORD_TYPE = "performance"
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent

# Positions sampled by the board programs. A configuration only needs the
# positions its token budget reaches.
POSITIONS = (16, 32, 64, 128, 192)

METRIC_ALIASES = {
    "cold_prefill_tok_s": "cold_prefill_tok_s",
    "warm_tok_s": "warm_tok_s",
}


class PerfError(Exception):
    pass


def _kv(text):
    out = {}
    for token in text.split():
        if "=" in token:
            key, value = token.split("=", 1)
            out[key] = value
    return out


def _number(value):
    if value is None:
        return None
    try:
        if re.fullmatch(r"[-+]?\d+", value):
            return int(value)
        return float(value)
    except (TypeError, ValueError):
        return value


def _sha256(path):
    digest = hashlib.sha256()
    with pathlib.Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_manifest(path):
    path = pathlib.Path(path)
    try:
        doc = json.loads(path.read_text())
    except FileNotFoundError:
        raise PerfError(f"manifest not found: {path}")
    except json.JSONDecodeError as exc:
        raise PerfError(f"manifest is not valid JSON: {exc}")
    if doc.get("schema_version") != SCHEMA_VERSION:
        raise PerfError(f"manifest schema_version must be {SCHEMA_VERSION}")
    if doc.get("suite") != "p4.1-performance":
        raise PerfError("manifest suite must be p4.1-performance")
    configs = doc.get("configurations")
    if not isinstance(configs, list) or not configs:
        raise PerfError("manifest has no configurations")
    seen = set()
    for config in configs:
        cid = config.get("id")
        if not cid or cid in seen:
            raise PerfError(f"configuration id missing or duplicated: {cid!r}")
        seen.add(cid)
        if config.get("status") not in ("measured", "pending", "blocked"):
            raise PerfError(f"{cid}: status must be measured, pending or blocked")
    for name, spec in doc.get("metrics", {}).items():
        if spec.get("direction") not in ("higher", "lower"):
            raise PerfError(f"metric {name}: direction must be higher or lower")
    return doc


def find_config(manifest, config_id):
    for config in manifest["configurations"]:
        if config["id"] == config_id:
            return config
    raise PerfError(f"unknown configuration: {config_id}")


def parse_capture(path):
    """Return {run_number: {section: {key: value}}} from one raw capture."""
    path = pathlib.Path(path)
    if not path.exists():
        raise PerfError(f"capture not found: {path}")
    text = path.read_text(encoding="utf-8", errors="replace")
    runs = {}
    current = None
    for raw in text.splitlines():
        line = raw.strip()
        if not line.startswith("PERF"):
            continue
        match = re.match(r"^PERF_([A-Z]+)\s*(.*)$", line)
        if not match:
            continue
        section = match.group(1)
        fields = _kv(match.group(2))
        if section == "BEGIN":
            run = int(fields.get("run", "0"))
            if run <= 0:
                raise PerfError(f"{path}: PERF_BEGIN without a run number")
            current = run
            runs.setdefault(run, {})["BEGIN"] = fields
            continue
        if section == "DONE":
            current = None
            continue
        if section in ("START", "WAIT", "READY", "ERROR", "FAIL"):
            # Lifecycle lines around the runs, and a board error that the
            # runner already treats as a failure. They carry no measurement.
            continue
        if current is None:
            raise PerfError(f"{path}: {line} outside a PERF_BEGIN block")
        runs[current].setdefault(section, {}).update(fields)
    if not runs:
        raise PerfError(f"{path}: no PERF block found")
    for run, sections in runs.items():
        if "END" not in sections:
            raise PerfError(f"{path}: run {run} has no PERF_END")
        if sections["END"].get("status") != "OK":
            raise PerfError(f"{path}: run {run} status is not OK")
    return runs


def _require(sections, name, keys):
    if name not in sections:
        raise PerfError(f"missing PERF_{name}")
    for key in keys:
        if key not in sections[name]:
            raise PerfError(f"PERF_{name} missing {key}")
    return sections[name]


def _run_metrics(sections, config):
    begin = _require(sections, "BEGIN", ("config", "backend"))
    if begin["config"] != config["id"]:
        raise PerfError(
            f"capture config {begin['config']!r} does not match {config['id']!r}")
    meta = _require(sections, "META", ("board", "context", "firmware"))
    load = _require(sections, "LOAD", ("us",))
    cold = _require(sections, "COLD",
                    ("ttft_us", "prefill_us", "prefill_tokens", "tokens",
                     "decode_us", "tok_s"))
    warm = _require(sections, "WARM",
                    ("ttft_us", "prefill_us", "prefill_tokens", "tokens",
                     "decode_us", "tok_s"))
    sustained = _require(sections, "SUSTAINED", ("tokens", "us", "tok_s"))
    mem = _require(sections, "MEM",
                   ("internal_total", "internal_free", "internal_min_free",
                    "psram_total", "psram_free", "psram_min_free"))

    metrics = {
        "load_us": _number(load["us"]),
        "cold_ttft_us": _number(cold["ttft_us"]),
        "cold_prefill_us": _number(cold["prefill_us"]),
        "cold_prefill_tok_s": _ratio(cold["prefill_tokens"], cold["prefill_us"]),
        "cold_tok_s": _number(cold["tok_s"]),
        "warm_ttft_us": _number(warm["ttft_us"]),
        "warm_tok_s": _number(warm["tok_s"]),
        "sustained_tok_s": _number(sustained["tok_s"]),
        "internal_peak_bytes": _peak(mem["internal_total"], mem["internal_min_free"]),
        "psram_peak_bytes": _peak(mem["psram_total"], mem["psram_min_free"]),
    }

    # The prompt token count belongs to the cold run. The board cannot print
    # it before generation, so take it from the cold block instead of META.
    meta = dict(meta)
    meta["prompt_tokens"] = _number(cold["prefill_tokens"])
    meta["generated_tokens"] = _number(cold["tokens"])
    return metrics, meta, sections


def _ratio(tokens, us):
    tokens = _number(tokens)
    us = _number(us)
    if not isinstance(tokens, (int, float)) or not isinstance(us, (int, float)):
        return None
    if us <= 0:
        return None
    return tokens * 1e6 / us


def _peak(total, minimum_free):
    total = _number(total)
    minimum_free = _number(minimum_free)
    if not isinstance(total, (int, float)) or not isinstance(minimum_free, (int, float)):
        return None
    return max(0, int(total - minimum_free))


def parse_positions(path):
    """Return {run: {position: {'us': n, 'tok_s': n}}} for POS lines."""
    out = {}
    current = None
    for raw in pathlib.Path(path).read_text(encoding="utf-8",
                                            errors="replace").splitlines():
        line = raw.strip()
        if line.startswith("PERF_BEGIN"):
            fields = _kv(line.split(None, 1)[1] if " " in line else "")
            current = int(fields.get("run", "0"))
            out.setdefault(current, {})
            continue
        if line.startswith("PERF_POS"):
            fields = _kv(line.split(None, 1)[1] if " " in line else "")
            run = int(fields.get("run", current or 0))
            pos = _number(fields.get("position"))
            if pos is not None:
                out.setdefault(run, {})[int(pos)] = {
                    "us_per_token": _number(fields.get("us")),
                    "tok_s": _number(fields.get("tok_s")),
                }
    return out


def _stats(values):
    clean = [v for v in values if isinstance(v, (int, float)) and
             not isinstance(v, bool) and math.isfinite(v)]
    if not clean:
        raise PerfError("no finite samples for a metric")
    clean.sort()
    median = clean[len(clean) // 2] if len(clean) % 2 else (
        clean[len(clean) // 2 - 1] + clean[len(clean) // 2]) / 2.0
    spread = ((clean[-1] - clean[0]) / median * 100.0) if median else 0.0
    return {"median": median, "min": clean[0], "max": clean[-1],
            "spread_pct": spread, "samples": len(clean)}


def aggregate(manifest, config, captures, generated_at):
    values = {}
    environments = []
    capture_entries = []
    runs_seen = 0
    position_values = {}
    for capture in captures:
        path = pathlib.Path(capture)
        runs = parse_capture(path)
        positions = parse_positions(path)
        capture_entries.append({
            "path": _relative(path),
            "sha256": _sha256(path),
            "runs": sorted(runs),
        })
        for run, sections in runs.items():
            runs_seen += 1
            metrics, meta, _ = _run_metrics(sections, config)
            for name, value in metrics.items():
                values.setdefault(name, []).append(value)
            environments.append(meta)
            for pos, sample in positions.get(run, {}).items():
                for key, value in sample.items():
                    position_values.setdefault(pos, {}).setdefault(key, []).append(value)

    if not environments:
        raise PerfError("no runs parsed")

    required_runs = int(manifest.get("runs_per_configuration", 1))
    if runs_seen < required_runs:
        raise PerfError(
            f"{config['id']}: {runs_seen} runs, need {required_runs}")

    context = environments[0]
    for env in environments[1:]:
        for key in ("board", "context", "firmware", "idf", "arduino_core",
                    "cpu_mhz", "model_sha256"):
            if env.get(key) != context.get(key):
                raise PerfError(
                    f"{config['id']}: environment mismatch for {key}: "
                    f"{context.get(key)!r} vs {env.get(key)!r}")

    metrics = {name: _stats(samples) for name, samples in values.items()}
    for pos, samples in sorted(position_values.items()):
        for key, values_for_key in samples.items():
            name = f"pos_{pos}_{key}"
            metrics[name] = _stats(values_for_key)

    required = _required_metrics(
        config, int(context.get("prompt_tokens") or 0),
        int(context.get("generated_tokens") or 0))
    missing = [name for name in required if name not in metrics]
    if missing:
        raise PerfError(
            f"{config['id']}: missing required metrics: {', '.join(missing)}")

    return {
        "schema_version": SCHEMA_VERSION,
        "record_type": RECORD_TYPE,
        "suite": manifest["suite"],
        "config": config["id"],
        "generated_at": generated_at,
        "runs": runs_seen,
        "status": "PASS",
        "config_snapshot": {
            key: config.get(key) for key in (
                "purpose", "backend", "model", "model_path", "model_sha256",
                "head_size", "kv_heads", "context", "prompt", "max_tokens",
                "warm_tokens", "fixture")
        },
        "environment": {
            key: context.get(key) for key in (
                "board", "cpu_mhz", "firmware", "arduino_core", "idf",
                "context", "model_sha256", "prompt_tokens", "generated_tokens")
        },
        "metrics": metrics,
        "captures": capture_entries,
    }


def _required_metrics(config, prompt_tokens=0, generated=0):
    required = [
        "load_us", "cold_ttft_us", "cold_prefill_us", "cold_prefill_tok_s",
        "cold_tok_s", "warm_ttft_us", "warm_tok_s", "sustained_tok_s",
        "internal_peak_bytes", "psram_peak_bytes",
    ]
    # A sampled position is required only when a decode forward actually runs
    # there. The first decode forward sits at prompt_tokens; the final emitted
    # token does not run one, so the last position is prompt + produced - 2.
    produced = generated or int(config.get("max_tokens", 0))
    first = prompt_tokens or 1
    last = first + produced - 2
    for pos in POSITIONS:
        if first <= pos <= last:
            required += [f"pos_{pos}_us_per_token", f"pos_{pos}_tok_s"]
    return required


def _relative(path):
    try:
        return str(pathlib.Path(path).resolve().relative_to(ROOT))
    except ValueError:
        return str(path)


def validate_record(manifest, record, config):
    problems = []
    if record.get("schema_version") != SCHEMA_VERSION:
        problems.append("record schema_version mismatch")
    if record.get("record_type") != RECORD_TYPE:
        problems.append("record_type must be performance")
    if record.get("config") != config["id"]:
        problems.append(
            f"record config {record.get('config')!r} does not match {config['id']!r}")

    runs = record.get("runs")
    required_runs = int(manifest.get("runs_per_configuration", 1))
    if not isinstance(runs, int) or runs < required_runs:
        problems.append(f"record has {runs} runs, need {required_runs}")
    if record.get("status") != "PASS":
        problems.append(f"record status is {record.get('status')!r}, not PASS")

    metrics = record.get("metrics", {})
    env = record.get("environment", {})
    for name in _required_metrics(
            config, int(env.get("prompt_tokens") or 0),
            int(env.get("generated_tokens") or 0)):
        entry = metrics.get(name)
        if not isinstance(entry, dict):
            problems.append(f"missing metric {name}")
            continue
        for key in ("median", "min", "max"):
            value = entry.get(key)
            if not isinstance(value, (int, float)) or not math.isfinite(value):
                problems.append(f"metric {name}.{key} is not finite")
        if not entry.get("samples"):
            problems.append(f"metric {name} has no samples")

    expected_sha = config.get("model_sha256")
    got_sha = record.get("environment", {}).get("model_sha256")
    if expected_sha and got_sha != expected_sha:
        problems.append(
            f"model hash mismatch: record {got_sha!r}, manifest {expected_sha!r}")

    for capture in record.get("captures", []):
        path = pathlib.Path(capture.get("path", ""))
        if not path.is_absolute():
            path = ROOT / path
        if not path.exists():
            problems.append(f"capture missing: {capture.get('path')}")
            continue
        if _sha256(path) != capture.get("sha256"):
            problems.append(f"capture hash mismatch: {capture.get('path')}")
    return problems


def validate_manifest(manifest):
    problems = []
    for config in manifest["configurations"]:
        cid = config["id"]
        status = config["status"]
        if status in ("pending", "blocked") and not config.get("reason"):
            problems.append(f"{cid}: {status} needs a reason")
        if status != "measured":
            continue
        record_path = config.get("record")
        if not record_path:
            problems.append(f"{cid}: measured configuration has no record")
            continue
        path = ROOT / record_path if not pathlib.Path(record_path).is_absolute() else pathlib.Path(record_path)
        if not path.exists():
            problems.append(f"{cid}: record missing: {record_path}")
            continue
        try:
            record = json.loads(path.read_text())
        except json.JSONDecodeError as exc:
            problems.append(f"{cid}: record is not valid JSON: {exc}")
            continue
        for problem in validate_record(manifest, record, config):
            problems.append(f"{cid}: {problem}")
    return problems


def _measured_records(manifest):
    records = {}
    for config in manifest["configurations"]:
        if config["status"] != "measured":
            continue
        record_path = config.get("record")
        if not record_path:
            raise PerfError(f"{config['id']}: measured configuration has no record")
        path = pathlib.Path(record_path)
        if not path.is_absolute():
            path = ROOT / path
        if not path.exists():
            raise PerfError(f"{config['id']}: record missing: {record_path}")
        records[config["id"]] = path
    return records


def freeze_baseline(manifest, manifest_path, out_path, frozen_at):
    """Write a lock file over the manifest and every measured record.

    The lock is deliberately brittle: a byte change in any frozen record, or in
    the manifest that points at it, fails check-freeze. A new measurement is a
    new baseline revision, not an edit to this one.
    """
    manifest_path = pathlib.Path(manifest_path)
    records = _measured_records(manifest)
    doc = {
        "schema_version": SCHEMA_VERSION,
        "suite": manifest["suite"],
        "frozen_at": frozen_at,
        "manifest": {
            "path": _relative(manifest_path),
            "sha256": _sha256(manifest_path),
        },
        "records": {
            cid: {"path": _relative(path), "sha256": _sha256(path)}
            for cid, path in sorted(records.items())
        },
        "note": ("P4.1 baseline freeze. Do not edit the manifest or these "
                 "records. A new measurement is a new baseline revision."),
    }
    _write_json(out_path, doc)
    return doc


def check_freeze(manifest, manifest_path, lock_path):
    lock_path = pathlib.Path(lock_path)
    if not lock_path.exists():
        return [f"baseline lock missing: {lock_path}"]
    try:
        lock = json.loads(lock_path.read_text())
    except json.JSONDecodeError as exc:
        return [f"baseline lock is not valid JSON: {exc}"]
    problems = []
    if lock.get("suite") != manifest["suite"]:
        problems.append("baseline lock suite mismatch")
    manifest_path = pathlib.Path(manifest_path)
    entry = lock.get("manifest", {})
    if entry.get("sha256") != _sha256(manifest_path):
        problems.append("manifest changed after the baseline freeze")
    expected = entry.get("path")
    if expected and expected != _relative(manifest_path):
        problems.append("baseline lock names another manifest")
    records = _measured_records(manifest)
    locked = lock.get("records", {})
    for cid, path in records.items():
        item = locked.get(cid)
        if not isinstance(item, dict):
            problems.append(f"{cid}: not in the baseline lock")
            continue
        if item.get("sha256") != _sha256(path):
            problems.append(f"{cid}: record changed after the baseline freeze")
        expected = item.get("path")
        if expected and expected != _relative(path):
            problems.append(f"{cid}: baseline lock names another record")
    for cid in locked:
        if cid not in records:
            problems.append(f"{cid}: frozen record is no longer measured")
    return problems


def compare_records(manifest, baseline, candidate):
    if baseline.get("config") != candidate.get("config"):
        return [f"config mismatch: {baseline.get('config')} vs {candidate.get('config')}"]
    allowance = float(manifest.get("regression", {}).get("allowed_drop_fraction", 0.10))
    problems = []
    directions = {name: spec["direction"]
                  for name, spec in manifest.get("metrics", {}).items()}
    for name, base in baseline.get("metrics", {}).items():
        cand = candidate.get("metrics", {}).get(name)
        if not isinstance(cand, dict):
            problems.append(f"{name}: missing from candidate")
            continue
        direction = directions.get(name)
        if direction is None:
            # Position samples are throughput; their direction is higher.
            direction = "higher" if name.endswith("_tok_s") else "lower"
        if direction == "higher":
            if cand["median"] < base["median"] * (1.0 - allowance) and \
                    cand["max"] < base["min"]:
                problems.append(
                    f"{name}: candidate median {cand['median']:.4g} is below "
                    f"baseline {base['median']:.4g} outside the allowance")
        else:
            if cand["median"] > base["median"] * (1.0 + allowance) and \
                    cand["min"] > base["max"]:
                problems.append(
                    f"{name}: candidate median {cand['median']:.4g} is above "
                    f"baseline {base['median']:.4g} outside the allowance")
    return problems


def _capture_text(config, run, scale=1.0):
    cold_tok = 300.0 * scale
    warm_tok = 305.0 * scale
    sustained = 298.0 * scale
    lines = [
        f"PERF_BEGIN run={run} config={config['id']} backend={config['backend']}",
        f"PERF_META run={run} board=esp32s3 cpu_mhz=240 firmware=0.6.3 "
        f"arduino_core=3.3.12 idf=5.4.4 context={config['context']} "
        f"psram_total=8388608 model_sha256={config.get('model_sha256') or 'fixture'} "
        f"prompt_tokens=4",
        f"PERF_LOAD run={run} us={200000 + run}",
        f"PERF_COLD run={run} ttft_us={14000 + run} prefill_us={13000 + run} "
        f"prefill_tokens=4 tokens={config['max_tokens']} "
        f"decode_us={int(config['max_tokens'] / cold_tok * 1e6)} tok_s={cold_tok}",
        f"PERF_WARM run={run} ttft_us={12000 + run} prefill_us={11000 + run} "
        f"prefill_tokens=4 tokens={config['warm_tokens']} "
        f"decode_us={int(config['warm_tokens'] / warm_tok * 1e6)} tok_s={warm_tok}",
        f"PERF_SUSTAINED run={run} tokens={config['max_tokens']} "
        f"us={int(config['max_tokens'] / sustained * 1e6)} tok_s={sustained}",
        f"PERF_MEM run={run} internal_total=327680 internal_free=210000 "
        f"internal_min_free=140000 psram_total=8388608 psram_free=6000000 "
        f"psram_min_free=5600000",
        f"PERF_END run={run} status=OK",
    ]
    for pos in POSITIONS:
        if 4 <= pos <= 4 + int(config["max_tokens"]) - 2:
            lines.insert(7, f"PERF_POS run={run} position={pos} "
                            f"us={int(1e6 / cold_tok)} tok_s={cold_tok}")
    lines.append("PERF_DONE")
    return "\n".join(lines) + "\n"


def self_test():
    manifest = load_manifest(ROOT / "benchmarks/performance/manifest.json")
    config = find_config(manifest, "stories260k-dense-arduino")
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        captures = []
        for run in range(1, int(manifest["runs_per_configuration"]) + 1):
            path = tmp / f"base-{run}.log"
            path.write_text(_capture_text(config, run))
            captures.append(path)
        record = aggregate(manifest, config, captures, "2026-12-03T00:00:00Z")
        problems = validate_record(manifest, record, config)
        if problems:
            raise PerfError("self-test record invalid: " + "; ".join(problems))
        problems = compare_records(manifest, record, record)
        if problems:
            raise PerfError("self-test identical record regressed: " + "; ".join(problems))

        assert record["metrics"]["cold_tok_s"]["samples"] == 5
        assert "pos_16_us_per_token" in record["metrics"]

        regression = []
        for run in range(1, int(manifest["runs_per_configuration"]) + 1):
            path = tmp / f"reg-{run}.log"
            path.write_text(_capture_text(config, run, scale=0.5))
            regression.append(path)
        worse = aggregate(manifest, config, regression, "2026-12-03T00:00:00Z")
        problems = compare_records(manifest, record, worse)
        if not problems:
            raise PerfError("self-test did not detect the synthetic regression")

        # A capture from another configuration must be refused.
        other = find_config(manifest, "stories260k-dense-idf")
        wrong = tmp / "wrong.log"
        wrong.write_text(_capture_text(other, 1))
        try:
            aggregate(manifest, config, [wrong], "2026-12-03T00:00:00Z")
        except PerfError:
            pass
        else:
            raise PerfError("self-test accepted a capture from another configuration")

        # The freeze is a byte lock. If the repository has one, it must verify,
        # and a changed record hash must fail.
        lock_path = ROOT / "benchmarks/performance/baseline.lock.json"
        if lock_path.exists():
            manifest_path = ROOT / "benchmarks/performance/manifest.json"
            problems = check_freeze(manifest, manifest_path, lock_path)
            if problems:
                raise PerfError("self-test freeze invalid: " + "; ".join(problems))
            tampered = json.loads(lock_path.read_text())
            first = sorted(tampered["records"])[0]
            tampered["records"][first]["sha256"] = "0" * 64
            bad_lock = tmp / "tampered.lock.json"
            bad_lock.write_text(json.dumps(tampered))
            if not check_freeze(manifest, manifest_path, bad_lock):
                raise PerfError("self-test did not detect a changed frozen record")

    print("PASS  perf_suite self-test: aggregate, validate, compare and refusal")
    print("PASS  synthetic regression detected")
    return 0


def _write_json(path, doc):
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, indent=2, sort_keys=False) + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("self-test", help="run the host-only pipeline test")

    agg = sub.add_parser("aggregate", help="build a record from captures")
    agg.add_argument("--manifest", required=True)
    agg.add_argument("--config", required=True)
    agg.add_argument("--capture", action="append", required=True)
    agg.add_argument("--out", required=True)
    agg.add_argument("--generated-at", default="unknown")

    val = sub.add_parser("validate", help="validate the manifest and measured records")
    val.add_argument("--manifest", required=True)

    cmp_ = sub.add_parser("compare", help="compare a candidate record with a baseline")
    cmp_.add_argument("--manifest", required=True)
    cmp_.add_argument("--baseline", required=True)
    cmp_.add_argument("--candidate", required=True)

    frz = sub.add_parser("freeze", help="write the P4.1 baseline lock file")
    frz.add_argument("--manifest", required=True)
    frz.add_argument("--out",
                     default=str(ROOT / "benchmarks/performance/baseline.lock.json"))
    frz.add_argument("--frozen-at", default="unknown")

    chk = sub.add_parser("check-freeze", help="verify the frozen manifest and records")
    chk.add_argument("--manifest", required=True)
    chk.add_argument("--lock",
                     default=str(ROOT / "benchmarks/performance/baseline.lock.json"))

    args = parser.parse_args(argv)
    try:
        if args.command == "self-test":
            return self_test()
        manifest = load_manifest(args.manifest)
        if args.command == "aggregate":
            config = find_config(manifest, args.config)
            record = aggregate(manifest, config, args.capture, args.generated_at)
            _write_json(args.out, record)
            print(f"wrote {args.out} ({record['runs']} runs)")
            return 0
        if args.command == "validate":
            problems = validate_manifest(manifest)
            if problems:
                for problem in problems:
                    print(f"FAIL  {problem}")
                return 1
            print("PASS  manifest and measured records are consistent")
            return 0
        if args.command == "freeze":
            doc = freeze_baseline(manifest, args.manifest, args.out, args.frozen_at)
            print(f"wrote {args.out} ({len(doc['records'])} records frozen)")
            return 0
        if args.command == "check-freeze":
            problems = check_freeze(manifest, args.manifest, args.lock)
            if problems:
                for problem in problems:
                    print(f"FAIL  {problem}")
                return 1
            print("PASS  manifest and records match the frozen baseline")
            return 0
        if args.command == "compare":
            baseline = json.loads(pathlib.Path(args.baseline).read_text())
            candidate = json.loads(pathlib.Path(args.candidate).read_text())
            problems = compare_records(manifest, baseline, candidate)
            if problems:
                for problem in problems:
                    print(f"FAIL  {problem}")
                return 1
            print("PASS  candidate is within the regression rule")
            return 0
    except PerfError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
