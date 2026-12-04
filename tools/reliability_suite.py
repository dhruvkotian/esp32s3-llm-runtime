#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""P4.2 reliability qualification pipeline.

Builds and flashes the reliability sketch, captures one raw UART log per
scenario, parses the REL_ lines into a machine-readable record, runs the host
and fault-injection groups, and validates the aggregate.

    tools/reliability_suite.py self-test
    tools/reliability_suite.py host --run-id local
    tools/reliability_suite.py board --scenario A --run-id local
    tools/reliability_suite.py all --run-id "$(date -u +%Y%m%dT%H%M%SZ)"

The capture is the evidence. A missing end marker is a failure, never a pass.
A missing artifact is BLOCKED, never PASS.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import shlex
import subprocess
import sys
import time

try:
    import serial
except ImportError:  # pragma: no cover
    serial = None

SCHEMA_VERSION = 1
SUITE = "p4.2-reliability"
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
DEFAULT_FQBN = (
    "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,"
    "PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
)
DEFAULT_BUILD = pathlib.Path("/var/tmp/reliability")
DEFAULT_PORT = "/dev/ttyACM0"
MODEL = ROOT / "host/models/default.m8"
MOE = ROOT / "host/models/moe.bin"
MOE_V3 = ROOT / "host/models/moe_v3.bin"
SYNTHETIC = ROOT / "models/synthetic48-q8.m8"
STATUSES = ("PASS", "FAIL", "BLOCKED", "SKIPPED")


class ReliabilityError(Exception):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with pathlib.Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run(cmd, cwd=ROOT, timeout=None, capture=False):
    printable = " ".join(shlex.quote(str(part)) for part in cmd)
    print("+", printable, flush=True)
    try:
        if capture:
            return subprocess.run([str(p) for p in cmd], cwd=cwd,
                                  check=True, timeout=timeout,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True)
        subprocess.run([str(p) for p in cmd], cwd=cwd, check=True,
                       timeout=timeout)
        return None
    except subprocess.CalledProcessError as exc:
        raise ReliabilityError(f"command failed ({exc.returncode}): {printable}")


def _num(value):
    if value is None:
        return None
    if re.fullmatch(r"[-+]?\d+", value):
        return int(value)
    try:
        return float(value)
    except ValueError:
        return value


def kv(text):
    out = {}
    for token in text.split():
        if "=" in token:
            key, value = token.split("=", 1)
            out[key] = value
    return out


def parse_capture(text):
    doc = {
        "start": {},
        "end": {},
        "final": {},
        "checks": [],
        "memory": [],
        "requests": [],
        "summaries": [],
        "cancels": [],
        "workers": [],
        "queue": [],
        "shutdown": [],
        "cycles": [],
        "cpu": {},
    }
    for raw in text.splitlines():
        line = raw.strip()
        if not line.startswith("REL"):
            continue
        if line.startswith("RELIABILITY_START"):
            doc["start"] = kv(line[len("RELIABILITY_START"):])
        elif line.startswith("RELIABILITY_END"):
            doc["end"] = kv(line[len("RELIABILITY_END"):])
        elif line.startswith("REL_CHECK"):
            doc["checks"].append(kv(line[len("REL_CHECK"):]))
        elif line.startswith("REL_MEM"):
            item = kv(line[len("REL_MEM"):])
            for key in ("seq", "heap", "heap_min", "heap_largest", "psram",
                        "psram_min", "psram_largest", "worker_stack",
                        "uptime_ms"):
                if key in item:
                    item[key] = _num(item[key])
            doc["memory"].append(item)
        elif line.startswith("REL_REQUEST"):
            item = kv(line[len("REL_REQUEST"):])
            for key in ("n", "prompt", "max", "kind", "tokens", "done",
                        "id_mismatch", "elapsed_ms"):
                if key in item:
                    item[key] = _num(item[key])
            doc["requests"].append(item)
        elif line.startswith("REL_SUMMARY"):
            doc["summaries"].append(kv(line[len("REL_SUMMARY"):]))
        elif line.startswith("REL_CANCEL"):
            doc["cancels"].append(kv(line[len("REL_CANCEL"):]))
        elif line.startswith("REL_WORKER"):
            doc["workers"].append(kv(line[len("REL_WORKER"):]))
        elif line.startswith("REL_QUEUE"):
            doc["queue"].append(kv(line[len("REL_QUEUE"):]))
        elif line.startswith("REL_SHUTDOWN"):
            doc["shutdown"].append(kv(line[len("REL_SHUTDOWN"):]))
        elif line.startswith("REL_CYCLE"):
            doc["cycles"].append(kv(line[len("REL_CYCLE"):]))
        elif line.startswith("REL_CPU"):
            doc["cpu"] = kv(line[len("REL_CPU"):])
        elif line.startswith("REL_FINAL"):
            item = kv(line[len("REL_FINAL"):])
            for key in item:
                item[key] = _num(item[key])
            doc["final"] = item
    return doc


