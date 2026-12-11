# M4-I3 Gate 3 readiness review

Decision: NOT READY

This document is the precondition for Gate 3, not Gate 3 itself. It records the
preparation that must exist before any irreversible step on a sacrificial
board. An item without retained evidence is `NOT MET`, and any `NOT MET` item
keeps Gate 3 `BLOCKED`.

The Gate 3 tests are defined in
[`M4-I3-HARDWARE-QUALIFICATION.md`](M4-I3-HARDWARE-QUALIFICATION.md), section 5.
The `KEY3` order and the partial-burn rules are fixed by
[`M4-PROVISIONING.md`](M4-PROVISIONING.md), section 13, including section
13.6. Passing this review does not authorise a burn; each irreversible
operation still needs its own approval.

## 1. Entry criteria

| Item | Required evidence | Status | Evidence reference |
|---|---|---|---|
| Board allocation | At least two identified sacrificial ESP32-S3 boards, with serial, MAC, flash size, chip revision and current eFuse snapshot. More boards are required when the failure matrix needs independent terminal starting states. | NOT MET | `logs/m4/gate3-readiness/boards/inventory.json`: 2 of 6 consumed boards identified, 4 missing |
| Operators | One named operator and one independent witness, their roles, and the approved execution window. The same person may not be both. | NOT MET | none |
| Test keys | Test-only `D_ROOT`, flash-encryption key, the `P_SB_ACTIVE` and `P_SB_STANDBY` Secure Boot signing keys, the `P_ROOT` and `P_REL` chain, the generation procedure, and a custody record. The DS HMAC key is device-generated under Option A and is never held by the station, so it is not part of custody. No production key may be present. | PREPARED | `logs/m4/gate3-readiness/test-keys/custody.json`; private material offline at `~/.m4-gate3-testkeys` (directory 0700, files 0600); verified by `tools/m4_gate3_testkeys.py`; not yet witnessed |
| Power-cut fixture | A repeatable interruption at each documented provisioning stage, with a stage marker and a recorded cut point. It must be able to cut before, during and after a burn. | NOT MET | none |
| Starting state | A read-only eFuse snapshot for every board, covering every field in HQ-1.5, taken with read commands only under the read-only intake permission in section 1a. | NOT MET | snapshots for 2 of 6 boards in `logs/m4/gate3-readiness/boards/`; not witnessed |
| Expected changes | A field-by-field eFuse change matrix for each step: field, value before, value after, write protection and read protection. HQ-3.2, HQ-3.3 and HQ-3.10 are separate rows. | PREPARED | `logs/m4/gate3-readiness/efuse-change-matrix.json`, checked against the ESP-IDF eFuse table by `tools/m4_gate3_matrix.py`; review surface `docs/M4-I3-EFUSE-CHANGE-MATRIX.md`; not yet witnessed |
| Failure policy | One explicit outcome, resume, quarantine or scrap, for every interruption in HQ-3.11 and section 13.6. The policy must say who decides and how the board is marked. | PREPARED | `logs/m4/gate3-readiness/failure-policy.json`, checked for exact 13.6 coverage by `tools/m4_gate3_matrix.py`; review surface `docs/M4-I3-FAILURE-POLICY.md`; not yet witnessed |
| Build provenance | The exact firmware commit, ESP-IDF version, `sdkconfig` and build flags, and the artifact hashes of the bootloader, partition table, application and model package. | NOT MET | none |
| Qualification firmware | A test-only image that implements section 13.5 as an ordered, interruptible sequence, with a host matrix for the durable order, the section 13.6 rows, a resume path that never regenerates the key, and every precondition refusal. The ESP-IDF adapter that calls the DS peripheral must compile against the pinned IDF and keep every irreversible operation disabled by default; board agreement is the separate HQ-3.10 test. | PREPARED | pure core `components/m4_provisioning/m4_dsign.c` and `m4_dsign_resume.c`; host matrix `host/m4_dsign_probe.c`, 77 checks including a 24-check resume matrix; gate `make check-m4-dsign`; device adapter `components/m4_dsign_qual/m4_dsign_device.c`, compiled and linked for ESP32-S3 by `test_apps/m4_dsign_device` under ESP-IDF v5.4.4, compile record `logs/m4/gate3-readiness/dsign-device/build-check.json`, structural gate `make check-m4-dsign-device`; not board-validated |
| DS parameter conversion | A test-only conversion from an RSA private key to the plaintext `esp_ds_p_data_t` operands, compared byte-for-byte against a pinned Espressif reference, with the 4096-bit storage width and the 3072-bit operation length checked independently, and every malformed input. | PREPARED | pure core `components/m4_provisioning/m4_ds_params.c`; vectors `logs/m4/gate3-readiness/ds-params/`; generator `tools/m4_ds_params_ref.py`; host matrix `host/m4_ds_params_probe.c`, 49 checks; gate `make check-m4-ds-params`; reference `espressif/esp_secure_cert_mgr@59cb5cc`, re-run against both fixtures in `reference-run.json`; not witnessed |
| Authorization | Explicit written approval before each irreversible operation, naming the board, the step, the operator and the witness. This is separate from the read-only intake permission in section 1a. | NOT MET | none |

