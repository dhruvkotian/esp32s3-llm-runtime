# H3 read-only OTA observation hardware run - 2026-12-12 - board-a

Status: **PARTIAL. Read-only observation and integrity cases recorded.
Signature enforcement BLOCKED. No independent witness.**

This is the first H3 hardware result. It is a single-operator observation. It is
not an independent attestation. The Secure Boot signature row is not
demonstrated.

## Setup

- Board: `board-a`, ESP32-S3 (QFN56) revision v0.2, 16 MB flash. MAC redacted.
- Application: `test_apps/m4_ota_port_qualification`, app SHA-256
  `4d08d1b9...69af82`, main source `d0942185...870aec`.
- Layout: partition table at `0x10000`, `nvs` `0x11000`, `otadata` `0x15000`,
  `ota_0` `0x20000`, `ota_1` `0x320000`. Dedicated H3 layout, not the frozen
  Candidate A provisioning layout.
- Flashed the H3 bootloader at `0x0`, table at `0x10000`, `otadata` at
  `0x15000`, the observer at `ota_0`, and for the two-slot cases the same
  observer at `ota_1`.
- Full-flash backup before any write: two independent 16 MB reads, identical
  SHA-256 `7ab98a64...f1a508`.

The application is read-only. It never calls `esp_ota_set_boot_partition`,
`esp_ota_mark_app_valid`, `esp_ota_mark_app_invalid`, `esp_ota_begin`,
`esp_ota_write`, `esp_partition_write`, `esp_partition_erase` or `nvs_set`. It
writes no eFuse. The station wrote the staged otadata and slot contents.

## Actual reads established first

The baseline and valid cases show the live reads the milestone asked for:

```
OTA-Q: OTADATA-PART offset=0x15000 size=0x2000
OTA-Q: OTA0-PART offset=0x20000 size=0x300000
OTA-Q: OTA1-PART offset=0x320000 size=0x300000
OTA-Q: SLOT0 present=1 desc=1 image=1 erased=0 sv=0 seq=1 state=valid crc=1
OTA-Q: SLOT1 present=1 desc=1 image=1 erased=0 sv=0 seq=4294967295 state=undefined crc=0
OTA-Q: ACTIVE-SLOT 0
```

The two-slot case additionally reads `SLOT1 seq=2 state=valid crc=1` and boots
`ota_1`, with `ACTIVE-SLOT 1` and `MODEL-BOOT slot=1`.

## Case results

| Case | Observed | Model | Active | Verdict |
|---|---|---|---|---|
| valid | SLOT0 seq=1 valid crc=1; `CASE valid` | 0 | 0 | PASS |
| two-populated | both slots desc=1 image=1, seq=1/2; `CASE valid` | 1 | 1 | PASS |
| unsupported-state | SLOT0 state=undefined; `CASE unsupported-state`; `FAIL-CLOSED` | 0 | 0 | PASS |
| pending-verify | SLOT0 state=valid; bootloader logged `Set actual ota_seq=1` | 0 | 0 | DEVIATION |
| invalid-crc | SLOT0 seq=5 crc=1; SLOT1 seq=6 crc=0; `CASE invalid-crc` | 0 | 0 | PASS |
| missing-image | SLOT1 erased=1 desc=0 image=0; `CASE missing-image` | 0 | 0 | PASS |
| invalid-descriptor | SLOT1 desc=0 image=0; `CASE invalid-descriptor` | 0 | 0 | PASS |
| invalid-checksum | SLOT1 desc=1 image=0; `CASE image-reject` | 0 | 0 | PASS |
| empty | `OTADATA POPULATED`, SLOT0 seq=1 valid; `CASE valid` | 0 | 0 | DEVIATION |

Each run printed `OTA-Q: RESULT pass=5 fail=0` and `OTA-Q: PASS`. That verdict
means the observed bank matched the pure model. It does not mean the pre-boot
staged label was observed.

## Deviations that the bootloader causes

Two staged pre-boot states are not observable from an application that runs
after the bootloader:

- **Empty otadata.** The bootloader takes the initial-contents path and writes
  `ota_seq=1`, state VALID into otadata sector 0 (`Set actual ota_seq=1`). The
  observer therefore sees `POPULATED`, seq=1 VALID, not `EMPTY`.
- **A lone PENDING_VERIFY entry.** With `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`
  set and anti-rollback off, the bootloader aborts the pending entry and then
  re-initialises otadata to seq=1 VALID. The observer therefore sees `valid`,
  not `pending_verify`.

Both are correct bootloader behaviour, not port failures. The model matched the
post-boot state in both runs. A pre-boot observation of these two states needs a
different instrument, not a change to the read-only adapter.

## Three verification tiers, kept separate

| Verification | Result | Evidence |
|---|---|---|
| OTA metadata CRC | PASS | invalid-crc: SLOT1 `crc=0`, model excludes it; model boots slot0 |
| Image checksum and descriptor | PASS | invalid-descriptor `desc=0`; invalid-checksum `image=0` |
| Secure Boot signature verification | **BLOCKED** | Board A has Secure Boot disabled |

A descriptor or checksum rejection is not a signature result. The
invalid-signature case was not run; it needs a Secure Boot v2 board with an
enrolled test key. See `secure-boot.txt`.

## Acceptance

| Item | Result |
|---|---|
| actual OTA metadata reading | PASS |
| both image descriptors | PASS |
| CRC and integrity rejection | PASS |
| correct running-slot identification | PASS |
| signature enforcement on a Secure Boot v2 target | BLOCKED |

## Evidence

- `transcript-redacted.txt` - nine boots, 115200, ASCII only, MAC redacted.
  SHA-256 `de6e09f5...df4b2`.
- `results.json` - machine-readable reads, cases and tiers.
- `secure-boot.txt` - why signature enforcement is blocked.

The full transcript and the full-flash backup stay in the restricted tree. The
backup was restored after the run and verified byte-for-byte: the read-back
SHA-256 equals the backup SHA-256, and the original firmware boots from the
factory partition at 0x10000.
