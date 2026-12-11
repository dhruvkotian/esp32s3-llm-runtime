#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Structural checks for the qualification-only D_SIGN device adapter.

This checker proves properties of the source mapping, not that hardware
agrees. It has no board, eFuse, partition or mbedTLS dependency.

  structure  source and header invariants only
  verify     structure plus the committed compile record and ASCII check
  selftest   mutate a copy and prove the checker rejects each mutation
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "components/m4_dsign_qual/m4_dsign_device.c"
HDR = ROOT / "components/m4_dsign_qual/include/m4_dsign_device.h"
PART = ROOT / "components/m4_dsign_qual/include/m4_dsign_partition.h"
README = ROOT / "components/m4_dsign_qual/README.md"
TEST_MAIN = ROOT / "test_apps/m4_dsign_device/main/main.c"
DEFAULTS = ROOT / "test_apps/m4_dsign_device/sdkconfig.defaults"
BUILD_RECORD = (ROOT / "logs/m4/gate3-readiness/dsign-device/"
                       "build-check.json")
REPRO_RECORD = (ROOT / "logs/m4/gate3-readiness/dsign-device/"
                       "reproducibility.json")

IRREVERSIBLE = [
    "op_seal_unwrap",
    "op_write_pending",
    "op_write_fault",
    "op_write_keys_ready",
    "op_ds_erase",
    "op_ds_write",
    "op_ds_sign",
    "op_burn_key3",
    "op_burn_wr_dis_rd_dis",
    "op_complete_key3_protection",
]

RESUME_FORBIDDEN = [
    "generate_key",
    "build_params",
    "encrypt_params",
    "ds_erase",
    "ds_write",
    "burn_key3",
    "m4_ds_params_from_rsa",
    "esp_ds_encrypt_params",
]

MAIN_REQUIRED = [
    "generate_key",
    "build_params",
    "encrypt_params",
    "ds_write",
    "burn_key3",
]


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def function_body(text: str, name: str) -> str | None:
    match = re.search(r"\b" + re.escape(name) + r"\s*\(", text)
    if match is None:
        return None
    start = text.find("{", match.end())
    if start < 0:
        return None
    depth = 0
    for index in range(start, len(text)):
        char = text[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:index]
    return None


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_ascii(path: pathlib.Path, problems: list[str]) -> None:
    try:
        data = path.read_bytes()
    except OSError as error:
        problems.append(f"{path}: {error}")
        return
    try:
        data.decode("ascii")
    except UnicodeDecodeError as error:
        problems.append(f"{path}: not ASCII: {error}")


