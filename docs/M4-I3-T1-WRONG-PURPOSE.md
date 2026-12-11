# M4-I3 T1 wrong-purpose KEY3 procedure

Status: **PROPOSED, NOT EXECUTED**. This is a procedure for one terminal
scenario. It is not permission to burn a board.

## 1. Scope

T1 is the section 13.6 case where, during step 10, the `KEY3` block is
non-empty and `KEY_PURPOSE_3` is not 7. The documented outcome is `SCRAP`: the
board is removed from the allocation and is never retried.

This procedure covers exactly one observed wrong-purpose state on one board. It
does not cover every partial `KEY3` programming failure.

Board B is the intended board for T1, after Board A's normal path result is
known. An additional sacrificial board is also acceptable. Board A is not used
for T1 before its normal path result, because that would spend the deployment
target on a terminal scenario.

## 2. Preconditions

- Read-only intake is complete and independently witnessed for the board.
- The board has a physical label, MAC and USB serial in the identity record.
- A baseline raw eFuse snapshot exists and matches the identity record.
- The power-cut fixture has been tested without a destructive eFuse operation.
- The test-key custody record is witnessed.
- A per-step written authorization names the board, the exact operation, the
  operator, the witness, the expected before and after eFuse state and the
  abort conditions.
- The firmware is the frozen qualification build, built with the irreversible
  macro and armed with a per-run token for this step only.
- No production key is present.

## 3. Method

Preferred method: a controlled power cut during the `KEY3` burn, at a recorded
point before purpose 7 is committed. The intended raw result is a non-empty
`BLOCK_KEY3` with `KEY_PURPOSE_3` not equal to 7.

Fallback method: a deliberate test-only burn with a non-7 purpose. This is a
synthetic wrong-purpose state. It is labeled synthetic because it reproduces
the raw state but not the mid-burn timing.

In both cases the board is not retried, `KEY3` is not rewritten, and the
sequence does not continue to step 11.

## 4. Expected raw eFuse state

Before the operation:

| Field | Expected |
|---|---|
| `BLOCK_KEY3` | blank |
| `KEY_PURPOSE_3` | 0 (`USER`) |
| `RD_DIS.BLOCK_KEY3` | 0 |
| `WR_DIS.BLOCK_KEY3` | 0 |
| `WR_DIS.KEY_PURPOSE_3` | 0 |
| `WR_DIS.RD_DIS` | 0, or the recorded prior value |
| `SECURE_VERSION` | unchanged |
| `dsign_fault` | absent |
| `keys_ready` | absent |

After the operation and the resume classification:

| Field | Expected |
|---|---|
| `BLOCK_KEY3` | non-empty; record partial or full, not the key bytes |
| `KEY_PURPOSE_3` | not 7; record the exact value |
| `RD_DIS.BLOCK_KEY3` | 0 |
| `WR_DIS.BLOCK_KEY3` | 0 |
| `WR_DIS.KEY_PURPOSE_3` | 0 |
| `WR_DIS.RD_DIS` | unchanged from before, record the exact value |
| `SECURE_VERSION` | unchanged |
| `dsign_fault` | present, written by the terminal path |
| `keys_ready` | absent |
| `m4ds`, `dsign_pending` | may be present; they do not change the scrap decision |

## 5. Terminal outcome

- The resume classification sees `M4_DSIGN_KEY3_PARTIAL_KEY`.
- The result is `SCRAP` with policy `SCRAP`.
- The authenticated `dsign_fault` record is written.
- The board is marked `SCRAP`, removed from the allocation and never retried.
- The operator, witness and security reviewer countersign the scrap.
- No attempt is made to clear the fault, rewrite `KEY3` or reuse the board.

## 6. Evidence

Retain:

- the raw `espefuse summary` before and after;
- the exact `KEY_PURPOSE_3` value;
- the three protection bits;
- whether `BLOCK_KEY3` is blank, partial or full;
- the `dsign_fault` record;
- the scrap sign-off;
- capture UTC, tool name and version, and source commit.

Do not retain key bytes or plaintext key material.

## 7. Abort and reclassification

Stop and reclassify if any of the following is observed:

- `KEY_PURPOSE_3` reads 7. Reclassify as T2 or T3 from the protection bits.
- `BLOCK_KEY3` reads blank. Reclassify as a recoverable S5 case and do not
  scrap.
- Any of `RD_DIS.BLOCK_KEY3`, `WR_DIS.BLOCK_KEY3` or
  `WR_DIS.KEY_PURPOSE_3` reads 1.
- `SECURE_VERSION` or the Secure Boot state differs from the intake record.
- The fixture fails to cut or the raw readback is unavailable. Report
  `BLOCKED`; do not substitute a simulated result.

## 8. Claim limit

A T1 result proves only the observed non-empty, wrong-purpose state and the
scrap decision for that state. It does not prove:

- every possible partial `KEY3` programming failure;
- every cut point in the burn;
- T2, T3, T4 or T5;
- that a second board will fail the same way;
- that a host-injected wrong-purpose case is physical eFuse evidence.

A host simulation of the same branch can support the logic, but it is labeled
`Simulated` and is not counted as T1 hardware evidence.

## 9. Relation to Gate 3

T1 is one independent terminal scenario. It is useful only if it is reported as
one scenario. Full HQ-3.11 still requires the other independent terminal
states, and Gate 3 stays `NOT READY` until the matrix is complete or a reviewed
scope reduction explicitly narrows it.