def _summary(doc):
    return doc["summaries"][-1] if doc["summaries"] else {}


def memory_problems(doc, prefix, heap_allow=16384, psram_allow=65536):
    # Compare the loaded steady state, not the pre-load sample. The first
    # sample in a run is taken before the model and worker exist, so including
    # it would report the model's own memory as a leak.
    samples = [s for s in doc["memory"]
               if s.get("heap") is not None and s.get("psram") is not None and
               str(s.get("tag", "")).startswith(prefix)]
    if len(samples) < 2:
        return [f"fewer than two {prefix} memory samples"]
    first = samples[0]
    last = samples[-1]
    problems = []
    if last["heap"] < first["heap"] - heap_allow:
        problems.append(
            f"heap fell from {first['heap']} to {last['heap']} "
            f"(allowance {heap_allow})")
    if last["psram"] < first["psram"] - psram_allow:
        problems.append(
            f"PSRAM fell from {first['psram']} to {last['psram']} "
            f"(allowance {psram_allow})")
    return problems


def board_record(scenario, capture_path, text, commit, duration_s, fqbn):
    doc = parse_capture(text)
    problems = []
    if not doc["start"]:
        problems.append("missing RELIABILITY_START")
    if not doc["end"]:
        problems.append(
            "capture ended before RELIABILITY_END (reset, watchdog or timeout)")
    status = "FAIL"
    if doc["end"]:
        status = doc["end"].get("status", "FAIL")
        if status not in STATUSES:
            problems.append(f"unknown end status {status!r}")
            status = "FAIL"
    for check in doc["checks"]:
        if check.get("status") == "FAIL":
            problems.append(f"failed check {check.get('name')}")

    summary = _summary(doc)
    if scenario == "A":
        required = {
            "requests": 1000, "error": 0, "seq_mismatch": 0,
            "done_mismatch": 0,
        }
        for key, want in required.items():
            got = summary.get(key)
            if got is None:
                problems.append(f"summary missing {key}")
            elif int(got) != want:
                problems.append(f"summary {key}={got}, expected {want}")
        if not doc["requests"]:
            problems.append("no per-request outcomes captured")
        heap_allow, psram_allow = 16384, 65536
    elif scenario == "B":
        required = {
            "cycles": 100, "moe_bind": 1, "streamed": 1,
            "failed_loads": 4, "recovery_marker": 1,
        }
        for key, want in required.items():
            got = summary.get(key)
            if got is None:
                problems.append(f"summary missing {key}")
            elif int(got) != want:
                problems.append(f"summary {key}={got}, expected {want}")
        heap_allow, psram_allow = 16384, 65536
    elif scenario == "C":
        required = {
            "queue_accept": 4, "queue_reject": 1, "cancel_stages": 4,
            "worker_cycles": 5, "worker_recovered": 5,
        }
        for key, want in required.items():
            got = summary.get(key)
            if got is None:
                problems.append(f"summary missing {key}")
            elif int(got) != want:
                problems.append(f"summary {key}={got}, expected {want}")
        stages = {c.get("stage") for c in doc["cancels"]}
        for stage in ("queued", "tokenize", "prefill", "decode"):
            if stage not in stages:
                problems.append(f"cancel stage {stage} missing")
        heap_allow, psram_allow = 16384, 65536
    elif scenario == "D":
        got = summary.get("requests")
        if got is None or int(got) <= 0:
            problems.append("summary requests missing or zero")
        if int(summary.get("error", -1)) != 0:
            problems.append("summary error is not zero")
        heap_allow, psram_allow = 32768, 131072
        elapsed = int(summary.get("elapsed_ms", 0))
        if elapsed < duration_s * 1000:
            problems.append(
                f"elapsed {elapsed} ms is below the requested "
                f"{duration_s * 1000} ms")
    elif scenario == "R":
        required = {"marker": 1, "load": 1, "generated": 4}
        for key, want in required.items():
            got = summary.get(key)
            if got is None:
                problems.append(f"summary missing {key}")
            elif int(got) != want:
                problems.append(f"summary {key}={got}, expected {want}")
        heap_allow, psram_allow = 16384, 65536
    else:
        problems.append(f"unknown scenario {scenario}")

    if status == "PASS" and scenario in ("A", "B", "C", "D"):
        problems += memory_problems(doc, scenario, heap_allow, psram_allow)
    if problems:
        status = "FAIL" if status != "BLOCKED" else "BLOCKED"

    if doc["start"] and doc["start"].get("scenario") != scenario:
        problems.append(
            f"capture scenario {doc['start'].get('scenario')} does not match "
            f"{scenario}")
        status = "FAIL"

    capture_path = pathlib.Path(capture_path)
    return {
        "scenario": scenario,
        "status": status,
        "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "commit": commit,
        "fqbn": fqbn,
        "duration_s": duration_s,
        "start": doc["start"],
        "end": doc["end"],
        "final": doc["final"],
        "summary": summary,
        "checks": doc["checks"],
        "memory": doc["memory"],
        "requests": doc["requests"],
        "cancels": doc["cancels"],
        "workers": doc["workers"],
        "queue": doc["queue"],
        "shutdown": doc["shutdown"],
        "cycles": doc["cycles"],
        "cpu": doc["cpu"],
        "capture": {
            "path": str(capture_path.relative_to(ROOT))
            if capture_path.is_relative_to(ROOT) else str(capture_path),
            "sha256": sha256(capture_path) if capture_path.exists() else None,
            "bytes": capture_path.stat().st_size if capture_path.exists() else 0,
        },
        "problems": problems,
    }


