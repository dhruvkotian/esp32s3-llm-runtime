#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build, flash and capture the P4.1 performance suite on a real board.

The raw UART capture is the evidence. This runner only drives the board and
then hands the capture to tools/perf_suite.py, which computes the statistics
and validates the record. It never fills in a missing measurement.

    tools/run_perf_suite.py --config stories260k-dense-idf
    tools/run_perf_suite.py --config stories260k-dense-arduino
    tools/run_perf_suite.py --config geometry-hs8-kv2-idf --skip-install
    tools/run_perf_suite.py --all

Fixtures are generated deterministically and installed over the SD installer
sketch. The dense model is installed from host/models/default.m8 so the record
hash is tied to the bytes on the card. Use --skip-install when the card is
already prepared.

Requires arduino-cli, pyserial, and an ESP-IDF checkout for the native rows.
Builds go under /var/tmp by default.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import shlex
import subprocess
import sys
import time

try:
    import serial
except ImportError:  # pragma: no cover
    sys.exit("pyserial is required: python3 -m pip install pyserial")

ROOT = pathlib.Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "benchmarks/performance/manifest.json"
DEFAULT_FQBN = (
    "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,"
    "PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
)
DEFAULT_IDF = pathlib.Path("/home/dhruvk/esp/esp-idf-v5.4.4")
DEFAULT_BUILD = pathlib.Path("/var/tmp/perf-suite")


def run(cmd: list[str], cwd: pathlib.Path = ROOT) -> None:
    print("+", " ".join(shlex.quote(str(part)) for part in cmd), flush=True)
    subprocess.run([str(part) for part in cmd], cwd=cwd, check=True)