Board A scope note, 2026-12-11: the expected-changes matrix is written for a
blank factory board. Board A already has `KEY2` burned under Decision 2
(purpose 8, `RD_DIS=4`) and is not a blank starting state. The Board A pre-3B
state and ledger are in
[`decision-3b-delta.json`](../logs/m4/gate3-readiness/dsign-qualification/decision-3b-delta.json).
The matrix's `preflight` and `s2-droot` rows must not be used as the Board A
pre-3B check. A fresh read-only snapshot is still required.

## 1a. Two separate permissions

Collecting the starting-state evidence requires powering and connecting a board.
That is not an irreversible operation, so it must not sit behind the
irreversible-operation authorization. The two permissions are separate.

| Permission | Scope | Required approval |
|---|---|---|
| Read-only intake | Connect and power one named board; read chip identity, flash identity and eFuse fields; capture read-only snapshots and logs. No flash write, eFuse write, key provisioning, bootloader change or OTA. | A recorded intake authorization naming the board, the operator and the witness. It is not an irreversible-operation authorization. |
| Irreversible-operation authorization | Any flash write, eFuse write, key burn, protection-bit burn, OTA, `D_UNWRAP`, `D_SIGN` or `KEY5` step. | A separate written authorization naming the board, the exact operation, the operator, the witness, the expected before and after eFuse values and the abort conditions. One authorization covers one named step. |

Read-only intake is a precondition for the `Starting state` item. It does not
satisfy the `Authorization` item, and it never authorizes a burn. An intake
capture that discovers a non-blank field stops and reports; it does not repair
or continue into a write.

## 2. Status rule

Each item has one of three statuses:

| Status | Meaning | Counts toward `READY` |
|---|---|---|
| `NOT MET` | no evidence, or evidence that does not satisfy the item | no |
| `PREPARED` | the artifact exists and is machine-checked, but it has not been reviewed and witnessed by the named people | no |
| `MET` | the artifact exists, is machine-checked where applicable, and has been reviewed and witnessed | yes |

A `PREPARED` item is progress, not credit. It becomes `MET` only at the
readiness review, in the same reviewed change that can move the decision line.
This prevents a written procedure from being counted as an executed one.

Gate 3 may start only when all eleven items above are `MET` and the decision line
reads `Decision: READY`. Changing that decision is a reviewed change to this
document and to `host/check_m4_gate3_readiness.sh`; it is not a runtime toggle.

A `MET` item must cite its evidence, not only assert it. A snapshot, a key
custody record, a cut-fixture log and a signed approval are different artifacts
and cannot substitute for one another.