def overall_status(groups):
    statuses = [g.get("status") for g in groups.values()]
    if any(s == "FAIL" for s in statuses):
        return "FAIL"
    if statuses and all(s == "PASS" for s in statuses):
        return "PASS"
    return "BLOCKED"


def validate_record(record):
    problems = []
    if record.get("schema_version") != SCHEMA_VERSION:
        problems.append("schema_version mismatch")
    if record.get("record_type") != "reliability":
        problems.append("record_type must be reliability")
    if record.get("suite") != SUITE:
        problems.append(f"suite must be {SUITE}")
    if not record.get("commit"):
        problems.append("missing commit")
    if not record.get("firmware"):
        problems.append("missing firmware")
    groups = record.get("groups", {})
    for name in ("A", "B", "C", "D", "R", "host", "fault_injection"):
        group = groups.get(name)
        if not isinstance(group, dict):
            problems.append(f"missing group {name}")
            continue
        status = group.get("status")
        if status not in STATUSES:
            problems.append(f"{name}: invalid status {status!r}")
        if status in ("BLOCKED", "SKIPPED") and not group.get("reason"):
            problems.append(f"{name}: {status} needs a reason")
        if status == "FAIL" and not group.get("problems"):
            problems.append(f"{name}: FAIL needs a reason")
    expected = overall_status(groups)
    if record.get("status") != expected:
        problems.append(
            f"overall status {record.get('status')!r}, expected {expected!r}")
    moe = record.get("moe_trained", {})
    if moe.get("status") not in STATUSES:
        problems.append("moe_trained has no valid status")
    if moe.get("status") == "BLOCKED" and not moe.get("reason"):
        problems.append("moe_trained BLOCKED needs a reason")
    # The capture names the hash of the artifact the board actually loaded.
    # It must match the local artifact the record claims, otherwise the record
    # describes a different file from the one in the repository.
    artifacts = record.get("artifacts", {})
    for name in ("A", "B", "C", "D", "R"):
        group = groups.get(name)
        if not isinstance(group, dict):
            continue
        start = group.get("start", {})
        for field, expected in (("commit", record.get("commit")),
                                ("firmware", record.get("firmware"))):
            actual = start.get(field)
            if expected and actual and expected != actual:
                problems.append(
                    f"{name}: {field} {actual} does not match the record "
                    f"{expected}")
        for field, artifact in (("model_sha", "model"),
                                ("moe_sha", "moe"),
                                ("moe_v3_sha", "moe_v3")):
            expected = (artifacts.get(artifact) or {}).get("sha256")
            actual = start.get(field)
            if expected and actual and expected != actual:
                problems.append(
                    f"{name}: {artifact} hash {actual} does not match the "
                    f"recorded artifact {expected}")
    return problems


