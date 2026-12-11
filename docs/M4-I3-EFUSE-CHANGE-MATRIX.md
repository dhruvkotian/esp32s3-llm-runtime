# M4-I3 eFuse change matrix

This document is the human review surface for the field-by-field eFuse change
matrix. The normative field list is
[`logs/m4/gate3-readiness/efuse-change-matrix.json`](../logs/m4/gate3-readiness/efuse-change-matrix.json);
`tools/m4_gate3_matrix.py` checks it and `make check-m4-gate3-readiness` runs
that check. The matrix is an expectation, not a burn authorisation.

## 1. Authority

The order comes from [`M4-PROVISIONING.md`](M4-PROVISIONING.md) section 13.4,
which amends the frozen section 6.2.2 order for the device-generated `D_SIGN`
sequence in section 13.5. The two amendments that matter here are:

- the station does not burn `KEY3` at step 3, and does not read-protect it at
  step 6;
- the station does not burn `WR_DIS.RD_DIS` at step 10.

Board A scope note, 2026-12-11: this matrix starts from a blank factory board.
Board A is not blank. Decision 2 already burned `KEY2` as a test `D_ROOT`
(purpose 8; `RD_DIS.BLOCK_KEY2=1`; `WR_DIS.BLOCK_KEY2=1`) at
2026-12-10T11:57:15Z. The Board A starting state and the pre-3B delta are in
[`decision-3b-delta.json`](../logs/m4/gate3-readiness/dsign-qualification/decision-3b-delta.json).
Do not use this matrix's `preflight` or `s2-droot` rows as the Board A pre-3B
check.

Only the verified provisioning firmware closes `KEY3` and the read-disable map,
after the key is committed and the DS self-test passes.

## 2. How the matrix is checked

`tools/m4_gate3_matrix.py` resolves every named field against the ESP-IDF
ESP32-S3 eFuse table. It does not trust a bit number written by hand. For every
field it proves:

1. the name exists in the table, directly or as a bracketed alias;
2. the value before a step equals the value the previous step left, so the
   matrix has no contradictions;
3. a station step never moves `RD_DIS.BLOCK_KEY3`, `WR_DIS.BLOCK_KEY3`,
   `WR_DIS.KEY_PURPOSE_3` or `WR_DIS.RD_DIS` away from `0`;
4. every key block that claims protection names a write bit and a read bit that
   exist and are burned to `1` later in the matrix;
5. the final state matches the design: `KEY_PURPOSE_3 = 7`,
   `RD_DIS.BLOCK_KEY3 = 1`, `WR_DIS.BLOCK_KEY3 = 1`,
   `WR_DIS.KEY_PURPOSE_3 = 1`, `WR_DIS.RD_DIS = 1`, `SECURE_VERSION = 0x0001`;
6. the blocks that must stay open do: `RD_DIS.BLOCK_KEY0`, `BLOCK_KEY4`,
   `BLOCK_KEY5`, `WR_DIS.BLOCK_KEY5`, `WR_DIS.BLOCK_SYS_DATA2` and
   `RD_DIS.BLOCK_SYS_DATA2` are all `0` at the end.

If the ESP-IDF table is absent the check prints `BLOCKED` and does not guess.

## 3. Protection closure

The four `KEY3` invariants are the ones a reviewer must look at first.

| Bit | Identity | Before | After `s15a-dsign` | Burned by |
|---|---|---|---|---|
| `KEY_PURPOSE_3` | purpose of `BLOCK_KEY3` | `USER (0)` | `7` | device |
| `RD_DIS.BLOCK_KEY3` | read-protect `KEY3` | `0` | `1` | device |
| `WR_DIS.BLOCK_KEY3` | write-protect `KEY3` | `0` | `1` | device |
| `WR_DIS.KEY_PURPOSE_3` | freeze purpose 3 | `0` | `1` | device |
| `WR_DIS.RD_DIS` | freeze the read-disable map | `0` | `1` | device |

The station leaves all five at `0`. `RD_DIS.BLOCK_KEY0`, `BLOCK_KEY4` and
`BLOCK_KEY5` stay `0`, so the Secure Boot digests remain readable and `KEY5`
remains writable for the one-time decommission marker.

## 4. Step summary

| Step | Actor | Source | What changes |
|---|---|---|---|
| `preflight` | station | 13.4 | read only; records the blank and open state |
| `s1-key1` | station | 6.2.2.1 | `KEY1` test XTS key, purpose 4 |
| `s2-droot` | station | 6.2.2.2 | `KEY2` test `D_ROOT`, purpose 8 |
| `s3-key3-skip` | station | 13.4.3 | no fuse change; `KEY3` stays blank and purpose 0 |
| `s4-sb-digests` | station | 6.2.2.4 | `KEY0` active digest, purpose 9; `KEY4` standby digest, purpose 10 |
| `s5-revoke2` | station | 6.2.2.5 | `SECURE_BOOT_KEY_REVOKE2` |
| `s6-rdkey12` | station | 13.4.6 | `RD_DIS.BLOCK_KEY1`, `RD_DIS.BLOCK_KEY2` only |
| `s7-wrkey` | station | 13.4.7 | write-protect `KEY0`, `KEY1`, `KEY2`, `KEY4` and purposes 0, 1, 2, 4, 5 |
| `s8-usrdata` | station | 6.2.2.8 | freeze `BLOCK_USR_DATA`; `SECURE_VERSION` stays `0` |
| `s9-debug` | station | 6.2.2.9 | `SOFT_DIS_JTAG = 7`, hard JTAG, direct boot |
| `s10-rdmap-skip` | station | 13.4.10 | no fuse change; `WR_DIS.RD_DIS` stays `0` |
| `s11-flashenc` | station | 6.2.2.11 | `SPI_BOOT_CRYPT_CNT = 7`, freeze count, block manual encryption |
| `s12-images` | station | 6.2.2.12 | constrain the download cache paths |
| `s13-secboot` | station | 6.2.2.13 | `SECURE_BOOT_EN` |
| `s15a-dsign` | device | 13.5.10-12 | `KEY3` purpose 7, all protections, freeze the map |
| `s17-retire` | device | 6.2.2.17b | `SECURE_VERSION` `0x0000` to `0x0001` |
| `s18-lockdown` | station | 6.2.2.18 | download disable bits, freeze the alias group; `KEY5` and the reserved block stay open |

## 5. Not covered here

The matrix states expected fuse values. It does not prove that a write
succeeded. `HQ-3.8` reads the final state back from the board, and the burn log
for each step records the raw readback. A matrix entry without a readback is a
`NOT MET` readiness item, not a result.
