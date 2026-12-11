# M4-I3 board scenario matrix for two boards

Status: **PROPOSED, NOT EXECUTED**. Adopted scope: the limited two-board
`D_SIGN` pilot in section 1a. This document is an allocation plan. It is not
permission to burn either board, and adopting the pilot does not change Gate 3
readiness.

## 1. Scope

Two boards are available:

- Board A: ESP32-S3 development module, MAC `7c:e8:b1:b0:47:a4`, USB serial
  `5CE5198681`. This is the confirmed deployment target.
- Board B: ESP32-S3-CAM with a 32 GB SD card, MAC `3c:dc:75:6f:09:ac`, USB
  serial `5B3E137243`.

The board identity is MAC + USB serial + applied physical label. The USB
by-path is a connection locator only. The flash ID distinguishes the flash
variant; it is not a unique board identifier.

Two boards are enough for a limited hardware qualification. They are not
enough to complete the full HQ-3.11 independent-state matrix. A two-board
result is a limited qualification result, not Gate 3 completion.

## 1a. Adopted scope: limited two-board D_SIGN pilot

The adopted scope is a limited hardware qualification pilot. It is recorded
here so that no later result is mistaken for full Gate 3 qualification.

### Objectives

1. Prove the normal hardware provisioning path on Board A: test HMAC key,
   device RSA-3072 identity, DS parameter encryption, the durable encrypted
   record, KEY3 provisioning and protection, DS self-test, and `keys_ready`.
2. Prove `D_SIGN` signing on Board A, then export the public key and signature
   and verify the signature independently on the Linux host.
3. Exercise the recoverable interruption points S1 to S5 on Board A, in
   sequence, with the raw state captured before and after each interruption.
4. Preserve Board B for one independent terminal scenario, T1 by default, and
   only after Board A's normal path result is known.

### Out of scope in this pilot

- The complete HQ-3.11 independent terminal-state matrix.
- T2: purpose 7, partial protection, self-test fails.
- T3: purpose 7, protected, self-test fails.
- T4: map frozen, self-test fails.
- T5: records do not verify.
- A second independent terminal state on Board B.
- Any physical partial `KEY3` burn other than the single T1 run.
- Decommissioning and `KEY5`.

### What the pilot does not establish

- It does not complete Gate 3.
- It does not prove every partial `KEY3` programming failure.
- It does not replace the host simulations, and the host simulations do not
  replace it.

Full Gate 3 stays blocked under its original acceptance criteria until either
the remaining independent boards exist or a separate reviewed scope change
narrows those criteria. Adopting this pilot is not that scope change. The
pilot runs inside the existing readiness contract.

## 2. Classification

| Class | Meaning | Evidence weight |
|---|---|---|
| Sequential | The same board can progress through the states, or reboot at successive recoverable points, without needing a fresh blank board. | Physical evidence for those points. The board's blank state is consumed by the normal path. |
| Independent | Requires a fresh blank starting state, or ends in a terminal state that cannot be returned to blank. | Physical evidence only on a dedicated board. Consumes that board. |
| Simulated | Exercised by host fixtures, injected step failures or controlled record corruption. | Logic evidence only. Never claimed as physical eFuse failure evidence. |

A reboot at a recoverable point does not consume a board. A terminal eFuse
state does. Board A is consumed by the normal path even if every step passes,
because its eFuse can never return to blank.

## 3. Matrix