def write_json(path, doc):
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, indent=2) + "\n")


def load_json(path):
    return json.loads(pathlib.Path(path).read_text())


# --------------------------------------------------------------- board runner

def flash_sd_installer(port, fqbn, build):
    out = build / "sd_install"
    run(["arduino-cli", "compile", "--fqbn", fqbn, "--library", ".",
         "examples/sd_install", "--output-dir", str(out)])
    run(["arduino-cli", "upload", "--fqbn", fqbn, "--port", port,
         "examples/sd_install", "--input-dir", str(out)])


def install_file(port, local, remote):
    last = None
    for attempt in range(3):
        try:
            run([sys.executable, "tools/sd_install.py", "--port", port,
                 "install", str(local), remote])
            return
        except ReliabilityError as exc:
            last = exc
            print(f"install attempt {attempt + 1} failed; retrying", flush=True)
            time.sleep(1.0)
    raise last  # type: ignore[misc]


def prepare_models(port, fqbn, build):
    flash_sd_installer(port, fqbn, build)
    installs = [
        (MODEL, "/sdcard/models/default.m8"),
        (MOE, "/sdcard/models/reliability.moe"),
        (MOE_V3, "/sdcard/models/reliability-v3.moe"),
        (SYNTHETIC, "/sdcard/models/synthetic48.m8"),
    ]
    for local, remote in installs:
        if not local.exists():
            raise ReliabilityError(f"missing local artifact: {local}")
        install_file(port, local, remote)


def build_and_flash(scenario, port, fqbn, build, commit, duration_s,
                    requests):
    out = build / "arduino" / scenario
    props = [
        f'-DRELIABILITY_SCENARIO="{scenario}"',
        f'-DRELIABILITY_MODEL="{"/sdcard/models/default.m8"}"',
        '-DRELIABILITY_MOE="/sdcard/models/reliability.moe"',
        '-DRELIABILITY_MOE_V3="/sdcard/models/reliability-v3.moe"',
        '-DRELIABILITY_SYNTHETIC="/sdcard/models/synthetic48.m8"',
        f'-DRELIABILITY_COMMIT="{commit}"',
        f"-DRELIABILITY_DURATION_S={int(duration_s)}",
        f"-DRELIABILITY_REQUESTS={int(requests)}",
    ]
    cpp_flags = " ".join(props)
    c_flags = ""
    if scenario == "C":
        cpp_flags += " -DRT_TEST_ATTN=1"
        c_flags = "-DRT_TEST_ATTN=1"
    cmd = ["arduino-cli", "compile", "--fqbn", fqbn, "--library", ".",
           "examples/reliability", "--output-dir", str(out),
           "--build-property", f"compiler.cpp.extra_flags={cpp_flags}"]
    if c_flags:
        cmd += ["--build-property", f"compiler.c.extra_flags={c_flags}"]
    run(cmd)
    run(["arduino-cli", "upload", "--fqbn", fqbn, "--port", port,
         "examples/reliability", "--input-dir", str(out)])
    return out


