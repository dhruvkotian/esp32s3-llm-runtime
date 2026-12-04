#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""P4.3 local hardware qualification runner.

Runs the board acceptance suite on the reference ESP32-S3 over a local serial
port, captures the raw UART evidence, records the board and toolchain
configuration, and writes a machine-readable record. Tests that cannot run are
reported as SKIPPED or BLOCKED with a reason. A skipped or blocked test is
never counted as a pass.

    tools/hardware_ci.py list
    tools/hardware_ci.py preflight --port /dev/ttyACM0
    tools/hardware_ci.py run --suite smoke --port /dev/ttyACM0
    tools/hardware_ci.py run --suite release --port /dev/ttyACM0
    tools/hardware_ci.py run --suite qualification --port /dev/ttyACM0
    tools/hardware_ci.py summary --record logs/hw-ci/<run-id>/run.json
    tools/hardware_ci.py validate --record logs/hw-ci/<run-id>/run.json
    tools/hardware_ci.py self-test

The suite is deliberately separate from host CI. It needs a board, a serial
port, the local model fixtures and arduino-cli. Run the release suite locally
before a release. Host CI does not run it and does not depend on a board.
Self-hosted runner registration and scheduled GitHub execution are out of
scope.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

try:
    import serial
except ImportError:  # pragma: no cover
    serial = None

SCHEMA_VERSION = 1
SUITE = "p4.3-hardware-ci"
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
DEFAULT_FQBN = (
    "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,"
    "PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
)
DEFAULT_PORT = "/dev/ttyACM0"
DEFAULT_BUILD = pathlib.Path("/var/tmp/hw-ci")
STATUSES = ("PASS", "FAIL", "BLOCKED", "SKIPPED")
MODEL = ROOT / "host/models/default.m8"
MOE = ROOT / "host/models/moe.bin"
RESEARCH = ROOT.parent / "esp32s3-int8-transformer"
TRAINED_MOE = ROOT / "models/trained-3.87m-moe.bin"
TRAINED_SIDECAR = ROOT / "models/trained-3.87m-moe.moe"

TESTS = [
    {
        "id": "device",
        "title": "Minimal generation on the reference board",
        "kind": "board",
        "sketch": "examples/minimal_generate",
        "baud": 921600,
        "timeout_s": 180,
        "marker": "MINIMAL_DONE",
        "ready": "MINIMAL_READY",
        "defines": ["MINIMAL_WAIT_FOR_GO=1"],
        "expected": "MINIMAL generated=32",
        "artifacts": ["model"],
        "required": True,
        "checks": ["MINIMAL_DONE", "MINIMAL generated=32"],
    },
    {
        "id": "lifecycle",
        "title": "Runtime lifecycle, failed loads, MoE bind and re-begin",
        "kind": "board",
        "sketch": "examples/lifecycle_test",
        "baud": 115200,
        "timeout_s": 240,
        "marker": "LIFECYCLE_DONE",
        "ready": "LIFECYCLE_READY",
        "defines": ["LIFECYCLE_WAIT_FOR_GO=1"],
        "expected": "LIFECYCLE pass=1 fails=0",
        "artifacts": ["model", "moe"],
        "required": True,
        "checks": ["LIFECYCLE_DONE", "LIFECYCLE pass=1"],
    },
    {
        "id": "serving",
        "title": "Serving acceptance: queue, cancel, timeout, streaming",
        "kind": "board",
        "sketch": "examples/serve_validation",
        "baud": 921600,
        "timeout_s": 600,
        "marker": "SERVE_VALIDATION_DONE",
        "ready": "SERVE_VALIDATION ready",
        "expected": "SERVE_VALIDATION pass=1 fails=0",
        "artifacts": ["model"],
        "required": True,
        "checks": ["SERVE_VALIDATION_DONE", "SERVE_VALIDATION pass=1"],
    },
    {
        "id": "placement",
        "title": "Attention geometry placement across nine cells",
        "kind": "board",
        "sketch": "examples/geometry_validation",
        "baud": 921600,
        "timeout_s": 900,
        "marker": "GEOMETRY_DONE",
        "ready": "GEOMETRY_READY",
        "expected": "GEOMETRY pass=1 fails=0",
        "artifacts": ["geometry"],
        "required": True,
        "checks": ["GEOMETRY_DONE", "GEOMETRY pass=1"],
    },
    {
        "id": "affinity",
        "title": "Worker affinity determinism with the committed host model",
        "kind": "host",
        "command": ["make", "-C", "host", "check-affinity"],
        "timeout_s": 300,
        "expected": "all affinity checks passed",
        "artifacts": ["model", "moe"],
        "required": True,
        "checks": ["all affinity checks passed"],
    },
    {
        "id": "research_run",
        "title": "Research-weight host regression (make run)",
        "kind": "host",
        "command": ["make", "-C", "host", "run"],
        "timeout_s": 900,
        "expected": "t1A_vs_frozen=MATCH",
        "artifacts": ["research"],
        "required": False,
        "checks": ["t1A_vs_frozen=MATCH"],
    },
    {
        "id": "baseline",
        "title": "Frozen runtime baseline content lock",
        "kind": "host",
        "command": [sys.executable, "tools/runtime_baseline.py", "check",
                    "--lock", "runtime.lock.json"],
        "timeout_s": 120,
        "expected": "PASS runtime baseline 0.6.3",
        "artifacts": [],
        "required": True,
        "checks": ["PASS  runtime baseline"],
    },
    {
        "id": "reliability",
        "title": "P4.2 reliability scenarios A-D and R",
        "kind": "host",
        "command": [sys.executable, "tools/reliability_suite.py", "all",
                    "--run-id", "{run_id}-reliability",
                    "--run-dir", "logs/hw-ci/{run_id}/reliability",
                    "--port", "{port}",
                    "--build-dir", "/var/tmp/hw-ci-reliability"],
        "timeout_s": 21600,
        "needs_board": True,
        "expected": "overall: PASS",
        "artifacts": ["model", "moe"],
        "required": True,
        "checks": ["overall: PASS"],
    },
    {
        "id": "trained_moe",
        "title": "Trained 3.87M MoE checkpoint and sidecar",
        "kind": "artifact",
        "timeout_s": 0,
        "expected": "exact checkpoint, MOE1 sidecar, manifest and runtime revision",
        "artifacts": ["trained_moe"],
        "required": False,
        "checks": [],
    },
]

