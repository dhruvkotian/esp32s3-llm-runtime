#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Freeze and verify the qualified runtime baseline.

P4.3 qualifies a specific runtime revision. The next phase may change the
tree, but the qualified core has to stay reproducible. This tool records the
runtime source files at a git revision as a content lock and verifies that the
same bytes still exist at that revision (or at the current ``HEAD``).

    tools/runtime_baseline.py freeze --ref HEAD --tag p4.3-runtime-baseline \
        --out runtime.lock.json
    tools/runtime_baseline.py check --lock runtime.lock.json
    tools/runtime_baseline.py check --lock runtime.lock.json --require-tag
    tools/runtime_baseline.py self-test

The lock covers the runtime sources, ``library.properties`` and
``library.json``. It deliberately does not cover examples, tools, docs or the
research weights: those may move while the qualified engine stays fixed. A
change to a locked file fails the check, which means a new baseline revision,
not a silent edit.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

SCHEMA_VERSION = 1
NAME = "p4.3-runtime-baseline"
PATHS = ("src", "library.properties", "library.json")
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
DEFAULT_LOCK = ROOT / "runtime.lock.json"


class BaselineError(Exception):
    pass


def git(args, cwd=ROOT, env=None):
    try:
        proc = subprocess.run(
            ["git"] + [str(arg) for arg in args], cwd=cwd, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            check=True)
    except subprocess.CalledProcessError as exc:
        message = (exc.stderr or exc.stdout or "").strip()
        raise BaselineError(f"git {' '.join(str(a) for a in args)}: "
                            f"{message}") from exc
    return proc.stdout


def resolve(ref, cwd=ROOT):
    return git(["rev-parse", f"{ref}^{{commit}}"], cwd=cwd).strip()


def tree_entries(ref, cwd=ROOT):
    """Return (path, git blob sha) for the locked files at ref."""
    raw = git(["ls-tree", "-r", "-z", "--full-tree", ref, "--", *PATHS],
              cwd=cwd)
    entries = []
    for item in raw.split("\0"):
        if not item:
            continue
        meta, path = item.split("\t", 1)
        mode, kind, blob = meta.split()
        if kind != "blob":
            continue
        entries.append((path, blob))
    entries.sort()
    if not entries:
        raise BaselineError(f"no locked files at {ref}")
    return entries


def blob_sha256(blob, cwd=ROOT):
    data = subprocess.run(
        ["git", "cat-file", "blob", blob], cwd=cwd,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True).stdout
    return hashlib.sha256(data).hexdigest()


def read_version(ref, cwd=ROOT):
    text = git(["show", f"{ref}:library.properties"], cwd=cwd)
    match = re.search(r"^version=(.+)$", text, re.MULTILINE)
    if not match:
        raise BaselineError("library.properties has no version")
    return match.group(1).strip()


def snapshot(ref, cwd=ROOT):
    commit = resolve(ref, cwd=cwd)
    files = []
    digest = hashlib.sha256()
    for path, blob in tree_entries(commit, cwd=cwd):
        sha = blob_sha256(blob, cwd=cwd)
        files.append({"path": path, "sha256": sha})
        digest.update(f"{path}\0{sha}\n".encode())
    return {
        "commit": commit,
        "version": read_version(commit, cwd=cwd),
        "tree_sha256": digest.hexdigest(),
        "file_count": len(files),
        "files": files,
    }


def tag_commit(tag, cwd=ROOT):
    try:
        return resolve(f"refs/tags/{tag}", cwd=cwd)
    except BaselineError:
        return None


def freeze(ref, tag, out):
    snap = snapshot(ref)
    lock = {
        "schema_version": SCHEMA_VERSION,
        "name": NAME,
        "frozen_at": time.strftime("%Y-%m-%d", time.gmtime()),
        "commit": snap["commit"],
        "tag": tag,
        "version": snap["version"],
        "tree_sha256": snap["tree_sha256"],
        "file_count": snap["file_count"],
        "files": snap["files"],
        "note": ("P4.3 runtime baseline. Do not edit these files for a "
                 "qualified revision. A change is a new baseline, not a "
                 "silent edit."),
    }
    pathlib.Path(out).write_text(json.dumps(lock, indent=2) + "\n")
    print(f"frozen {snap['file_count']} files at {snap['commit']} "
          f"({snap['version']}) -> {out}")


def load_lock(path):
    try:
        lock = json.loads(pathlib.Path(path).read_text())
    except FileNotFoundError as exc:
        raise BaselineError(f"baseline lock missing: {path}") from exc
    except json.JSONDecodeError as exc:
        raise BaselineError(f"baseline lock is not valid JSON: {exc}") from exc
    for key in ("schema_version", "name", "commit", "version", "tree_sha256",
                "file_count", "files"):
        if key not in lock:
            raise BaselineError(f"baseline lock is missing {key}")
    if lock["schema_version"] != SCHEMA_VERSION:
        raise BaselineError(f"unsupported lock schema {lock['schema_version']}")
    if lock["name"] != NAME:
        raise BaselineError(f"lock name is not {NAME}")
    if not re.fullmatch(r"[0-9a-f]{40}", str(lock["commit"])):
        raise BaselineError("lock commit is not a 40-character SHA-1")
    if not re.fullmatch(r"[0-9a-f]{64}", str(lock["tree_sha256"])):
        raise BaselineError("lock tree_sha256 is not a SHA-256")
    if lock["file_count"] != len(lock["files"]):
        raise BaselineError("lock file_count does not match files")
    return lock