def capture(port, baud, log, timeout, scenario):
    if serial is None:
        raise ReliabilityError("pyserial is required: pip install pyserial")
    log.parent.mkdir(parents=True, exist_ok=True)
    ser = serial.Serial(port, baud, timeout=0.2)
    deadline = time.time() + timeout
    start = time.time()
    data = bytearray()
    sent = False
    try:
        with log.open("wb") as handle:
            while time.time() < deadline:
                chunk = ser.read(4096)
                if chunk:
                    handle.write(chunk)
                    handle.flush()
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    data += chunk
                if not sent and b"RELIABILITY_READY" in data:
                    ser.write(b"go\n")
                    sent = True
                if b"RELIABILITY_END" in data:
                    break
                # A panic, watchdog or reboot ends the capture without the
                # final marker. Stopping here keeps the failure short instead
                # of reading a boot loop until the timeout.
                if sent and (b"Guru Meditation Error" in data or
                             b"Task watchdog got triggered" in data or
                             b"abort() was called" in data or
                             data.count(b"RELIABILITY_START") >= 2):
                    break
    finally:
        ser.close()
    text = data.decode("utf-8", "replace")
    print(f"\ncaptured {len(data)} B in {time.time() - start:.1f} s "
          f"(scenario {scenario})", flush=True)
    return text


def run_board(scenario, run_dir, port, fqbn, build, commit, duration_s,
              skip_install, requests):
    if scenario == "D":
        timeout = duration_s + 900
    else:
        timeout = 1800
    if not skip_install:
        prepare_models(port, fqbn, build)
    build_and_flash(scenario, port, fqbn, build, commit, duration_s,
                    requests)
    log = run_dir / f"capture-{scenario}.log"
    text = capture(port, 115200, log, timeout, scenario)
    record = board_record(scenario, log, text, commit, duration_s, fqbn)
    write_json(run_dir / f"board-{scenario}.json", record)
    return record


def run_host(run_dir):
    host_log = run_dir / "host.txt"
    fault_log = run_dir / "fault-injection.txt"
    run_dir.mkdir(parents=True, exist_ok=True)

    def one(script, log, prefix):
        try:
            proc = subprocess.run([str(ROOT / script)], cwd=ROOT,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True,
                                  timeout=3600)
            text = proc.stdout
            code = proc.returncode
        except subprocess.TimeoutExpired as exc:
            text = (exc.stdout or "") + "\nTIMEOUT\n"
            code = 124
        log.write_text(text)
        status = "PASS" if code == 0 else "FAIL"
        tests = []
        for line in text.splitlines():
            m = re.match(rf"^{prefix} (\S+) (PASS|FAIL)$", line)
            if m:
                tests.append({"name": m.group(1), "status": m.group(2)})
        return {
            "status": status,
            "tests": tests,
            "log": {"path": str(log.relative_to(ROOT)),
                    "sha256": sha256(log)},
            "reason": None if status == "PASS" else f"exit {code}",
        }

    host = one("tests/host/run.sh", host_log, "HOST")
    fault = one("tests/fault-injection/run.sh", fault_log, "FAULT")
    write_json(run_dir / "host.json", host)
    write_json(run_dir / "fault-injection.json", fault)
    return host, fault


def moe_trained():
    checkpoint = ROOT / "models/trained-3.87m.m8"
    sidecar = ROOT / "models/trained-3.87m.moe"
    if checkpoint.exists() and sidecar.exists():
        return {
            "status": "BLOCKED",
            "reason": ("artifacts are present but the trained MoE workload is "
                       "not part of this runner yet; it needs its own exact "
                       "record"),
            "checkpoint": str(checkpoint.relative_to(ROOT)),
            "sidecar": str(sidecar.relative_to(ROOT)),
        }
    return {
        "status": "BLOCKED",
        "reason": ("the trained 3.87M checkpoint and MOE1 sidecar are not in "
                   "the repository"),
    }


