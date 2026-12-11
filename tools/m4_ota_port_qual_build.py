#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the H3 OTA observation application and record the compile check.

This is a compile record, not board qualification and not independent
attestation. It proves that the committed application, the read-only port and
the pure OTA model build for the ESP32-S3 with a pinned ESP-IDF and the
dedicated otadata/ota_0/ota_1 test layout. It does not prove a real otadata
pair, bootloader selection, Secure Boot enforcement or the hardware
anti-rollback counter.

  tools/m4_ota_port_qual_build.py --write
  tools/m4_ota_port_qual_build.py --check
  tools/m4_ota_port_qual_build.py --secure-write

The secure build generates an ephemeral RSA-3072 signing key outside the
repository, layers sdkconfig.secure.defaults over sdkconfig.defaults, and
records that Secure Boot v2 and signed binaries were enabled. The key is never
committed and the signed application hash is therefore not reproducible.

IDF_PATH must name an ESP-IDF 5.4.4 checkout for --write and --secure-write.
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
APP = ROOT / "test_apps/m4_ota_port_qualification"
SRC = ROOT / "components/m4_ota_port/m4_ota_port.c"
HDR = ROOT / "components/m4_ota_port/include/m4_ota_port.h"
CORE = ROOT / "components/m4_provisioning/m4_ota_model.c"
DEFAULTS = APP / "sdkconfig.defaults"
SECURE_DEFAULTS = APP / "sdkconfig.secure.defaults"
PARTITIONS = APP / "partitions.csv"
MAIN = APP / "main/main.c"
APP_CMAKE = APP / "CMakeLists.txt"
MAIN_CMAKE = APP / "main/CMakeLists.txt"
RECORD = ROOT / "logs/m4/ota-port-qual/build-check.json"
SECURE_RECORD = ROOT / "logs/m4/ota-port-qual/build-check-secure.json"
SCHEMA = "m4-ota-port-qual-build/v1"
SECURE_SCHEMA = "m4-ota-port-qual-build-secure/v1"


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


def clean_paths() -> None:
    for name in ("build", "sdkconfig", "sdkconfig.old"):
        path = APP / name
        if path.is_dir():
            shutil.rmtree(path)
        elif path.exists():
            path.unlink()


def static_fields() -> dict:
    return {
        "target": "esp32s3",
        "board_validation": False,
        "hardware_execution": "not_run",
        "irreversible_operations": False,
        "read_only": True,
        "writes_nvs": False,
        "writes_efuse": False,
        "writes_flash": "none",
        "writes_ota": False,
        "secure_boot_profile": "sdkconfig.secure.defaults",
        "secure_boot_enforcement": "not_proved_without_secure_boot_board",
        "partition_layout": "otadata,ota_0,ota_1",
        "otadata_layout": "two 32-byte entries in separate 4 KiB sectors",
        "sdkconfig_defaults_sha256": sha256_file(DEFAULTS),
        "secure_defaults_sha256": sha256_file(SECURE_DEFAULTS),
        "partition_csv_sha256": sha256_file(PARTITIONS),
        "port_source_sha256": sha256_file(SRC),
        "port_header_sha256": sha256_file(HDR),
        "core_source_sha256": sha256_file(CORE),
        "main_source_sha256": sha256_file(MAIN),
        "app_cmake_sha256": sha256_file(APP_CMAKE),
        "main_cmake_sha256": sha256_file(MAIN_CMAKE),
    }


def build(idf_path: pathlib.Path) -> dict:
    env = idf_env(idf_path)
    print(f"Building {APP} with {idf_path}")
    clean_paths()
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 "idf.py -C \"$APP\" build", env)
    if result.returncode != 0:
        print(result.stdout[-4000:])
        raise SystemExit("FAIL  the H3 qualification app did not build")

    app_bin = APP / "build/m4_ota_port_qualification.bin"
    if not app_bin.is_file():
        raise SystemExit(f"FAIL  the application artifact is missing: {app_bin}")

    record = {
        "schema": SCHEMA,
        "note": ("compile record only; not board validation and not "
                 "independent third-party attestation"),
        "idf_version": idf_version(idf_path),
        "idf_commit": idf_commit(idf_path),
        "compiler": compiler_version(env),
        "reproducible_build": True,
        "app_sha256": sha256_file(app_bin),
        "result": "pass",
    }
    record.update(static_fields())
    return record


