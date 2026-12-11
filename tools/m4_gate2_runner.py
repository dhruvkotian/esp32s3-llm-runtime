#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Gate 2 evidence runner for M4-I3.

Runs HQ-2.1 to HQ-2.7, records the command, output, commit, toolchain and
source-artifact hashes, and fails when an expected test is absent, a marker is
missing, a command fails or a declared artifact cannot be hashed.

The runner is host-only. It must not use a board, an eFuse key or a serial
device. A clean worktree is required by default; use --allow-dirty only while
developing.

Typical final run:

  python3 tools/m4_gate2_runner.py --from-clean

Verify a later run against an earlier record:

  python3 tools/m4_gate2_runner.py --verify logs/m4/gate2/<commit>/run.json

The evidence record is not a hardware qualification. It is Gate 2 only.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
HOST = ROOT / "host"

# These files define the runner and the gate wrapper. Their hashes are recorded
# with every test so a later run cannot silently use a different oracle. The
# Makefile is deliberately excluded: a new target should not invalidate a
# record whose commands are already stored in it.
RUNNER_ARTIFACTS = [
    "tools/m4_gate2_runner.py",
    "host/check_m4_gate2.sh",
]


TESTS = [
    {
        "id": "HQ-2.1",
        "name": "Software HMAC-SHA256 KAT",
        "cwd": "host",
        "commands": [
            ["mkdir", "-p", "build"],
            ["{cc}", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
             "-I../src", "-o", "build/m4_hq21_probe",
             "m4_hq21_probe.c", "../src/secure/rt_sec_format.c"],
            ["./build/m4_hq21_probe"],
        ],
        "markers": [
            "RFC 4231 case 1", "RFC 4231 case 7",
            "K_wrap derivation", "K_floor derivation", "K_state derivation",
            "domain separation", "explicit key buffer wipe",
            "HQ-2.1 PASS",
        ],
        "artifacts": [
            "src/secure/rt_sec_format.c",
            "src/secure/rt_sec_format.h",
            "host/m4_hq21_probe.c",
        ],
    },
    {
        "id": "HQ-2.2",
        "name": "D_UNWRAP seal and unseal",
        "cwd": "host",
        "commands": [["make", "-s", "check-m4-unwrap"]],
        "markers": [
            "AES-256-GCM known-answer", "M4-I3 D_UNWRAP gate PASS",
        ],
        "artifacts": [
            "host/check_m4_unwrap.sh",
            "host/m4_unwrap_probe.c",
            "components/m4_provisioning/m4_unwrap.c",
            "components/m4_provisioning/include/m4_unwrap.h",
        ],
    },
    {
        "id": "HQ-2.3",
        "name": "RSA software profile",
        "cwd": ".",
        "commands": [["{python}", "tools/m4_identity.py", "self-test"]],
        "markers": [
            "a valid P_REL record signature verifies",
            "a one-bit signature change is rejected",
            "a substituted public key is rejected",
            "38 checks, 0 failures",
        ],
        "artifacts": [
            "tools/m4_identity.py",
            "tools/m4_manifest.py",
            "host/check_m4_identity.sh",
        ],
    },
    {
        "id": "HQ-2.4",
        "name": "Package authentication ordering",
        "cwd": ".",
        "commands": [
            ["{python}", "tools/m4_hq24.py", "--evidence", "{out}/HQ-2.4.json"],
            ["make", "-C", "host", "-s", "check-secure-loader"],
        ],
        "markers": [
            "valid package: signature is verified before DEK unwrap",
            "valid package: a tag check precedes plaintext release",
            "tampered ciphertext: no plaintext is released on failure",
            "tampered tag: no plaintext is released on failure",
            "wrong device key: no plaintext is released on failure",
            "HQ-2.4 PASS",
            "PASS  76 checks, 0 failure(s)",
        ],
        "artifacts": [
            "tools/m4_hq24.py",
            "tools/model_package.py",
            "docs/MODEL-PACKAGE-FORMAT.md",
            "host/secure_probe.c",
            "src/secure/rt_sec_load.c",
        ],
    },
    {
        "id": "HQ-2.5",
        "name": "Device identity, software",
        "cwd": ".",
        "commands": [["{python}", "tools/m4_identity.py", "self-test"]],
        "markers": [
            "a fresh D_SIGN challenge verifies",
            "a replayed nonce is rejected",
            "a substituted D_SIGN key is rejected",
            "38 checks, 0 failures",
        ],
        "artifacts": [
            "tools/m4_identity.py",
            "tools/m4_manifest.py",
            "host/check_m4_identity.sh",
        ],
    },
    {
        "id": "HQ-2.6",
        "name": "State and generation records",
        "cwd": "host",
        "commands": [
            ["make", "-s", "check-m4-provisioning"],
            ["make", "-s", "check-m4-generation"],
        ],
        "markers": [
            "M4-I3 provisioning state gate PASS",
            "212 checks, 0 failures",
        ],
        "artifacts": [
            "host/check_m4_provisioning.sh",
            "host/m4_provisioning_probe.c",
            "components/m4_provisioning/m4_provisioning_state.c",
            "components/m4_provisioning/include/m4_provisioning_state.h",
            "host/check_m4_generation.sh",
            "host/m4_generation_probe.c",
            "components/m4_generation/m4_generation.c",
        ],
    },
    {
        "id": "HQ-2.7",
        "name": "Raw SECURE_VERSION",
        "cwd": "host",
        "commands": [["make", "-s", "check-m4-generation"]],
        "markers": [
            "0x0002 is non-prefix",
            "partial prefix is not loadable and does not use popcount",
            "212 checks, 0 failures",
        ],
        "artifacts": [
            "host/check_m4_generation.sh",
            "host/m4_generation_probe.c",
            "components/m4_generation/m4_generation.c",
            "components/m4_generation/m4_generation_s3.c",
            "components/m4_generation/include/m4_generation.h",
        ],
    },
]


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def display_path(path: pathlib.Path, base: pathlib.Path) -> str:
    """Record a path relative to the evidence directory when possible."""
    try:
        return str(path.resolve().relative_to(base.resolve()))
    except ValueError:
        return str(path.resolve())


