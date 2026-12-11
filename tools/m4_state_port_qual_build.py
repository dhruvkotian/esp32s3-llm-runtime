#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the H2 NVS qualification application and record the compile check.

This is a compile record, not board qualification and not independent
attestation. It proves that the committed application, the state port and the
pure state core build for the ESP32-S3 with a pinned ESP-IDF. It does not prove
that NVS is durable, that a reset preserves the record or that the HMAC
peripheral agrees with the contract. Those are H2 execution results and need a
sacrificial board.

The record is produced from a clean build with CONFIG_APP_REPRODUCIBLE_BUILD
and no commit-derived version in the image, so the application hash repeats
across directories, clean checkouts and commits with identical sources.

  tools/m4_state_port_qual_build.py --write   build and write the record
  tools/m4_state_port_qual_build.py --check   check the committed record

IDF_PATH must name an ESP-IDF 5.4.4 checkout for --write.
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
APP = ROOT / "test_apps/m4_state_port_qualification"
SRC = ROOT / "components/m4_state_port/m4_state_port.c"
HDR = ROOT / "components/m4_state_port/include/m4_state_port.h"
CORE = ROOT / "components/m4_provisioning/m4_provisioning_state.c"
DEFAULTS = APP / "sdkconfig.defaults"
PARTITIONS = APP / "partitions.csv"
MAIN = APP / "main/main.c"
APP_CMAKE = APP / "CMakeLists.txt"
MAIN_CMAKE = APP / "main/CMakeLists.txt"
RECORD = ROOT / "logs/m4/state-port-qual/build-check.json"
SCHEMA = "m4-state-port-qual-build/v1"


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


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
    for name in ("build", "sdkconfig", "sdkconfig.old"):
        path = APP / name
        if path.is_dir():
            shutil.rmtree(path)
        elif path.exists():
            path.unlink()


def build(idf_path: pathlib.Path) -> dict:
    env = idf_env(idf_path)
    print(f"Building {APP} with {idf_path}")
    clean_build_dir()
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 "idf.py -C \"$APP\" build", env)
    if result.returncode != 0:
        print(result.stdout[-4000:])
        raise SystemExit("FAIL  the H2 qualification app did not build")

    app_bin = APP / "build/m4_state_port_qualification.bin"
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
        "board_validation": False,
        "hardware_execution": "not_run",
        "irreversible_operations": False,
        "writes_nvs": True,
        "writes_efuse": False,
        "writes_flash": "nvs_namespaces_only",
        "writes_ota": False,
        "reproducible_build": True,
        "sdkconfig_defaults_sha256": sha256_file(DEFAULTS),
        "partition_csv_sha256": sha256_file(PARTITIONS),
        "partition_layout": "factory,dedicated-nvs,phy_init",
        "nvs_partition_offset": "0x110000",
        "port_source_sha256": sha256_file(SRC),
        "port_header_sha256": sha256_file(HDR),
        "core_source_sha256": sha256_file(CORE),
        "main_source_sha256": sha256_file(MAIN),
        "app_cmake_sha256": sha256_file(APP_CMAKE),
        "main_cmake_sha256": sha256_file(MAIN_CMAKE),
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
    check(record.get("board_validation") is False,
          "the record claims no board validation")
    check(record.get("hardware_execution") == "not_run",
          "the record claims no hardware execution")
    check(record.get("irreversible_operations") is False,
          "the record claims no irreversible operation")
    check(record.get("writes_nvs") is True, "the app writes NVS")
    check(record.get("writes_efuse") is False, "the app writes no eFuse")
    check(record.get("writes_ota") is False, "the app writes no OTA state")
    check(record.get("writes_flash") == "nvs_namespaces_only",
          "the app writes only NVS namespaces")
    check(record.get("reproducible_build") is True,
          "the recorded build is reproducible")
    check(record.get("sdkconfig_defaults_sha256") == sha256_file(DEFAULTS),
          "the record matches the committed sdkconfig defaults")
    check(record.get("partition_csv_sha256") == sha256_file(PARTITIONS),
          "the record matches the dedicated test layout")
    check(record.get("partition_layout") == "factory,dedicated-nvs,phy_init",
          "the record names the dedicated test layout")
    check(record.get("nvs_partition_offset") == "0x110000",
          "the record names the isolated NVS offset")
    check(record.get("port_source_sha256") == sha256_file(SRC),
          "the record matches the port source")
    check(record.get("port_header_sha256") == sha256_file(HDR),
          "the record matches the port header")
    check(record.get("core_source_sha256") == sha256_file(CORE),
          "the record matches the pure state core")
    check(record.get("main_source_sha256") == sha256_file(MAIN),
          "the record matches the qualification entry point")
    check(record.get("app_cmake_sha256") == sha256_file(APP_CMAKE),
          "the record matches the application CMake file")
    check(record.get("main_cmake_sha256") == sha256_file(MAIN_CMAKE),
          "the record matches the main component CMake file")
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
    print("PASS  the compile record matches the committed H2 application")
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