def sha256(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_manifest() -> dict:
    return json.loads(MANIFEST.read_text())


def find_config(manifest: dict, config_id: str) -> dict:
    for config in manifest["configurations"]:
        if config["id"] == config_id:
            return config
    raise SystemExit(f"unknown configuration: {config_id}")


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
        except subprocess.CalledProcessError as exc:
            last = exc
            print(f"install attempt {attempt + 1} failed; retrying", flush=True)
            time.sleep(1.0)
    raise last  # type: ignore[misc]


def make_fixture(config: dict, build: pathlib.Path) -> pathlib.Path:
    local = build / "fixtures" / f"{config['id']}.m8"
    local.parent.mkdir(parents=True, exist_ok=True)
    run([sys.executable, "host/make_geometry_model.py", str(local),
         "--head-size", str(config["head_size"]),
         "--kv-heads", str(config["kv_heads"]), "--target", "258"])
    return local


def prepare_models(manifest: dict, configs: list[dict], port: str,
                   fqbn: str, build: pathlib.Path) -> dict[str, str]:
    """Install the dense model and every selected fixture. Return hashes."""
    flash_sd_installer(port, fqbn, build)
    hashes: dict[str, str] = {}
    for config in configs:
        cid = config["id"]
        if config.get("fixture"):
            local = make_fixture(config, build)
        elif cid == "stories260k-dense-arduino" or cid == "stories260k-dense-idf":
            local = ROOT / "host/models/default.m8"
        else:
            # A blocked row is never prepared; the caller skips it.
            continue
        digest = sha256(local)
        expected = config.get("model_sha256")
        if expected and expected != digest:
            raise SystemExit(
                f"{cid}: local model hash {digest} does not match the manifest "
                f"{expected}")
        install_file(port, local, config["model_path"])
        hashes[cid] = digest
    return hashes


def arduino_build(config: dict, port: str, fqbn: str, build: pathlib.Path,
                  model_hash: str) -> pathlib.Path:
    cid = config["id"]
    out = build / "arduino" / cid
    props = [
        f'-DPERF_CONFIG_ID="{cid}"',
        '-DPERF_BACKEND="arduino"',
        f'-DPERF_MODEL_PATH="{config["model_path"]}"',
        f'-DPERF_MODEL_SHA256="{model_hash}"',
        f'-DPERF_MAX_TOKENS={int(config["max_tokens"])}',
        f'-DPERF_WARM_TOKENS={int(config["warm_tokens"])}',
        f'-DPERF_CONTEXT={int(config.get("context") or 0)}',
        f'-DPERF_MOE_PATH="{config.get("moe_path") or ""}"',
    ]
    run(["arduino-cli", "compile", "--fqbn", fqbn, "--library", ".",
         "examples/perf_suite", "--output-dir", str(out),
         "--build-property", "compiler.cpp.extra_flags=" + " ".join(props)])
    run(["arduino-cli", "upload", "--fqbn", fqbn, "--port", port,
         "examples/perf_suite", "--input-dir", str(out)])
    return out


def idf_build(config: dict, port: str, idf_path: pathlib.Path,
              build: pathlib.Path, model_hash: str) -> pathlib.Path:
    cid = config["id"]
    out = build / "idf" / cid
    out.mkdir(parents=True, exist_ok=True)
    fragment = out / "sdkconfig.perf"
    fragment.write_text(
        f'CONFIG_PERF_CONFIG_ID="{cid}"\n'
        f'CONFIG_PERF_MODEL_PATH="{config["model_path"]}"\n'
        f'CONFIG_PERF_MODEL_SHA256="{model_hash}"\n'
        f'CONFIG_PERF_MAX_TOKENS={int(config["max_tokens"])}\n'
        f'CONFIG_PERF_WARM_TOKENS={int(config["warm_tokens"])}\n'
        f'CONFIG_PERF_CONTEXT={int(config.get("context") or 0)}\n'
        f'CONFIG_PERF_MOE_PATH="{config.get("moe_path") or ""}"\n')
    defaults = f"{ROOT}/examples/idf_perf/sdkconfig.defaults;{fragment}"
    command = (
        f"source {shlex.quote(str(idf_path / 'export.sh'))} >/dev/null 2>&1 && "
        f"idf.py -B {shlex.quote(str(out))} "
        f"-DSDKCONFIG={shlex.quote(str(out / 'sdkconfig'))} "
        f"-DSDKCONFIG_DEFAULTS={shlex.quote(defaults)} build && "
        f"idf.py -B {shlex.quote(str(out))} -p {shlex.quote(port)} flash")
    run(["bash", "-lc", command], cwd=ROOT / "examples/idf_perf")
    return out


def capture(port: str, baud: int, log: pathlib.Path, timeout: float,
            send_go: bool) -> str:
    log.parent.mkdir(parents=True, exist_ok=True)
    ser = serial.Serial(port, baud, timeout=0.2)
    deadline = time.time() + timeout
    start = time.time()
    data = bytearray()
    try:
        with log.open("wb") as handle:
            while time.time() < deadline:
                if send_go and b"PERF_START" not in data:
                    ser.write(b"go\n")
                chunk = ser.read(4096)
                if not chunk:
                    continue
                handle.write(chunk)
                handle.flush()
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                data += chunk
                if b"PERF_DONE" in data:
                    break
    finally:
        ser.close()
    text = data.decode("utf-8", "replace")
    print(f"\ncaptured {len(data)} B in {time.time() - start:.1f} s", flush=True)
    return text


def aggregate(config: dict, log: pathlib.Path) -> pathlib.Path:
    record = ROOT / "benchmarks/performance/records" / f"{config['id']}.json"
    run([sys.executable, "tools/perf_suite.py", "aggregate",
         "--manifest", str(MANIFEST), "--config", config["id"],
         "--capture", str(log),
         "--out", str(record),
         "--generated-at", time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())])
    return record