### 2a. Prepared artifacts

Five items are prepared away from the board. They are `PREPARED`: the artifact
exists and is machine-checked, but no person has reviewed or witnessed it.

| Item | Artifact | Check |
|---|---|---|
| Test keys | `logs/m4/gate3-readiness/test-keys/custody.json`; private material offline at `~/.m4-gate3-testkeys` | schema, `production_key` false, all six station roles present, the DS HMAC key excluded from station custody and recorded as device-generated, no private key text in the record, 0700 directory and 0600 files, every file hash matches |
| Expected changes | `logs/m4/gate3-readiness/efuse-change-matrix.json` | every field resolved against the ESP-IDF ESP32-S3 eFuse table, continuity of every before/after, station never closes a `KEY3` bit, every named protection bit burned, final state matches the design |
| Failure policy | `logs/m4/gate3-readiness/failure-policy.json` | exact coverage of the section 13.6 rows in order, the same `KEY3` state per row, blank rows resume, a partial key is scrapped, every terminal state is terminal |
| Qualification firmware core | `components/m4_provisioning/m4_dsign.c`; `host/m4_dsign_probe.c` | EMSA and pending-record known answers, the durable order, every precondition refusal, a reset at each durable point, nine injected step failures that must land on the documented row, and a resume path that cannot regenerate a key or reburn `KEY3`, cannot sign again after a recorded terminal fault or durable `keys_ready` |
| Device adapter | `components/m4_dsign_qual/m4_dsign_device.c`; `test_apps/m4_dsign_device`; `logs/m4/gate3-readiness/dsign-device/build-check.json`; `.../reproducibility.json` | compiles and links the adapter and the pure core for ESP32-S3 from a clean, reproducible build under ESP-IDF v5.4.4; the two guarded entry points call the preflight and the table builders are static, so there is no public route around it; every eFuse and partition write checks the interlock before its side effect, behind a build default of 0 and a per-run token; a disarmed run is `BLOCKED` with policy `NONE`; the `m4ds` partition identity is checked at init and before every read or write; a generation read failure returns `UINT32_MAX` and is blocked as already provisioned; the resume table has no generation, parameter build, encryption, `m4ds` write or `KEY3` burn member; the compile record matches the adapter, header and sdkconfig defaults, and a clean clone in a second directory reproduces the same application hash |
| DS parameter conversion | `components/m4_provisioning/m4_ds_params.c`; `host/m4_ds_params_probe.c` | byte-for-byte agreement with the pinned Espressif reference for Y, M, Rb, M_prime and length, the 4096-bit operand width on a 3072-bit key, a full-width carry case and thirteen malformed-input refusals |

The human review surfaces are
[`M4-I3-EFUSE-CHANGE-MATRIX.md`](M4-I3-EFUSE-CHANGE-MATRIX.md),
[`M4-I3-FAILURE-POLICY.md`](M4-I3-FAILURE-POLICY.md) and
[`M4-I3-ADAPTER-REVIEW.md`](M4-I3-ADAPTER-REVIEW.md). `make
check-m4-gate3-matrix` runs the matrix checker and its 12 negative cases,
`make check-m4-gate3-testkeys` runs the custody check and its 5 negative cases,
`make check-m4-dsign` runs the firmware core matrix, `make
check-m4-dsign-device` runs the adapter structure and compile-record gate,
and `make check-m4-ds-params` runs the DS parameter conversion against its
pinned reference. A checker that accepted a tampered input would fail.

The core and the conversion are the parts of the image that can be proven on a
host. The adapter now maps `esp_efuse_write_key()`,
`esp_ds_encrypt_params()` and `esp_ds_sign()` and compiles against the pinned
IDF, but no board has run it. The conversion removes the mathematical unknown:
it is checked against `espressif/esp_secure_cert_mgr@59cb5cc`,
`configure_ds.py`, `calculate_rsa_ds_params`, which matches ESP-IDF's own DS
test generator. The compile record proves only that the mapping builds. What
remains is hardware agreement, which section 13.5 requires and which needs a
board and an approved burn window. Until then the adapter stays `BLOCKED`.