def aggregate(run_dir, commit, firmware, duration_s, fqbn):
    groups = {}
    for scenario in ("A", "B", "C", "D", "R"):
        path = run_dir / f"board-{scenario}.json"
        if path.exists():
            rec = load_json(path)
            groups[scenario] = rec
        else:
            groups[scenario] = {
                "status": "SKIPPED",
                "reason": "scenario record was not produced",
                "problems": ["no record"],
            }
    host = load_json(run_dir / "host.json") if (run_dir / "host.json").exists() else {
        "status": "SKIPPED", "reason": "host group was not run", "tests": []}
    fault = (load_json(run_dir / "fault-injection.json")
             if (run_dir / "fault-injection.json").exists() else {
                 "status": "SKIPPED",
                 "reason": "fault-injection group was not run", "tests": []})
    groups["host"] = host
    groups["fault_injection"] = fault

    record = {
        "schema_version": SCHEMA_VERSION,
        "record_type": "reliability",
        "suite": SUITE,
        "run_id": run_dir.name,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "commit": commit,
        "firmware": firmware,
        "board": "esp32s3",
        "fqbn": fqbn,
        "duration_s": duration_s,
        "groups": groups,
        "moe_trained": moe_trained(),
        "artifacts": {
            "model": {"path": str(MODEL.relative_to(ROOT)),
                      "sha256": sha256(MODEL) if MODEL.exists() else None},
            "moe": {"path": str(MOE.relative_to(ROOT)),
                    "sha256": sha256(MOE) if MOE.exists() else None},
            "moe_v3": {"path": str(MOE_V3.relative_to(ROOT)),
                       "sha256": sha256(MOE_V3) if MOE_V3.exists() else None},
            "synthetic": {"path": str(SYNTHETIC.relative_to(ROOT)),
                          "sha256": sha256(SYNTHETIC)
                          if SYNTHETIC.exists() else None},
        },
    }
    record["status"] = overall_status(groups)
    write_json(run_dir / "run.json", record)
    return record


def firmware_version():
    text = (ROOT / "src/rt_version.h").read_text()
    match = re.search(r'RT_VERSION_STRING\s+"([^"]+)"', text)
    return match.group(1) if match else "unknown"


def git_commit():
    try:
        out = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                      text=True).strip()
        return out
    except Exception:
        return "unknown"


# ------------------------------------------------------------------- self test

def _capture(scenario):
    lines = [
        f'RELIABILITY_START scenario={scenario} firmware=0.6.3 commit=test '
        f'board=esp32s3 cpu_mhz=240 reset=poweron '
        f'model=/sdcard/models/default.m8 model_sha=abc '
        f'moe_sha=def moe_v3_sha=ghi',
        f'REL_MEM tag={scenario}_base seq=0 heap=200000 heap_min=190000 '
        'heap_largest=150000 psram=7000000 psram_min=6900000 '
        'psram_largest=6000000 worker_stack=6000 uptime_ms=100',
        f'REL_MEM tag={scenario}_mid seq=50 heap=199000 heap_min=189000 '
        'heap_largest=149000 psram=6995000 psram_min=6895000 '
        'psram_largest=5950000 worker_stack=5950 uptime_ms=1000',
    ]
    if scenario == "A":
        lines.append('REL_REQUEST n=1 prompt=0 max=4 kind=0 outcome=ok '
                     'tokens=4 done=4 id_mismatch=0 elapsed_ms=20')
        lines.append('REL_MEM tag=A seq=100 heap=198000 heap_min=188000 '
                     'heap_largest=148000 psram=6990000 psram_min=6890000 '
                     'psram_largest=5900000 worker_stack=5900 uptime_ms=2000')
        lines.append('REL_SUMMARY scenario=A requests=1000 ok=850 cancelled=100 '
                     'timeout=50 error=0 seq_mismatch=0 done_mismatch=0 '
                     'tokens=10000 reused=500 checks=6 fails=0')
    elif scenario == "B":
        lines.append('REL_SUMMARY scenario=B cycles=100 moe_bind=1 streamed=1 '
                     'failed_loads=4 recovery_marker=1 checks=10 fails=0')
    elif scenario == "C":
        lines.append('REL_CANCEL stage=queued accepted=1 result=cancelled tokens=0')
        lines.append('REL_CANCEL stage=tokenize accepted=1 result=cancelled tokens=0')
        lines.append('REL_CANCEL stage=prefill accepted=1 result=cancelled tokens=0')
        lines.append('REL_CANCEL stage=decode accepted=1 result=cancelled tokens=1')
        lines.append('REL_SUMMARY scenario=C queue_accept=4 queue_reject=1 '
                     'cancel_stages=4 worker_cycles=5 worker_recovered=5 '
                     'checks=10 fails=0')
    elif scenario == "D":
        lines.append('REL_MEM tag=D seq=1000 heap=197000 heap_min=187000 '
                     'heap_largest=147000 psram=6980000 psram_min=6880000 '
                     'psram_largest=5800000 worker_stack=5800 uptime_ms=7000000')
        lines.append('REL_SUMMARY scenario=D requests=10000 ok=9000 '
                     'cancelled=500 timeout=500 error=0 tokens=100000 '
                     'elapsed_ms=7200000 duration_s=7200 checks=3 fails=0')
    elif scenario == "R":
        lines.append('REL_SUMMARY scenario=R marker=1 load=1 generated=4 '
                     'checks=3 fails=0')
    if scenario in ("B", "C", "R"):
        lines.append(f'REL_MEM tag={scenario}_end seq=99 heap=198000 '
                     'heap_min=188000 heap_largest=148000 psram=6990000 '
                     'psram_min=6890000 psram_largest=5900000 '
                     'worker_stack=5900 uptime_ms=2000')
    lines.append('REL_FINAL heap_start=200000 heap_end=197000 heap_min=187000 '
                 'psram_start=7000000 psram_end=6980000 psram_min=6880000 '
                 'worker_stack_min=5800 uptime_ms=8000000')
    lines.append(f'RELIABILITY_END scenario={scenario} status=PASS '
                 f'checks=5 fails=0')
    return "\n".join(lines) + "\n"