def command_output(command: list[str], cwd: pathlib.Path) -> tuple[int, str]:
    try:
        result = subprocess.run(
            command, cwd=cwd, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, timeout=600)
        return result.returncode, result.stdout
    except FileNotFoundError as exc:
        return 127, f"missing command: {exc}\n"
    except subprocess.TimeoutExpired:
        return 124, "command timed out after 600 seconds\n"


def git(*args: str) -> str:
    result = subprocess.run(
        ["git", *args], cwd=ROOT, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL, text=True)
    return result.stdout.strip()


def toolchain() -> dict:
    info = {}
    for name, command in (
        ("cc", [os.environ.get("CC", "cc"), "--version"]),
        ("python", [sys.executable, "--version"]),
        ("make", ["make", "--version"]),
        ("git", ["git", "--version"]),
        ("kernel", ["uname", "-srm"]),
    ):
        try:
            result = subprocess.run(
                command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=30)
            info[name] = result.stdout.splitlines()[0] if result.stdout else ""
        except (OSError, subprocess.TimeoutExpired):
            info[name] = "absent"
    try:
        import cryptography
        info["cryptography"] = cryptography.__version__
    except Exception:
        info["cryptography"] = "absent"
    return info


def expanded(test: dict, out_dir: pathlib.Path) -> dict:
    values = {
        "cc": os.environ.get("CC", "cc"),
        "python": sys.executable,
        "out": str(out_dir),
    }
    commands = []
    for command in test["commands"]:
        commands.append([part.format(**values) for part in command])
    return {**test, "commands": commands}


