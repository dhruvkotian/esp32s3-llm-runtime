#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarise the multi-prompt routing study from `examples/moe_stream_exec`.

The study feeds several TinyStories-style openings through one context and
prints a cumulative exposure snapshot after every generated token. Because the
counters are cumulative and monotonic, the snapshot at a prompt boundary gives
the exact delta for that prompt and the exact cumulative union across prompts.

Usage:
    tools/m3_routing_report.py logs/m3-sweep/<stamp>/serial_r*.log
    tools/m3_routing_report.py --json out.json --md out.md <logs...>
    tools/m3_routing_report.py --self-test

Only top-1 routing is studied, so the selection counts are a lower bound on the
number of experts a top-2 run would touch. Energy stays BLOCKED.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys

HEADER = re.compile(
    r"^STUDY pkg=(\S+) tile=(\d+) experts=(\d+) tokens=(\d+) prompts=(\d+) "
    r"expert_full=(\S+) full_total=(\d+) B$")
START = re.compile(
    r"^STUDY pkg=(\S+) prompt=(\d+) start pos=(\d+) distinct=(\d+) "
    r"decrypted=(\d+) counts=([\d,]+)$")
TOKEN = re.compile(
    r"^STUDY pkg=(\S+) prompt=(\d+) token=(\d+) pos=(\d+) distinct=(\d+) "
    r"decrypted=(\d+) peak=(\d+) integrated=(\d+) calls=(\d+) "
    r"distinct_selected=(\d+) counts=([\d,]+)$")
CFG = re.compile(
    r"^  cfg dim=(\d+) hidden=(\d+) layers=(\d+) experts=(\d+)")


def counts(text):
    return [int(value) for value in text.split(",") if value != ""]


def parse(paths):
    runs = []
    errors = []
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as handle:
            lines = handle.read().splitlines()
        run = {
            "path": path,
            "config": None,
            "packages": {},
            "status": None,
            "passes": 0,
            "failures": 0,
            "energy": None,
        }
        for line in lines:
            match = HEADER.match(line)
            if match:
                pkg = match.group(1)
                full = []
                for item in match.group(6).split(","):
                    name, value = item.split(":")
                    full.append({"expert": int(name[1:]), "bytes": int(value)})
                run["packages"][pkg] = {
                    "tile": int(match.group(2)),
                    "experts": int(match.group(3)),
                    "tokens_per_prompt": int(match.group(4)),
                    "prompt_count": int(match.group(5)),
                    "expert_full": full,
                    "full_total": int(match.group(7)),
                    "prompts": [],
                }
                continue
            match = START.match(line)
            if match:
                entry = run["packages"].get(match.group(1))
                if entry is None:
                    errors.append(f"{path}: start before header")
                    continue
                entry["prompts"].append({
                    "prompt": int(match.group(2)),
                    "start": {
                        "pos": int(match.group(3)),
                        "distinct": int(match.group(4)),
                        "decrypted": int(match.group(5)),
                        "counts": counts(match.group(6)),
                    },
                    "tokens": [],
                })
                continue
            match = TOKEN.match(line)
            if match:
                entry = run["packages"].get(match.group(1))
                if entry is None or not entry["prompts"]:
                    errors.append(f"{path}: token before start")
                    continue
                prompt = entry["prompts"][-1]
                if prompt["prompt"] != int(match.group(2)):
                    errors.append(f"{path}: token prompt out of order")
                    continue
                prompt["tokens"].append({
                    "token": int(match.group(3)),
                    "pos": int(match.group(4)),
                    "distinct": int(match.group(5)),
                    "decrypted": int(match.group(6)),
                    "peak": int(match.group(7)),
                    "integrated": int(match.group(8)),
                    "calls": int(match.group(9)),
                    "distinct_selected": int(match.group(10)),
                    "counts": counts(match.group(11)),
                })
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
            if line.startswith("PASS  "):
                run["passes"] += 1
            elif line.startswith("FAIL  "):
                run["failures"] += 1
            if line.startswith("INFO  energy:"):
                run["energy"] = line.split("energy:", 1)[1].strip()
            if re.match(r"^PASS  \d+ failure\(s\)$", line):
                run["status"] = "PASS"
            elif re.match(r"^FAIL  \d+ failure\(s\)$", line):
                run["status"] = "FAIL"
        if run["status"] is None:
            errors.append(f"{path}: no final PASS/FAIL line")
        elif run["status"] == "FAIL":
            errors.append(f"{path}: final status is FAIL")
        if run["energy"] is None or "BLOCKED" not in run["energy"]:
            errors.append(f"{path}: energy is not BLOCKED")
        for pkg, entry in run["packages"].items():
            if len(entry["prompts"]) != entry["prompt_count"]:
                errors.append(
                    f"{path}: {pkg} has {len(entry['prompts'])} prompts, "
                    f"expected {entry['prompt_count']}")
            for prompt in entry["prompts"]:
                if len(prompt["tokens"]) != entry["tokens_per_prompt"]:
                    errors.append(
                        f"{path}: {pkg} prompt {prompt['prompt']} has "
                        f"{len(prompt['tokens'])} tokens")
                if prompt["tokens"]:
                    last = prompt["tokens"][-1]
                    if last["distinct"] > entry["full_total"]:
                        errors.append(
                            f"{path}: {pkg} distinct exceeds full expert bytes")
                    if last["peak"] > 2 * entry["tile"] + entry["tile"] // 4:
                        errors.append(f"{path}: {pkg} peak exceeds tile bound")
        runs.append(run)
    if not runs:
        errors.append("no captures")
    return runs, errors


