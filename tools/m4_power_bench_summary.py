#!/usr/bin/env python3
"""Summarise an H2 step 10 power-interruption capture.

Reads <capture>.markers, which the capture helper writes alongside the raw
serial capture. Each LOST event is paired with the write-intent marker and the
first resume line printed by the next boot, and every cut is classified:

  IN-WRITE         the intent names the write that was in flight, so the cut
                   landed between the intent commit and the record commit
  between-commits  the intent names a write that had already committed
  no-write-window  the boot did not reach its first write (reset or re-cut)

Only INTENT lines that follow a LOST are considered, so buffered output from
before the capture started cannot be mistaken for a cut.

Usage:
    m4_power_bench_summary.py /path/to/capture.txt
"""
import argparse
import os
import re
import sys

INTENT_RE = re.compile(r"seq=(\d+) ns=(\d+) target=(\d+)")
RESUME_RE = re.compile(r"ns=(\S+) target=(\d+) intent_match=(\d)")
STATE_RE = re.compile(
    r"ns=(\S+) cycle=\d+ state=(\S+?)\((\d+)\) counter=(\d+)")
DONE_RE = re.compile(r"seq=(\d+) status=(\S+) committed=(\d)")


def parse(markers_path):
    events = []
    with open(markers_path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if not line[:1].isdigit():
                continue
            stamp, body = line.split(" ", 1)
            body = body.strip()
            if body == "LOST":
                events.append(("LOST", float(stamp), None))
            elif body.startswith("PWR INTENT"):
                m = INTENT_RE.search(body)
                if m:
                    events.append(("INTENT", float(stamp), m.groups()))
            elif "resume-first" in body:
                m = RESUME_RE.search(body)
                if m:
                    events.append(("RESUME", float(stamp), m.groups()))
            elif body.startswith("PWR ns="):
                m = STATE_RE.search(body)
                if m:
                    events.append(("STATE", float(stamp), m.groups()))
            elif body.startswith("PWR done"):
                m = DONE_RE.search(body)
                if m:
                    events.append(("DONE", float(stamp), m.groups()))
    return events


def cuts(events):
    found = []
    for i, event in enumerate(events):
        if event[0] != "LOST":
            continue
        intent = resume = retained = done = None
        for later in events[i + 1:]:
            if later[0] == "LOST":
                break
            if later[0] == "INTENT" and intent is None:
                intent = later[2]
            elif later[0] == "RESUME" and intent and resume is None:
                resume = later[2]
            elif later[0] == "STATE" and intent and retained is None:
                if later[2][1] != "production_active":
                    retained = later[2]
            elif later[0] == "DONE" and resume and done is None:
                done = later[2]
        found.append((intent, resume, retained, done))
    return found


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    args = ap.parse_args()

    markers = args.capture + ".markers"
    if not os.path.exists(markers):
        markers = os.path.splitext(args.capture)[0] + ".markers"
    events = parse(markers)
    found = cuts(events)

    in_write = 0
    print(f"{'#':>3} {'intent':>10} {'resumed':>14} {'m':>2} "
          f"{'retained':>26} verdict")
    for n, (intent, resume, retained, done) in enumerate(found, 1):
        ist = f"b{int(intent[1]):02d}/t{intent[2]}" if intent else "-"
        rst = f"{resume[0].split('-')[-1]}/t{resume[1]}" if resume else "-"
        match = resume[2] if resume else "-"
        ret = (f"{retained[0].split('-')[-1]}:{retained[1]} "
               f"c={retained[3]}") if retained else "-"
        if match == "1":
            verdict = "IN-WRITE"
            in_write += 1
        elif resume is None:
            verdict = "no-write-window"
        else:
            verdict = "between-commits"
        print(f"{n:>3} {ist:>10} {rst:>14} {match:>2} {ret:>26} {verdict}")

    print(f"\ncuts={len(found)} in_write={in_write} "
          f"between_or_outside={len(found) - in_write}")
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