def run_tests(out_dir: pathlib.Path) -> tuple[list[dict], int, int]:
    tests = []
    failures = 0
    blocked = 0
    out_dir.mkdir(parents=True, exist_ok=True)
    for test in TESTS:
        entry = expanded(test, out_dir)
        cwd = ROOT / entry["cwd"]
        log_parts = [f"# {entry['id']} {entry['name']}", ""]
        verdict = "PASS"
        for command in entry["commands"]:
            code, output = command_output(command, cwd)
            log_parts.append("$ " + " ".join(command))
            log_parts.append(output.rstrip("\n"))
            log_parts.append("")
            if code == 127 and verdict == "PASS":
                verdict = "BLOCKED"
            elif code != 0 and verdict != "FAIL":
                verdict = "FAIL"
        log_text = "\n".join(log_parts).rstrip() + "\n"
        missing_markers = [
            marker for marker in entry["markers"] if marker not in log_text
        ]
        if missing_markers and verdict == "PASS":
            verdict = "FAIL"
        artifacts = {}
        missing_artifacts = []
        for relative in entry["artifacts"]:
            path = ROOT / relative
            if path.is_file():
                artifacts[relative] = sha256_file(path)
            else:
                missing_artifacts.append(relative)
        if missing_artifacts and verdict == "PASS":
            verdict = "FAIL"
        log_path = out_dir / f"{entry['id']}.log"
        log_path.write_text(log_text)
        extra = None
        if entry["id"] == "HQ-2.4":
            extra_path = out_dir / "HQ-2.4.json"
            if extra_path.is_file():
                extra = {
                    "path": display_path(extra_path, out_dir),
                    "sha256": sha256_file(extra_path),
                }
        record = {
            "id": entry["id"],
            "name": entry["name"],
            "verdict": verdict,
            "cwd": entry["cwd"],
            "commands": entry["commands"],
            "markers": entry["markers"],
            "missing_markers": missing_markers,
            "missing_artifacts": missing_artifacts,
            "log": display_path(log_path, out_dir),
            "log_sha256": sha256_file(log_path),
            "artifacts": artifacts,
        }
        if extra is not None:
            record["extra_evidence"] = extra
        tests.append(record)
        print(f"{entry['id']} {verdict}  {log_path}")
        if verdict == "FAIL":
            failures += 1
            for marker in missing_markers:
                print(f"  missing marker: {marker}")
            for artifact in missing_artifacts:
                print(f"  missing artifact: {artifact}")
        elif verdict == "BLOCKED":
            blocked += 1
    return tests, failures, blocked


def compare_baseline(baseline_path: pathlib.Path, tests: list[dict],
                     overall: str, runner_artifacts: dict | None = None) -> int:
    baseline = json.loads(baseline_path.read_text())
    errors = []
    if baseline.get("schema") != "m4-gate2-evidence/v1":
        errors.append(
            f"schema {baseline.get('schema')} is not m4-gate2-evidence/v1")
    if baseline.get("overall") != overall:
        errors.append(
            f"overall {overall} != baseline {baseline.get('overall')}")
    baseline_tests = {item["id"]: item for item in baseline.get("tests", [])}
    current_tests = {item["id"]: item for item in tests}
    for test_id in sorted(set(baseline_tests) | set(current_tests)):
        old = baseline_tests.get(test_id)
        new = current_tests.get(test_id)
        if old is None:
            errors.append(f"{test_id}: absent from baseline")
            continue
        if new is None:
            errors.append(f"{test_id}: absent from this run")
            continue
        if old.get("verdict") != new.get("verdict"):
            errors.append(
                f"{test_id}: verdict {new.get('verdict')} != "
                f"baseline {old.get('verdict')}")
        if old.get("artifacts") != new.get("artifacts"):
            errors.append(f"{test_id}: artifact hashes differ")
    if runner_artifacts is not None:
        if baseline.get("runner_artifacts") != runner_artifacts:
            errors.append("the runner or gate wrapper differs from the baseline")
    if errors:
        print("Gate 2 evidence does not reproduce the baseline:")
        for error in errors:
            print(f"  {error}")
        return 1
    print("Gate 2 evidence reproduces the baseline")
    return 0


def archive_head(commit: str, target: pathlib.Path) -> None:
    result = subprocess.run(
        ["git", "archive", commit], cwd=ROOT, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, check=True)
    with tarfile.open(fileobj=io.BytesIO(result.stdout)) as archive:
        try:
            archive.extractall(target, filter="data")
        except TypeError:
            archive.extractall(target)