## 3. Board count

A programmed eFuse cannot be returned to blank, so a board that ends in a
terminal state cannot be reused. A recoverable reset point can be repeated on
one board because `KEY3` stays blank until the burn.

| Group | 13.6 point | End state | Boards |
|---|---|---|---|
| S | resets before step 8, during step 8, after step 8, before step 10, during step 10 with a blank block, partial protection recovered, after step 11, after step 12, and the post-`keys_ready` re-export | recoverable, one identity | 1 |
| T1 | during step 10, block non-empty and purpose not 7 | quarantined and scrapped | 1 |
| T2 | during step 10, purpose 7 with a protection bit 0, DS self-test fails | quarantine | 1 |
| T3 | during step 10, purpose 7 with all protection bits 1, DS self-test fails | quarantine | 1 |
| T4 | after step 12 with the map frozen, DS self-test fails | quarantine | 1 |
| T5 | after `keys_ready`, the records do not verify | FAIL, no regeneration | 1 |

Six boards are consumed by the matrix. One spare is recommended for cut-fixture
validation and operator error, so allocate seven. A reviewer who requires an
independent pristine board for every named reset point rather than every
terminal state would need eleven; that stricter reading is not required here
because the recoverable points return to a blank `KEY3`.

## 3a. Current inventory

| MAC | Port | USB serial | Chip | Flash variant | `KEY3` | `SECURE_VERSION` | Board type |
|---|---|---|---|---|---|---|---|
| `3c:dc:75:6f:09:ac` | `/dev/ttyACM0` | `5B3E137243` | ESP32-S3 QFN56 rev v0.2 | 16 MB (0x68:0x4018) | blank | `0` | s3cam with 32 GB SD card |
| `7c:e8:b1:b0:47:a4` | `/dev/ttyACM1` | `5CE5198681` | ESP32-S3 QFN56 rev v0.2 | 16 MB (0xc2:0x2018) | blank | `0` | dev module |

Both boards are blank in `SECURE_BOOT_EN`, `RD_DIS`, `WR_DIS`, every key block
and `KEY_PURPOSE_3`. The read-only captures are in
`logs/m4/gate3-readiness/boards/`, with the machine-readable summary in
`inventory.json`.

The two USB descriptors are identical CH343 bridges. Each board is identified
by its MAC, its USB serial and the physical label once applied; the by-path is
only the connection locator, and the flash ID distinguishes the flash variant
rather than identifying the board. The operator reports that
`3c:dc:75:6f:09:ac` is the s3cam with the 32 GB SD card and
`7c:e8:b1:b0:47:a4` is the dev module. That assignment is not yet independently
witnessed and the physical labels must still be applied. The snapshot paths and
capture timestamp in the inventory are operator-reported captures, not
completed independent intake. This is an identification capture, not an
authorized allocation: no item is `MET`, and four consumed boards
and one spare are still missing.

The deployment target is confirmed as the dev module, so Board A is
`7c:e8:b1:b0:47:a4` and Board B is the S3-CAM `3c:dc:75:6f:09:ac`. The
allocation is a proposal, not a burn authorization. The two-board scenario
matrix, the recoverable power-cut sequence and the T1 claim boundary are in
[`M4-I3-BOARD-SCENARIOS.md`](M4-I3-BOARD-SCENARIOS.md); the dedicated T1
procedure is [`M4-I3-T1-WRONG-PURPOSE.md`](M4-I3-T1-WRONG-PURPOSE.md).

### 3b. Two-board limited qualification