def update_manifest(config: dict, record: pathlib.Path,
                    model_hash: str) -> None:
    manifest = load_manifest()
    for entry in manifest["configurations"]:
        if entry["id"] == config["id"]:
            entry["status"] = "measured"
            entry["record"] = str(record.relative_to(ROOT))
            if model_hash and model_hash != "unknown":
                entry["model_sha256"] = model_hash
            entry.pop("reason", None)
            break
    MANIFEST.write_text(json.dumps(manifest, indent=2) + "\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", default="/dev/ttyACM0")
    parser.add_argument("--fqbn", default=DEFAULT_FQBN)
    parser.add_argument("--idf-path", type=pathlib.Path, default=DEFAULT_IDF)
    parser.add_argument("--build-dir", type=pathlib.Path, default=DEFAULT_BUILD)
    parser.add_argument("--config", action="append", default=[],
                        help="configuration id; repeat for more than one")
    parser.add_argument("--all", action="store_true",
                        help="run every non-blocked configuration")
    parser.add_argument("--skip-install", action="store_true",
                        help="reuse the models already on the card")
    parser.add_argument("--skip-flash", action="store_true",
                        help="capture from the image that is already flashed")
    parser.add_argument("--no-manifest-update", action="store_true")
    parser.add_argument("--timeout", type=float, default=600.0)
    args = parser.parse_args()

    manifest = load_manifest()
    if args.all:
        configs = [c for c in manifest["configurations"]
                   if c["status"] != "blocked"]
    elif args.config:
        configs = [find_config(manifest, cid) for cid in args.config]
    else:
        parser.error("choose --config or --all")

    blocked = [c["id"] for c in configs if c["status"] == "blocked"]
    if blocked:
        print(f"skipping blocked configurations: {', '.join(blocked)}")
        configs = [c for c in configs if c["status"] != "blocked"]
    if not configs:
        print("nothing to run", file=sys.stderr)
        return 1

    build = args.build_dir
    build.mkdir(parents=True, exist_ok=True)

    hashes: dict[str, str] = {}
    if not args.skip_install:
        hashes = prepare_models(manifest, configs, args.port, args.fqbn, build)

    failures = 0
    for config in configs:
        cid = config["id"]
        print(f"\n=== {cid} ({config['backend']}) ===", flush=True)
        model_hash = hashes.get(cid)
        if not model_hash and config.get("fixture"):
            # --skip-install still needs the fixture identity for the record.
            # The generator is deterministic, so this is the installed file.
            model_hash = sha256(make_fixture(config, build))
        if not model_hash:
            model_hash = config.get("model_sha256") or "unknown"
        try:
            if not args.skip_flash:
                if config["backend"] == "arduino":
                    arduino_build(config, args.port, args.fqbn, build,
                                  model_hash)
                elif config["backend"] == "idf":
                    idf_build(config, args.port, args.idf_path, build,
                              model_hash)
                else:
                    raise SystemExit(f"{cid}: unknown backend {config['backend']}")
            baud = 921600 if config["backend"] == "arduino" else 115200
            log = ROOT / "logs/perf" / f"{cid}_{time.strftime('%Y-%m-%d')}.log"
            text = capture(args.port, baud, log,
                           args.timeout, send_go=config["backend"] == "arduino")
            if "PERF_DONE" not in text:
                print(f"FAIL  {cid}: PERF_DONE not seen", file=sys.stderr)
                failures += 1
                continue
            if "PERF_ERROR" in text or "PERF_FAIL" in text:
                print(f"FAIL  {cid}: board reported an error", file=sys.stderr)
                failures += 1
                continue
            record = aggregate(config, log)
            if not args.no_manifest_update:
                update_manifest(config, record, model_hash)
            print(f"PASS  {cid}: {record.relative_to(ROOT)}")
        except subprocess.CalledProcessError as exc:
            print(f"FAIL  {cid}: command failed: {exc}", file=sys.stderr)
            failures += 1

    if failures:
        print(f"\n{failures} configuration(s) failed", file=sys.stderr)
        return 1

    run([sys.executable, "tools/perf_suite.py", "validate",
         "--manifest", str(MANIFEST)])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
