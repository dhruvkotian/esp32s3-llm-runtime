#!/usr/bin/env python3
"""Serial capture that survives a power cut and USB re-enumeration.

Keeps running when the device disappears and reappears on the native USB port.
Every open/loss event and every PWR line is written to <out>.markers with a
wall-clock timestamp, so the cut instant is recorded even though the device log
stops at the cut. Writes are flushed and fsynced per chunk so a host reboot
cannot discard the tail.

Usage:
    m4_power_bench_capture.py --out ./run.txt --timeout 900
"""
import argparse
import glob
import os
import sys
import time

import serial


def find_port(preferred: str):
    if os.path.exists(preferred):
        return preferred
    for cand in sorted(glob.glob("/dev/ttyACM*")):
        return cand
    return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout", type=float, default=900.0)
    ap.add_argument("--out", required=True)
    ap.add_argument("--reset", action="store_true",
                    help="pulse EN on the first open (cold start only)")
    args = ap.parse_args()

    start = time.time()
    ser = None
    first = True
    total = 0

    with open(args.out, "wb", buffering=0) as out, \
            open(args.out + ".markers", "w") as markers:
        def sync(fh):
            fh.flush()
            os.fsync(fh.fileno())

        while time.time() - start < args.timeout:
            if ser is None:
                port = find_port(args.port)
                if port is None:
                    time.sleep(0.2)
                    continue
                try:
                    ser = serial.Serial(port, args.baud, timeout=0.2)
                except (serial.SerialException, OSError):
                    ser = None
                    time.sleep(0.2)
                    continue
                ser.setDTR(False)
                ser.setRTS(False)
                if first and args.reset:
                    time.sleep(0.1)
                    ser.setRTS(True)
                    time.sleep(0.2)
                    ser.setRTS(False)
                first = False
                markers.write(f"{time.time():.3f} OPEN {port}\n")
                sync(markers)
                print(f"[follow] opened {port}", file=sys.stderr, flush=True)

            try:
                data = ser.read(4096)
            except (serial.SerialException, OSError):
                markers.write(f"{time.time():.3f} LOST\n")
                sync(markers)
                print("[follow] device lost (cut)", file=sys.stderr, flush=True)
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
                continue

            if not data:
                continue

            out.write(data)
            total += len(data)
            text = data.decode("utf-8", "replace")
            sys.stdout.write(text)
            sys.stdout.flush()
            for line in text.splitlines():
                line = line.strip()
                if line.startswith("PWR"):
                    markers.write(f"{time.time():.3f} {line}\n")
            sync(markers)

        if ser is not None:
            ser.close()

    print(f"\n[follow] bytes={total} elapsed={time.time() - start:.0f}s",
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
