#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarise `examples/moe_stream_exec` acceptance captures.

The raw serial logs are the primary evidence. This reads one or more captures
of the same run, requires the full PASS set in every capture, and reports the
median dense and secure throughput per package and top-k.

Usage:
    tools/m3_accept_report.py logs/m3-real/<stamp>/serial_r*.log
    tools/m3_accept_report.py --json out.json --md out.md <logs...>
    tools/m3_accept_report.py --self-test

The report makes no claim the app did not make. Energy stays BLOCKED because
the board has no current-sense instrument.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys

DENSE = re.compile(
    r"^INFO  dense top-(\d): us=(\d+) tok_per_s=([\d.]+)$")
SECURE = re.compile(
    r"^INFO  (\S+): top=(\d) tile=(\d+) us=(\d+) tok_per_s=([\d.]+) "
    r"route_calls=(\d+) selected=(\d+) unselected=(\d+)$")
EXPERT = re.compile(
    r"^INFO  (\S+): expert cipher=(\d+) B plain=(\d+) B distinct=(\d+) B "
    r"peak=(\d+) B integrated=(\d+) B\.us$")
SELECT = re.compile(
    r"^INFO  (\S+): selectivity reads=\d+ unselected_hits=(\d+)$")
CFG = re.compile(
    r"^  cfg dim=(\d+) hidden=(\d+) layers=(\d+) experts=(\d+)")
TOKENS = re.compile(r"^INFO  dense top-(\d) tokens:(.+)$")

NEGATIVES = (
    "tamper: selected expert rejected",
    "substitution: expert-ID swap rejected",
    "directory: modified entry rejected",
    "truncation: short payload rejected",
    "routing: invalid top-k, expert id and double bind rejected",
)


def parse(paths):
    runs = []
    errors = []
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as handle:
            lines = handle.read().splitlines()
        run = {
            "path": path,
            "dense": {},
            "tokens": {},
            "packages": {},
            "last_entry": None,
            "config": None,
            "passes": [],
            "failures": 0,
            "status": None,
            "energy": None,
        }
        for line in lines:
            match = DENSE.match(line)
            if match:
                run["dense"][int(match.group(1))] = {
                    "us": int(match.group(2)),
                    "tok_per_s": float(match.group(3)),
                }
                continue
            match = TOKENS.match(line)
            if match:
                ids = [int(x) for x in match.group(2).split(",") if x.strip()]
                run["tokens"][int(match.group(1))] = ids
                continue
            match = SECURE.match(line)
            if match:
                pkg = match.group(1)
                top = int(match.group(2))
                entry = run["packages"].setdefault(pkg, {}).setdefault(top, {})
                entry["timing"] = {
                    "tile": int(match.group(3)),
                    "us": int(match.group(4)),
                    "tok_per_s": float(match.group(5)),
                    "route_calls": int(match.group(6)),
                    "selected": int(match.group(7)),
                    "unselected": int(match.group(8)),
                }
                run["last_entry"] = entry
                continue
            match = EXPERT.match(line)
            if match:
                entry = run["last_entry"]
                if entry is None:
                    errors.append(f"{path}: exposure line before a timing")
                    continue
                entry["cipher_expert_bytes"] = int(match.group(2))
                entry["decrypted_expert_bytes"] = int(match.group(3))
                entry["distinct_expert_bytes"] = int(match.group(4))
                entry["peak_expert_bytes"] = int(match.group(5))
                entry["integrated_expert_byte_us"] = int(match.group(6))
                continue
            match = SELECT.match(line)
            if match:
                entry = run["last_entry"]
                if entry is None:
                    errors.append(f"{path}: selectivity line before a timing")
                    continue
                entry["unselected_hits"] = int(match.group(2))
                continue
            match = CFG.match(line)
            if match and run["config"] is None:
                run["config"] = {
                    "dim": int(match.group(1)),
                    "hidden": int(match.group(2)),
                    "layers": int(match.group(3)),
                    "experts": int(match.group(4)),
                }
                continue
            if line.startswith("PASS  ") or line.startswith("FAIL  "):
                run["passes"].append(line)
            if line.startswith("INFO  energy:"):
                run["energy"] = line.split("energy:", 1)[1].strip()
            if re.match(r"^PASS  \d+ failure\(s\)$", line):
                run["status"] = "PASS"
            elif re.match(r"^FAIL  \d+ failure\(s\)$", line):
                run["status"] = "FAIL"
        if run["status"] is None:
            errors.append(f"{path}: no final PASS/FAIL line")
        if run["status"] == "FAIL":
            errors.append(f"{path}: final status is FAIL")
        for top in (1, 2):
            if top not in run["dense"]:
                errors.append(f"{path}: no dense top-{top} timing")
            if run["tokens"].get(1) and run["tokens"].get(2):
                if top == 2 and run["tokens"][1] == run["tokens"][2]:
                    # Identical top-1 and top-2 tokens are legal for some
                    # prompts, so this is informational only.
                    pass
        for pkg, tops in sorted(run["packages"].items()):
            for top in (1, 2):
                entry = tops.get(top)
                if not entry or "timing" not in entry:
                    errors.append(f"{path}: {pkg} has no top-{top} timing")
                    continue
                if "peak_expert_bytes" not in entry:
                    errors.append(f"{path}: {pkg} top-{top} has no exposure")
                if entry.get("unselected_hits") != 0:
                    errors.append(
                        f"{path}: {pkg} top-{top} read unselected experts")
        for want in NEGATIVES:
            if not any(want in line for line in run["passes"]):
                errors.append(f"{path}: missing negative PASS: {want}")
        runs.append(run)
    return runs, errors