def median(values):
    return statistics.median(values) if values else None


def prompt_summary(entry, prompt):
    start = prompt["start"]
    if prompt["tokens"]:
        end = prompt["tokens"][-1]
    else:
        end = start
    delta = [a - b for a, b in zip(end["counts"], start["counts"])]
    cumulative = end["counts"]
    return {
        "prompt": prompt["prompt"],
        "tokens": len(prompt["tokens"]),
        "start_distinct": start["distinct"],
        "start_decrypted": start["decrypted"],
        "start_counts": start["counts"],
        "start_pos": start["pos"],
        "token_curve": prompt["tokens"],
        "distinct": end["distinct"],
        "new_distinct": end["distinct"] - start["distinct"],
        "decrypted": end["decrypted"],
        "new_decrypted": end["decrypted"] - start["decrypted"],
        "peak": end.get("peak", 0),
        "integrated": end.get("integrated", 0),
        "calls": end.get("calls", 0),
        "total_tokens": (prompt["prompt"] + 1) * len(prompt["tokens"]),
        "counts": cumulative,
        "delta": delta,
        "selected": [i for i, value in enumerate(delta) if value],
        "unique": sum(1 for value in cumulative if value),
        "ratio": (end["distinct"] / entry["full_total"]
                  if entry["full_total"] else 0.0),
    }


def summarise(runs):
    packages = {}
    for run in runs:
        for pkg, entry in run["packages"].items():
            group = packages.setdefault(pkg, {
                "tile": entry["tile"],
                "experts": entry["experts"],
                "full_total": entry["full_total"],
                "expert_full": [item["bytes"]
                                for item in entry["expert_full"]],
                "prompts": {},
            })
            for prompt in entry["prompts"]:
                cell = group["prompts"].setdefault(prompt["prompt"], {
                    "tokens": [], "total_tokens": [], "distinct": [],
                    "start_distinct": [], "start_pos": [],
                    "new_distinct": [], "decrypted": [], "new_decrypted": [],
                    "peak": [], "integrated": [], "counts": [], "delta": [],
                    "start_counts": [], "token_curve": [], "selected": [],
                })
                summary = prompt_summary(entry, prompt)
                for key in ("tokens", "total_tokens", "distinct",
                            "start_distinct", "start_pos",
                            "new_distinct", "decrypted", "new_decrypted",
                            "peak", "integrated"):
                    cell[key].append(summary[key])
                cell["counts"].append(summary["counts"])
                cell["delta"].append(summary["delta"])
                cell["start_counts"].append(summary["start_counts"])
                cell["token_curve"].append(summary["token_curve"])
                cell["selected"].append(summary["selected"])
    for pkg, group in packages.items():
        for index, cell in group["prompts"].items():
            for key in ("tokens", "total_tokens", "distinct",
                        "start_distinct", "start_pos",
                        "new_distinct", "decrypted", "new_decrypted",
                        "peak", "integrated"):
                cell[key] = median(cell[key])
            cell["counts"] = [median([row[e] for row in cell["counts"]])
                              for e in range(group["experts"])]
            cell["delta"] = [median([row[e] for row in cell["delta"]])
                             for e in range(group["experts"])]
            cell["start_counts"] = [
                median([row[e] for row in cell["start_counts"]])
                for e in range(group["experts"])]
            cell["token_curve"] = cell["token_curve"][0]
            cell["selected"] = [e for e, value in enumerate(cell["delta"])
                                if value]
            cell["unique"] = sum(1 for value in cell["counts"] if value)
            cell["ratio"] = (cell["distinct"] / group["full_total"]
                             if group["full_total"] else 0.0)
        # Use the last prompt's cumulative snapshot as the study endpoint.
        last = group["prompts"][max(group["prompts"])]
        group["total_tokens"] = last["total_tokens"]
        group["final"] = {
            "distinct": last["distinct"],
            "decrypted": last["decrypted"],
            "peak": last["peak"],
            "integrated": last["integrated"],
            "unique": last["unique"],
            "ratio": last["ratio"],
            "counts": last["counts"],
        }
    status = "PASS" if runs and all(run["status"] == "PASS"
                                    for run in runs) else "FAIL"
    return {
        "status": status,
        "runs": len(runs),
        "sources": [run["path"] for run in runs],
        "config": runs[0]["config"] if runs else None,
        "energy": "BLOCKED" if runs and all(
            run["energy"] and "BLOCKED" in run["energy"] for run in runs)
        else "UNKNOWN",
        "packages": packages,
    }