def structure_checks(src_text: str, hdr_text: str) -> tuple[list[str], int]:
    problems: list[str] = []
    checks = 0

    def check(condition: bool, name: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            problems.append(name)

    src = strip_comments(src_text)
    hdr = strip_comments(hdr_text)

    # The default build must not be able to write an eFuse or a partition.
    check(bool(re.search(
        r"#ifndef\s+M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE\s*\n"
        r"\s*#define\s+M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE\s+0\b", hdr)),
        "the irreversible build default is 0")

    pem = re.search(r"#define\s+M4_DSIGN_DEVICE_PEM_MAX\s+(\d+)u?", hdr)
    check(pem is not None and int(pem.group(1)) >= 700,
          "the public PEM buffer is at least 700 bytes")
    check("uint8_t public_pem[M4_DSIGN_DEVICE_PEM_MAX];" in hdr,
          "the adapter owns the exact public PEM bytes")

    # The durable public key must come from the authenticated store, not from
    # a regenerated private key.
    check("read_public_pem" in hdr, "the store exposes the durable public PEM")
    check("write_pending)(void *ctx, const m4_dsign_pending_t *pending," in hdr,
          "the pending write carries the public PEM")
    check("read_fault" in hdr and "read_keys_ready" in hdr,
          "the store exposes the terminal fault and keys_ready records")

    # Authorisation must be both a build gate and a per-run token.
    auth = function_body(src, "m4_dsign_device_authorize")
    check(auth is not None, "m4_dsign_device_authorize exists")
    if auth is not None:
        check("M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE == 0" in auth,
              "authorize refuses a build with the macro at 0")
        check("ESP_ERR_NOT_SUPPORTED" in auth,
              "authorize returns NOT_SUPPORTED for an inert build")
        check("token[i]" in auth or "token[" in auth,
              "authorize inspects the per-run token")
        check("irreversible_authorized = true" in auth,
              "authorize arms the interlock only after a token")

    authorized = function_body(src, "m4_dsign_device_authorized")
    check(authorized is not None, "m4_dsign_device_authorized exists")
    if authorized is not None:
        check("irreversible_allowed(" in authorized,
              "the authorized predicate queries the interlock")
        check("return true" not in authorized.replace(" ", ""),
              "the authorized predicate never returns true unconditionally")

    preflight = function_body(src, "m4_dsign_device_preflight")
    check(preflight is not None, "m4_dsign_device_preflight exists")
    if preflight is not None:
        check("m4_dsign_device_authorized(" in preflight,
              "the preflight asks the authorized predicate")
        check("M4_DSIGN_BLOCKED" in preflight,
              "a disarmed preflight reports BLOCKED")
        check("M4_DSIGN_POLICY_NONE" in preflight,
              "a disarmed preflight applies no failure-policy row")
        check("M4_DSIGN_STEP_PRECONDITION" in preflight,
              "a disarmed preflight stops at the precondition step")
        check("M4_DSIGN_PASS" not in preflight,
              "a disarmed preflight is never a pass")
        check("return allowed;" in preflight,
              "the preflight returns the interlock state")

    # Every irreversible operation must test the interlock in its own body
    # before the first side effect, not only once at entry to the adapter.
    side_effect = re.compile(
        r"esp_efuse_|esp_partition_|esp_ds_sign\s*\(|set_field_if_clear\s*\(|"
        r"->store\.(?:seal_unwrap|write_pending|write_fault|"
        r"write_keys_ready)\s*\(")
    for name in IRREVERSIBLE:
        body = function_body(src, name)
        check(body is not None, f"{name} exists")
        check(body is not None and "irreversible_allowed(" in body,
              f"{name} checks the irreversible interlock")
        if body is not None:
            guard = body.find("irreversible_allowed(")
            effect = side_effect.search(body)
            check(effect is not None,
                  f"{name} has an identifiable side effect")
            check(guard >= 0 and effect is not None and
                  guard < effect.start(),
                  f"{name} checks the interlock before its side effect")

    # The main table is the only place that generates and burns. The builder is
    # private: the header exposes only the guarded entry points.
    main_ops = function_body(src, "build_main_ops")
    check(main_ops is not None, "build_main_ops exists")
    check("m4_dsign_device_ops(" not in hdr and
          "m4_dsign_device_resume_ops(" not in hdr and
          "build_main_ops" not in hdr and
          "build_resume_ops" not in hdr,
          "the header does not expose the operations tables")
    for name in MAIN_REQUIRED:
        check(main_ops is not None and name in main_ops,
              f"the main table maps {name}")

    # The resume table has no generating, encrypting, m4ds-writing or burning
    # member. This is the structural guarantee, not a runtime check.
    resume_ops = function_body(src, "build_resume_ops")
    check(resume_ops is not None, "build_resume_ops exists")
    if resume_ops is not None:
        for name in RESUME_FORBIDDEN:
            check(name not in resume_ops,
                  f"the resume table does not map {name}")
        check("complete_key3_protection" in resume_ops,
              "the resume table can complete only missing protection bits")
        check("terminal_fault_recorded" in resume_ops,
              "the resume table reads the terminal fault")
        check("keys_ready_recorded" in resume_ops,
              "the resume table reads keys_ready")
        check("verify_public" in resume_ops,
              "the resume table verifies with the durable public key")

    # The only core calls are inside the guarded entry points, and each entry
    # point must ask the preflight before it builds a table or calls the core.
    for wrapper, core in [("m4_dsign_device_run", "m4_dsign_run("),
                          ("m4_dsign_device_resume", "m4_dsign_resume(")]:
        body = function_body(src, wrapper)
        check(body is not None, f"{wrapper} exists")
        check(src.count(core) == 1,
              f"{core} is called once, from its guarded entry point")
        if body is not None:
            gate = body.find("m4_dsign_device_preflight(")
            call = body.find(core)
            check(gate >= 0 and call > gate,
                  f"{wrapper} runs the preflight before the core")
            check("M4_DSIGN_BLOCKED" in body,
                  f"{wrapper} returns BLOCKED when disarmed")
    check("m4_dsign_run(" not in src.replace(
              function_body(src, "m4_dsign_device_run") or "", ""),
          "no second call reaches the main sequence")
    check("m4_dsign_resume(" not in src.replace(
              function_body(src, "m4_dsign_device_resume") or "", ""),
          "no second call reaches the resume sequence")

    # The exact eFuse and DS calls that the qualification item names.
    burn = function_body(src, "op_burn_key3")
    check(burn is not None and "esp_efuse_write_key" in burn,
          "the KEY3 burn uses esp_efuse_write_key")
    check(burn is not None and "EFUSE_BLK_KEY3" in burn,
          "the KEY3 burn targets EFUSE_BLK_KEY3")
    check(burn is not None and
          "ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE" in burn,
          "the KEY3 burn uses purpose 7")
    check(burn is not None and
          "esp_efuse_key_block_unused(EFUSE_BLK_KEY3)" in burn,
          "the KEY3 burn refuses a used block")

    sign = function_body(src, "op_ds_sign")
    check(sign is not None and "esp_ds_sign" in sign,
          "the self-test uses esp_ds_sign")
    check(sign is not None and "HMAC_KEY3" in sign,
          "the self-test uses HMAC_KEY3")
    encrypt = function_body(src, "op_encrypt_params")
    check(encrypt is not None and "esp_ds_encrypt_params" in encrypt,
          "the record is encrypted with esp_ds_encrypt_params")

    build = function_body(src, "op_build_params")
    check(build is not None and "m4_ds_params_from_rsa" in build,
          "the parameters come from the pinned converter")
    check(build is not None and "M4_DS_PARAMS_MAX_BITS" in build,
          "the converter uses the 4096-bit storage width")

    # A read failure of the generation must not look like generation 0.
    generation = function_body(src, "op_generation")
    check(generation is not None and "UINT32_MAX" in generation,
          "a generation read failure fails closed")

    # The m4ds partition identity is part of the contract. A same-sized
    # partition with another label, type, subtype or flag must be rejected at
    # init and re-checked before every read or write, so the adapter can never
    # operate on a different region than the one the procedure names.
    part = strip_comments(PART.read_text(encoding="ascii"))
    check('#include "m4_dsign_partition.h"' in src,
          "the adapter includes the partition identity header")
    check('#define M4_DSIGN_PARTITION_LABEL "m4ds"' in part,
          "the partition label is m4ds")
    check("#define M4_DSIGN_PARTITION_TYPE 0x01u" in part,
          "the partition type is data")
    check("#define M4_DSIGN_PARTITION_SUBTYPE 0x06u" in part,
          "the partition subtype is undefined")
    check("#define M4_DSIGN_PARTITION_BYTES 4096u" in part,
          "the partition is exactly 4096 bytes")
    check("strcmp(label, M4_DSIGN_PARTITION_LABEL) == 0" in part,
          "the identity check compares the label")
    check("encrypted &&" in part and "!readonly" in part,
          "the identity check requires encrypted and writable")
    init = function_body(src, "m4_dsign_device_init")
    check(init is not None and "partition_matches(" in init,
          "init rejects a partition that is not the m4ds region")
    check(init is not None and "partition->size <" not in init,
          "init does not accept a partition on size alone")
    ready = function_body(src, "partition_ready")
    check(ready is not None and "partition_matches(" in ready,
          "every partition operation re-checks the identity")

    # The DS record buffer must be zeroed so an unused ciphertext tail is
    # deterministic across a re-read.
    check("heap_caps_calloc" in (encrypt or ""),
          "the encrypted DS record starts zeroed")

    # No logging of key material and no raw allocator.
    for pattern, name in [
        (r"\bprintf\s*\(", "the adapter does not printf"),
        (r"\bESP_LOG[EWID]\s*\(", "the adapter does not log"),
        (r"(?<![A-Za-z0-9_])malloc\s*\(", "the adapter does not call malloc"),
        (r"(?<![A-Za-z0-9_])calloc\s*\(", "the adapter does not call calloc"),
        (r"(?<![A-Za-z0-9_])free\s*\(", "the adapter does not call free"),
    ]:
        check(re.search(pattern, src) is None, name)

    # Every named-key path wipes its RAM copy on the way out.
    for name in ["op_generate_key", "op_destroy_key", "op_encrypt_params",
                 "op_ds_sign"]:
        body = function_body(src, name)
        check(body is not None and "wipe(" in body,
              f"{name} wipes its RAM copy")

    return problems, checks


def build_record_checks(src_hash: str, hdr_hash: str,
                        part_hash: str) -> tuple[list[str], int]:
    problems: list[str] = []
    checks = 0

    def check(condition: bool, name: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            problems.append(name)

    if not BUILD_RECORD.is_file():
        problems.append("the compile record exists "
                        "(run tools/m4_dsign_device_build.py --write)")
        return problems, checks + 1

    try:
        record = json.loads(BUILD_RECORD.read_text(encoding="ascii"))
    except (OSError, ValueError) as error:
        problems.append(f"the compile record is readable JSON: {error}")
        return problems, checks + 1

    check(record.get("schema") == "m4-dsign-device-build/v1",
          "the compile record schema is m4-dsign-device-build/v1")
    check(record.get("result") == "pass", "the compile check passed")
    check(record.get("target") == "esp32s3", "the compile target is esp32s3")
    check(record.get("irreversible_default") == 0,
          "the compile check kept the irreversible default at 0")
    check(record.get("reproducible_build") is True,
          "the compile record is from a reproducible build")
    check(DEFAULTS.is_file() and
          record.get("sdkconfig_defaults_sha256") ==
          sha256_file(DEFAULTS),
          "the compile record matches the committed sdkconfig defaults")
    check(record.get("adapter_sha256") == src_hash,
          "the compile record matches the adapter source")
    check(record.get("header_sha256") == hdr_hash,
          "the compile record matches the adapter header")
    check(record.get("partition_sha256") == part_hash,
          "the compile record matches the partition identity header")
    version = str(record.get("idf_version", ""))
    check(version.startswith("ESP-IDF v5.4.4"),
          "the compile used ESP-IDF v5.4.4")
    app_hash = str(record.get("app_sha256", ""))
    check(bool(re.fullmatch(r"[0-9a-f]{64}", app_hash)),
          "the compile record names the application artifact hash")
    rproblems, rchecks = reproducibility_checks(record)
    problems.extend(rproblems)
    checks += rchecks
    return problems, checks


def reproducibility_checks(record: dict) -> tuple[list[str], int]:
    problems: list[str] = []
    checks = 0

    def check(condition: bool, name: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            problems.append(name)

    if not REPRO_RECORD.is_file():
        problems.append("the reproducibility record exists "
                        "(run a second clean build in another directory)")
        return problems, checks + 1
    try:
        repro = json.loads(REPRO_RECORD.read_text(encoding="ascii"))
    except (OSError, ValueError) as error:
        problems.append(f"the reproducibility record is readable JSON: {error}")
        return problems, checks + 1

    def same(key: str) -> bool:
        return repro.get(key) == record.get(key) and \
            repro.get(key) is not None

    check(repro.get("schema") == "m4-dsign-device-reproducibility/v1",
          "the reproducibility record schema is current")
    check(repro.get("result") == "match",
          "the reproducibility record reports a match")
    for key in ("idf_version", "idf_commit", "compiler", "adapter_sha256",
                "header_sha256", "partition_sha256",
                "sdkconfig_defaults_sha256", "app_sha256"):
        check(same(key), f"the reproducibility record matches the compile "
                         f"record for {key}")
    builds = repro.get("builds")
    check(isinstance(builds, list) and len(builds) >= 2,
          "the reproducibility record covers at least two builds")
    if isinstance(builds, list) and builds:
        hashes = [b.get("app_sha256") for b in builds
                  if isinstance(b, dict)]
        labels = [b.get("label") for b in builds if isinstance(b, dict)]
        check(all(h == record.get("app_sha256") for h in hashes),
              "every recorded build produced the committed application hash")
        check(len(set(labels)) == len(labels),
              "the recorded builds have distinct labels")
    return problems, checks


def run_structure() -> int:
    src_text = SRC.read_text(encoding="ascii")
    hdr_text = HDR.read_text(encoding="ascii")
    problems, checks = structure_checks(src_text, hdr_text)
    for problem in problems:
        print(f"FAIL  {problem}")
    print(f"PASS  adapter structure ({checks} checks, {len(problems)} failure(s))")
    return 1 if problems else 0


def run_verify() -> int:
    problems: list[str] = []
    for path in [SRC, HDR, PART, README, TEST_MAIN, DEFAULTS]:
        check_ascii(path, problems)

    src_text = SRC.read_text(encoding="ascii")
    hdr_text = HDR.read_text(encoding="ascii")
    structural, checks = structure_checks(src_text, hdr_text)
    problems.extend(structural)
    if not (DEFAULTS.is_file() and
            "CONFIG_APP_REPRODUCIBLE_BUILD=y" in
            DEFAULTS.read_text(encoding="ascii") and
            "CONFIG_APP_EXCLUDE_PROJECT_VER_VAR=y" in
            DEFAULTS.read_text(encoding="ascii")):
        problems.append("the build defaults enable a reproducible build without "
                        "a commit-derived version")
    checks += 1
    if "m4_dsign_device_authorized" not in README.read_text(encoding="ascii"):
        problems.append("the README tells the app to gate resume on the "
                        "authorized predicate")
    checks += 1
    if "m4_dsign_device_preflight" not in README.read_text(encoding="ascii"):
        problems.append("the README tells the app to classify a disarmed run "
                        "as BLOCKED")
    checks += 1
    if "m4_dsign_device_authorized" not in TEST_MAIN.read_text(encoding="ascii"):
        problems.append("the compile-check app exercises the authorized "
                        "predicate")
    checks += 1
    if "m4_dsign_device_run" not in TEST_MAIN.read_text(encoding="ascii"):
        problems.append("the compile-check app calls the guarded run entry "
                        "point")
    checks += 1
    if "m4_dsign_device_resume" not in TEST_MAIN.read_text(encoding="ascii"):
        problems.append("the compile-check app calls the guarded resume entry "
                        "point")
    checks += 1
    record, record_checks = build_record_checks(sha256_file(SRC),
                                                sha256_file(HDR),
                                                sha256_file(PART))
    problems.extend(record)
    checks += record_checks

    for problem in problems:
        print(f"FAIL  {problem}")
    print(f"PASS  adapter verification ({checks} checks, "
          f"{len(problems)} failure(s))")
    return 1 if problems else 0


def run_selftest() -> int:
    src_text = SRC.read_text(encoding="ascii")
    hdr_text = HDR.read_text(encoding="ascii")
    base, _ = structure_checks(src_text, hdr_text)
    if base:
        for problem in base:
            print(f"FAIL  base source is already invalid: {problem}")
        return 1
    print("PASS  the unmodified source passes the structural checks")

    def must_fail(name: str, mutated_src: str, mutated_hdr: str) -> bool:
        problems, _ = structure_checks(mutated_src, mutated_hdr)
        if problems:
            print(f"PASS  selftest rejects: {name}")
            return True
        print(f"FAIL  selftest accepted: {name}")
        return False

    ok = True

    mutated = src_text.replace(
        "if (!irreversible_allowed(device) ||\n"
        "        !esp_efuse_key_block_unused(EFUSE_BLK_KEY3)) {",
        "if (!esp_efuse_key_block_unused(EFUSE_BLK_KEY3)) {")
    if mutated == src_text:
        print("FAIL  selftest could not find the burn interlock")
        ok = False
    else:
        ok &= must_fail("a burn without the interlock", mutated, hdr_text)

    # The main and resume tables both map ds_read. Insert into the resume one,
    # which is the second occurrence in the source.
    first = src_text.find("ops->ds_read = op_ds_read;")
    second = src_text.find("ops->ds_read = op_ds_read;", first + 1)
    if first < 0 or second < 0:
        print("FAIL  selftest could not find the resume table")
        ok = False
    else:
        mutated = (src_text[:second]
                   + "    ops->generate_key = op_generate_key;\n"
                   + src_text[second:])
        ok &= must_fail("a generating member in the resume table", mutated,
                        hdr_text)

    mutated_hdr = hdr_text.replace(
        "#define M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE 0",
        "#define M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE 1", 1)
    if mutated_hdr == hdr_text:
        print("FAIL  selftest could not find the irreversible default")
        ok = False
    else:
        ok &= must_fail("an enabled irreversible default", src_text,
                        mutated_hdr)

    mutated = src_text.replace("HMAC_KEY3", "HMAC_KEY0", 1)
    if mutated == src_text:
        print("FAIL  selftest could not find HMAC_KEY3")
        ok = False
    else:
        ok &= must_fail("a self-test on the wrong HMAC key", mutated, hdr_text)

    authorized = function_body(strip_comments(src_text), "m4_dsign_device_authorized")
    if authorized is None:
        print("FAIL  selftest could not find the authorized predicate")
        ok = False
    else:
        mutated = src_text.replace(
            authorized, "\n    (void)device;\n    return true;\n", 1)
        if mutated == src_text:
            print("FAIL  selftest could not rewrite the authorized predicate")
            ok = False
        else:
            ok &= must_fail("an authorized predicate that ignores the "
                            "interlock", mutated, hdr_text)

    preflight = function_body(strip_comments(src_text),
                             "m4_dsign_device_preflight")
    preflight_raw = function_body(src_text, "m4_dsign_device_preflight")
    if preflight is None or preflight_raw is None:
        print("FAIL  selftest could not find the preflight")
        ok = False
    else:
        mutated = src_text.replace(
            preflight_raw,
            "\n    (void)device;\n    (void)result;\n    return true;\n", 1)
        if mutated == src_text:
            print("FAIL  selftest could not rewrite the preflight")
            ok = False
        else:
            ok &= must_fail("a preflight that ignores the interlock", mutated,
                            hdr_text)

    auth = function_body(strip_comments(src_text), "m4_dsign_device_authorize")
    token_loop = (
        "    bool nonzero = false;\n"
        "    for (size_t i = 0; i < 32u; i++) {\n"
        "        if (token[i] != 0u) {\n"
        "            nonzero = true;\n"
        "        }\n"
        "    }\n")
    if auth is None or token_loop not in src_text:
        print("FAIL  selftest could not find the token loop")
        ok = False
    else:
        mutated = src_text.replace(token_loop, "    bool nonzero = true;\n", 1)
        if mutated == src_text:
            print("FAIL  selftest could not rewrite the token loop")
            ok = False
        else:
            ok &= must_fail("authorize that accepts a zero token", mutated,
                            hdr_text)

    # A self-test without its own interlock is the path that reaches
    # esp_ds_sign() and turns an unarmed resume into a quarantine.
    sign = function_body(strip_comments(src_text), "op_ds_sign")
    sign_guard = ("    if (!irreversible_allowed(device)) {\n"
                  "        return false;\n"
                  "    }\n")
    if sign is None or sign_guard not in sign:
        print("FAIL  selftest could not find the self-test interlock")
        ok = False
    else:
        mutated = src_text.replace(sign, sign.replace(sign_guard, "", 1), 1)
        if mutated == src_text:
            print("FAIL  selftest could not remove the self-test interlock")
            ok = False
        else:
            ok &= must_fail("a self-test without the interlock", mutated,
                            hdr_text)

    # The guarded entry point is the only route to the core. Removing its
    # preflight must fail, so a caller cannot reach the sequence disarmed.
    run_wrapper = function_body(src_text, "m4_dsign_device_run")
    wrapper_gate = ("    if (!m4_dsign_device_preflight(device, result)) {\n"
                    "        return M4_DSIGN_BLOCKED;\n"
                    "    }\n")
    if run_wrapper is None or wrapper_gate not in run_wrapper:
        print("FAIL  selftest could not find the run wrapper gate")
        ok = False
    else:
        mutated = src_text.replace(
            run_wrapper, run_wrapper.replace(wrapper_gate, "", 1), 1)
        if mutated == src_text:
            print("FAIL  selftest could not remove the run wrapper gate")
            ok = False
        else:
            ok &= must_fail("a run entry point that skips the preflight",
                            mutated, hdr_text)

    mutated_hdr = hdr_text + "\nvoid build_main_ops(void *, void *);\n"
    ok &= must_fail("a header that exposes the main operations table",
                    src_text, mutated_hdr)

    # The partition identity must be enforced at init, not only at the first
    # operation. A size-only accept would point the adapter at another region.
    init = function_body(src_text, "m4_dsign_device_init")
    init_guard = "if (store == NULL || !partition_matches(partition)) {"
    if init is None or init_guard not in init:
        print("FAIL  selftest could not find the partition identity guard")
        ok = False
    else:
        mutated = src_text.replace(
            init_guard,
            "if (store == NULL ||\n"
            "        partition->size < M4_DSIGN_DS_PARTITION_BYTES) {", 1)
        if mutated == src_text:
            print("FAIL  selftest could not rewrite the partition guard")
            ok = False
        else:
            ok &= must_fail("init that accepts a partition on size alone",
                            mutated, hdr_text)

    ok &= must_fail("a second provisioning sequence call",
                    src_text + "\nvoid extra(void) { m4_dsign_run(0, 0, 0); }\n",
                    hdr_text)

    mutated_hdr = hdr_text.replace(
        "#define M4_DSIGN_DEVICE_PEM_MAX 800u",
        "#define M4_DSIGN_DEVICE_PEM_MAX 600u", 1)
    if mutated_hdr == hdr_text:
        print("FAIL  selftest could not find the PEM buffer size")
        ok = False
    else:
        ok &= must_fail("a PEM buffer too small for a 3072-bit key", src_text,
                        mutated_hdr)

    print("PASS  adapter checker selftest" if ok else "FAIL  adapter checker selftest")
    return 0 if ok else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["structure", "verify", "selftest"])
    args = parser.parse_args()
    if args.mode == "structure":
        return run_structure()
    if args.mode == "verify":
        return run_verify()
    return run_selftest()


if __name__ == "__main__":
    sys.exit(main())
