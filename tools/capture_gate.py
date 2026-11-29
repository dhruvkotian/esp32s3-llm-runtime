#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Capture a gated board benchmark without losing the first lines.

`examples/mem_bench` prints `MEM_BENCH ready` and waits for one serial byte
before it starts timed work, because uploading resets the board and the host
may still be attaching when the sketch would otherwise begin.

This script opens the port, keeps sending a start byte for a few seconds in
case the open itself resets the board, and writes every received byte to the
output file unedited. It stops when the marker appears or the timeout expires.

    capture_gate.py <port> <baud> <out> <marker> [timeout_s]

Requires pyserial. The output is a raw UART capture; do not normalise its line
endings.
"""

import sys
import time

import serial


def main(argv):
    if len(argv) < 5:
        print(__doc__)
        return 2
    port = argv[1]
    baud = int(argv[2])
    out = argv[3]
    marker = argv[4].encode()
    timeout = float(argv[5]) if len(argv) > 5 else 300.0

    ser = serial.Serial(port, baud, timeout=0.2)
    deadline = time.time() + timeout
    start = time.time()
    tail = b""
    found = False
    with open(out, "wb") as f:
        while time.time() < deadline:
            # The gate is one byte. Repeat it briefly so a reset caused by the
            # port open does not swallow the only chance to start the sketch.
            if time.time() - start < 5.0:
                ser.write(b"go\n")
            chunk = ser.read(4096)
            if not chunk:
                continue
            f.write(chunk)
            f.flush()
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            window = tail + chunk
            if marker in window:
                found = True
                break
            tail = window[-len(marker):]
    ser.close()
    if not found:
        print("capture_gate: marker not seen before timeout", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