Two boards are enough for a limited hardware qualification: read-only eFuse
inspection, one normal `D_SIGN` provisioning path, independent signature
verification, recoverable power-loss points in sequence on one board, and a
resume after a successful `KEY3` programming on the same board. Board A is the
confirmed deployment target, the dev module.

The recoverable power-cut points are sequential and monotonic. Once `KEY3` is
non-blank, the earlier blank-state points cannot be repeated on that board. One
reserve board can cover at most one terminal scenario. T1 is one such scenario,
not a general partial-burn result.

Two boards are not enough for the full HQ-3.11 matrix. The terminal states T1
to T5 need independent blank starting states, and one reserve board can cover
at most one of them. A host-injected failure is `Simulated`; it is never
physical eFuse failure evidence. Board A is consumed by the normal path even
when every step passes.

The full matrix stays required. A two-board result is a limited qualification
result, not Gate 3 completion, and the `Board allocation` item stays `NOT MET`
until the additional boards are allocated and witnessed or a reviewed change
narrows the scope.

### 3c. Two outcomes that must not merge

| Outcome | Content | Does it move this decision |
|---|---|---|
| Limited hardware result | One normal `D_SIGN` provisioning and signing path on Board A, independent signature verification, and selected recoverable power-cut points | No. It is reported as limited and leaves the decision `NOT READY`. |
| Full Gate 3 qualification | The complete HQ-3.11 independent terminal-state matrix, or a formally reviewed scope reduction | Yes, once every item is `MET` and the review is independently witnessed. |

A limited hardware result is a real technical result and is reported as one. It
is never described as full Gate 3 qualification, and it is never combined with
host simulations to imply a physical failure-matrix result. Host simulations
cover logic only.

### 3d. Read-only intake record

The intake evidence is held in
[`M4-I3-INTAKE-RECORD.md`](M4-I3-INTAKE-RECORD.md). Its six required items are
intake permission, physical labels, witnessed snapshots, the power-cut fixture
test, the test-key custody record and the build provenance bundle. None is
recorded yet. Intake completion does not authorise any irreversible operation;
each one still needs its own written approval.

### 3e. Adopted pilot scope

The active work scope is the limited two-board `D_SIGN` pilot in
[`M4-I3-BOARD-SCENARIOS.md`](M4-I3-BOARD-SCENARIOS.md) section 1a. It covers
the normal provisioning and signing path plus the recoverable interruption
points on Board A, and reserves Board B for one independent terminal scenario.

Adopting the pilot changes no item status and does not revise the Gate 3
acceptance criteria. The complete HQ-3.11 matrix stays required for Gate 3,
and the decision stays `NOT READY`. A pilot result is reported as a limited
result.

## 4. Relationship to the design

- The durable order is `m4ds`, `dsign_pending`, `KEY3`, protection bits,
  `WR_DIS.RD_DIS`, DS self-test, then `keys_ready`.
- A reset inside the `KEY3` burn is the only terminal window. A non-empty,
  unprotected `KEY3` is quarantined or scrapped unless the documented resume
  case applies.
- `D_SIGN` has no in-field rotation and no recovery. Loss or compromise means
  device replacement, which is limitation N14 and a permanent limit on the
  design, not a provisioning defect.
- The station never burns `KEY3` or `WR_DIS.RD_DIS`; the verified provisioning
  firmware does, after protecting `KEY3`.

## 5. Evidence handling

- Read-only snapshots are taken before and after each irreversible step.
- Every irreversible step has its own log with the board, step, operator,
  witness, command and raw readback.
- No production key, private key or plaintext secret appears in any log.
- A committed hash record shows internal consistency with the recorded
  artifacts. It is not independent third-party attestation and must not be
  described as such.

## 6. Sign-off

This table stays empty until the review is actually held. An empty table means
the review has not happened, not that it passed.

| Role | Name | Date | Scope |
|---|---|---|---|
| Operator | | | |
| Witness | | | |
| Board owner | | | |
| Security reviewer | | | |
