# M4-I3 device adapter review surface

Status: PREPARED (host evidence only, no board)

This document is the human review surface for the qualification-only D_SIGN
device adapter in `components/m4_dsign_qual/`. It records three scrutiny items
that must be answered before the adapter is used on a board. It does not change
Gate 3 readiness: the decision in
[`M4-I3-GATE3-READINESS.md`](M4-I3-GATE3-READINESS.md) stays `NOT READY` and
every irreversible operation stays `BLOCKED`.

A check listed here is host evidence. It is not a board result and it is not an
independent attestation.

## 1. The irreversible-operation interlock

The build default `M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE` is `0`. The review must
confirm three properties before the adapter is used.

| Id | Property | Where it is checked |
|---|---|---|
| A1 | Every side-effecting path tests the interlock immediately before the operation, in its own function body, before any `esp_efuse_*`, `esp_partition_*`, `esp_ds_sign` or store call. | `tools/m4_dsign_device_check.py`: every name in `IRREVERSIBLE` must call `irreversible_allowed()` before the first side effect. |
| A2 | A missing authorization is reported as `BLOCKED`, not as a cryptographic failure. `m4_dsign_device_run()` and `m4_dsign_device_resume()` call `m4_dsign_device_preflight()` first; a disarmed device yields `M4_DSIGN_BLOCKED` with `M4_DSIGN_POLICY_NONE` and the core is never entered. | The two guarded entry points in the adapter; the operations-table builders are `static`; `test_apps/m4_dsign_device` calls both entry points disarmed; the checker rejects a wrapper that skips the preflight and a header that exposes a table builder. |
| A3 | Setting the compile-time macro alone is insufficient. `m4_dsign_device_authorize()` still refuses without a non-zero 32-byte token. | `m4_dsign_device_authorize()` checks the macro and the token; the checker rejects a token that is ignored. |

The specific hazard is an unauthorized resume. A refused `ds_sign` looks like a
failed DS self-test in the core, and a failed self-test quarantines the board.
The two guarded entry points are therefore the only route to the sequence, and
they stop with `BLOCKED` instead of calling the core. `op_ds_sign` also checks
the interlock itself, so a refused call cannot reach `esp_ds_sign()` even if an
entry point were bypassed.

### 1a. Code-path review

The review walks the actual call graph, not only the checker.

Review status: the host code-path review is complete. The independent witness and
the Gate 3 readiness sign-off are still pending, so this is not an attestation
and it does not change the readiness decision.

| Path | Finding |
|---|---|
| Public surface | Before this review `m4_dsign_device_ops()` and `m4_dsign_device_resume_ops()` were public. Any caller could build either table and call `m4_dsign_run()` or `m4_dsign_resume()` without the preflight. On a healthy purpose-7 board that reachable path ends in a refused `ds_sign` and a false quarantine. **Fixed**: the builders are now `static`, and the header exposes only `m4_dsign_device_run()` and `m4_dsign_device_resume()`, which call the preflight first. |
| eFuse writes | `esp_efuse_write_key()` occurs only in `op_burn_key3`; `esp_efuse_write_field_bit()` only in `set_field_if_clear`, which is called only by the three protection-burn helpers. Every caller checks `irreversible_allowed()` before the first side effect. |
| Partition writes | `esp_partition_erase_range()` and `esp_partition_write()` occur only in `op_ds_erase` and `op_ds_write`, both of which also require `partition_ready()`. Reads are unguarded on purpose: a read has no persistent effect, and a failed read stops the core. |
| DS call | `esp_ds_sign()` occurs only in `op_ds_sign`, after the interlock and the record copy. `esp_ds_encrypt_params()` is part of the main table only and has no persistent effect. |
| Store writes | `seal_unwrap`, `write_pending`, `write_fault` and `write_keys_ready` are guarded; the read and verify callbacks are not, because they have no persistent effect. |
| Error propagation | The adapter returns `bool`, so the core sees only success or failure. Every refusal and every ESP-IDF error stops the sequence before the next durable step. No error path retries a burn or rewrites `KEY3`. A transient read error is classified by the core as `FAIL` (resumable) or `QUARANTINE`/`SCRAP` (terminal); the adapter never turns it into a pass. |
| Partition identity | `m4_dsign_device_init()` accepts only the exact `m4ds` region: type `data`, subtype `undefined`, label `m4ds`, exactly 4096 bytes, encrypted and not read-only. `partition_ready()` re-checks the same fields before every read, erase and write, so a same-sized partition with another label or flag cannot be used. **Fixed** in the adapter and the structural gate; the qualification application must still pass the partition it resolved from the partition table. |
| Resume | The resume table has no generation, parameter build, encryption, `m4ds` write or `KEY3` burn member. `complete_key3_protection()` sets only the three one-way bits and never rewrites the key or the purpose. The self-test uses the stored record and `HMAC_KEY3`. A durable `keys_ready` short-circuits to re-export, and a recorded terminal fault short-circuits to quarantine, both before any signature. |
| Key lifetime | `op_generate_key` refuses a second key, `op_destroy_key` frees and wipes the RSA context and the PEM, and `m4_dsign_device_disarm` calls it. |

## 2. The generation-read failure

