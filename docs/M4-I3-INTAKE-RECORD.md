# M4-I3 read-only intake record

Status: **OPEN, NOT EXECUTED**. No intake item below is recorded. This record
authorises nothing beyond read-only access, and read-only access authorises no
write of any kind.

Authority: section 1a of [`M4-I3-GATE3-READINESS.md`](M4-I3-GATE3-READINESS.md)
defines the two permissions. This record holds the evidence for the read-only
one. The irreversible-operation authorization is separate and is not started.

## 1. Permission boundary

| Allowed under read-only intake | Forbidden under read-only intake |
|---|---|
| Connect and power one named board | Any flash write, erase or image load |
| Read chip identity, flash identity and eFuse fields | Any eFuse write or key burn |
| Read the partition table and existing image metadata | Any bootloader change |
| Capture `esptool` and `espefuse` read-only output | Any OTA operation |
| Record the physical label and its mapping | Any `D_UNWRAP`, `D_SIGN` or `KEY5` step |
| Stop and report a non-blank field | Any repair, retry or continuation into a write |

A non-blank field discovered during intake stops the intake for that board. It
is reported, not repaired.

## 2. Required evidence

Intake is complete only when every item is recorded and the record is
independently witnessed.

| Item | Required evidence | Current status |
|---|---|---|
| Intake permission | Named boards, operator, witness and execution window | NOT RECORDED |
| Physical labels | Applied label on each board, matched to its MAC and USB serial | NOT RECORDED |
| Snapshot verification | Read-only eFuse snapshot per board, identity-checked and witnessed | NOT RECORDED |
| Power-cut fixture | Repeatable test log with stage markers, run with no destructive eFuse operation | NOT RECORDED |
| Test-key custody | Witnessed custody record for the test-only keys | PREPARED, unwitnessed; see `logs/m4/gate3-readiness/test-keys/custody.json` |
| Build provenance | Complete qualification firmware artifact bundle tied to the frozen milestone | NOT RECORDED |

No row is complete. `PREPARED` here is also unwitnessed, so it does not count
as evidence either.

## 3. Per-board record fields

Each board records, at intake:

- applied physical label;
- MAC;
- USB serial;
- chip revision;
- flash size;
- flash variant;
- read-only eFuse snapshot path;
- capture date and time in UTC;
- tool name and version;
- source commit that recorded the snapshot;
- operator;
- witness;
- outcome: `ACCEPTED`, `STOPPED_NON_BLANK` or `REJECTED`.

The identity record is MAC + USB serial + applied physical label. The USB
by-path is a connection locator only. The flash ID is a variant discriminator,
never a board identifier.

## 4. Current board records

The MAC, USB serial and board type below are operator-reported. The label,
witness and verified snapshot are not recorded. Nothing here is a completed
intake.

| Field | Board A | Board B |
|---|---|---|
| Board type | dev module | S3-CAM with 32 GB SD |
| Module | ESP32-S3-WROOM-1-N16R8 | not recorded |
| MAC | `7c:e8:b1:b0:47:a4` | `3c:dc:75:6f:09:ac` |
| USB serial | `5CE5198681` | `5B3E137243` |
| Applied physical label | not recorded | not recorded |
| Chip revision | operator-reported, ESP32-S3 QFN56 rev v0.2 | operator-reported, ESP32-S3 QFN56 rev v0.2 |
| Flash size | operator-reported, 16 MB | operator-reported, 16 MB |
| Flash variant | operator-reported, `0xc2:0x2018` | operator-reported, `0x68:0x4018` |
| Snapshot path | operator-reported | operator-reported |
| Capture UTC | operator-reported, `2026-12-10T04:52:07Z` | operator-reported, `2026-12-10T04:52:07Z` |
| Tool versions | operator-reported, esptool 4.12.0, espefuse 4.12.0 | operator-reported, esptool 4.12.0, espefuse 4.12.0 |
| Source commit | operator-reported, `f2884d6` | operator-reported, `f2884d6` |
| Current firmware | `arduino-lib-builder 6671d0b`, unchanged | `board_probe` diagnostic; previous `network_adapter` backed up |
| Operator | not recorded | not recorded |
| Witness | not recorded | not recorded |
| Outcome | NOT RECORDED | NOT RECORDED |

### 4a. Diagnostic results, operator-reported

