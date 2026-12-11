#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the qualification D_SIGN adapter and record the compile check.

This is a compile record, not board validation and not independent
attestation. It proves that the committed adapter and the pure core build for
the ESP32-S3 with a pinned ESP-IDF. It does not prove that the DS peripheral
agrees with the host converter.

The record is produced from a clean build with CONFIG_APP_REPRODUCIBLE_BUILD
and no commit-derived version in the image, so the application hash repeats
across directories, clean checkouts and commits with identical sources. A
different application hash means the sources or the configuration changed.

  tools/m4_dsign_device_build.py --write   build and write the record
  tools/m4_dsign_device_build.py --check   check the committed record

IDF_PATH must name an ESP-IDF 5.4.4 checkout.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
APP = ROOT / "test_apps/m4_dsign_device"
SRC = ROOT / "components/m4_dsign_qual/m4_dsign_device.c"
HDR = ROOT / "components/m4_dsign_qual/include/m4_dsign_device.h"
PART = ROOT / "components/m4_dsign_qual/include/m4_dsign_partition.h"
DEFAULTS = APP / "sdkconfig.defaults"
RECORD = ROOT / "logs/m4/gate3-readiness/dsign-device/build-check.json"
SCHEMA = "m4-dsign-device-build/v1"


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def irreversible_default() -> int:
    text = HDR.read_text(encoding="ascii")
    match = re.search(
        r"#define\s+M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE\s+(\d+)\b", text)
    if match is None:
        raise SystemExit("FAIL  the irreversible default is not a literal")
    return int(match.group(1))


def run(command: str, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run(["bash", "-lc", command], env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def idf_env(idf_path: pathlib.Path) -> dict[str, str]:
    env = dict(os.environ)
    env["IDF_PATH"] = str(idf_path)
    env["APP"] = str(APP)
    return env


def idf_version(idf_path: pathlib.Path) -> str:
    version = idf_path / "version.txt"
    if version.is_file():
        text = version.read_text(encoding="utf-8", errors="replace").strip()
        first = text.splitlines()[0] if text else ""
        if first.startswith("ESP-IDF"):
            return first
        if first.startswith("v"):
            return "ESP-IDF " + first

    # A source checkout has no version.txt. The exact tag is the revision pin.
    result = subprocess.run(
        ["git", "-C", str(idf_path), "describe", "--tags"],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    tag = result.stdout.strip()
    if result.returncode == 0 and tag.startswith("v"):
        return "ESP-IDF " + tag
    return "unknown"


def idf_commit(idf_path: pathlib.Path) -> str:
    result = subprocess.run(["git", "-C", str(idf_path), "rev-parse", "HEAD"],
                            text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL)
    return result.stdout.strip() if result.returncode == 0 else "unknown"


def compiler_version(env: dict[str, str]) -> str:
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 "xtensa-esp32s3-elf-gcc --version | head -n 1", env)
    return result.stdout.strip() if result.returncode == 0 else "unknown"


def clean_build_dir() -> None:
    # A compile record must come from a clean build. Reusing an incremental
    # build directory would hash whatever object files happened to be present.
    for name in ("build", "sdkconfig", "sdkconfig.old"):
        path = APP / name
        if path.is_dir():
            shutil.rmtree(path)
        elif path.exists():
            path.unlink()


def build(idf_path: pathlib.Path) -> dict:
    default = irreversible_default()
    if default != 0:
        raise SystemExit(
            "FAIL  the committed adapter enables irreversible operations")

    env = idf_env(idf_path)
    print(f"Building {APP} with {idf_path}")
    clean_build_dir()
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 "idf.py -C \"$APP\" build", env)
    if result.returncode != 0:
        print(result.stdout[-4000:])
        raise SystemExit("FAIL  the adapter did not build")

    app_bin = APP / "build/m4_dsign_device.bin"
    if not app_bin.is_file():
        raise SystemExit(f"FAIL  the application artifact is missing: {app_bin}")

    return {
        "schema": SCHEMA,
        "note": ("compile record only; not board validation and not "
                 "independent third-party attestation"),
        "target": "esp32s3",
        "idf_version": idf_version(idf_path),
        "idf_commit": idf_commit(idf_path),
        "compiler": compiler_version(env),
        "irreversible_default": default,
        "reproducible_build": True,
        "sdkconfig_defaults_sha256": sha256_file(DEFAULTS),
        "adapter_sha256": sha256_file(SRC),
        "header_sha256": sha256_file(HDR),
        "partition_sha256": sha256_file(PART),
        "app_sha256": sha256_file(app_bin),
        "result": "pass",
    }


def write_record(record: dict) -> None:
    RECORD.parent.mkdir(parents=True, exist_ok=True)
    RECORD.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n",
                      encoding="ascii")
    print(f"PASS  wrote {RECORD}")


def check_record(idf_path: pathlib.Path | None) -> int:
    if not RECORD.is_file():
        print("FAIL  the compile record is missing; run with --write")
        return 1
    record = json.loads(RECORD.read_text(encoding="ascii"))
    problems: list[str] = []

    def check(condition: bool, name: str) -> None:
        if not condition:
            problems.append(name)

    check(record.get("schema") == SCHEMA, "the record schema is current")
    check(record.get("result") == "pass", "the recorded build passed")
    check(record.get("target") == "esp32s3", "the recorded target is esp32s3")
    check(record.get("irreversible_default") == 0,
          "the recorded build kept the irreversible default at 0")
    check(record.get("reproducible_build") is True,
          "the recorded build is reproducible")
    check(record.get("sdkconfig_defaults_sha256") == sha256_file(DEFAULTS),
          "the record matches the committed sdkconfig defaults")
    check(record.get("adapter_sha256") == sha256_file(SRC),
          "the record matches the adapter source")
    check(record.get("header_sha256") == sha256_file(HDR),
          "the record matches the adapter header")
    check(record.get("partition_sha256") == sha256_file(PART),
          "the record matches the partition identity header")
    check(str(record.get("idf_version", "")).startswith("ESP-IDF v5.4.4"),
          "the record names ESP-IDF v5.4.4")
    check(bool(re.fullmatch(r"[0-9a-f]{64}",
                            str(record.get("app_sha256", "")))),
          "the record names the application artifact hash")
    if idf_path is not None:
        check(idf_version(idf_path) == record.get("idf_version"),
              "the local checkout is the recorded ESP-IDF version")

    for problem in problems:
        print(f"FAIL  {problem}")
    if problems:
        return 1
    print("PASS  the compile record matches the committed adapter")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true",
                        help="build and write the record")
    parser.add_argument("--check", action="store_true",
                        help="check the committed record without building")
    parser.add_argument("--idf-path", default=os.environ.get("IDF_PATH"))
    args = parser.parse_args()

    idf_path = pathlib.Path(args.idf_path).expanduser() if args.idf_path else None
    if args.write:
        if idf_path is None or not (idf_path / "export.sh").is_file():
            print("FAIL  IDF_PATH must name an ESP-IDF 5.4.4 checkout")
            return 1
        write_record(build(idf_path))
        return 0
    return check_record(idf_path)


if __name__ == "__main__":
    sys.exit(main())