def self_test():
    with __import__("tempfile").TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        for scenario in ("A", "B", "C", "D", "R"):
            path = tmp / f"{scenario}.log"
            path.write_text(_capture(scenario))
            rec = board_record(scenario, path, path.read_text(), "test",
                               7200 if scenario == "D" else 0, "test")
            if rec["status"] != "PASS":
                raise ReliabilityError(
                    f"self-test {scenario} did not pass: {rec['problems']}")
        # A reset or watchdog leaves no end marker and must fail.
        broken = tmp / "broken.log"
        broken.write_text(_capture("A").replace(
            "RELIABILITY_END scenario=A status=PASS checks=5 fails=0", ""))
        rec = board_record("A", broken, broken.read_text(), "test", 0, "test")
        if rec["status"] != "FAIL":
            raise ReliabilityError("self-test accepted a capture without an end")
        # A skipped group cannot produce an overall PASS.
        record = {
            "schema_version": SCHEMA_VERSION,
            "record_type": "reliability",
            "suite": SUITE,
            "commit": "test",
            "firmware": "0.6.3",
            "status": "PASS",
            "groups": {
                "A": {"status": "PASS"},
                "B": {"status": "PASS"},
                "C": {"status": "PASS"},
                "D": {"status": "PASS"},
                "R": {"status": "PASS"},
                "host": {"status": "PASS"},
                "fault_injection": {"status": "SKIPPED",
                                    "reason": "not run"},
            },
            "moe_trained": {"status": "BLOCKED", "reason": "missing"},
        }
        problems = validate_record(record)
        if not problems:
            raise ReliabilityError(
                "self-test accepted a skipped fault-injection group as PASS")
        if overall_status(record["groups"]) != "BLOCKED":
            raise ReliabilityError("self-test overall status rule is wrong")
    print("PASS  reliability_suite self-test: parse, statuses, reset refusal")
    return 0


