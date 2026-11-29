#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build or verify the reproducible source archive for a release tag.

The archive is `git archive` of a committed ref. That makes it reproducible:
two runs on the same commit produce the same bytes, and the published v0.4.0
assets regenerate bit for bit from their tag. The script never archives the
working tree, so an uncommitted edit cannot leak into a release.

    tools/release_archive.py --ref v0.5.0 --out dist
    tools/release_archive.py --ref v0.5.0 --out dist --check

`--check` rebuilds into a temporary directory and compares byte for byte with
the files already in `--out`, then re-verifies `SHA256SUMS`. CI uses it to prove
the published archive still matches its tag.
"""

import argparse
import hashlib
import pathlib
import subprocess
import sys
import tempfile

TOOL_NAME = "release_archive.py"
TOOL_VERSION = "0.5.0"
LIBRARY_NAME = "esp32s3-llm-runtime"


class ArchiveError(Exception):
    pass


def git(*args, cwd=None):
    proc = subprocess.run(["git", *args], cwd=cwd, capture_output=True)
    if proc.returncode != 0:
        raise ArchiveError(
            f"git {' '.join(args)} failed: {proc.stderr.decode(errors='replace').strip()}")
    return proc.stdout


def ref_version(ref, cwd):
    text = git("show", f"{ref}:library.properties", cwd=cwd).decode()
    for line in text.splitlines():
        if line.startswith("version="):
            return line.split("=", 1)[1].strip()
    raise ArchiveError(f"{ref}:library.properties has no version=")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build(ref, out_dir, cwd=None):
    cwd = pathlib.Path(cwd or ".").resolve()
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    # Resolve the ref to a commit so a moving branch cannot change the archive.
    commit = git("rev-parse", "--verify", f"{ref}^{{commit}}", cwd=cwd).decode().strip()
    version = ref_version(ref, cwd)
    prefix = f"{LIBRARY_NAME}-{version}/"

    tar_gz = out_dir / f"{LIBRARY_NAME}-{version}.tar.gz"
    zip_path = out_dir / f"{LIBRARY_NAME}-{version}.zip"

    for fmt, dest in (("tar.gz", tar_gz), ("zip", zip_path)):
        git("archive", f"--format={fmt}", f"--prefix={prefix}", commit,
            "-o", str(dest), cwd=cwd)

    # Release notes are read from the ref, not the working tree, so an old tag
    # cannot pick up today's notes.
    notes_name = f"RELEASE_NOTES_v{version}.md"
    try:
        notes = git("show", f"{commit}:docs/{notes_name}", cwd=cwd)
    except ArchiveError:
        notes = None
    names = [tar_gz.name, zip_path.name]
    published = [tar_gz, zip_path]
    if notes is not None:
        copy = out_dir / notes_name
        copy.write_bytes(notes)
        names.append(copy.name)
        published.append(copy)

    sums = out_dir / "SHA256SUMS"
    lines = [f"{sha256_file(p)}  {p.name}" for p in published]
    sums.write_text("\n".join(lines) + "\n")
    return {"ref": ref, "commit": commit, "version": version,
            "prefix": prefix, "files": published, "sums": sums, "lines": lines}


def verify_sums(path, base):
    failures = []
    for line in pathlib.Path(path).read_text().splitlines():
        if not line.strip():
            continue
        digest, name = line.split("  ", 1)
        target = pathlib.Path(base) / name
        if not target.exists():
            failures.append(f"missing {name}")
        elif sha256_file(target) != digest:
            failures.append(f"hash mismatch {name}")
    return failures


def check(ref, out_dir, cwd=None):
    out_dir = pathlib.Path(out_dir)
    with tempfile.TemporaryDirectory() as td:
        fresh = build(ref, td, cwd=cwd)
        problems = []
        for built in fresh["files"] + [fresh["sums"]]:
            published = out_dir / built.name
            if not published.exists():
                problems.append(f"published file is missing: {published.name}")
            elif sha256_file(published) != sha256_file(built):
                problems.append(f"published file differs from the rebuild: {published.name}")
        if (out_dir / "SHA256SUMS").exists():
            problems.extend(verify_sums(out_dir / "SHA256SUMS", out_dir))
        return fresh, problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ref", default="HEAD",
                    help="tag or commit to archive (default: HEAD)")
    ap.add_argument("--out", default="dist", help="output directory")
    ap.add_argument("--check", action="store_true",
                    help="rebuild and compare with the published files")
    ap.add_argument("--repo", default=".", help="repository root")
    args = ap.parse_args(argv)

    try:
        if args.check:
            fresh, problems = check(args.ref, args.out, cwd=args.repo)
            if problems:
                for p in problems:
                    print(f"FAIL  {p}")
                return 1
            print(f"PASS  archive for {fresh['ref']} ({fresh['commit'][:12]}) "
                  f"is byte-identical to the published copy")
            print(f"PASS  SHA256SUMS in {args.out} verifies")
            return 0

        result = build(args.ref, args.out, cwd=args.repo)
    except ArchiveError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    print(f"archived {result['ref']} ({result['commit'][:12]}) as {result['prefix']}")
    for line in result["lines"]:
        print(f"  {line}")
    print(f"wrote {result['sums']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