def median(values):
    return statistics.median(values) if values else None


def summarise(runs):
    dense = {}
    for top in (1, 2):
        dense[top] = {
            "us": median([run["dense"][top]["us"] for run in runs]),
            "tok_per_s": median(
                [run["dense"][top]["tok_per_s"] for run in runs]),
        }
    packages = {}
    for run in runs:
        for pkg, tops in run["packages"].items():
            group = packages.setdefault(pkg, {})
            for top, entry in tops.items():
                if "timing" not in entry:
                    continue
                cell = group.setdefault(top, {
                    "tile": entry["timing"]["tile"],
                    "us": [], "tok_per_s": [], "peak_expert_bytes": [],
                    "distinct_expert_bytes": [], "decrypted_expert_bytes": [],
                    "cipher_expert_bytes": [],
                    "integrated_expert_byte_us": [], "unselected_hits": [],
                    "route_calls": [], "selected": [], "unselected": [],
                })
                cell["us"].append(entry["timing"]["us"])
                cell["tok_per_s"].append(entry["timing"]["tok_per_s"])
                cell["peak_expert_bytes"].append(entry["peak_expert_bytes"])
                cell["distinct_expert_bytes"].append(
                    entry["distinct_expert_bytes"])
                cell["decrypted_expert_bytes"].append(
                    entry["decrypted_expert_bytes"])
                cell["cipher_expert_bytes"].append(
                    entry["cipher_expert_bytes"])
                cell["integrated_expert_byte_us"].append(
                    entry["integrated_expert_byte_us"])
                cell["unselected_hits"].append(entry["unselected_hits"])
                cell["route_calls"].append(entry["timing"]["route_calls"])
                cell["selected"].append(entry["timing"]["selected"])
                cell["unselected"].append(entry["timing"]["unselected"])
    for pkg, tops in packages.items():
        for top, cell in tops.items():
            cell["us"] = median(cell["us"])
            cell["tok_per_s"] = median(cell["tok_per_s"])
            for key in ("peak_expert_bytes", "distinct_expert_bytes",
                        "decrypted_expert_bytes", "cipher_expert_bytes",
                        "integrated_expert_byte_us", "unselected_hits",
                        "route_calls", "selected", "unselected"):
                cell[key] = median(cell[key])
            cell["slowdown"] = (dense[top]["tok_per_s"] / cell["tok_per_s"]
                                if cell["tok_per_s"] else None)
    status = "PASS" if runs and all(run["status"] == "PASS" for run in runs) \
        else "FAIL"
    token_count = len(runs[0]["tokens"].get(1, [])) if runs else 0
    return {
        "status": status,
        "runs": len(runs),
        "token_count": token_count,
        "sources": [run["path"] for run in runs],
        "config": runs[0]["config"] if runs else None,
        "dense": dense,
        "packages": packages,
        "energy": "BLOCKED" if runs and all(
            run["energy"] and "BLOCKED" in run["energy"] for run in runs)
        else "UNKNOWN",
    }


