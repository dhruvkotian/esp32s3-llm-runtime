#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Send a file to the board's SD card over USB serial.

The host has no SD reader. examples/sd_install/sd_install.ino receives a file
in acknowledged 4 KiB chunks, writes it, and returns the SHA-256 it computed
while writing. A mismatch deletes the partial file on the device.

    tools/sd_install.py --port /dev/ttyACM0 install \\
        models/synthetic48-q8.m8 /sdcard/models/synthetic48-q8.m8

    tools/sd_install.py --port /dev/ttyACM0 sha /sdcard/models/synthetic48-q8.m8
    tools/sd_install.py --port /dev/ttyACM0 ls /sdcard/models
    tools/sd_install.py --port /dev/ttyACM0 mkdir /sdcard/secure
    tools/sd_install.py --port /dev/ttyACM0 rm /sdcard/models/old.m8

Flash the installer sketch first:

    arduino-cli compile --fqbn <fqbn> --library . examples/sd_install
    arduino-cli upload  --fqbn <fqbn> --port /dev/ttyACM0 examples/sd_install
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import sys
import time

try:
    import serial
except ImportError:  # pragma: no cover
    sys.exit("pyserial is required: python3 -m pip install pyserial")

CHUNK = 4096
BAUD = 921600


class Link:
    def __init__(self, port: str, timeout: float = 5.0):
        self.ser = serial.Serial(port, BAUD, timeout=0.2)
        self.deadline = time.time() + timeout

    def close(self) -> None:
        self.ser.close()

    def line(self, timeout: float = 10.0) -> str | None:
        end = time.time() + timeout
        while time.time() < end:
            raw = self.ser.readline()
            if not raw:
                continue
            text = raw.decode("utf-8", "replace").strip()
            if text:
                return text
        return None

    def send(self, text: str) -> None:
        self.ser.write((text + "\n").encode())

    def command(self, text: str, timeout: float = 10.0) -> str:
        self.send(text)
        reply = self.line(timeout)
        if reply is None:
            raise TimeoutError(f"no reply to {text!r}")
        return reply

    def wait_for(self, prefix: str, timeout: float = 10.0) -> str:
        end = time.time() + timeout
        while time.time() < end:
            reply = self.line(max(0.2, end - time.time()))
            if reply is None:
                continue
            if reply.startswith(prefix):
                return reply
            if reply.startswith("ERR"):
                raise RuntimeError(reply)
        raise TimeoutError(f"no {prefix} reply")


def install(link: Link, local: pathlib.Path, remote: str) -> int:
    data = local.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    print(f"local  {local} {len(data)} B sha256={digest}")

    parent = remote.rsplit("/", 1)[0]
    if parent and parent != "/sdcard":
        reply = link.command(f"MKDIR {parent}")
        if not reply.startswith("OK"):
            print(f"FAIL  cannot create {parent}: {reply}", file=sys.stderr)
            return 1

    link.send(f"INSTALL {len(data)} {digest} {remote}")
    reply = link.wait_for("READY", timeout=15.0)
    print(f"device {reply}")

    sent = 0
    t0 = time.time()
    while sent < len(data):
        chunk = data[sent:sent + CHUNK]
        link.send(f"DATA {len(chunk)}")
        link.ser.write(chunk)
        link.ser.flush()
        ack = link.wait_for("ACK", timeout=15.0)
        sent += len(chunk)
        if ack != "ACK":
            raise RuntimeError(f"unexpected acknowledgement {ack!r}")
        if sent % (64 * 1024) == 0 or sent == len(data):
            print(f"  sent {sent}/{len(data)} B", flush=True)

    reply = link.wait_for("OK", timeout=20.0)
    dt = time.time() - t0
    print(f"device {reply} ({len(data) / dt / 1024:.0f} KiB/s)")

    # Read the file back and hash it independently, so the result does not
    # depend on the device's own bookkeeping.
    verify = link.command(f"SHA {remote}", timeout=20.0)
    print(f"verify {verify}")
    parts = verify.split()
    if len(parts) != 3 or parts[2] != digest:
        print("FAIL  read-back hash does not match", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("command", choices=["install", "sha", "ls", "rm", "mkdir",
                                        "ping"])
    ap.add_argument("args", nargs="*")
    ns = ap.parse_args()

    link = Link(ns.port)
    try:
        if ns.command == "install":
            if len(ns.args) != 2:
                ap.error("install takes <local> <remote>")
            return install(link, pathlib.Path(ns.args[0]), ns.args[1])
        if ns.command == "ping":
            print(link.command("PING"))
            return 0
        if ns.command == "sha":
            if len(ns.args) != 1:
                ap.error("sha takes <remote>")
            print(link.command(f"SHA {ns.args[0]}", timeout=20.0))
            return 0
        if ns.command == "ls":
            if len(ns.args) != 1:
                ap.error("ls takes <remote-dir>")
            link.send(f"LS {ns.args[0]}")
            while True:
                reply = link.line(timeout=20.0)
                if reply is None:
                    print("FAIL  no reply", file=sys.stderr)
                    return 1
                print(reply)
                if reply.startswith("OK") or reply.startswith("ERR"):
                    return 0 if reply.startswith("OK") else 1
        if ns.command == "rm":
            if len(ns.args) != 1:
                ap.error("rm takes <remote>")
            print(link.command(f"RM {ns.args[0]}"))
            return 0
        if ns.command == "mkdir":
            if len(ns.args) != 1:
                ap.error("mkdir takes <remote-dir>")
            print(link.command(f"MKDIR {ns.args[0]}"))
            return 0
    finally:
        link.close()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