A generation read failure returns `UINT32_MAX`, not `0`. `0` passes the D_SIGN
precondition, so a read failure must not look like a blank device.

| Id | Property | Where it is checked |
|---|---|---|
| B1 | The adapter returns `UINT32_MAX` on a read failure. | `op_generation()`; structural checker. |
| B2 | The core rejects the sentinel before any durable step. `m4_dsign_run()` stops at `M4_DSIGN_STEP_PRECONDITION` with `M4_DSIGN_BLOCKED` and `M4_DSIGN_POLICY_NONE`. | `host/m4_dsign_probe.c` precondition case for `UINT32_MAX`. |
| B3 | The sentinel never reaches a release-policy calculation or authorizes provisioning. No durable effect occurs after the sentinel is read. | The host probe asserts the operation order is empty. |

The adapter reads a 32-bit `SECURE_VERSION` field, so `UINT32_MAX` is not a
legal generation. The core treats every value `>= 1` as "already provisioned,
refuse", which is the same branch the sentinel takes.

## 3. The encrypted DS record

A successful partition write is not the property that matters. The sequence
must be write, read back, verify the stored record hash, persist the pending
record, and only then burn `KEY3`. After the burn, resume must only
authenticate the stored record and use the existing key.

| Id | Property | Where it is checked |
|---|---|---|
| C1 | The durable order is `m4ds` erase, `m4ds` write, `m4ds` read, `dsign_pending`, `KEY3`, `RD_DIS`, `keys_ready`. | `host/m4_dsign_probe.c` success group records each durable effect and asserts the index order. |
| C2 | The `ds_record_hash` persisted in `dsign_pending` is the SHA-256 of the exact bytes read back from the partition, not of a RAM copy. | New success-path check compares `pending.ds_record_hash` with the hash of the stored `m4ds` bytes. |
| C3 | A resume does not erase or write `m4ds`, does not reburn `KEY3`, and does not regenerate the key. | The resume table has no such member; the probe counts calls before and after a resume and the checker rejects a forbidden member. |

The read-disable freeze is a separate durable effect after the burn. The
adapter's restricted resume interface is the structural guarantee: it has no
key generation, no parameter build, no encryption, no `m4ds` write and no
`KEY3` burn member.

## 4. Build reproducibility

The first clean-checkout run exposed a gap: the application binary embedded the
wall-clock build time and date (`13:54:13`, `Dec 10 2026`) in the ESP-IDF app
descriptor, so two clean builds of the same commit produced different
`app_sha256` values. The source hashes, compiler and IDF pin matched, but the
artifact hash did not.

The fix is `CONFIG_APP_REPRODUCIBLE_BUILD=y` in
`test_apps/m4_dsign_device/sdkconfig.defaults`, and the build tool now removes
`build/`, `sdkconfig` and `sdkconfig.old` before every `--write`. A second
difference then appeared: the image embedded `git describe`, so the hash
changed with every commit. That is a self-reference, because the record for a
commit must be committed with that commit. `CONFIG_APP_EXCLUDE_PROJECT_VER_VAR=y`
removes the commit-derived version from the image; the record names the source
and configuration hashes instead.

The compile record adds `reproducible_build: true` and
`sdkconfig_defaults_sha256`, so the record is tied to the committed
configuration.

Evidence: two clean builds of the same commit produce the same `app_sha256`. A
clean clone at the same commit in a different directory produces the same
`app_sha256`, and `--check` verifies the record against the committed adapter,
header and sdkconfig defaults. The result is recorded in
`logs/m4/gate3-readiness/dsign-device/reproducibility.json` and the adapter gate
checks it against the compile record. The compile record is still consistency
evidence, not independent attestation, and it is still not a board result.

This does not satisfy the separate Build provenance readiness item. That item
covers the qualification firmware image and the model package, including the
bootloader and partition table, and it stays `NOT MET`.

## 5. Next sequence

The host implementation is not expanded further until these steps are
satisfied in order.

1. Adapter code review: inspect every eFuse and partition write path, with
   attention to the interlock and error classification. **Host review complete;
   independent witness pending.**
2. Build reproducibility: rebuild from a clean checkout and preserve the
   compile record. **Complete for the adapter: two clean source copies produce
   the same application hash; the separate Build provenance item stays
   `NOT MET`.**
3. Board allocation and read-only intake: secure the consumed qualification
   boards plus one spare, under a recorded intake permission that allows
   identification and read-only eFuse snapshots but no write.
4. Qualification equipment: complete the repeatable power-cut fixture and the
   stage markers.
5. Operational preparation: name the operator and the independent witness,
   prepare the test-key custody record and the board-specific eFuse snapshots.
6. Separate readiness review: only with all evidence present, consider
   authorizing the first physical operation.

Compiling is not a reason to bypass the gate. The progression stays: design,
host qualification, device integration (compiles), physical qualification
(outstanding).

## 6. What this does not prove

- No board has executed the adapter.
- The DS known-answer test (encrypt, sign with the burned key, independent
  verify) has not run. HQ-3.10 hardware agreement is still owed.
- The compile record is consistency evidence, not independent attestation.
- No eFuse, `KEY3`, OTA, `D_UNWRAP`, `D_SIGN` or `KEY5` operation is
  authorized by this document.
