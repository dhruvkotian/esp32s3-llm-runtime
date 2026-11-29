#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarise a mem_bench capture.

The sketch prints one `S` line per sample:

    S <backend> <pattern> <bytes> <align> <pass> <us>

This tool groups the samples, reports median, p95 and worst latency, and
derives effective throughput. It does not modify the capture.

    tools/bench_summary.py logs/hw/mem_bench_2026-11-29.log
    tools/bench_summary.py --self-test
"""

import math
import sys
from collections import defaultdict

FIELDS = ("backend", "pattern", "bytes", "align", "pass")


def parse(lines):
    groups = defaultdict(list)
    mem = []
    parts = []
    other = []
    for raw in lines:
        line = raw.strip()
        if line.startswith("S "):
            parts_line = line.split()
            if len(parts_line) != 7:
                continue
            _, backend, pattern, size, align, phase, us = parts_line
            try:
                key = (backend, pattern, int(size), align, phase)
                groups[key].append(int(us))
            except ValueError:
                continue
        elif line.startswith("MEM "):
            mem.append(line)
        elif line.startswith("PART "):
            parts.append(line)
        elif line.startswith(("KV ", "MOE ", "RT ", "SD ", "FLASH ", "sizes ",
                              "arduino_core", "MEM_BENCH")):
            other.append(line)
    return groups, mem, parts, other


def percentile(values, pct):
    if not values:
        return 0
    ordered = sorted(values)
    rank = max(1, math.ceil(pct / 100.0 * len(ordered)))
    return ordered[rank - 1]


def summarise(groups):
    rows = []
    for key in sorted(groups, key=lambda k: (k[0], k[1], k[2], k[3], k[4])):
        samples = groups[key]
        median = percentile(samples, 50)
        rows.append({
            "backend": key[0],
            "pattern": key[1],
            "bytes": key[2],
            "align": key[3],
            "pass": key[4],
            "n": len(samples),
            "min": min(samples),
            "median": median,
            "p95": percentile(samples, 95),
            "max": max(samples),
            "mb_s": key[2] / median if median else 0.0,
        })
    return rows


def markdown(rows, mem, parts, other):
    out = []
    out.append("### Storage samples")
    out.append("")
    out.append("| Backend | Pattern | Bytes | Align | Pass | n | median us | "
               "p95 us | max us | median MB/s |")
    out.append("|---|---|---:|---|---|---:|---:|---:|---:|---:|")
    for r in rows:
        out.append("| {backend} | {pattern} | {bytes} | {align} | {pass} | "
                   "{n} | {median} | {p95} | {max} | {mb_s:.2f} |".format(**r))
    if mem:
        out.append("")
        out.append("### Memory phases")
        out.append("")
        out.append("| Phase | int free | int largest | int min free | "
                   "psram free | psram largest | psram min free | dma largest | "
                   "stack free |")
        out.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|")
        for line in mem:
            kv = {}
            for token in line.split()[2:]:
                if "=" in token:
                    k, v = token.split("=", 1)
                    kv[k] = v
            out.append("| {} | {} | {} | {} | {} | {} | {} | {} | {} |".format(
                line.split()[1], kv.get("int_free", ""),
                kv.get("int_largest", ""), kv.get("int_min_free", ""),
                kv.get("psram_free", ""), kv.get("psram_largest", ""),
                kv.get("psram_min_free", ""), kv.get("dma_largest", ""),
                kv.get("stack_free", "")))
    if parts:
        out.append("")
        out.append("### Partitions")
        out.append("")
        out.append("| Label | Type | Subtype | Address | Size |")
        out.append("|---|---:|---:|---:|---:|")
        for line in parts:
            kv = {}
            for token in line.split()[1:]:
                if "=" in token:
                    k, v = token.split("=", 1)
                    kv[k] = v
            out.append("| {} | {} | {} | {} | {} |".format(
                kv.get("label", ""), kv.get("type", ""), kv.get("subtype", ""),
                kv.get("addr", ""), kv.get("size", "")))
    if other:
        out.append("")
        out.append("### Runtime")
        out.append("")
        out.append("```")
        out.extend(other)
        out.append("```")
    return "\n".join(out) + "\n"


def self_test():
    lines = [
        "S sd rand 4096 aligned first 100",
        "S sd rand 4096 aligned first 200",
        "S sd rand 4096 aligned first 1000",
        "S flashmap seq 8192 aligned first 50",
        "not a sample",
    ]
    groups, _, _, _ = parse(lines)
    rows = summarise(groups)
    assert len(rows) == 2
    sd = [r for r in rows if r["backend"] == "sd"][0]
    assert sd["n"] == 3
    assert sd["median"] == 200
    assert sd["p95"] == 1000
    assert sd["max"] == 1000
    # Throughput is derived from the median, not the mean, so one slow sample
    # does not move the headline number.
    assert abs(sd["mb_s"] - 4096 / 200.0) < 1e-9
    print("bench summary self-test passed")
    return 0


def main(argv):
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    if len(argv) != 2:
        print(__doc__)
        return 2
    with open(argv[1], "r", encoding="utf-8", errors="replace") as f:
        groups, mem, parts, other = parse(f)
    if not groups:
        print("no S samples in", argv[1], file=sys.stderr)
        return 1
    sys.stdout.write(markdown(summarise(groups), mem, parts, other))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
