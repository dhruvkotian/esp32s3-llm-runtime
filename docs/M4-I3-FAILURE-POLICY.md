# M4-I3 failure and interruption policy

This document is the human review surface for the `KEY3` interruption policy.
The normative row list is
[`logs/m4/gate3-readiness/failure-policy.json`](../logs/m4/gate3-readiness/failure-policy.json);
`tools/m4_gate3_matrix.py` checks it. The check parses the section 13.6 table
from [`M4-PROVISIONING.md`](M4-PROVISIONING.md) and requires the policy to cover
every row, in order, with the same `KEY3` state. A missing row, an invented row
or a changed `KEY3` state fails the check.

The policy is an outcome decision, not a procedure. An interruption that is not
in this table is `BLOCKED` until the table is amended by a reviewed change.

## 1. Decision authority

| Outcome | Who decides | What is recorded |
|---|---|---|
| `resume` | operator, with the independent witness confirming the blank `KEY3` readback | the blank readback and the retry point |
| `quarantine` | operator and witness, countersigned by the security reviewer | `dsign_fault`, the raw field dump and the quarantine label |
| `scrap` | operator and witness, countersigned by the security reviewer | `dsign_fault`, the raw field dump and the scrap sign-off |
| `fail` | operator and witness | `FAIL`, the record hashes and the replacement decision |

The same person may not be both operator and witness.

## 2. Interruption outcomes

`attempt_resume` means the device attempts the DS self-test: success resumes,
failure follows the named terminal outcome. Every terminal case writes the
authenticated `dsign_fault` state record.

| Reset point | `KEY3` | Outcome | Board after |
|---|---|---|---|
| Before 13.5 step 8 completes | Blank | `resume` | reusable |
| During step 8 | Blank | `resume` | reusable |
| After step 8, before step 9 is durable | Blank | `resume` | reusable |
| During or after step 9, before step 10 | Blank | `resume` | reusable |
| During step 10, block still unused | Blank | `resume` | reusable |
| During step 10, purpose 7 and all three protection bits 1 | Burned, protected | `attempt_resume`, else `quarantine` | reusable only on success |
| During step 10, purpose 7 but one or more protection bits 0 | Burned, partly protected | `attempt_resume`, else `quarantine` | reusable only on success |
| During step 10, block non-empty and purpose is not 7 | Partial key | `scrap` | scrapped |
| After step 11, before step 12 | Burned, protected | `attempt_resume`, else `quarantine` | reusable only on success |
| After step 12, before step 15 | Burned, protected, map frozen | `attempt_resume`, else `quarantine` | reusable only on success |
| After `keys_ready` | Burned, protected | `re_export_or_fail` | reused for re-export only, never reprovisioned |

## 3. Terminal states and board count

The five terminal states consume one board each because a programmed eFuse
cannot be returned to blank:

| ID | Point | Outcome |
|---|---|---|
| `T1` | during step 10, block non-empty and purpose not 7 | `scrap` |
| `T2` | during step 10, purpose 7 with a protection bit 0 | `quarantine` |
| `T3` | during step 10, purpose 7 with all protection bits 1 | `quarantine` |
| `T4` | after step 12 with the map frozen | `quarantine` |
| `T5` | after `keys_ready`, records do not verify | `fail` |

The recoverable rows can repeat on one success board because `KEY3` stays blank
until the burn. That gives six consumed boards for the matrix and a recommended
seventh for cut-fixture validation and operator error. The derivation is in
[`M4-I3-GATE3-READINESS.md`](M4-I3-GATE3-READINESS.md) section 3.

## 3.1 Attempt marker and reset during the self-test

The durable hazard marker is `dsign_pending`. It is written at 13.5 step 9,
before the `KEY3` burn and before step 13, and it is authenticated. It records
the `m4ds` hash, the public-key hash and the `attempt_id`. It is what stops a
resume from regenerating a key or rewriting the record: the resume path has no
operation that can do either.

`dsign_pending` does not encode "the self-test has started". The frozen 13.6
row `After step 12, before step 15` covers a reset during step 13, and maps it
to `attempt_resume`, not to a terminal outcome. The reason is that a reset is
an interruption, not a failed self-test. The self-test is a deterministic use
of the existing key over a fixed digest, and it produces no output that leaves
the device during provisioning. Repeating it after a reset does not create a
second identity and does not consume a one-way resource.

A *completed* failure is different. A failed self-test writes the authenticated
`dsign_fault` record. The resume core now reads that record before it signs:
`terminal_fault_recorded()` short-circuits to `quarantine`, and
`keys_ready_recorded()` short-circuits to `pass` so a completed identity is
re-exported rather than re-signed. Both are read-only checks; the resume table
still has no record replacement.

If a stricter policy is adopted later, "one self-test attempt in total, even
across a reset during signing", it needs a new durable attempt-started marker
written before step 13 and a new 13.6 row that makes an interrupted attempt
terminal. That is a reviewed design revision and it changes the board count.
It is not introduced silently here, because the current matrix and the six-board
derivation assume the retry after an interruption.

## 4. Rules that apply to every row

- The next boot reads the authenticated state and the raw `KEY3` fields before
  it does anything else.
- If `KEY3` is still `esp_efuse_key_block_unused()`, the station may clear the
  fault with a signed command and authorise one full restart. No identity has
  left the device.
- If `KEY3` is non-empty, the fault is terminal and the unit is scrapped. It is
  never returned to the allocation.
- A device is never shipped with a non-empty `KEY3` that is not purpose 7 and
  not fully read-disabled, write-disabled and purpose-frozen.
- The station records the raw purpose, the three disable bits and whether the
  block is blank before it scraps a unit.
- A partial-burn board is never repaired with a lower-level key-write API.