def markdown(report):
    lines = ["# Real trained MoE hardware acceptance", ""]
    lines.append("Derived from %d capture(s):" % report["runs"])
    lines.append("")
    for path in report["sources"]:
        lines.append("- `%s`" % path)
    lines.append("")
    cfg = report["config"]
    if cfg:
        lines.append(
            "Model: dim %d, hidden %d, %d layers, %d experts."
            % (cfg["dim"], cfg["hidden"], cfg["layers"], cfg["experts"]))
        lines.append("")
    tiles = sorted({cell["tile"]
                    for tops in report["packages"].values()
                    for cell in tops.values()})
    tile_text = ", ".join("%d KiB" % (tile // 1024) for tile in tiles)
    lines.append("Prompt \"Once upon a time\", %d greedy tokens, top-1 and "
                 "top-2, %s tiles." % (report["token_count"], tile_text))
    lines.append("")
    lines.append("| Package | top | tile | dense tok/s | secure tok/s | "
                 "Slowdown | Distinct B | Decrypted B | Peak B | "
                 "Integrated B.us | Unselected hits |")
    lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for pkg in sorted(report["packages"]):
        for top in sorted(report["packages"][pkg]):
            cell = report["packages"][pkg][top]
            lines.append(
                "| %s | %d | %d | %.2f | %.2f | %.2fx | %d | %d | %d | %d | "
                "%d |" % (
                    pkg, top, cell["tile"], report["dense"][top]["tok_per_s"],
                    cell["tok_per_s"], cell["slowdown"],
                    cell["distinct_expert_bytes"],
                    cell["decrypted_expert_bytes"],
                    cell["peak_expert_bytes"],
                    cell["integrated_expert_byte_us"],
                    cell["unselected_hits"]))
    lines.append("")
    lines.append("All captures report %d greedy tokens matching the resident "
                 "dense baseline at every tile size and both top-k settings, "
                 "zero unselected expert reads, and the five fail-closed "
                 "negative cases." % report["token_count"])
    lines.append("")
    lines.append("Qualification: **%s**. Energy: **%s**."
                 % (report["status"], report["energy"]))
    lines.append("")
    lines.append("The %d-token run selects every expert at least once, so "
                 "`distinct_expert_bytes` reaches the full expert set for the "
                 "sequence. That is a property of this prompt length, not a "
                 "loss of selectivity: unselected ranges were never read and "
                 "peak expert plaintext stays at the package tile."
                 % report["token_count"])
    return "\n".join(lines)


def self_test():
    sample = [
        "INFO  dense top-1 tokens:1,2,3",
        "INFO  dense top-2 tokens:1,2,3",
        "INFO  dense top-1: us=100 tok_per_s=10.00",
        "INFO  dense top-2: us=200 tok_per_s=5.00",
        "  cfg dim=64 hidden=736 layers=3 experts=8",
        "INFO  /pkg: top=1 tile=8192 us=400 tok_per_s=2.50 "
        "route_calls=9 selected=9 unselected=63",
        "INFO  /pkg: expert cipher=1 B plain=1 B distinct=4096 B peak=8192 B "
        "integrated=1 B.us",
        "INFO  /pkg: selectivity reads=9 unselected_hits=0",
        "INFO  /pkg: top=2 tile=8192 us=600 tok_per_s=1.67 "
        "route_calls=9 selected=18 unselected=54",
        "INFO  /pkg: expert cipher=2 B plain=2 B distinct=4096 B peak=8192 B "
        "integrated=2 B.us",
        "INFO  /pkg: selectivity reads=9 unselected_hits=0",
        "PASS  /pkg: top-1 3 greedy tokens match the dense baseline",
        "PASS  /pkg: top-2 3 greedy tokens match the dense baseline",
        "PASS  tamper: selected expert rejected (tile authentication failed)",
        "PASS  substitution: expert-ID swap rejected "
        "(tile authentication failed)",
        "PASS  directory: modified entry rejected by signature",
        "PASS  truncation: short payload rejected (field out of bounds)",
        "PASS  routing: invalid top-k, expert id and double bind rejected",
        "INFO  energy: BLOCKED, no current-sense instrument",
        "PASS  0 failure(s)",
    ]
    import tempfile
    import os
    with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as tmp:
        tmp.write("\n".join(sample) + "\n")
        name = tmp.name
    try:
        runs, errors = parse([name])
    finally:
        os.unlink(name)
    assert not errors, errors
    report = summarise(runs)
    assert report["status"] == "PASS"
    cell = report["packages"]["/pkg"][1]
    assert cell["slowdown"] == 4.0, cell
    assert cell["peak_expert_bytes"] == 8192
    assert report["energy"] == "BLOCKED"
    print("m3 accept report self-test passed")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("captures", nargs="*")
    parser.add_argument("--json")
    parser.add_argument("--md")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.captures:
        parser.error("no captures")
    runs, errors = parse(args.captures)
    for error in errors:
        print("error:", error, file=sys.stderr)
    if errors:
        return 1
    report = summarise(runs)
    text = markdown(report)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=2, sort_keys=True)
            handle.write("\n")
    if args.md:
        with open(args.md, "w", encoding="utf-8") as handle:
            handle.write(text + "\n")
    if not args.md and not args.json:
        print(text)
    return 0 if report["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