| Scenario | Design point | Class | Board | Limit |
|---|---|---|---|---|
| Read-only eFuse baseline and pre-burn re-check | HQ-3.1, HQ-1.5, HQ-1.7 | Sequential | A | None for a read-only capture. Not a burn authorization. |
| Test `D_ROOT` burn and readback | HQ-3.2 | Sequential | A | Board A is no longer blank after this step. |
| Test Secure Boot digests | HQ-3.3 | Sequential | A | Same normal path. |
| Replica image gate | HQ-3.4 | Sequential | A | Image and descriptor evidence. |
| Flash and partition encryption | HQ-3.5 | Sequential | A | Same normal path. |
| Identity, `D_UNWRAP` seal and state | HQ-3.6 | Sequential | A | Same normal path. |
| First retirement and generation advance | HQ-3.7 | Sequential | A | Same normal path. |
| Final eFuse readback matrix | HQ-3.8 | Sequential | A | Evaluated after HQ-3.10 and HQ-3.11. |
| HMAC peripheral KAT | HQ-3.9 | Sequential | A | Same normal path. |
| `D_SIGN` provisioning and `KEY3` protection | HQ-3.10 | Sequential | A | The normal successful path. |
| Reset before step 8 completes | 13.6 | Sequential | A | `KEY3` blank, recoverable. |
| Reset during step 8 | 13.6 | Sequential | A | `m4ds` is rewritten, `KEY3` blank, recoverable. |
| Reset after step 8, before step 9 is durable | 13.6 | Sequential | A | `KEY3` blank, recoverable. |
| Reset during or after step 9, before step 10 | 13.6 | Sequential | A | `KEY3` blank, recoverable. |
| Reset during step 10 with the block still unused | 13.6 | Sequential | A | `KEY3` blank, recoverable. |
| Step 10, purpose 7, all protection bits set, self-test succeeds | 13.6 | Sequential | A | Success branch only. |
| Step 10, purpose 7, protected, self-test fails | 13.6 T3 | Independent | B or additional | Quarantine. Cannot share Board A after the normal success path. |
| Step 10, purpose 7, partial protection, self-test fails | 13.6 T2 | Independent | B or additional | Quarantine. Requires a dedicated partial-protection state. |
| Step 10, non-empty block, purpose not 7 | 13.6 T1 | Independent | B or additional | Scrap. The most direct partial-key failure. |
| After step 11, before step 12, failure | 13.6 | Independent | B or additional | Quarantine. Same terminal family as T4. |
| After step 12, map frozen, self-test fails | 13.6 T4 | Independent | B or additional | Quarantine. |
| After `keys_ready`, records verify, re-export | 13.6 | Sequential | A | Re-export only. Never reprovision. |
| After `keys_ready`, records do not verify | 13.6 T5 | Independent or Simulated | B or host | Physical FAIL on a board, or record corruption on the host. |
| Partial `KEY3` programming failure | HQ-3.11 | Independent or Simulated | B or host | A physical partial burn needs a dedicated board. A host injection is not physical evidence. |
| Multiple independent terminal states | HQ-3.11 | Independent | More than two | Not possible with two boards. |

## 4. Two-board allocation

### Board A: primary

Board A is the development module. It is the confirmed deployment target, so it
runs the first complete `D_SIGN` provisioning experiment and the sequential
recoverable points. Board A is consumed by that path and is not available
afterward as a blank board.

### Board B: reserve

Board B is the S3-CAM. Keep it untouched until Board A's result is understood.
It can then serve one of three roles:

1. Recovery if Board A becomes unusable before a result.
2. One independent terminal scenario, preferably T1 if Board A completes the
   normal path.
3. A second hardware comparison.

Board B cannot cover T1 to T5 at the same time. The remaining terminal
scenarios stay unexercised on hardware.

The deployment target was confirmed as the development module, so the earlier
proposal that put the CAM on Board A is superseded. If the target changes
again, swap the roles before intake and record the change.

## 5. Recommended order

1. Read-only intake and labelling of Board A and Board B.
2. Normal path on Board A, with a read-only capture before and after every
   irreversible step and a reset at each recoverable point.
3. Decide Board B's role only after Board A's normal path result is known.
4. Use the host fault injection for the terminal logic that no available board
   can cover, and label it simulated.
5. Do not claim full HQ-3.11 completion with two boards.

## 6. What two boards do not prove

- They do not exercise every independent terminal state.
- They do not prove the scrap path unless Board B is spent on it.
- They do not turn a simulated failure into a physical eFuse result.
- They do not satisfy the full Gate 3 readiness contract.

Gate 3 stays `NOT READY` until either the remaining independent boards are
allocated or a reviewed change explicitly narrows the qualification scope. No
such narrowing is recorded here.

## 7. Snapshot metadata

Every intake snapshot retains:

- applied physical label;
- MAC;
- USB serial;
- chip revision;
- flash size;
- flash variant;
- snapshot path;
- capture date and time in UTC;
- tool name and version;
- source commit that recorded the snapshot.

The source commit identifies the repository state that captured the evidence.
It is not a claim that the commit time equals the capture time. The by-path is
recorded as a connection locator, not as a permanent identifier.

## 8. Recoverable power-cut sequence

