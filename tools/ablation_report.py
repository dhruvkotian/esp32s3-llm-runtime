#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarise an moe_ablation capture.

The device app prints one line per run:

    DENSE us=<n> tok_per_s=<f>
    MODE  pkg=<name> mode=<name> run=<n> tile=<bytes> us=<n> tok_per_s=<f> ...
    EXPO  pkg=<name> mode=<name> run=<n> backbone_cipher=<n> ...
    PROF  pkg=<name> mode=<name> run=<n> stage=<name> count=<n> total_us=<n> ...

This tool groups the runs, takes the median of every field and derives the
stage shares and the ablation deltas. It does not modify the capture, and the
capture stays the primary evidence.

    tools/ablation_report.py logs/perf/<stamp>/serial_r*.log
    tools/ablation_report.py --json out.json --md out.md logs/perf/<stamp>/*.log
    tools/ablation_report.py --self-test
"""

import argparse
import glob
import json
import math
import os
import re
import statistics
import sys

MODES = ("full", "plain_tiled", "auth_only", "crypto_nocompute", "read_only")
STAGES = ("read", "read_seek", "read_call", "read_observe",
          "hmac", "hmac_aad", "hmac_setup", "hmac_update", "hmac_finish",
          "hmac_free",
          "aes", "aes_setup", "aes_process", "aes_free",
          "scale_join", "wipe", "matmul", "tile_total", "router", "expert",
          "accum")
# Stages nested inside tile_total. Router and accum run outside it.
TILE_STAGES = ("read", "hmac", "aes", "scale_join", "wipe", "matmul")

MODE_RE = re.compile(
    r"^MODE\s+pkg=(\S+)\s+mode=(\S+)\s+run=(\d+)\s+tile=(\d+)\s+us=(\d+)"
    r"\s+tok_per_s=([\d.]+)\s+route_calls=(\d+)\s+selected=(\d+)"
    r"\s+unselected=(\d+)$")
EXPO_RE = re.compile(
    r"^EXPO\s+pkg=(\S+)\s+mode=(\S+)\s+run=(\d+)\s+backbone_cipher=(\d+)"
    r"\s+expert_cipher=(\d+)\s+expert_plain=(\d+)"
    r"\s+expert_distinct=(\d+)\s+expert_peak=(\d+)$")
PROF_RE = re.compile(
    r"^PROF\s+pkg=(\S+)\s+mode=(\S+)\s+run=(\d+)\s+stage=(\S+)\s+count=(\d+)"
    r"\s+total_us=(\d+)\s+median_us=(\d+)\s+p95_us=(\d+)"
    r"\s+max_us=(\d+)\s+overflow=(\d+)$")
DENSE_RE = re.compile(r"^DENSE\s+us=(\d+)\s+tok_per_s=([\d.]+)$")


def median(values):
    return statistics.median(values) if values else 0


def parse(paths):
    runs = []
    errors = []
    for path in paths:
        dense = None
        modes = {}
        order = []
        qual = []
        done = False
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            for raw in handle:
                line = raw.strip()
                hit = DENSE_RE.match(line)
                if hit:
                    dense = {"us": int(hit.group(1)),
                             "tok_per_s": float(hit.group(2))}
                    continue
                hit = MODE_RE.match(line)
                if hit:
                    key = (hit.group(1), hit.group(2))
                    if key not in modes:
                        modes[key] = {
                            "tile": int(hit.group(4)),
                            "wall_us": [], "tok_per_s": [],
                            "route_calls": int(hit.group(7)),
                            "selected": int(hit.group(8)),
                            "unselected": int(hit.group(9)),
                            "stage": {},
                        }
                        order.append(key)
                    entry = modes[key]
                    entry["wall_us"].append(int(hit.group(5)))
                    entry["tok_per_s"].append(float(hit.group(6)))
                    continue
                hit = EXPO_RE.match(line)
                if hit:
                    key = (hit.group(1), hit.group(2))
                    if key in modes:
                        modes[key]["exposure"] = {
                            "backbone_cipher": int(hit.group(4)),
                            "expert_cipher": int(hit.group(5)),
                            "expert_plain": int(hit.group(6)),
                            "expert_distinct": int(hit.group(7)),
                            "expert_peak": int(hit.group(8)),
                        }
                    continue
                hit = PROF_RE.match(line)
                if hit:
                    key = (hit.group(1), hit.group(2))
                    if key not in modes:
                        continue
                    stage = modes[key]["stage"].setdefault(
                        hit.group(4), {"count": [], "total_us": [],
                                       "median_us": [], "p95_us": [],
                                       "max_us": [], "overflow": []})
                    for name, group in (("count", 5), ("total_us", 6),
                                        ("median_us", 7), ("p95_us", 8),
                                        ("max_us", 9), ("overflow", 10)):
                        stage[name].append(int(hit.group(group)))
                    continue
                if line.startswith("QUAL "):
                    qual.append(line)
                if line == "ABLATION_DONE":
                    done = True
        if dense is None:
            errors.append(f"{path}: no DENSE line")
        if not done:
            errors.append(f"{path}: no ABLATION_DONE line")
        runs.append({"path": path, "dense": dense, "modes": modes,
                     "order": order, "qual": qual})
    return runs, errors


def summarise(runs):
    dense_tps = median([r["dense"]["tok_per_s"] for r in runs
                        if r["dense"]])
    dense_us = median([r["dense"]["us"] for r in runs if r["dense"]])
    packages = {}
    for run in runs:
        for key, entry in run["modes"].items():
            pkg, mode = key
            group = packages.setdefault(pkg, {"tile": entry["tile"],
                                              "modes": {}})
            agg = group["modes"].setdefault(mode, {
                "wall_us": [], "tok_per_s": [], "route_calls": [],
                "selected": [], "unselected": [], "stage": {},
                "exposure": entry.get("exposure")})
            agg["wall_us"] += entry["wall_us"]
            agg["tok_per_s"] += entry["tok_per_s"]
            agg["route_calls"].append(entry["route_calls"])
            agg["selected"].append(entry["selected"])
            agg["unselected"].append(entry["unselected"])
            for name, values in entry["stage"].items():
                stage = agg["stage"].setdefault(
                    name, {field: [] for field in values})
                for field, samples in values.items():
                    stage[field] += samples
    for pkg, group in packages.items():
        for mode, agg in group["modes"].items():
            wall = median(agg["wall_us"])
            tps = median(agg["tok_per_s"])
            agg["wall_us_median"] = wall
            agg["tok_per_s_median"] = tps
            agg["slowdown"] = dense_tps / tps if tps else 0.0
            agg["route_calls"] = median(agg["route_calls"])
            agg["selected"] = median(agg["selected"])
            agg["unselected"] = median(agg["unselected"])
            stages = {}
            for name, values in agg["stage"].items():
                stages[name] = {field: median(samples)
                                for field, samples in values.items()}
                if stages[name]["overflow"]:
                    agg.setdefault("overflow", 0)
                    agg["overflow"] += stages[name]["overflow"]
            agg["stages"] = stages
            tile_total = stages.get("tile_total", {}).get("total_us", 0)
            agg["tile_share_pct"] = (100.0 * tile_total / wall) if wall else 0
            shares = {}
            for name in TILE_STAGES:
                if name in stages and tile_total:
                    shares[name] = 100.0 * stages[name]["total_us"] / tile_total
            agg["tile_stage_share_pct"] = shares
            outside = wall - tile_total
            for name in ("router", "accum"):
                if name in stages:
                    outside -= stages[name]["total_us"]
            agg["outside_tile_us"] = outside
    return {"dense_us": dense_us, "dense_tok_per_s": dense_tps,
            "packages": packages}


def attribution(packages):
    out = {}
    for pkg, group in packages.items():
        modes = group["modes"]
        if "full" not in modes:
            continue
        full = modes["full"]
        row = {
            "wall_us": full["wall_us_median"],
            "tile_us": full["stages"].get("tile_total", {}).get("total_us", 0),
            "tile_share_pct": full["tile_share_pct"],
            "stage_share_pct": full.get("tile_stage_share_pct", {}),
            "outside_tile_us": full["outside_tile_us"],
            "deltas_vs_read_only_us": {},
            "crypto_vs_plain_us": None,
        }
        base = modes.get("read_only", {}).get("wall_us_median", 0)
        for mode, agg in modes.items():
            row["deltas_vs_read_only_us"][mode] = agg["wall_us_median"] - base
        if "plain_tiled" in modes:
            row["crypto_vs_plain_us"] = (
                full["wall_us_median"]
                - modes["plain_tiled"]["wall_us_median"])
        out[pkg] = row
    return out


def control_section(lines, control):
    lines.append("## Uninstrumented performance (profiler off)")
    lines.append("")
    lines.append("The control build compiles `RT_SEC_PROFILE=0` and runs the "
                 "same five modes. These are the headline numbers.")
    lines.append("")
    for pkg in sorted(control["packages"]):
        group = control["packages"][pkg]
        modes = group["modes"]
        lines.append("### %s, %d B tiles" % (pkg, group["tile"]))
        lines.append("")
        lines.append("| Mode | tok/s | Slowdown | Wall ms | "
                     "Added over read-only |")
        lines.append("|---|---:|---:|---:|---:|")
        base = modes.get("read_only", {}).get("wall_us_median", 0)
        for mode in MODES:
            if mode not in modes:
                continue
            agg = modes[mode]
            lines.append("| %s | %.2f | %.1fx | %.0f | +%.0f ms |" % (
                mode, agg["tok_per_s_median"], agg["slowdown"],
                agg["wall_us_median"] / 1000.0,
                (agg["wall_us_median"] - base) / 1000.0))
        lines.append("")


def overhead_section(lines, report, control):
    lines.append("## Instrumentation overhead")
    lines.append("")
    lines.append("The profiled build adds one timestamp pair per event. The "
                 "control build times the same work without it.")
    lines.append("")
    for pkg in sorted(report["packages"]):
        if pkg not in control["packages"]:
            continue
        modes = report["packages"][pkg]["modes"]
        cmodes = control["packages"][pkg]["modes"]
        lines.append("### %s, %d B tiles" % (
            pkg, report["packages"][pkg]["tile"]))
        lines.append("")
        lines.append("| Mode | Profiled tok/s | Control tok/s | "
                     "Overhead ms | Overhead |")
        lines.append("|---|---:|---:|---:|---:|")
        for mode in MODES:
            if mode not in modes or mode not in cmodes:
                continue
            pu = modes[mode]["wall_us_median"]
            cu = cmodes[mode]["wall_us_median"]
            lines.append("| %s | %.2f | %.2f | +%.0f | %.1f%% |" % (
                mode, modes[mode]["tok_per_s_median"],
                cmodes[mode]["tok_per_s_median"],
                (pu - cu) / 1000.0, 100.0 * (pu - cu) / cu if cu else 0))
        lines.append("")


def fine_section(lines, stages):
    groups = (
        ("HMAC", "hmac", ("hmac_aad", "hmac_setup", "hmac_update",
                          "hmac_finish", "hmac_free")),
        ("AES-CTR", "aes", ("aes_setup", "aes_process", "aes_free")),
        ("Payload read", "read", ("read_seek", "read_call", "read_observe")),
    )
    present = [g for g in groups
               if g[1] in stages and any(s in stages for s in g[2])]
    if not present:
        return
    lines.append("#### Fine-grained full-mode breakdown")
    lines.append("")
    lines.append("The sub-stages split each hot call into its setup and work "
                 "parts. Medians are per event; a residual is the whole-call "
                 "total minus the measured sub-stage totals.")
    lines.append("")
    for label, total_name, subs in present:
        total = stages[total_name]
        lines.append("| %s part | Count | Total ms | Median us | p95 us | "
                     "Max us |" % label)
        lines.append("|---|---:|---:|---:|---:|---:|")
        measured = 0
        for name in subs:
            if name not in stages:
                continue
            st = stages[name]
            measured += st["total_us"]
            lines.append("| %s | %d | %.1f | %d | %d | %d |" % (
                name, st["count"], st["total_us"] / 1000.0,
                st["median_us"], st["p95_us"], st["max_us"]))
        residual = total["total_us"] - measured
        lines.append("| other in %s | %d | %.1f | - | - | - |" % (
            total_name, total["count"],
            max(residual, 0) / 1000.0))
        lines.append("")
        lines.append("%s total: %.0f ms over %d calls. Measured sub-stages "
                     "cover %.0f ms (%.1f%%); residual %.1f ms (%.1f%%)."
                     % (label, total["total_us"] / 1000.0, total["count"],
                        measured / 1000.0,
                        100.0 * measured / total["total_us"]
                        if total["total_us"] else 0,
                        max(residual, 0) / 1000.0,
                        100.0 * max(residual, 0) / total["total_us"]
                        if total["total_us"] else 0))
        lines.append("")


def markdown(report, sources, control=None, control_sources=None):
    lines = []
    lines.append("# M2/M3 performance attribution")
    lines.append("")
    lines.append("Derived from %d profiled capture(s):" % len(sources))
    lines.append("")
    for path in sources:
        lines.append("- `%s`" % path)
    if control and control_sources:
        lines.append("")
        lines.append("and %d control capture(s):" % len(control_sources))
        lines.append("")
        for path in control_sources:
            lines.append("- `%s`" % path)
    lines.append("")
    lines.append("Dense resident reference: %.2f tok/s (%.0f us per 16 tokens)."
                 % (report["dense_tok_per_s"], report["dense_us"]))
    lines.append("")
    if control:
        control_section(lines, control)
        overhead_section(lines, report, control)
    lines.append("## Stage attribution (profiler on)")
    lines.append("")
    lines.append("Absolute stage times include the instrumentation. Use the "
                 "shares and the ranking, and take wall times from the "
                 "control build above.")
    lines.append("")
    for pkg in sorted(report["packages"]):
        group = report["packages"][pkg]
        modes = group["modes"]
        lines.append("### %s, %d B tiles" % (pkg, group["tile"]))
        lines.append("")
        lines.append("| Mode | tok/s | Wall ms | Tile ms | "
                     "Tile share | Read | HMAC | AES | Wipe | Matmul |")
        lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for mode in MODES:
            if mode not in modes:
                continue
            agg = modes[mode]
            share = agg.get("tile_stage_share_pct", {})
            lines.append(
                "| %s | %.2f | %.0f | %.0f | %.1f%% | %.1f%% | "
                "%.1f%% | %.1f%% | %.1f%% | %.1f%% |" % (
                    mode, agg["tok_per_s_median"],
                    agg["wall_us_median"] / 1000.0,
                    agg["stages"].get("tile_total", {}).get("total_us", 0)
                    / 1000.0,
                    agg.get("tile_share_pct", 0),
                    share.get("read", 0), share.get("hmac", 0),
                    share.get("aes", 0), share.get("wipe", 0),
                    share.get("matmul", 0)))
        lines.append("")
        full = modes.get("full")
        if full:
            stages = full["stages"]
            lines.append("| Full-mode stage | Count | Total ms | Median us | "
                         "p95 us | Max us |")
            lines.append("|---|---:|---:|---:|---:|---:|")
            for name in STAGES:
                if name not in stages:
                    continue
                stage = stages[name]
                lines.append("| %s | %d | %.0f | %d | %d | %d |" % (
                    name, stage["count"], stage["total_us"] / 1000.0,
                    stage["median_us"], stage["p95_us"], stage["max_us"]))
            lines.append("")
            lines.append("Time outside tile fetch, router and accumulation: "
                         "%.0f ms (attention, sampling and fixed overhead)."
                         % (full["outside_tile_us"] / 1000.0))
            lines.append("")
            fine_section(lines, stages)
        base = modes.get("read_only")
        if base:
            lines.append("| Mode | Added over read-only (instrumented) |")
            lines.append("|---|---:|")
            for mode in MODES:
                if mode not in modes:
                    continue
                lines.append("| %s | +%.0f ms |" % (
                    mode,
                    (modes[mode]["wall_us_median"]
                     - base["wall_us_median"]) / 1000.0))
            lines.append("")
    return "\n".join(lines)


def self_test():
    sample = [
        "DENSE us=1000 tok_per_s=100.00",
        "MODE  pkg=p mode=full run=1 tile=4096 us=10000 tok_per_s=10.00 "
        "route_calls=1 selected=1 unselected=1",
        "PROF  pkg=p mode=full run=1 stage=hmac count=2 total_us=500 "
        "median_us=250 p95_us=300 max_us=350 overflow=0",
        "PROF  pkg=p mode=full run=1 stage=tile_total count=1 total_us=800 "
        "median_us=800 p95_us=800 max_us=800 overflow=0",
        "ABLATION_DONE",
    ]
    runs, errors = parse_lines(sample, "self")
    assert not errors, errors
    summary = summarise(runs)
    assert summary["dense_tok_per_s"] == 100.0
    agg = summary["packages"]["p"]["modes"]["full"]
    assert agg["tok_per_s_median"] == 10.0
    assert agg["slowdown"] == 10.0
    assert agg["tile_stage_share_pct"]["hmac"] == 62.5
    print("ablation report self-test passed")
    return 0


def parse_lines(lines, path):
    # The self-test reuses the parser without touching the filesystem.
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as tmp:
        tmp.write("\n".join(lines) + "\n")
        name = tmp.name
    try:
        return parse([name])
    finally:
        os.unlink(name)


def expand(paths):
    out = []
    for path in paths:
        if os.path.isdir(path):
            out.extend(sorted(glob.glob(os.path.join(path, "serial_r*.log"))))
        else:
            out.append(path)
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", nargs="*", help="log files or a directory")
    parser.add_argument("--control", help="profiler-off capture directory")
    parser.add_argument("--json", help="write the derived JSON here")
    parser.add_argument("--md", help="write the derived Markdown here")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()
    paths = expand(args.captures)
    if not paths:
        parser.print_usage(sys.stderr)
        return 2
    runs, errors = parse(paths)
    bad = [line for run in runs for line in run["qual"]
           if "token equivalence" in line and "PASS" not in line]
    if errors or bad:
        for error in errors:
            print("error:", error, file=sys.stderr)
        for line in bad:
            print("error: unexpected qualification:", line, file=sys.stderr)
        return 1
    report = summarise(runs)
    report["attribution"] = attribution(report["packages"])
    report["sources"] = [run["path"] for run in runs]
    for pkg, group in report["packages"].items():
        for mode, agg in group["modes"].items():
            if agg.get("overflow"):
                print("error: %s/%s profiler overflow" % (pkg, mode),
                      file=sys.stderr)
                return 1
    control = None
    control_sources = None
    if args.control:
        cpaths = expand([args.control])
        if not cpaths:
            print("error: no control captures", file=sys.stderr)
            return 1
        cruns, cerrors = parse(cpaths)
        cbad = [line for run in cruns for line in run["qual"]
                if "token equivalence" in line and "PASS" not in line]
        if cerrors or cbad:
            for error in cerrors:
                print("error:", error, file=sys.stderr)
            for line in cbad:
                print("error: unexpected qualification:", line,
                      file=sys.stderr)
            return 1
        control = summarise(cruns)
        control["attribution"] = attribution(control["packages"])
        control["sources"] = [run["path"] for run in cruns]
        control_sources = control["sources"]
        report["control"] = control
    text = markdown(report, report["sources"], control, control_sources)
    if args.md:
        with open(args.md, "w", encoding="utf-8") as handle:
            handle.write(text + "\n")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=2, sort_keys=True)
            handle.write("\n")
    if not args.md and not args.json:
        sys.stdout.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
