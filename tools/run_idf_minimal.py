#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build, flash and capture the native ESP-IDF minimal application.

The Arduino adapter and this application load the same ``.m8`` file through the
same Layer 1 engine. This runner is the native-side acceptance check: it builds
with the pinned ESP-IDF, flashes over the published board port, and requires
the ``IDF_MINIMAL`` summary line with 32 generated tokens.

    source "$IDF_PATH/export.sh"
    tools/run_idf_minimal.py --port /dev/ttyACM0

The IDF console runs at 115200, unlike the Arduino sketches that call
``Serial.begin(921600)``, so the capture opens at the IDF rate.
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
EXAMPLE = ROOT / "examples" / "idf_minimal"


def run(cmd: list[str], cwd: Path = ROOT) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=cwd, check=True)


def capture(port: str, log: Path, timeout: float) -> str:
    log.parent.mkdir(parents=True, exist_ok=True)
    ser = serial.Serial(port, 115200, timeout=0.2)
    ser.setDTR(False)
    ser.setRTS(True)
    time.sleep(0.15)
    ser.setRTS(False)
    time.sleep(0.1)
    deadline = time.time() + timeout
    data = bytearray()
    try:
        with log.open("wb") as f:
            while time.time() < deadline:
                chunk = ser.read(4096)
                if not chunk:
                    continue
                f.write(chunk)
                f.flush()
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                data += chunk
                if b"IDF_MINIMAL_DONE" in data:
                    break
    finally:
        ser.close()
    return data.decode("utf-8", "replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--build-dir", default="/var/tmp/idf-minimal")
    ap.add_argument("--log", default=str(ROOT / "logs" / "hw" /
                                         f"idf_minimal_{time.strftime('%Y-%m-%d')}.log"))
    ap.add_argument("--skip-flash", action="store_true",
                    help="only capture an already flashed application")
    ap.add_argument("--timeout", type=float, default=180.0)
    args = ap.parse_args()

    if not args.skip_flash:
        run(["idf.py", "-B", args.build_dir, "-p", args.port, "flash"],
            cwd=EXAMPLE)

    text = capture(args.port, Path(args.log), args.timeout)
    if "IDF_MINIMAL_DONE" not in text:
        print("FAIL  marker not seen before timeout", file=sys.stderr)
        return 1
    summary = re.search(
        r"IDF_MINIMAL prompt=(\d+) generated=(\d+) ttft_us=(\d+) gen_us=(\d+)",
        text)
    if summary is None:
        print("FAIL  summary line missing", file=sys.stderr)
        return 1
    generated = int(summary.group(2))
    print(f"prompt={summary.group(1)} generated={generated} "
          f"ttft_us={summary.group(3)} gen_us={summary.group(4)}")
    return 0 if generated == 32 else 1


if __name__ == "__main__":
    raise SystemExit(main())
