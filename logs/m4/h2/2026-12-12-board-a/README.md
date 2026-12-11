# H2 real NVS hardware run - 2026-12-12 - board-a

Status: **PASS on steps 1-9; step 10 NOT RUN; no independent witness.**

This is the first H2 hardware result. It is a single-operator observation. It is
not an independent attestation, and it is not complete: the physical power
interruption and the independent witness are still outstanding.

## Setup

- Board: `board-a`, ESP32-S3 (QFN56) revision v0.2, 16 MB flash. MAC redacted.
- Application: `test_apps/m4_state_port_qualification`, app SHA-256
  `807d1c2f...3d9ed3`, main source `5be5c003...e8de60`, port source
  `9d758788...aff28`.
- Build record: `logs/m4/state-port-qual/build-check.json` (compile record; not
  acceptance).
- IDF: ESP-IDF v5.4.4.
- Dedicated test layout: `factory` at `0x10000`, `nvs` at `0x110000` (64 KiB),
  `phy_init` at `0x120000`. The device's existing NVS at `0x9000` is absent from
  this table and was not touched.
- Flashed only `partition-table.bin` at `0x8000` and the application at
  `0x10000`. The bootloader was not written.
- Full-flash backup before any write: two independent 16 MB reads, identical
  SHA-256 `7ab98a64...f1a508`.

## Result

| Step | Result | Marker |
|---|---|---|
| 1 initial state creation | PASS | `nvs: an empty namespace boots blank` |
| 2 first committed record | PASS | `nvs: blank to keys_ready commits` |
| 3 second-slot persistence | PASS | `nvs: keys_ready to provisioned commits` |
| 4 read-after-commit | PASS | `nvs: both slot HMACs verify` |
| 5 MCU restart and restoration | PASS | `durability: keys_ready survives the reset at counter 1` |
| 6 corruption fallback | PASS | `nvs: a bad newest MAC falls back to the older valid slot` |
| 7 invalid HMAC rejection | PASS | `nvs: two bad MACs resolve to blank, not a trusted state` |
| 8 failed commit handling | PASS | `nvs: a refused backend write returns FAIL, not a silent success` |
| 9 previous valid slot retention | PASS | `nvs: the refused write left the committed state unchanged` |
| 10 physical power interruption | NOT RUN | no fixture |

First boot: `STATE-PORT-QUAL: RESULT pass=47 fail=0`. Second boot after
`esp_restart()`: `STATE-PORT-QUAL: RESULT pass=4 fail=0`, ending
`STATE-PORT-QUAL: PASS`.

Step 8 initially failed because the test closed the port handle, which made
`m4_state_port_ops()` return `NULL` and produced `BLOCKED`/`missing operations`
instead of a write failure. The test now refuses only the slot write through an
operations wrapper, leaving the real port and its NVS handle valid. The
committed state after the refused write is still `keys_ready` at counter 1.

## Two durability results, kept separate

- `esp_restart()` durability: **PASS**. The committed record and its HMAC
  survive the software reset and read back at counter 1.
- Physical power interruption: **NOT RUN**. There is no power-cut fixture. The
  in-application `power:` markers prove the ordering rule and recovery path;
  they are not a physical cut.

## Scope

This run used the public H1 qualification root as `K_state`. It demonstrates
HMAC integration, the `K_state` derivation contract and storage integrity
mechanics. It does not demonstrate authentication of the production root
against an attacker.

## Evidence

- `transcript-redacted.txt` - both boots, 115200, MAC redacted (none present).
  SHA-256 `0c7f5ac8...7b8cb8`.
- `results.json` - machine-readable step verdicts.
- `power-cut.txt` - not produced; step 10 not run.

The full transcript and the full-flash backup stay in the restricted tree. The
backup was restored after the run and verified byte-for-byte: the read-back
SHA-256 equals the backup SHA-256, and the original firmware boots from the
factory partition at 0x10000.
