# M4-I3 protection scope and evaluation plan

Status: **PLAN, NOT EXECUTED**. This document fixes the claims that M4-I3 is
allowed to make, the claims it must not make, and the evidence each claim
requires. It does not authorise a burn. It does not replace
[`M4-I3-HARDWARE-QUALIFICATION.md`](M4-I3-HARDWARE-QUALIFICATION.md); that
procedure remains the normative test list.

Authority: design revision 2 in [`M4-PROVISIONING.md`](M4-PROVISIONING.md),
[`M4-I3-DEVICE-PACKAGES.md`](M4-I3-DEVICE-PACKAGES.md),
[`M4-I3-DSIGN-SEQUENCE.md`](M4-I3-DSIGN-SEQUENCE.md) and
[`SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md). The model package stays
revision 2. The tag `m4-design-baseline-v1` does not move.

## 1. Research scope

The scope is written down before any hardware test so that a later result cannot
silently expand into a stronger claim than the hardware supports.

### 1.1 Intended protection

| Claim | What is protected | Mechanism | Primary evidence |
|---|---|---|---|
| C1 Unauthorised model installation | A device refuses a model that is not signed for the device class and generation | `P_REL` signature over the manifest and release record, `P_ROOT` chain, `D_UNWRAP` envelope | HQ-2.4, HQ-2.5, HQ-3.3, HQ-4.10 |
| C2 Model-package modification | A modified, reordered, truncated or substituted package is rejected before plaintext is released | Revision 2 package authentication, AES-256-GCM tag, signed manifest | HQ-2.2, HQ-2.4, HQ-4.11, HQ-4.12 |
| C3 Copying encrypted storage to another device | A copied `m4keys` or model partition does not unwrap on a different device | `K_wrap = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")`, `D_UNWRAP` private key sealed at rest | HQ-2.1, HQ-3.2, HQ-4.12 |
| C4 Unauthorised firmware and model rollback | A lower firmware or model generation is rejected after the anchor advances | Secure Boot digest in eFuse, unary `SECURE_VERSION`, release generation equality | HQ-3.7, HQ-4.1, HQ-4.3, HQ-4.6 |
| C5 Recovery from interrupted provisioning | A reset before or during a key burn leaves a defined recoverable or terminal state, never a silently reused identity | Durable `m4ds` and `dsign_pending`, `dsign_fault`, one-way protection completion, quarantine | HQ-3.11, HQ-4.2, HQ-4.5 |
| C6 Device identity and measurement report | A device proves possession of `D_SIGN` over a station nonce | `D_SIGN` in `KEY3` through the DS peripheral, `D_ID` digest, challenge transcript | HQ-2.5, HQ-3.10, HQ-4.5 |

C1 to C5 are the provisioning milestone. C6 is the identity milestone. A claim
is only made for the exact board, image, key and package recorded in the
evidence bundle.

### 1.2 Out of scope

None of the following is claimed by M4-I3 even if a test happens to run:

- invasive chip attacks, decapping, focused ion beam, eFuse readout or
  microprobing;
- power, timing, electromagnetic or cache side channels, and fault injection
  beyond the explicit redundant checks;
- a compromised, already-authorised runtime, including arbitrary code
  execution in the application, bootloader or a signed but malicious image;
- full plaintext confidentiality while the model is executing, including the
  flash cache, PSRAM decryption or a bus trace of a running device;
- extraction resistance measured only from inference queries, API responses or
  token timing;
- vendor-rooted hardware attestation, trusted time or proof that a report
  describes the model actually executed;
- `D_SIGN` rotation or recovery after `KEY3` is burned. This is the permanent
  limitation N14 in design revision 2.

### 1.3 Claim boundary

Encryption at rest does not imply extraction resistance. A device that is authorised to
run a model can ask the HMAC and DS peripherals to use their keys, and the cache
decrypts model bytes transparently while the model executes. The M4 claim is
key-extraction resistance at rest, device-bound distribution and a coordinated
rollback policy. It is not a claim that plaintext cannot be observed by a
compromised runtime.

Any publication must pair every positive result with the attack that was not
tested. A missing board, key or instrument is `BLOCKED`, never a silent pass.

## 2. Gate order

This is the execution order. Earlier gates are prerequisites, not alternatives.

| Order | Milestone | Existing procedure | Hardware risk | Current state |
|---:|---|---|---|---|
| 1 | Protection scope and claim matrix | this document | none | drafted |
| 2 | Software cryptographic qualification | Gate 2, HQ-2.1 to HQ-2.7 | none | `PASS` on the host record |
| 3 | Sacrificial-board provisioning | Gate 3, HQ-3.1 to HQ-3.11 | destructive | `BLOCKED`; readiness review `NOT READY` |
| 4A | `D_UNWRAP` and model loading | Gate 4 gap, proposed HQ-4.10 to HQ-4.14 | destructive board, no burn | `BLOCKED` |
| 4B | OTA and rollback lifecycle | Gate 4, HQ-4.1 to HQ-4.7 and HQ-4.9 | destructive | `BLOCKED` |
| 4C | `KEY5` decommission | Gate 4, HQ-4.8 and HQ-4.9 | terminal burn | `BLOCKED` |
| 5 | Production factory tool | `tools/m4_factory.py` | production burn | not started |

The factory tool is last. It must encode a procedure that has already passed on
hardware. It must expose read-only inspection, preparation, one irreversible
operation at a time, and a separate post-operation verification. It must not be
a single command that burns every key and lock in one sequence.

## 3. Gate 2 evidence status

Gate 2 is software-only. It must not touch an eFuse key, a burned block or a
device key. The host gates already exercise much of the same code, but a host
gate result is not automatically a Gate 2 record unless the test is named and
the evidence is retained.

| ID | Test | Test probe | Gate 2 status | Note |
|---|---|---|---|---|
| HQ-2.1 | Software HMAC-SHA256 KAT | `host/m4_hq21_probe.c` | `PASS` | RFC 4231 cases 1 to 7, `K_wrap`, `K_floor` and `K_state`, domain separation, wrong key and label, explicit buffer wipe. Not the toy `SHA256(key \|\| data)` MAC in `host/m4_generation_probe.c`. |
| HQ-2.2 | `D_UNWRAP` seal and unseal | `host/check_m4_unwrap.sh` | `PASS` | AES-256-GCM known-answer, tag tamper, nonce reuse, padding hash. |
| HQ-2.3 | RSA software profile | `tools/m4_identity.py self-test` | `PASS` | RSASSA-PKCS1-v1_5 SHA-256, substituted key, one-bit change, short signature. |
| HQ-2.4 | Package authentication ordering | `tools/m4_hq24.py`, `host/secure_probe.c` | `PASS` | Signature, then DEK unwrap, then tag check, then plaintext release. Unauthorised unwrap and unauthenticated release are separate assertions. A late tamper after 11 authenticated tiles returns no plaintext, and the device loader wipes plaintext appended before the failure. Temporary plaintext inside a cryptographic operation and plaintext released to the runtime are different boundaries. |
| HQ-2.5 | Device identity, software | `tools/m4_identity.py self-test` | `PASS` | `m4/id-challenge/v1`, replay refusal, substituted `D_SIGN` key and `D_ID`. |
| HQ-2.6 | State and generation records | `host/check_m4_provisioning.sh`, `host/check_m4_generation.sh` | `PASS` | Replay refusal, `prev_hash`, power-loss injection, terminal `G = 16`. |
| HQ-2.7 | Raw `SECURE_VERSION` | `host/check_m4_generation.sh` | `PASS` | Non-prefix detection, no popcount, partial-prefix refusal. |

Gate 2 exits `PASS` only when all seven tests have a retained transcript for the
same toolchain and commit. `tools/m4_gate2_runner.py` produces that record and
`host/check_m4_gate2.sh` checks it; the record includes the commit, worktree
state, toolchain, commands, log hashes and artifact hashes. The record is not a
hardware qualification: the HMAC peripheral, the DS peripheral and a burned key
are Gate 3.

The current record is
`logs/m4/gate2/2562dff016c9e5f74aa8428114617c27d2479951/run.json`. Its `commit`
field names the code commit that was tested, not the later commit that adds the
log files. Paths inside the record are relative to the record directory, so the
bundle can be copied. Reproduce it from a clean checkout with `--from-clean
--verify`.

The earlier bundle at `15fe148` is retained in commit `99a1542`. It was
produced before the oracle was narrowed to the runner and gate script, so the
current verifier reports an oracle mismatch for it. It is superseded by the
current record and is not the record to cite.

A committed hash record shows internal consistency with the recorded
artifacts. It is not independent third-party attestation and must not be
described as such. A hash proves that the bytes match the record, not that the
record is true or that the test was run by an independent party.

## 4. Gate 3 and Gate 4 evidence

Gate 3 is the first destructive milestone. It uses test keys only. The minimum
evidence is:

- the raw eFuse summary before and after each irreversible step;
- the `KEY3` purpose, `RD_DIS.BLOCK_KEY3`, `WR_DIS.BLOCK_KEY3` and
  `WR_DIS.KEY_PURPOSE_3` at each stage;
- the exported `D_SIGN` public key and a DS signature verified by an independent
  verifier;
- the `m4ds` record and `dsign_pending` state before and after reboot;
- the 13.6 power-loss matrix on one or more sacrificial chips;
- proof that no unintended eFuse field changed.

Gate 3 needs multiple sacrificial chips because a programmed eFuse cannot be
returned to blank. One chip cannot cover independent failure scenarios after a
terminal burn.

Gate 4A is currently missing from the procedure. It must cover:

| Proposed ID | Test | `PASS` condition |
|---|---|---|
| HQ-4.10 | Valid encrypted model load | A revision 2 package loads through `D_UNWRAP`, authenticates, decrypts and executes; the recorded hashes match |
| HQ-4.11 | Modified package and tag | A changed ciphertext, tag or signature is rejected before any plaintext is released or written to SD |
| HQ-4.12 | Wrong device or wrong key | A package copied from another device, or a wrong `D_UNWRAP` key, fails without plaintext release |
| HQ-4.13 | Interrupted loading | A cut during read, authenticate or decrypt leaves no plaintext on SD and recovers on the next boot |
| HQ-4.14 | Residency and cost | Peak plaintext bytes, integrated byte-us, load time, inference throughput, RAM/PSRAM use and flash/SD overhead are recorded |

HQ-4.14 must use the exposure counters in
[`BOUNDED-TILE-EXECUTION.md`](BOUNDED-TILE-EXECUTION.md), not an estimate. The
test also verifies that plaintext model data is never written to the SD card.

Gate 4B covers HQ-4.1 to HQ-4.7 and HQ-4.9. Gate 4C covers HQ-4.8 and the
terminal `KEY5` state. Gate 4C is terminal: it is not a routine reset or a
recovery mechanism.

## 5. Evaluation baselines

The useful comparison is not "M4 versus nothing". It is four configurations on
the same board, model and workload:

| Baseline | Storage and loading | Identity and keys | Rollback policy |
|---|---|---|---|
| Baseline A | Normal model storage, plaintext or ordinary filesystem | none | none |
| Baseline B | Signed model package, no device-bound encryption | publisher signature only | signed version, no eFuse anchor |
| Baseline C | Encrypted model package, conventional software key handling | software key in flash or OS storage | software version check |
| M4 | Encrypted package, device-bound unwrap, authenticated load | eFuse-backed `D_ROOT`, `D_UNWRAP`, `D_SIGN` | unary `SECURE_VERSION` plus release generation |

The comparison answers whether the eFuse complexity buys measurable protection
beyond ordinary signing and encryption. It must report the cost as well as the
security delta.

## 6. Evaluation matrix

### 6.1 Security correctness

| Test | A | B | C | M4 | Evidence |
|---|---|---|---|---|---|
| Unsigned package | accepted | rejected | rejected | rejected | load log |
| Modified ciphertext | accepted or corrupt | rejected | rejected | rejected | load log |
| Invalid authentication tag | accepted or corrupt | n/a | rejected | rejected | load log |
| Substituted package from another model | accepted | rejected | rejected | rejected | load log |
| Copied storage from another device | accepted | accepted | accepted if key copied | rejected | load log |
| Lower model generation | accepted | accepted or policy | software check | rejected | boot log |
| Lower firmware image | accepted | accepted or bootloader policy | software check | rejected | boot log |
| Replayed provisioning record | n/a | n/a | n/a | rejected | record log |

### 6.2 Failure recovery

| Test | What is recorded |
|---|---|
| Power loss at each provisioning step | last durable state, next-boot action, whether an identity was regenerated |
| Partial `KEY3` burn | raw purpose and disable bits, quarantine or documented resume |
| OTA cut before, during and after the record write | selected slot, `G`, bootable image, recovery time |
| NVS corruption in both slots | floor used, model accepted or rejected |
| Lost `D_SIGN` or `D_ROOT` | replacement decision and ledger entry |

### 6.3 Resource cost

| Metric | Unit | Source |
|---|---|---|
| Peak plaintext residency | bytes | `rt_sec_exposure_t.peak_bytes` |
| Integrated plaintext exposure | byte-us | `rt_sec_exposure_t.integrated_byte_us` |
| Decrypted bytes | bytes | `rt_sec_exposure_t.decrypted_bytes` |
| Load time | ms | wall clock around load |
| Inference throughput | tokens/s | existing benchmark harness |
| Flash and SD overhead | bytes | partition and package sizes |
| RAM and PSRAM high-water mark | bytes | runtime counters |

### 6.4 Practical limitations

- `D_SIGN` and `D_ROOT` are permanent. A lost key means device replacement.
- `KEY3` cannot be re-encrypted. There is no in-field `D_SIGN` rotation.
- A partial secret burn scraps the board.
- A decommissioned device cannot be returned to service.
- Recovery depends on the documented state machine, not on a vendor service.

## 7. What is publishable

A result is publishable only when it has all of the following:

1. A named board, commit, toolchain, image, key set and package hash.
2. A terminal verdict per test: `PASS`, `FAIL`, `BLOCKED` or `SKIPPED`.
3. The raw evidence bundle, not only a summary table.
4. A negative control for every positive security claim.
5. The baseline comparison in section 5.
6. The cost metrics in section 6.3.
7. An explicit statement of the out-of-scope attacks in section 1.2.

The defensible claims are:

- unauthorised packages and modified packages are rejected before plaintext
  release on the tested board;
- a copied encrypted storage image does not unwrap on a different tested device;
- rollback is rejected under the stated generation policy;
- interrupted provisioning has a measured recovery or terminal behaviour;
- the protection has a measured RAM, flash, SD, load-time and throughput cost.

The claims that must not be made are:

- that encryption prevents model extraction by an authorised or compromised
  runtime;
- that the device resists invasive, side-channel or unrestricted fault attacks;
- that a report proves the model actually executed;
- that a committed hash record is independent third-party attestation; it shows
  consistency with the recorded artifacts only;
- that M4 is production-ready before Gate 2, Gate 3 and Gate 4 pass;
- that a host gate is hardware qualification.

## 8. Current blockers

- Gate 3 readiness is `NOT READY`: two boards are identified and snapshotted,
  but the HQ-3.11 terminal-state matrix needs six consumed boards. The eFuse
  change matrix, the interruption failure policy, the test-only key custody
  record, the qualification firmware core and the DS parameter conversion are
  `PREPARED` and machine-checked, not witnessed. Operators, the power-cut
  fixture, build provenance and per-step authorization are still `NOT MET`.
  The core proves the durable order and every section 13.6 row on a host,
  including a resume path that cannot generate a key or reburn `KEY3`, and the
  conversion matches the pinned Espressif reference byte-for-byte, including
  the 4096-bit operand width. The device adapter that burns `KEY3`
  and calls the DS peripheral is not written, and the on-hardware known-answer
  test has not run. The review is `docs/M4-I3-GATE3-READINESS.md` and the
  inventory is `logs/m4/gate3-readiness/boards/inventory.json`.
- Gate 3 needs a disposable ESP32-S3 and test keys. No burn is authorised. A
  Gate 2 pass is a host result only and does not authorise provisioning.
- Gate 4A needs a sacrificial provisioned board. Its test definitions now exist
  as HQ-4.10 to HQ-4.14, but no board has run them.
- The production factory tool stays unstarted until the hardware procedure
  passes.

The Gate 2 record is generated by `tools/m4_gate2_runner.py` and checked by
`make check-m4-gate2`. It is tied to one commit and one set of artifact hashes.
It does not prove the HMAC peripheral, the DS peripheral, a burned key or any
model-loading behaviour.