# ---------------------------------------------------------------------- CLI

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("self-test")

    host = sub.add_parser("host", help="run the host and fault-injection groups")
    host.add_argument("--run-id", required=True)
    host.add_argument("--run-dir", type=pathlib.Path)

    board = sub.add_parser("board", help="run one board scenario")
    board.add_argument("--scenario", required=True,
                       choices=("A", "B", "C", "D", "R"))
    board.add_argument("--run-id", required=True)
    board.add_argument("--run-dir", type=pathlib.Path)
    board.add_argument("--port", default=DEFAULT_PORT)
    board.add_argument("--fqbn", default=DEFAULT_FQBN)
    board.add_argument("--build-dir", type=pathlib.Path, default=DEFAULT_BUILD)
    board.add_argument("--duration-hours", type=float, default=2.0)
    board.add_argument("--skip-install", action="store_true")
    board.add_argument("--requests", type=int, default=1000,
                       help="mixed requests in scenario A (default 1000)")

    allcmd = sub.add_parser("all", help="run every group and aggregate")
    allcmd.add_argument("--run-id", required=True)
    allcmd.add_argument("--run-dir", type=pathlib.Path)
    allcmd.add_argument("--port", default=DEFAULT_PORT)
    allcmd.add_argument("--fqbn", default=DEFAULT_FQBN)
    allcmd.add_argument("--build-dir", type=pathlib.Path, default=DEFAULT_BUILD)
    allcmd.add_argument("--duration-hours", type=float, default=2.0)
    allcmd.add_argument("--skip-install", action="store_true")
    allcmd.add_argument("--skip-host", action="store_true")
    allcmd.add_argument("--requests", type=int, default=1000,
                        help="mixed requests in scenario A (default 1000)")

    rec = sub.add_parser("record", help="aggregate an existing run directory")
    rec.add_argument("--run-dir", required=True)
    rec.add_argument("--duration-hours", type=float, default=2.0)

    val = sub.add_parser("validate", help="validate an aggregate record")
    val.add_argument("--record", required=True)

    args = parser.parse_args(argv)
    try:
        if args.command == "self-test":
            return self_test()
        if args.command == "host":
            run_dir = args.run_dir or ROOT / "logs/reliability" / args.run_id
            run_host(run_dir)
            return 0
        if args.command == "board":
            run_dir = args.run_dir or ROOT / "logs/reliability" / args.run_id
            run_dir.mkdir(parents=True, exist_ok=True)
            duration_s = int(round(args.duration_hours * 3600))
            commit = git_commit()
            rec = run_board(args.scenario, run_dir, args.port, args.fqbn,
                            args.build_dir, commit, duration_s,
                            args.skip_install, args.requests)
            print(f"{args.scenario}: {rec['status']}")
            return 0 if rec["status"] == "PASS" else 1
        if args.command == "all":
            run_dir = args.run_dir or ROOT / "logs/reliability" / args.run_id
            run_dir.mkdir(parents=True, exist_ok=True)
            duration_s = int(round(args.duration_hours * 3600))
            commit = git_commit()
            if not args.skip_host:
                run_host(run_dir)
            if not args.skip_install:
                prepare_models(args.port, args.fqbn, args.build_dir)
            for scenario in ("A", "B", "C", "R"):
                run_board(scenario, run_dir, args.port, args.fqbn,
                          args.build_dir, commit, duration_s, True,
                          args.requests)
            run_board("D", run_dir, args.port, args.fqbn, args.build_dir,
                      commit, duration_s, True, args.requests)
            rec = aggregate(run_dir, commit, firmware_version(), duration_s,
                            args.fqbn)
            problems = validate_record(rec)
            for problem in problems:
                print(f"FAIL  {problem}")
            print(f"overall: {rec['status']}")
            return 0 if rec["status"] == "PASS" and not problems else 1
        if args.command == "record":
            run_dir = pathlib.Path(args.run_dir)
            rec = aggregate(run_dir, git_commit(), firmware_version(),
                            int(round(args.duration_hours * 3600)),
                            DEFAULT_FQBN)
            problems = validate_record(rec)
            for problem in problems:
                print(f"FAIL  {problem}")
            print(f"overall: {rec['status']}")
            return 0 if rec["status"] == "PASS" and not problems else 1
        if args.command == "validate":
            rec = load_json(args.record)
            problems = validate_record(rec)
            for problem in problems:
                print(f"FAIL  {problem}")
            if problems:
                return 1
            print("PASS  reliability record is consistent")
            return 0
    except ReliabilityError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