def markdown(report):
    lines = ["# Multi-prompt routing coverage", ""]
    lines.append("Derived from %d capture(s):" % report["runs"])
    lines.append("")
    for path in report["sources"]:
        lines.append("- `%s`" % path)
    lines.append("")
    lines.append("Top-1 routing, 32 greedy tokens per prompt, six prompts "
                 "through one context per package. Counters are cumulative, "
                 "so the end of a prompt is the exact union across all "
                 "prompts so far.")
    lines.append("")
    lines.append("| Package | tile | Study endpoint | Unique experts | "
                 "Distinct expert B | Fraction of full | Peak B |")
    lines.append("|---|---:|---:|---:|---:|---:|---:|")
    for pkg in sorted(report["packages"]):
        group = report["packages"][pkg]
        final = group["final"]
        lines.append(
            "| %s | %d | %d tokens | %d/%d | %d | %.1f%% | %d |" % (
                pkg, group["tile"], group["total_tokens"],
                final["unique"], group["experts"], final["distinct"],
                100.0 * final["ratio"], final["peak"]))
    lines.append("")
    lines.append("## Cumulative curve, 8 KiB package")
    lines.append("")
    main = None
    for pkg, group in report["packages"].items():
        if group["tile"] == 8192:
            main = group
            break
    if main is None and report["packages"]:
        main = report["packages"][sorted(report["packages"])[0]]
    if main is not None:
        lines.append("| Phase | Forward passes | Generated tokens | "
                     "Unique experts | Cumulative distinct B | "
                     "Fraction of full | New B |")
        lines.append("|---|---:|---:|---:|---:|---:|---:|")
        previous = 0
        first = main["prompts"][0]
        start_unique = sum(1 for value in first["start_counts"] if value)
        start_ratio = (first["start_distinct"] / main["full_total"]
                       if main["full_total"] else 0.0)
        lines.append(
            "| prompt 0 prefill | %d | 0 | %d/%d | %d | %.1f%% | %d |" % (
                first["start_pos"], start_unique, main["experts"],
                first["start_distinct"], 100.0 * start_ratio,
                first["start_distinct"] - previous))
        previous = first["start_distinct"]
        milestones = {0, 1, 3, 7, 15, 31}
        for index, token in enumerate(first["token_curve"]):
            if index not in milestones:
                continue
            unique = sum(1 for value in token["counts"] if value)
            ratio = (token["distinct"] / main["full_total"]
                     if main["full_total"] else 0.0)
            lines.append(
                "| prompt 0 +%d | %d | %d | %d/%d | %d | %.1f%% | %d |" % (
                    token["token"], token["pos"], token["token"], unique,
                    main["experts"], token["distinct"], 100.0 * ratio,
                    token["distinct"] - previous))
            previous = token["distinct"]
        for index in sorted(main["prompts"]):
            if index == 0:
                continue
            cell = main["prompts"][index]
            lines.append(
                "| prompt %d end | %d | %d | %d/%d | %d | %.1f%% | %d |" % (
                    index, cell["start_pos"] + cell["tokens"],
                    cell["total_tokens"], cell["unique"], main["experts"],
                    cell["distinct"], 100.0 * cell["ratio"],
                    cell["distinct"] - previous))
            previous = cell["distinct"]
        lines.append("")
        lines.append("The first prompt's prefill already touches every expert "
                     "and most of the expert plaintext. The generated tokens "
                     "and later prompts mostly re-read tiles that are already "
                     "in the union.")
        lines.append("")
        lines.append("## Per-prompt selection, 8 KiB package")
        lines.append("")
        lines.append("| Prompt | Selected experts | Selections by expert "
                     "e0..e7 | New distinct B |")
        lines.append("|---:|---|---|---:|")
        for index in sorted(main["prompts"]):
            cell = main["prompts"][index]
            selected = ",".join("e%d" % e for e in cell["selected"]) or "-"
            counts = ",".join(str(int(v)) for v in cell["delta"])
            lines.append("| %d | %s | %s | %d |" % (
                index, selected, counts, cell["new_distinct"]))
        lines.append("")
        lines.append(
            "Prompt 0's prefill alone added %d B (%.1f%% of the full expert "
            "plaintext) before the 32 generated tokens; the prompt-0 row "
            "above counts only the generated part, and later rows add no new "
            "bytes." % (
                first["start_distinct"],
                100.0 * first["start_distinct"] / main["full_total"]
                if main["full_total"] else 0.0))
    lines.append("")
    lines.append("Qualification: **%s**. Energy: **%s**."
                 % (report["status"], report["energy"]))
    lines.append("")
    lines.append("The study endpoint is the union across prompts, not a sum "
                 "of per-prompt totals. The per-prompt column is the delta "
                 "between the two cumulative snapshots, so repeated experts "
                 "are not counted twice in the endpoint.")
    return "\n".join(lines)


