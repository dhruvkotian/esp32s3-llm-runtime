# Disarmed review record

This record is the evidence for Decision 1, the app review before any flash. It
describes what was inspected, what was exercised, and what remains outside the
scope of this app. It is not a hardware result and it does not authorise a
flash, an eFuse burn, or an irreversible board operation.

## What was built

- ESP-IDF 5.4.4 application at this directory, target `esp32s3`.
- Disarmed configuration: `M4Q_ALLOW_IRREVERSIBLE=0` and
  `M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=0`, both confirmed in
  `compile_commands.json`.
- Partition table with 4 KiB encrypted `m4keys` and `m4ds` records and a 3 MiB
  factory slot, decoded from the built `partition-table.bin`.
- Eleven stage handlers in section 13.5 order, checked structurally.
- An authenticated NVS store sealed with `K_state`, and the real
  `esp_ds_data_t` record copied verbatim.

## Checks that ran

| Check | Result |
| --- | --- |
| `idf.py build` (disarmed) | clean, no warnings, app image fits |
| `scripts/structural_check.sh` | 54 of 54 checks pass |
| `scripts/repro_check.sh` | app, bootloader and table images identical across two clean builds |
| `scripts/build_record.sh` | source manifest, toolchain and image hashes recorded |
| ASCII scan | all sources ASCII, no em dash |
| KAT vectors | recomputed independently and matched the constants |

## Defect found and fixed during review

The engine originally compared a read-back `dsign_pending` record with the
in-memory record using `memcmp` over the whole 172-byte struct. The engine
builds its copy with a zero HMAC field, while the store returns the real
HMAC-SHA256 tag in that field. The comparison would therefore always fail at
stage 7 and again at stage 8, on every board, even with a correct store.

The fix compares only the 140 authenticated payload bytes
(`pending_payload_equal`). The tag is still verified separately and in constant
time by the store. This is a software defect only; it was found before any
hardware run and no board state changed.

Two compile-time guards were also added in `m4q_crypto.c`:

- `sizeof(esp_ds_data_t) == 1604`, so the record copy cannot silently change
  size.
- `m4_ds_params_t` and `esp_ds_p_data_t` have the same size and the same
  `M_prime` and `length` offsets, so the plaintext parameter copy is valid for
  the 4096-bit target width.

## Deliberate stop points

- No automatic provisioning. Every stage is a console command.
- Every burn needs the armed build, a completed preflight, the exact board MAC
  and a non-zero 32-byte token.
- KEY2 and KEY3 are separate commands with separate authorisations. KEY2 is
  never combined with KEY3 in one operation.
- Before and after snapshots bracket each burn and the after state is verified
  from a fresh read.
- Stages 5 to 11 refuse while Secure Boot and flash encryption are off, because
  the frozen core requires them.
- The plaintext DS operands are wiped after stage 6, and the private key is
  freed after stage 7.
- After KEY3, a missing or mismatched record is quarantine, never a retry.

## Open item before a DS result on Board A

Board A is blank for Secure Boot and flash encryption:
`SECURE_BOOT_EN=0` and `SPI_BOOT_CRYPT_CNT=0`. It already has the
qualification `KEY2` burned under Decision 2; that key is not production
material and must not be burned again. This app keeps the frozen precondition,
so stages 5 to 11 stop honestly after stage 4. A hardware DS signature on Board
A requires enabling Secure Boot and flash encryption first, which is a separate
irreversible decision with its own key custody and recovery plan. Until that
decision is recorded, the DS hardware result remains blocked and Gate 3 stays
`NOT READY`.

## Decision 1

Review this directory, `artifacts/build-record.txt` and this record. Approval
covers only a disarmed flash of Board A. It does not cover KEY2, KEY3, Secure
Boot, flash encryption, or any other irreversible operation.