def missing_dependencies() -> list[str]:
    """Return the names of required host dependencies that are absent."""
    missing = []
    try:
        import cryptography  # noqa: F401
    except Exception:
        missing.append("cryptography")
    for name in ("cc", "make", "git"):
        if shutil.which(os.environ.get("CC", name) if name == "cc" else name) is None:
            missing.append(name)
    return missing


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path)
    parser.add_argument("--allow-dirty", action="store_true")
    parser.add_argument("--from-clean", action="store_true")
    parser.add_argument("--verify", type=pathlib.Path)
    parser.add_argument("--commit")
    parser.add_argument("--source", default="worktree")
    parser.add_argument("--no-git", action="store_true")
    args = parser.parse_args(argv)

    verify_path = args.verify.resolve() if args.verify else None

    if args.from_clean:
        if not args.allow_dirty and git("status", "--porcelain"):
            print("refusing --from-clean on a dirty worktree")
            return 1
        commit = args.commit or git("rev-parse", "HEAD")
        out_dir = args.out or (ROOT / "logs/m4/gate2" / commit)
        out_dir = out_dir.resolve()
        with tempfile.TemporaryDirectory(
                prefix="m4-gate2-clean-", dir="/tmp/opencode") as tmp:
            target = pathlib.Path(tmp)
            archive_head(commit, target)
            command = [
                sys.executable, str(target / "tools/m4_gate2_runner.py"),
                "--allow-dirty", "--no-git", "--commit", commit,
                "--source", "git-archive", "--out", str(out_dir),
            ]
            if verify_path is not None:
                command.extend(["--verify", str(verify_path)])
            result = subprocess.run(command, cwd=target)
        if result.returncode != 0:
            return result.returncode
        print(f"clean-checkout evidence: {out_dir / 'run.json'}")
        return 0

    if args.no_git:
        commit = args.commit or "unknown"
        branch = "archive"
        status = ""
        clean = True
    else:
        status = git("status", "--porcelain")
        clean = status == ""
        if not clean and not args.allow_dirty:
            print("refusing to record Gate 2 evidence on a dirty worktree")
            print(status)
            return 1
        commit = args.commit or git("rev-parse", "HEAD")
        branch = git("branch", "--show-current")

    out_dir = (args.out or (ROOT / "logs/m4/gate2" / commit)).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    dependency_gaps = missing_dependencies()
    if dependency_gaps:
        record = {
            "schema": "m4-gate2-evidence/v1",
            "created_unix": int(time.time()),
            "commit": commit,
            "branch": branch,
            "source": args.source,
            "worktree_clean": clean,
            "worktree_status": status,
            "toolchain": toolchain(),
            "missing_dependencies": dependency_gaps,
            "tests": [],
            "failures": 0,
            "blocked": len(TESTS),
            "overall": "BLOCKED",
        }
        record_path = out_dir / "run.json"
        record_path.write_text(
            json.dumps(record, indent=2, sort_keys=True) + "\n")
        print("Gate 2 BLOCKED: missing host dependencies: "
              + ", ".join(dependency_gaps))
        print(f"evidence: {record_path}")
        return 1

    tests, failures, blocked = run_tests(out_dir)
    overall = "PASS"
    if blocked:
        overall = "BLOCKED"
    if failures:
        overall = "FAIL"

    runner_artifacts = {}
    missing_runner_artifacts = []
    for relative in RUNNER_ARTIFACTS:
        path = ROOT / relative
        if path.is_file():
            runner_artifacts[relative] = sha256_file(path)
        else:
            missing_runner_artifacts.append(relative)

    record = {
        "schema": "m4-gate2-evidence/v1",
        "created_unix": int(time.time()),
        "commit": commit,
        "branch": branch,
        "source": args.source,
        "worktree_clean": clean,
        "worktree_status": status,
        "toolchain": toolchain(),
        "tests": tests,
        "runner_artifacts": runner_artifacts,
        "missing_runner_artifacts": missing_runner_artifacts,
        "failures": failures,
        "blocked": blocked,
        "overall": overall,
    }
    if missing_runner_artifacts and overall == "PASS":
        record["overall"] = overall = "FAIL"
        print("missing runner artifact: "
              + ", ".join(missing_runner_artifacts))
    record_path = out_dir / "run.json"
    record_path.write_text(
        json.dumps(record, indent=2, sort_keys=True) + "\n")
    print(f"Gate 2 overall {overall}")
    print(f"evidence: {record_path}")

    if verify_path is not None:
        return compare_baseline(verify_path, tests, overall, runner_artifacts)
    return 0 if overall == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