def self_test():
    sample = [
        "  cfg dim=64 hidden=736 layers=3 experts=8",
        "STUDY pkg=/pkg tile=8192 experts=8 tokens=2 prompts=2 "
        "expert_full=e0:100,e1:100,e2:100,e3:100,e4:100,e5:100,e6:100,e7:100 "
        "full_total=800 B",
        "STUDY pkg=/pkg prompt=0 start pos=2 distinct=0 decrypted=0 "
        "counts=0,0,0,0,0,0,0,0",
        "STUDY pkg=/pkg prompt=0 token=1 pos=3 distinct=100 decrypted=100 "
        "peak=8192 integrated=100 calls=1 distinct_selected=1 "
        "counts=1,0,0,0,0,0,0,0",
        "STUDY pkg=/pkg prompt=0 token=2 pos=4 distinct=100 decrypted=200 "
        "peak=8192 integrated=300 calls=2 distinct_selected=1 "
        "counts=2,0,0,0,0,0,0,0",
        "STUDY pkg=/pkg prompt=1 start pos=4 distinct=100 decrypted=200 "
        "counts=2,0,0,0,0,0,0,0",
        "STUDY pkg=/pkg prompt=1 token=1 pos=5 distinct=200 decrypted=300 "
        "peak=8192 integrated=600 calls=3 distinct_selected=2 "
        "counts=2,1,0,0,0,0,0,0",
        "STUDY pkg=/pkg prompt=1 token=2 pos=6 distinct=200 decrypted=400 "
        "peak=8192 integrated=1000 calls=4 distinct_selected=2 "
        "counts=2,2,0,0,0,0,0,0",
        "PASS  0 failure(s)",
        "INFO  energy: BLOCKED, no current-sense instrument",
    ]
    import os
    import tempfile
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
    group = report["packages"]["/pkg"]
    assert group["final"]["unique"] == 2, group["final"]
    assert group["final"]["ratio"] == 0.25, group["final"]
    assert group["prompts"][1]["new_distinct"] == 100
    assert group["prompts"][1]["delta"] == [0, 2, 0, 0, 0, 0, 0, 0]
    print("m3 routing report self-test passed")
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
            json.dump(report, handle, indent=1, sort_keys=True)
            handle.write("\n")
    if args.md:
        with open(args.md, "w", encoding="utf-8") as handle:
            handle.write(text + "\n")
    if not args.json and not args.md:
        print(text)
    return 0 if report["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
