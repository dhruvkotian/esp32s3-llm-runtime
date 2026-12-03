#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the P2 attention geometry fixtures on a real ESP32-S3.

The host gate (``make check-geometry``) already compares all nine cells with an
independent fp32 numpy reference. This script adds the part a host build cannot
show: the same fixtures execute with the Xtensa int8 dot product and its
four-at-a-time tails.

It builds the nine fixtures, flashes the SD installer, writes them to
``/sdcard/models``, flashes ``examples/geometry_validation``, then captures the
serial log until ``GEOMETRY_DONE``.

    tools/run_geometry_board.py --port /dev/ttyACM0

Requires arduino-cli, pyserial and a mounted SD card. The FQBN defaults to the
published board configuration.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import time
from pathlib import Path

try:
    import serial
except ImportError:  # pragma: no cover
    sys.exit("pyserial is required: python3 -m pip install pyserial")

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_FQBN = (
    "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,"
    "PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
)
CELLS = [(hs, kv) for hs in (8, 16, 32) for kv in (8, 2, 1)]


def run(cmd: list[str]) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=ROOT, check=True)


def build_models(out: Path) -> list[Path]:
    out.mkdir(parents=True, exist_ok=True)
    paths = []
    for hs, kv in CELLS:
        path = out / f"hs{hs}-kv{kv}.m8"
        run([
            sys.executable, str(ROOT / "host" / "make_geometry_model.py"),
            str(path), "--head-size", str(hs), "--kv-heads", str(kv),
            "--target", "258",
        ])
        paths.append(path)
    return paths


def install_models(port: str, models: list[Path]) -> None:
    for path in models:
        remote = f"/sdcard/models/geometry-{path.stem}.m8"
        last = None
        for attempt in range(3):
            try:
                run([
                    sys.executable, str(ROOT / "tools" / "sd_install.py"),
                    "--port", port, "install", str(path), remote,
                ])
                break
            except subprocess.CalledProcessError as exc:
                last = exc
                print(f"install attempt {attempt + 1} failed; retrying",
                      flush=True)
                time.sleep(1.0)
        else:
            raise last  # type: ignore[misc]


def capture(port: str, log: Path, timeout: float) -> str:
    log.parent.mkdir(parents=True, exist_ok=True)
    ser = serial.Serial(port, 921600, timeout=0.2)
    deadline = time.time() + timeout
    start = time.time()
    data = bytearray()
    try:
        with log.open("wb") as f:
            while time.time() < deadline:
                if time.time() - start < 10.0:
                    ser.write(b"go\n")
                chunk = ser.read(4096)
                if not chunk:
                    continue
                f.write(chunk)
                f.flush()
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                data += chunk
                if b"GEOMETRY_DONE" in data:
                    break
    finally:
        ser.close()
    return data.decode("utf-8", "replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--fqbn", default=DEFAULT_FQBN)
    ap.add_argument("--build-dir", default="/var/tmp/geometry-board")
    ap.add_argument("--log", default=str(ROOT / "logs" / "hw" /
                                         f"geometry_{time.strftime('%Y-%m-%d')}.log"))
    ap.add_argument("--skip-install", action="store_true",
                    help="reuse the fixtures already on the card")
    ap.add_argument("--skip-flash", action="store_true",
                    help="only capture an already flashed sketch")
    ap.add_argument("--timeout", type=float, default=180.0)
    args = ap.parse_args()

    build = Path(args.build_dir)
    if not args.skip_flash:
        if not args.skip_install:
            models = build_models(build / "models")
            sd_dir = build / "sd_install"
            run(["arduino-cli", "compile", "--fqbn", args.fqbn,
                 "--library", ".", "examples/sd_install",
                 "--output-dir", str(sd_dir)])
            run(["arduino-cli", "upload", "--fqbn", args.fqbn,
                 "--port", args.port, "examples/sd_install",
                 "--input-dir", str(sd_dir)])
            install_models(args.port, models)

        geo_dir = build / "geometry_validation"
        run(["arduino-cli", "compile", "--fqbn", args.fqbn,
             "--library", ".", "examples/geometry_validation",
             "--output-dir", str(geo_dir)])
        run(["arduino-cli", "upload", "--fqbn", args.fqbn,
             "--port", args.port, "examples/geometry_validation",
             "--input-dir", str(geo_dir)])

    text = capture(args.port, Path(args.log), args.timeout)
    if "GEOMETRY_DONE" not in text:
        print("FAIL  marker not seen before timeout", file=sys.stderr)
        return 1

    cells = re.findall(r"geometry hs=(\d+) kv=(\d+) checks=(\d+) fails=(\d+)",
                       text)
    total = re.search(r"GEOMETRY_TOTAL checks=(\d+) fails=(\d+)", text)
    passed = re.search(r"GEOMETRY pass=(\d+)", text)
    expected = {f"{hs}-{kv}" for hs, kv in CELLS}
    seen = {f"{hs}-{kv}" for hs, kv, _, _ in cells}
    cell_fails = sum(int(f) for _, _, _, f in cells)
    ok = (seen == expected and cell_fails == 0 and total is not None and
          int(total.group(2)) == 0 and passed is not None and
          passed.group(1) == "1")
    print(f"cells={len(cells)}/{len(CELLS)} "
          f"checks={total.group(1) if total else '?'} "
          f"fails={total.group(2) if total else '?'} "
          f"GEOMETRY pass={passed.group(1) if passed else '?'}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