def verify(lock_path, ref, require_tag, cwd=ROOT):
    """Return (lock, problems) without printing or exiting."""
    lock = load_lock(lock_path)
    problems = []
    # The content check below only needs the requested ref. The frozen commit
    # is informational, and a shallow host checkout may not contain it. A tag
    # is required only when the caller asks for it.
    tag = lock.get("tag")
    if require_tag:
        if not tag:
            problems.append("lock does not name a tag")
        elif tag_commit(tag, cwd=cwd) is None:
            problems.append(f"tag {tag} is missing")
        elif tag_commit(tag, cwd=cwd) != lock["commit"]:
            problems.append(f"tag {tag} does not point at the frozen commit")
    try:
        snap = snapshot(ref, cwd=cwd)
    except BaselineError as exc:
        raise BaselineError(f"cannot snapshot {ref}: {exc}") from exc
    if snap["tree_sha256"] != lock["tree_sha256"]:
        problems.append(
            f"runtime tree at {ref} does not match the frozen baseline")
    if snap["version"] != lock["version"]:
        problems.append(
            f"runtime version {snap['version']} does not match frozen "
            f"{lock['version']}")
    if snap["files"] != lock["files"]:
        changed = []
        want = {item["path"]: item["sha256"] for item in lock["files"]}
        got = {item["path"]: item["sha256"] for item in snap["files"]}
        for path in sorted(set(want) | set(got)):
            if want.get(path) != got.get(path):
                changed.append(path)
        problems.append("locked files differ: " + ", ".join(changed))
    return lock, problems


def check(lock_path, ref, require_tag):
    lock, problems = verify(lock_path, ref, require_tag)
    if problems:
        for problem in problems:
            print(f"FAIL  {problem}", file=sys.stderr)
        raise SystemExit(1)
    print(f"PASS  runtime baseline {lock['version']} matches at {ref} "
          f"({lock['file_count']} files, {lock['tree_sha256'][:12]})")


def self_test(_args):
    failures = 0

    def check_case(name, condition):
        nonlocal failures
        if condition:
            print(f"PASS  {name}")
        else:
            print(f"FAIL  {name}", file=sys.stderr)
            failures += 1

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        env = dict(os.environ)
        env.update({
            "GIT_AUTHOR_NAME": "Baseline Test",
            "GIT_AUTHOR_EMAIL": "baseline@example.invalid",
            "GIT_COMMITTER_NAME": "Baseline Test",
            "GIT_COMMITTER_EMAIL": "baseline@example.invalid",
        })
        git(["init", "-q"], cwd=root, env=env)
        (root / "src").mkdir()
        (root / "src/core.c").write_text("int core = 1;\n")
        (root / "src/core.h").write_text("extern int core;\n")
        (root / "library.properties").write_text("version=0.6.3\n")
        (root / "library.json").write_text("{}\n")
        git(["add", "."], cwd=root, env=env)
        git(["commit", "-qm", "one"], cwd=root, env=env)
        git(["tag", "p4.3-runtime-baseline"], cwd=root, env=env)
        frozen = resolve("HEAD", cwd=root)
        lock = root / "runtime.lock.json"

        snap = snapshot(frozen, cwd=root)
        doc = {
            "schema_version": SCHEMA_VERSION, "name": NAME,
            "frozen_at": "2026-12-04", "commit": frozen,
            "tag": "p4.3-runtime-baseline", "version": snap["version"],
            "tree_sha256": snap["tree_sha256"],
            "file_count": snap["file_count"], "files": snap["files"],
        }
        lock.write_text(json.dumps(doc))
        check_case("snapshot is stable",
                   snapshot(frozen, cwd=root)["tree_sha256"] ==
                   snap["tree_sha256"])
        _, problems = verify(lock, "HEAD", True, cwd=root)
        check_case("frozen HEAD verifies", not problems)

        (root / "src/core.c").write_text("int core = 2;\n")
        git(["add", "."], cwd=root, env=env)
        git(["commit", "-qm", "two"], cwd=root, env=env)
        check_case("changed tree is detected",
                   snapshot("HEAD", cwd=root)["tree_sha256"] !=
                   snap["tree_sha256"])
        _, problems = verify(lock, "HEAD", True, cwd=root)
        check_case("changed HEAD is rejected", bool(problems))
        _, problems = verify(lock, frozen, True, cwd=root)
        check_case("frozen revision still matches", not problems)

        doc["tree_sha256"] = "0" * 64
        lock.write_text(json.dumps(doc))
        _, problems = verify(lock, frozen, True, cwd=root)
        check_case("tampered lock is rejected", bool(problems))

    if failures:
        print(f"\n{failures} self-test failure(s)", file=sys.stderr)
        return 1
    print("\nPASS  runtime baseline self-test")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    fr = sub.add_parser("freeze", help="write a baseline lock")
    fr.add_argument("--ref", default="HEAD")
    fr.add_argument("--tag", default=None)
    fr.add_argument("--out", default=str(DEFAULT_LOCK))

    ch = sub.add_parser("check", help="verify a baseline lock")
    ch.add_argument("--lock", default=str(DEFAULT_LOCK))
    ch.add_argument("--ref", default="HEAD")
    ch.add_argument("--require-tag", action="store_true")

    sub.add_parser("self-test", help="run host-only checks")

    args = parser.parse_args(argv)
    if args.command == "freeze":
        freeze(args.ref, args.tag, args.out)
        return 0
    if args.command == "check":
        check(args.lock, args.ref, args.require_tag)
        return 0
    return self_test(args)


if __name__ == "__main__":
    raise SystemExit(main())