The recoverable sequence is a single board progressing forward through durable
states. It is not a set of independent trials. A controlled interruption at a
recoverable stage is followed by a recovery, and the board continues. The raw
state is captured before and after every interruption.

### 8a. Stages and repeatability

| Stage | Cut point | Raw `KEY3` before | Expected state after recovery | Still repeatable later |
|---|---|---|---|---|
| S0 | Baseline, no cut | blank, purpose 0, all protection bits 0 | No `m4ds`, no pending record, no `keys_ready` | Until the first burn |
| S1 | Before step 8 completes | blank | Restart, no `m4ds`, no pending record | While `KEY3` is blank |
| S2 | During step 8, `m4ds` write | blank | Partial `m4ds` erased and rewritten, restart from step 4 | While `KEY3` is blank |
| S3 | After step 8, before step 9 is durable | blank | `m4ds` discarded and rewritten, restart from step 4 | While `KEY3` is blank |
| S4 | During or after step 9, before step 10 | blank | Block verified unused, new keypair and HMAC key, `m4ds` and pending rewritten | While `KEY3` is blank |
| S5 | During step 10, block still unused | blank | Treated as before step 10, sequence retried | While `KEY3` is blank |
| S6 | Step 10 completes, purpose 7, protection bits set | blank | Resume only through the DS self-test; no blank-state restart | No. S1 to S5 are no longer available. |
| S7 | After step 11, before step 12 | burned, purpose 7, protected | Resume, freeze `WR_DIS.RD_DIS` if needed, write `keys_ready` | No blank-state repeat. Resume failure is terminal. |
| S8 | After step 12, before step 15 | burned, purpose 7, protected, map frozen | Resume, write `keys_ready` | No blank-state repeat. Resume failure is terminal. |
| S9 | After `keys_ready` | burned, purpose 7, protected | Re-export the same identity | No. Never re-sign or reprovision. |

### 8b. Raw fields to record

Before and after every interruption, capture at least:

- `SECURE_VERSION`, `SECURE_BOOT_EN`, `SPI_BOOT_CRYPT_CNT`;
- `KEY_PURPOSE_3`;
- whether `BLOCK_KEY3` is blank, partial or full;
- `RD_DIS.BLOCK_KEY3`, `WR_DIS.BLOCK_KEY3`, `WR_DIS.KEY_PURPOSE_3`;
- `WR_DIS.RD_DIS`;
- the `m4ds` record hash and whether it is absent, partial or complete;
- the `dsign_pending` presence and hash;
- the `dsign_fault` presence;
- the `keys_ready` presence.

Do not record key bytes. Record the blank/partial/full classification, the raw
purpose and the protection bits.

### 8c. What the sequence proves

- A blank-`KEY3` interruption at S1 to S5 recovers without exporting an
  identity and without leaving a non-blank key block.
- The durable order up to the burn is observed: `m4ds`, readback and hash,
  `dsign_pending`, and only then `KEY3`.
- The next boot reads the authenticated state and the raw `KEY3` fields before
  it acts.
- The board can be rebooted at successive recoverable points without a new
  MCU.

It does not prove any partial-burn state, any terminal outcome, or the
post-burn resume paths. Those are S6 to S9, T1 to T5, or host simulations.

### 8d. What can no longer be repeated

Once S6 is reached, the board has a non-blank `KEY3`. S1 to S5 cannot be run
again on that board. Once `keys_ready` is written at S9, even the resume path
is closed; only re-export remains. A terminal failure at S6, S7 or S8 consumes
the board and no retry is permitted.

One board therefore cannot produce independent evidence for two terminal
states. A sequential recovery run on Board A is evidence for the recoverable
stages only, not for T1 to T5.

## 9. T1 claim constraint

T1 is one specific terminal scenario: during step 10 the `KEY3` block is
non-empty and its purpose is not 7. It is not a general test of partial `KEY3`
programming.

The dedicated procedure is
[`M4-I3-T1-WRONG-PURPOSE.md`](M4-I3-T1-WRONG-PURPOSE.md). It fixes the
preconditions, the expected raw eFuse state, the terminal outcome and the
evidence. A T1 result proves only the observed wrong-purpose non-empty state
and the scrap decision for that state. It does not prove T2, T3, T4, T5, every
possible cut point, or every possible partial key pattern.