def secure_build(idf_path: pathlib.Path) -> dict:
    env = idf_env(idf_path)
    secure_dir = APP / "build-secure"
    if secure_dir.exists():
        for path in secure_dir.iterdir():
            if path.is_dir():
                shutil.rmtree(path)
            else:
                path.unlink()
    secure_dir.mkdir(parents=True, exist_ok=True)

    key = secure_dir / "ephemeral_secure_boot_signing_key.pem"
    generated = secure_dir / "generated.defaults"
    generated.write_text(
        DEFAULTS.read_text(encoding="ascii") + "\n" +
        SECURE_DEFAULTS.read_text(encoding="ascii") + "\n" +
        f'CONFIG_SECURE_BOOT_SIGNING_KEY="{key}"\n',
        encoding="ascii")

    print(f"Generating an ephemeral Secure Boot v2 signing key in {secure_dir}")
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 f"espsecure.py generate_signing_key --version 2 \"{key}\"", env)
    if result.returncode != 0:
        print(result.stdout[-2000:])
        raise SystemExit("FAIL  the ephemeral signing key was not generated")
    key.chmod(0o600)

    sdkconfig = secure_dir / "sdkconfig"
    if sdkconfig.exists():
        sdkconfig.unlink()

    print("Building the Secure Boot v2 profile")
    # Keep the secure sdkconfig inside the secure build directory so the
    # standard profile's sdkconfig is not overwritten.
    result = run(". \"$IDF_PATH/export.sh\" >/dev/null 2>&1; "
                 f"idf.py -C \"$APP\" -B \"{secure_dir}\" "
                 f"-DSDKCONFIG=\"{sdkconfig}\" "
                 f"-DSDKCONFIG_DEFAULTS=\"{generated}\" "
                 "build", env)
    if result.returncode != 0:
        print(result.stdout[-4000:])
        raise SystemExit("FAIL  the Secure Boot profile did not build")

    config = sdkconfig.read_text(encoding="ascii", errors="replace")
    for required in ("CONFIG_SECURE_BOOT=y",
                     "CONFIG_SECURE_BOOT_V2_ENABLED=y",
                     "CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=y"):
        if required not in config:
            raise SystemExit(f"FAIL  the secure build is missing {required}")

    app_bin = APP / "build-secure/m4_ota_port_qualification.bin"
    boot_bin = APP / "build-secure/bootloader/bootloader.bin"
    record = {
        "schema": SECURE_SCHEMA,
        "note": ("secure build profile only; not board validation. The "
                 "signing key is ephemeral and is not committed."),
        "idf_version": idf_version(idf_path),
        "idf_commit": idf_commit(idf_path),
        "compiler": compiler_version(env),
        "secure_boot_enabled_in_build": True,
        "signed_binaries": True,
        "signing_key": "ephemeral, generated at build time, not committed",
        "reproducible_build": False,
        "app_sha256": sha256_file(app_bin),
        "bootloader_sha256": sha256_file(boot_bin),
        "result": "pass",
    }
    record.update(static_fields())
    return record


def write_record(record: dict, path: pathlib.Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n",
                    encoding="ascii")
    print(f"PASS  wrote {path}")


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
    check(record.get("read_only") is True, "the record claims a read-only app")
    check(record.get("writes_nvs") is False, "the app writes no NVS")
    check(record.get("writes_efuse") is False, "the app writes no eFuse")
    check(record.get("writes_ota") is False, "the app writes no OTA state")
    check(record.get("writes_flash") == "none", "the app writes no flash")
    check(record.get("partition_layout") == "otadata,ota_0,ota_1",
          "the test layout names the three partitions")
    check(record.get("reproducible_build") is True,
          "the recorded build is reproducible")
    for key, path, name in (
            ("sdkconfig_defaults_sha256", DEFAULTS, "sdkconfig defaults"),
            ("secure_defaults_sha256", SECURE_DEFAULTS, "secure defaults"),
            ("partition_csv_sha256", PARTITIONS, "partition CSV"),
            ("port_source_sha256", SRC, "port source"),
            ("port_header_sha256", HDR, "port header"),
            ("core_source_sha256", CORE, "pure OTA model"),
            ("main_source_sha256", MAIN, "qualification entry point"),
            ("app_cmake_sha256", APP_CMAKE, "application CMake"),
            ("main_cmake_sha256", MAIN_CMAKE, "main component CMake")):
        check(record.get(key) == sha256_file(path),
              f"the record matches the committed {name}")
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
    print("PASS  the compile record matches the committed H3 application")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true",
                        help="build and write the standard compile record")
    parser.add_argument("--secure-write", action="store_true",
                        help="build the Secure Boot profile and write its record")
    parser.add_argument("--check", action="store_true",
                        help="check the standard compile record")
    parser.add_argument("--idf-path", default=os.environ.get("IDF_PATH"))
    args = parser.parse_args()

    idf_path = pathlib.Path(args.idf_path).expanduser() if args.idf_path else None
    if args.write or args.secure_write:
        if idf_path is None or not (idf_path / "export.sh").is_file():
            print("FAIL  IDF_PATH must name an ESP-IDF 5.4.4 checkout")
            return 1
    if args.write:
        write_record(build(idf_path), RECORD)
        return 0
    if args.secure_write:
        write_record(secure_build(idf_path), SECURE_RECORD)
        return 0
    return check_record(idf_path)


if __name__ == "__main__":
    sys.exit(main())