A throwaway read-only probe was run on Board B on 2026-12-10. It mounts no
filesystem, writes no eFuse and only reads the card and the camera bus.

| Item | Board B result |
|---|---|
| SD init | PASS at 40 MHz, CMD 38, CLK 39, D0 40, 1-bit |
| SD card | `SK32G`, SDHC, 30436 MB |
| SD partition and filesystem | MBR type `0x0c`, FAT32, 31913410560 bytes |
| Camera SCCB | present at `0x3c`, SDA 4 / SCL 5, XCLK 15 |
| Camera sensor | OV3660, id `0x3660` |

The evidence is in `logs/m4/gate3-readiness/boards/hardware-probe/`. It is
unwitnessed and the firmware is not the qualification build, so it is not
intake evidence and does not change any status. It does establish that the SD
card and camera are electrically functional.

The probe replaced the board's previous `network_adapter` firmware. The first
1 MB was backed up first. That backup has since been checked: it covers the
original bootloader, the partition table and the complete original application,
and every byte the probe wrote is inside it. The backup is sufficient to
restore the previous firmware, but no restore has been executed. See
[`M4-I3-BOARD-B-FLASH-RESTORE.md`](M4-I3-BOARD-B-FLASH-RESTORE.md). No eFuse
was written, so Board B is still blank for the qualification path.

The deployment target stays the development module. An external SD option for
that module is analysed in
[`M4-I3-EXTERNAL-SD-OPTION.md`](M4-I3-EXTERNAL-SD-OPTION.md). Camera support
is not required for M4.

### 4b. Proposed label text

The operator applies the labels. The text below is a proposal, not an applied
label.

| Board | Proposed label | MAC |
|---|---|---|
| A | `M4-A 7CE8B1B047A4` | `7c:e8:b1:b0:47:a4` |
| B | `M4-B 3CDC756F09AC` | `3c:dc:75:6f:09:ac` |

The witness checks that the applied label matches the MAC read from the board
and the USB serial in the inventory. A label on its own is not identity
evidence until that check is recorded.

At the 2026-12-10 scan only Board A was connected, on USB serial `5CE5198681`
and MAC `7c:e8:b1:b0:47:a4`. The S3-CAM was absent. The operator confirmed the
connected board is the dev module. That is a physical confirmation of Board A,
still unwitnessed. Board B's label check must wait until it is reconnected.

### 4c. Flash backups

Both boards now have a verified read-only flash backup. Neither backup has been
restored, and neither is a substitute for the eFuse snapshot.

| Board | Range | SHA-256 | Record |
|---|---|---|---|
| A | `0x0-0x400000` | `d741a99e...` | `board-a-backup/results.json` |
| B | `0x0-0x100000` | `3db35dac...` | `hardware-probe/results.json` |

Board A's backup covers every partition the original firmware references and
is the required precondition for flashing the qualification firmware to Board
A. See `board-a-backup/README.md` for the verified restore plan. Board B's
restore analysis is in
[`M4-I3-BOARD-B-FLASH-RESTORE.md`](M4-I3-BOARD-B-FLASH-RESTORE.md).

## 5. Why the current snapshots are not intake evidence

The existing captures in `logs/m4/gate3-readiness/boards/` were taken by the
operator and committed by the same operator. A committed hash record is
consistency evidence, not independent attestation. Until a named witness
confirms the label, the board identity and the snapshot together, the capture
stays operator-reported.

## 6. Completion and handover

When all six items are recorded and witnessed, this record becomes the input
to the readiness review. The review then decides whether Board A may enter its
first individually authorised irreversible operation. Intake completion does
not grant that authorisation; it is a separate, per-step written approval for
one named operation.

## 7. Claim separation

Intake feeds two different outcomes and must not merge them:

| Outcome | What it is | What it is not |
|---|---|---|
| Limited hardware result | One normal `D_SIGN` provisioning and signing path on Board A, independent signature verification, and selected recoverable power-cut points | Not Gate 3 qualification; not a failure-matrix result |
| Full Gate 3 qualification | The complete HQ-3.11 independent terminal-state matrix, or a formally reviewed scope reduction | Not implied by a limited hardware result |

A limited hardware result is reportable and useful. It does not move the Gate 3
decision on its own. The full matrix stays required until the remaining
independent boards exist or a reviewed change narrows the scope.