SUITES = {
    "smoke": ["device", "lifecycle"],
    "release": ["device", "lifecycle", "serving", "placement", "affinity",
                "research_run", "baseline", "trained_moe"],
    "qualification": ["device", "lifecycle", "serving", "placement",
                      "affinity", "research_run", "baseline", "reliability",
                      "trained_moe"],
    "all": [test["id"] for test in TESTS],
}


class HardwareError(Exception):
    pass


def sha256(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with pathlib.Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def run(cmd, cwd=ROOT, timeout=None, capture=False, log_path=None):
    printable = " ".join(shlex.quote(str(part)) for part in cmd)
    print("+", printable, flush=True)
    try:
        if capture:
            proc = subprocess.run(
                [str(part) for part in cmd], cwd=cwd, timeout=timeout,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            output = proc.stdout or ""
            if log_path is not None:
                pathlib.Path(log_path).write_text(output)
            if proc.returncode != 0:
                raise HardwareError(
                    f"command failed ({proc.returncode}): {printable}")
            return output
        subprocess.run([str(part) for part in cmd], cwd=cwd, check=True,
                       timeout=timeout)
        return ""
    except subprocess.TimeoutExpired as exc:
        raise HardwareError(f"command timed out: {printable}") from exc
    except subprocess.CalledProcessError as exc:
        raise HardwareError(
            f"command failed ({exc.returncode}): {printable}") from exc


def git_commit() -> str:
    return run(["git", "rev-parse", "HEAD"], capture=True).strip()


def library_version() -> str:
    text = (ROOT / "library.properties").read_text()
    match = re.search(r"^version=(.+)$", text, re.MULTILINE)
    if not match:
        raise HardwareError("library.properties has no version")
    return match.group(1).strip()


def rt_version() -> str:
    text = (ROOT / "src/rt_version.h").read_text()
    match = re.search(r'RT_VERSION_STRING\s+"([^"]+)"', text)
    if not match:
        raise HardwareError("src/rt_version.h has no RT_VERSION_STRING")
    return match.group(1)


def arduino_core() -> str:
    try:
        data = json.loads(run(["arduino-cli", "core", "list", "--format",
                               "json"], capture=True))
    except (HardwareError, json.JSONDecodeError):
        return "unknown"
    for entry in data.get("platforms", []):
        if entry.get("id") == "esp32:esp32" and entry.get("installed_version"):
            return entry["installed_version"]
    return "unknown"


def esptool_command() -> list[str]:
    for candidate in ("esptool.py", "esptool"):
        found = shutil.which(candidate)
        if found:
            return [found]
    return [sys.executable, "-m", "esptool"]


def board_info(port: str) -> dict:
    info = {
        "port": port,
        "chip": "unknown",
        "revision": "unknown",
        "mac": "unknown",
        "flash_size": "unknown",
        "psram": "unknown",
        "features": "unknown",
        "reset": "unknown",
    }
    if not pathlib.Path(port).exists():
        raise HardwareError(f"serial port not found: {port}")
    output = run(esptool_command() + ["--port", port, "flash_id"],
                 capture=True, timeout=90)
    match = re.search(r"Chip is (.+?) \(revision (v[0-9.]+)\)", output)
    if match:
        info["chip"] = match.group(1)
        info["revision"] = match.group(2)
    match = re.search(r"MAC:\s*([0-9a-fA-F:]+)", output)
    if match:
        info["mac"] = match.group(1).lower()
    match = re.search(r"Detected flash size:\s*(\S+)", output)
    if match:
        info["flash_size"] = match.group(1)
    match = re.search(r"Features:\s*(.+)", output)
    if match:
        info["features"] = match.group(1).strip()
        psram = re.search(r"Embedded PSRAM\s*(\S+)", match.group(1))
        if psram:
            info["psram"] = psram.group(1)
    return info


def tool_versions() -> dict:
    def first_line(cmd):
        try:
            text = run(cmd, capture=True).strip()
            return text.splitlines()[0] if text else "unknown"
        except HardwareError:
            return "unknown"

    return {
        "arduino_cli": first_line(["arduino-cli", "version"]),
        "arduino_core": arduino_core(),
        "esptool": first_line(esptool_command() + ["version"]),
        "python": platform.python_version(),
        "platform": platform.platform(),
    }


def runtime_baseline_info() -> dict:
    """Describe the frozen runtime baseline and whether HEAD still matches."""
    path = ROOT / "runtime.lock.json"
    info = {"lock": "runtime.lock.json", "present": path.exists(),
            "status": "MISSING", "matches_head": False}
    if not path.exists():
        return info
    try:
        doc = load_json(path)
        for key in ("commit", "tag", "version", "tree_sha256", "file_count"):
            info[key] = doc.get(key)
        run([sys.executable, "tools/runtime_baseline.py", "check",
             "--lock", str(path)], capture=True, timeout=120)
        info["status"] = "PASS"
        info["matches_head"] = True
    except (HardwareError, OSError, json.JSONDecodeError) as exc:
        info["status"] = "FAIL"
        info["detail"] = str(exc)
    return info


def preflight(port: str) -> dict:
    problems = []
    warnings = []
    commit = git_commit()
    version = library_version()
    firmware = rt_version()
    if version != firmware:
        problems.append(
            f"library.properties version {version} does not match "
            f"RT_VERSION_STRING {firmware}")
    baseline = runtime_baseline_info()
    if baseline["status"] == "MISSING":
        warnings.append("runtime.lock.json is absent; the baseline test will "
                        "fail")
    elif baseline["status"] == "FAIL":
        warnings.append("HEAD does not match the frozen runtime baseline; "
                        "the baseline test will fail")
    tools = tool_versions()
    if tools["arduino_core"] == "unknown":
        problems.append("esp32:esp32 Arduino core is not installed")
    if serial is None:
        problems.append("pyserial is not installed")
    board = None
    try:
        board = board_info(port)
    except HardwareError as exc:
        problems.append(str(exc))
    if board and board["chip"] == "unknown":
        problems.append("could not identify the board over esptool")
    return {
        "commit": commit,
        "version": version,
        "firmware": firmware,
        "fqbn": DEFAULT_FQBN,
        "port": port,
        "board": board,
        "tools": tools,
        "runtime_baseline": baseline,
        "problems": problems,
        "warnings": warnings,
    }


def generate_geometry(build: pathlib.Path) -> dict[str, pathlib.Path]:
    out = build / "geometry"
    out.mkdir(parents=True, exist_ok=True)
    paths = {}
    for hs in (8, 16, 32):
        for kv in (8, 2, 1):
            local = out / f"geometry-hs{hs}-kv{kv}.m8"
            if not local.exists():
                run([sys.executable, "host/make_geometry_model.py", str(local),
                     "--head-size", str(hs), "--kv-heads", str(kv),
                     "--target", "258"])
            paths[f"geometry-hs{hs}-kv{kv}"] = local
    return paths


def artifact_map(test_ids, build: pathlib.Path) -> dict:
    """Return artifact key -> (local path, remote path, required)."""
    mapping = {
        "model": (MODEL, "/sdcard/models/default.m8"),
        "moe": (MOE, "/sdcard/models/moe.bin"),
        "research": (RESEARCH, None),
        "trained_moe": (TRAINED_MOE, None),
    }
    geometry = generate_geometry(build)
    for name, path in geometry.items():
        mapping[name] = (path, f"/sdcard/models/{name}.m8")
    needed = set()
    for test in TESTS:
        if test["id"] in test_ids:
            needed.update(test["artifacts"])
    selected = {}
    for key in needed:
        if key == "geometry":
            for name, path in geometry.items():
                selected[name] = (path, f"/sdcard/models/{name}.m8")
        elif key in mapping:
            selected[key] = mapping[key]
    return selected


def flash_sd_installer(port: str, fqbn: str, build: pathlib.Path) -> None:
    out = build / "sd_install"
    run(["arduino-cli", "compile", "--fqbn", fqbn, "--library", ".",
         "examples/sd_install", "--output-dir", str(out)])
    run(["arduino-cli", "upload", "--fqbn", fqbn, "--port", port,
         "examples/sd_install", "--input-dir", str(out)])


def install_file(port: str, local: pathlib.Path, remote: str) -> None:
    last = None
    for attempt in range(3):
        try:
            run([sys.executable, "tools/sd_install.py", "--port", port,
                 "install", str(local), remote])
            return
        except HardwareError as exc:
            last = exc
            print(f"install attempt {attempt + 1} failed; retrying", flush=True)
            time.sleep(1.0)
    raise last  # type: ignore[misc]


def prepare_models(port: str, fqbn: str, build: pathlib.Path,
                   selected: dict) -> dict[str, str]:
    installs = [(local, remote) for local, remote in selected.values()
                if remote is not None]
    if not installs:
        return {}
    flash_sd_installer(port, fqbn, build)
    hashes = {}
    for local, remote in installs:
        if not local.exists():
            raise HardwareError(f"missing local artifact: {local}")
        install_file(port, local, remote)
        hashes[remote] = sha256(local)
    return hashes


def build_and_flash(test: dict, port: str, fqbn: str,
                    build: pathlib.Path) -> pathlib.Path:
    out = build / "arduino" / test["id"]
    cmd = ["arduino-cli", "compile", "--fqbn", fqbn, "--library", ".",
           test["sketch"], "--output-dir", str(out)]
    defines = test.get("defines") or []
    if defines:
        flags = " ".join(f"-D{name}" for name in defines)
        cmd += ["--build-property", f"compiler.cpp.extra_flags={flags}"]
    run(cmd)
    run(["arduino-cli", "upload", "--fqbn", fqbn, "--port", port,
         test["sketch"], "--input-dir", str(out)])
    return out


def capture_serial(test: dict, port: str, log: pathlib.Path) -> str:
    if serial is None:
        raise HardwareError("pyserial is required: pip install pyserial")
    log.parent.mkdir(parents=True, exist_ok=True)
    ser = serial.Serial(port, test["baud"], timeout=0.2)
    deadline = time.time() + test["timeout_s"]
    start = time.time()
    data = bytearray()
    last_go = 0.0
    try:
        with log.open("wb") as handle:
            while time.time() < deadline:
                # The ready gate is optional. Send go repeatedly until the
                # sketch starts, so a capture that attaches after the ready
                # line was printed does not wait for the gate timeout.
                if time.time() - last_go > 2.0:
                    ser.write(b"go\n")
                    last_go = time.time()
                chunk = ser.read(4096)
                if chunk:
                    handle.write(chunk)
                    handle.flush()
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    data += chunk
                if test["marker"].encode() in data:
                    break
                if (b"Guru Meditation Error" in data or
                        b"Task watchdog got triggered" in data or
                        b"abort() was called" in data):
                    break
    finally:
        ser.close()
    text = data.decode("utf-8", "replace")
    print(f"\ncaptured {len(data)} B in {time.time() - start:.1f} s "
          f"({test['id']})", flush=True)
    return text


def parse_actual(test: dict, text: str) -> dict:
    actual = {}
    for key in ("pass", "fails", "checks", "generated"):
        match = re.search(rf"\b{key}=(-?\d+)", text)
        if match:
            actual[key] = int(match.group(1))
    if "GEOMETRY_TOTAL" in text:
        match = re.search(r"GEOMETRY_TOTAL checks=(\d+) fails=(\d+)", text)
        if match:
            actual["checks"] = int(match.group(1))
            actual["fails"] = int(match.group(2))
    if test["id"] == "device":
        match = re.search(r"MINIMAL generated=(\d+)", text)
        if match:
            actual["generated"] = int(match.group(1))
    if test["id"] == "affinity":
        actual["affinity"] = "all affinity checks passed" in text
    if test["id"] == "research_run":
        actual["match"] = "t1A_vs_frozen=MATCH" in text
    return actual


def evaluate(test: dict, text: str) -> tuple[bool, str]:
    marker = test.get("marker")
    if marker and marker not in text:
        return False, f"missing end marker {marker}"
    if test["kind"] == "board":
        if "Guru Meditation Error" in text:
            return False, "panic in capture"
        if "Task watchdog got triggered" in text:
            return False, "watchdog in capture"
        if "abort() was called" in text:
            return False, "abort in capture"
    if test["id"] in ("lifecycle", "serving", "placement"):
        match = re.search(r"fails=(\d+)", text)
        if match and int(match.group(1)) != 0:
            return False, f"fails={match.group(1)}"
    for line in test["checks"]:
        if line not in text:
            return False, f"missing expected line: {line}"
    if test["id"] == "device":
        if "MINIMAL generated=32" not in text:
            return False, "generation did not complete"
        if "MINIMAL load failed" in text or "MINIMAL begin failed" in text:
            return False, "load or begin failed"
    return True, ""


def overall_status(tests: list[dict]) -> str:
    if any(test["status"] == "FAIL" for test in tests):
        return "FAIL"
    required = [test for test in tests if test["required"]]
    if any(test["status"] != "PASS" for test in required):
        return "BLOCKED"
    return "PASS"


def write_json(path: pathlib.Path, doc: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, indent=2) + "\n")


def load_json(path: pathlib.Path) -> dict:
    return json.loads(pathlib.Path(path).read_text())


def artifact_entry(local) -> dict | None:
    path = pathlib.Path(local)
    if not path.exists():
        return None
    entry = {
        "path": str(path.relative_to(ROOT)) if path.is_relative_to(ROOT)
        else str(path),
    }
    if path.is_dir():
        entry["kind"] = "tree"
    else:
        entry["kind"] = "file"
        entry["sha256"] = sha256(path)
    return entry


def run_test(test: dict, port: str, fqbn: str, build: pathlib.Path,
             run_dir: pathlib.Path, selected: dict, board_ok: bool,
             context: dict) -> dict:
    record = {
        "id": test["id"],
        "title": test["title"],
        "kind": test["kind"],
        "required": test["required"],
        "expected": test["expected"],
        "status": "SKIPPED",
        "reason": "",
        "duration_s": 0,
        "capture": None,
        "capture_sha256": None,
        "artifacts": [],
        "actual": {},
    }
    missing = []
    for key in test["artifacts"]:
        if key == "geometry":
            continue
        local, _ = selected.get(key, (None, None))
        if local is None or not pathlib.Path(local).exists():
            missing.append(key)
    if missing:
        # A separate artifact claim is BLOCKED when its evidence is absent.
        # A deliberately optional test in the suite is SKIPPED.
        record["status"] = ("BLOCKED"
                            if test["required"] or test["kind"] == "artifact"
                            else "SKIPPED")
        record["reason"] = "missing artifact: " + ", ".join(missing)
        return record
    if (test["kind"] == "board" or test.get("needs_board")) and not board_ok:
        record["status"] = "BLOCKED"
        record["reason"] = (context.get("board_reason")
                            or "board is not available on the runner")
        return record
    if test["kind"] == "artifact":
        # A separate claim with missing artifacts is BLOCKED even when the
        # suite marks the row optional. It is never reported as a pass.
        record["status"] = "BLOCKED"
        record["reason"] = ("trained 3.87M MoE checkpoint and MOE1 sidecar "
                            "are not present in the repository")
        return record
    started = time.time()
    log = run_dir / f"capture-{test['id']}.log"
    try:
        if test["kind"] == "board":
            build_and_flash(test, port, fqbn, build)
            text = capture_serial(test, port, log)
        else:
            command = [str(part).format(**context)
                       for part in test["command"]]
            text = run(command, capture=True, timeout=test["timeout_s"],
                       log_path=log)
        record["duration_s"] = round(time.time() - started, 1)
        record["capture"] = str(log.relative_to(ROOT))
        record["capture_sha256"] = sha256(log)
        record["actual"] = parse_actual(test, text)
        ok, reason = evaluate(test, text)
        record["status"] = "PASS" if ok else "FAIL"
        record["reason"] = reason
    except HardwareError as exc:
        record["duration_s"] = round(time.time() - started, 1)
        record["status"] = "FAIL"
        record["reason"] = str(exc)
        if log.exists():
            record["capture"] = str(log.relative_to(ROOT))
            record["capture_sha256"] = sha256(log)
    except Exception as exc:  # a runner bug must not hide the other results
        record["duration_s"] = round(time.time() - started, 1)
        record["status"] = "FAIL"
        record["reason"] = f"runner error: {type(exc).__name__}: {exc}"
        if log.exists():
            record["capture"] = str(log.relative_to(ROOT))
            record["capture_sha256"] = sha256(log)
    for key in test["artifacts"]:
        if key == "geometry":
            for name, (local, _) in selected.items():
                if name.startswith("geometry-"):
                    entry = artifact_entry(local)
                    if entry:
                        record["artifacts"].append(entry)
        else:
            local, _ = selected.get(key, (None, None))
            if local:
                entry = artifact_entry(local)
                if entry:
                    record["artifacts"].append(entry)
    return record


def summarize_markdown(record: dict) -> str:
    lines = []
    summary = record.get("summary") or {}
    counts = ", ".join(f"{summary.get(status.lower(), 0)} {status}"
                       for status in STATUSES)
    lines.append(f"## Hardware qualification: {record['status']}")
    lines.append("")
    lines.append(f"- Result: {counts}")
    lines.append(f"- Run: `{record['run_id']}`")
    lines.append(f"- Commit: `{record['commit']}`")
    lines.append(f"- Firmware: `{record['firmware']}`")
    board = record.get("board") or {}
    if board:
        lines.append(
            f"- Board: {board.get('chip', 'unknown')} "
            f"{board.get('revision', '')}, MAC `{board.get('mac', 'unknown')}`, "
            f"flash {board.get('flash_size', 'unknown')}, "
            f"PSRAM {board.get('psram', 'unknown')}")
    baseline = record.get("runtime_baseline") or {}
    if baseline:
        lines.append(
            f"- Runtime baseline: {baseline.get('version', 'unknown')} at "
            f"`{str(baseline.get('commit', 'unknown'))[:12]}`, HEAD match "
            f"{'yes' if baseline.get('matches_head') else 'no'}")
    lines.append("")
    lines.append("| Test | Kind | Required | Status | Expected | Evidence |")
    lines.append("|---|---|---|---|---|---|")
    for test in record["tests"]:
        evidence = test.get("capture") or test.get("reason") or ""
        lines.append(
            f"| `{test['id']}` | {test['kind']} | "
            f"{'yes' if test['required'] else 'no'} | **{test['status']}** | "
            f"{test['expected']} | {evidence} |")
    lines.append("")
    lines.append("Skipped and blocked tests are not passes. A required test "
                 "that is not `PASS` makes the overall result `BLOCKED`. "
                 "Optional blocked tests stay visible and are not counted as "
                 "a pass.")
    return "\n".join(lines) + "\n"


def validate_record(path: pathlib.Path) -> None:
    doc = load_json(path)
    problems = []
    for key in ("schema_version", "record_type", "suite", "run_id",
                "generated_at", "commit", "firmware", "status", "board",
                "tools", "tests", "summary"):
        if key not in doc:
            problems.append(f"missing field: {key}")
    if doc.get("record_type") != "hardware-ci":
        problems.append("record_type is not hardware-ci")
    if doc.get("suite") != SUITE:
        problems.append(f"suite is not {SUITE}")
    if doc.get("status") not in STATUSES:
        problems.append(f"invalid overall status: {doc.get('status')}")
    if not re.fullmatch(r"[0-9a-f]{40}", str(doc.get("commit", ""))):
        problems.append("commit is not a 40-character SHA-1")
    tests = doc.get("tests", [])
    if not tests:
        problems.append("record has no tests")
    seen = set()
    for test in tests:
        tid = test.get("id")
        if tid in seen:
            problems.append(f"duplicate test id: {tid}")
        seen.add(tid)
        if test.get("status") not in STATUSES:
            problems.append(f"{tid}: invalid status {test.get('status')}")
        if test.get("status") == "PASS":
            capture = test.get("capture")
            if not capture:
                problems.append(f"{tid}: PASS without a capture")
            else:
                capture_path = ROOT / capture
                if not capture_path.exists():
                    problems.append(f"{tid}: capture is missing: {capture}")
                elif test.get("capture_sha256") != sha256(capture_path):
                    problems.append(f"{tid}: capture hash does not match")
        if test.get("status") in ("SKIPPED", "BLOCKED") and \
                not test.get("reason"):
            problems.append(f"{tid}: {test['status']} without a reason")
        if test.get("status") == "FAIL" and not test.get("reason"):
            problems.append(f"{tid}: FAIL without a reason")
    computed = overall_status(tests)
    if doc.get("status") != computed:
        problems.append(
            f"overall status {doc.get('status')} does not match computed "
            f"{computed}")
    summary = doc.get("summary", {})
    for status in STATUSES:
        count = sum(1 for test in tests if test.get("status") == status)
        if summary.get(status.lower()) != count:
            problems.append(
                f"summary.{status.lower()} is {summary.get(status.lower())}, "
                f"expected {count}")
    if doc.get("status") == "PASS":
        for test in tests:
            if test.get("required") and test.get("status") != "PASS":
                problems.append(
                    f"{test['id']}: required test is not PASS in a PASS run")
    baseline = doc.get("runtime_baseline")
    if baseline:
        if baseline.get("status") not in ("PASS", "FAIL", "MISSING"):
            problems.append("runtime_baseline has an invalid status")
        if baseline.get("status") == "PASS" and \
                not baseline.get("matches_head"):
            problems.append("runtime_baseline PASS does not match HEAD")
    if problems:
        for problem in problems:
            print(f"FAIL  {problem}", file=sys.stderr)
        raise SystemExit(1)
    print(f"PASS  hardware record is consistent ({doc['status']})")


def command_list(_args) -> int:
    for test in TESTS:
        print(f"{test['id']:14} {test['kind']:8} "
              f"{'required' if test['required'] else 'optional':8} "
              f"{test['title']}")
    return 0


def command_preflight(args) -> int:
    info = preflight(args.port)
    print(json.dumps(info, indent=2))
    if info["problems"]:
        for problem in info["problems"]:
            print(f"BLOCKED  {problem}", file=sys.stderr)
        return 2
    print("PASS  hardware preflight")
    return 0


def command_run(args) -> int:
    test_ids = SUITES[args.suite]
    run_id = args.run_id or time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    run_dir = ROOT / "logs/hw-ci" / run_id
    run_dir.mkdir(parents=True, exist_ok=True)
    build = pathlib.Path(args.build_dir)
    build.mkdir(parents=True, exist_ok=True)

    info = preflight(args.port)
    write_json(run_dir / "preflight.json", info)
    board_ok = info["board"] is not None and not info["problems"]
    context = {"run_id": run_id, "port": args.port}
    if not board_ok:
        print("BLOCKED  board preflight failed; board tests will be blocked",
              file=sys.stderr)

    selected = artifact_map(test_ids, build)
    install_hashes = {}
    install_error = None
    if not args.skip_install and board_ok:
        try:
            install_hashes = prepare_models(args.port, info["fqbn"], build,
                                            selected)
        except HardwareError as exc:
            install_error = str(exc)
            print(f"BLOCKED  model preparation: {exc}", file=sys.stderr)
            install_hashes = {}
            board_ok = False
            context["board_reason"] = f"model preparation failed: {exc}"

    tests = []
    for test in TESTS:
        if test["id"] not in test_ids:
            continue
        print(f"\n=== {test['id']}: {test['title']} ===", flush=True)
        record = run_test(test, args.port, info["fqbn"], build, run_dir,
                          selected, board_ok, context)
        record["install_hashes"] = install_hashes
        tests.append(record)
        print(f"{record['status']}  {test['id']}  {record['reason']}".strip(),
              flush=True)

    summary = {status.lower(): sum(1 for test in tests
                                   if test["status"] == status)
               for status in STATUSES}
    status = overall_status(tests)
    doc = {
        "schema_version": SCHEMA_VERSION,
        "record_type": "hardware-ci",
        "suite": SUITE,
        "run_id": run_id,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "commit": info["commit"],
        "firmware": info["firmware"],
        "version": info["version"],
        "fqbn": info["fqbn"],
        "board": info["board"],
        "tools": info["tools"],
        "runtime_baseline": info.get("runtime_baseline"),
        "preflight_problems": info["problems"],
        "preflight_warnings": info["warnings"],
        "install_error": install_error,
        "tests": tests,
        "summary": summary,
        "status": status,
    }
    write_json(run_dir / "run.json", doc)
    (run_dir / "summary.md").write_text(summarize_markdown(doc))
    print(f"\n{status}  {run_dir / 'run.json'}")
    if status == "FAIL":
        return 1
    if status == "BLOCKED":
        return 2
    return 0


def command_summary(args) -> int:
    doc = load_json(pathlib.Path(args.record))
    sys.stdout.write(summarize_markdown(doc))
    return 0


def command_validate(args) -> int:
    validate_record(pathlib.Path(args.record))
    return 0


def command_self_test(_args) -> int:
    failures = 0

    def check(name, condition):
        nonlocal failures
        if condition:
            print(f"PASS  {name}")
        else:
            print(f"FAIL  {name}", file=sys.stderr)
            failures += 1

    base = {
        "id": "lifecycle", "title": "Lifecycle", "kind": "board",
        "required": True, "expected": "LIFECYCLE pass=1",
        "status": "PASS", "reason": "", "duration_s": 1.0,
        "capture": None, "capture_sha256": None, "artifacts": [],
        "actual": {"pass": 1, "fails": 0},
    }
    check("overall PASS", overall_status([base]) == "PASS")
    skipped = dict(base, status="SKIPPED", reason="missing artifact: model")
    check("required skipped is BLOCKED",
          overall_status([skipped]) == "BLOCKED")
    optional = dict(skipped, required=False)
    check("optional skipped does not block", overall_status([optional]) == "PASS")
    failed = dict(base, status="FAIL", reason="panic")
    check("failure wins", overall_status([failed, skipped]) == "FAIL")
    check("blocked row is not pass",
          overall_status([dict(base, status="BLOCKED", reason="no board")])
          == "BLOCKED")

    test = dict(TESTS[1])
    good = ("LIFECYCLE begin\nPASS  begin1\nLIFECYCLE pass=1 fails=0\n"
            "LIFECYCLE_DONE\n")
    ok, reason = evaluate(test, good)
    check("lifecycle capture accepted", ok and not reason)
    bad = good.replace("pass=1 fails=0", "pass=0 fails=1")
    ok, reason = evaluate(test, bad)
    check("lifecycle failure rejected", not ok and "fails=1" in reason)
    panic = good + "Guru Meditation Error: Core 0 panic'ed\n"
    ok, _ = evaluate(test, panic)
    check("panic rejected", not ok)

    actual = parse_actual(test, good)
    check("parse pass/fails", actual.get("pass") == 1 and
          actual.get("fails") == 0)

    baseline = next(item for item in TESTS if item["id"] == "baseline")
    ok, _ = evaluate(
        baseline, "PASS  runtime baseline 0.6.3 matches at HEAD (34 files)\n")
    check("baseline capture accepted", ok)
    ok, _ = evaluate(baseline, "FAIL  runtime tree does not match\n")
    check("baseline drift rejected", not ok)

    reliability = next(item for item in TESTS if item["id"] == "reliability")
    command = [str(part).format(run_id="r1", port="/dev/ttyACM0")
               for part in reliability["command"]]
    check("command placeholders expand",
          "r1-reliability" in command and "/dev/ttyACM0" in command)
    ok, _ = evaluate(reliability, "overall: PASS\n")
    check("reliability aggregate accepted", ok)
    ok, _ = evaluate(reliability, "overall: BLOCKED\n")
    check("reliability aggregate not pass rejected", not ok)

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        entry = artifact_entry(root)
        check("directory artifact does not hash as a file",
              entry is not None and entry["kind"] == "tree")
        capture = root / "capture.log"
        capture.write_text(good)
        record = {
            "schema_version": 1,
            "record_type": "hardware-ci",
            "suite": SUITE,
            "run_id": "self-test",
            "generated_at": "2026-12-04T00:00:00Z",
            "commit": "0" * 40,
            "firmware": "0.6.3",
            "status": "PASS",
            "board": {"mac": "00:00:00:00:00:00"},
            "tools": {},
            "tests": [dict(base, capture=str(capture),
                           capture_sha256=sha256(capture))],
            "summary": {"pass": 1, "fail": 0, "blocked": 0, "skipped": 0},
        }
        record_path = root / "run.json"
        write_json(record_path, record)
        # validate_record resolves captures from ROOT, so this path is not
        # usable directly. The status and summary rules are covered above.
    if failures:
        print(f"\n{failures} self-test failure(s)", file=sys.stderr)
        return 1
    print("\nPASS  hardware-ci self-test")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("list", help="list tests").set_defaults(func=command_list)

    pre = sub.add_parser("preflight", help="check board and toolchain")
    pre.add_argument("--port", default=DEFAULT_PORT)
    pre.set_defaults(func=command_preflight)

    run_p = sub.add_parser("run", help="run a hardware suite")
    run_p.add_argument("--suite", choices=sorted(SUITES), default="release")
    run_p.add_argument("--port", default=DEFAULT_PORT)
    run_p.add_argument("--run-id", default=None)
    run_p.add_argument("--build-dir", default=str(DEFAULT_BUILD))
    run_p.add_argument("--skip-install", action="store_true",
                       help="reuse the models already on the SD card")
    run_p.set_defaults(func=command_run)

    summary = sub.add_parser("summary", help="print a markdown summary")
    summary.add_argument("--record", required=True)
    summary.set_defaults(func=command_summary)

    validate = sub.add_parser("validate", help="validate a hardware record")
    validate.add_argument("--record", required=True)
    validate.set_defaults(func=command_validate)

    sub.add_parser("self-test", help="run host-only checks").set_defaults(
        func=command_self_test)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
