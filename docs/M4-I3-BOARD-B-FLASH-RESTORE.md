# Board B flash backup and restore analysis

Status: **ANALYSED, NOT EXECUTED**. No restore has been attempted. This document
establishes whether the 1 MB backup taken before the diagnostic probe flash is
sufficient. It does not authorise a restore.

Board: S3-CAM, MAC `3c:dc:75:6f:09:ac`, USB serial `5B3E137243`.

## 1. What was written by the probe

The final probe flash command wrote three images:

| Offset | Image | Size | Range written |
|---|---|---|---|
| `0x0` | bootloader | 20,928 (`0x51c0`) | `0x0` to `0x51c0` |
| `0x8000` | partition table | 3,072 (`0xc00`) | `0x8000` to `0x8c00` |
| `0x10000` | application | 258,128 (`0x3f050`) | `0x10000` to `0x4f050` |

`esptool` erases whole 4 KiB sectors before writing, so the highest affected
boundary is `0x50000`. Every written byte is below `0x100000`.

## 2. Backup

| Field | Value |
|---|---|
| Range | `0x0` to `0x100000` |
| Size | 1,048,576 bytes |
| SHA-256 | `3db35dac11f3d9dd43ee8d22d69ee670c6d7c4fdf2c9bd275f54d955a5db65a2` |
| Copy 1 | `<offline-backup>/ttyACM0-cam-0x0-0x100000.bin` |
| Copy 2 | `/tmp/opencode/backups/ttyACM0-cam-0x0-0x100000.bin` |

Both copies hash to the same value.

The backup contains two complete images with their appended SHA-256:

| Image | Offset | Length | Appended hash |
|---|---|---|---|
| Original bootloader | `0x0` | `0x4580` | verified |
| Original factory app | `0x10000` | `0xa6fa0` | verified |

The original app descriptor reads project `network_adapter`, version
`55a9703-dirty`.

## 3. Original flash layout

| Partition | Offset | Size | End | In backup |
|---|---|---|---|---|
| nvs | `0xa000` | `0x5000` | `0xf000` | yes |
| phy_init | `0xf000` | `0x1000` | `0x10000` | yes |
| factory (app) | `0x10000` | `0xc0000` | `0xd0000` | yes, app ends `0xb6fa0` |
| etc | `0xd0000` | `0x70000` | `0x140000` | no |
| linux | `0x140000` | `0x400000` | `0x540000` | no |
| rootfs | `0x540000` | `0x780000` | `0xcc0000` | no |
| home | `0xcc0000` | `0x340000` | `0x1000000` | no |

The original app is `0xa6fa0` bytes inside a `0xc0000` factory partition, so it
fits with `0x19060` bytes spare. It ends at `0xb6fa0`, which is inside the
backup and inside the original partition.

## 4. Coverage verdict

| Question | Answer |
|---|---|
| Are the original bootloader and partition table covered? | Yes. `0x0` to `0x4580` and `0x8000` to `0x8c00` are inside the backup. |
| Does the complete original application fit in the backup? | Yes. It ends at `0xb6fa0`, well below `0x100000`. |
| Were any regions outside the backup written? | No. The highest written boundary is `0x50000`. `etc` starts at `0xd0000`. |
| Are other modified regions backed up? | Nothing above `0x100000` was modified, so nothing else needs a backup. |

Restoring the full 1 MB therefore restores every byte the probe flash changed.
The previous firmware is fully restorable, subject to the conditions below.

## 5. Conditions before a restore

1. Re-verify the backup hash immediately before use.
2. Restore the whole 1 MB at `0x0`, not only the application image.
3. Confirm the board MAC before writing.
4. Do not boot another firmware under the probe partition table first. The
   probe table declares a 1 MB factory partition that overlaps the original
   `etc` partition (`0xd0000` to `0x110000`). The probe never writes there, but
   a different firmware could. Restore directly from the bootloader.
5. Flash encryption is off (`SPI_BOOT_CRYPT_CNT` is 0), so a plain restore is
   valid. If it were on, this plaintext backup would not be usable.

## 6. Restore command, for a separately authorised run

```
esptool.py --chip esp32s3 --port /dev/ttyACM0 -b 460800 \
  write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0 <offline-backup>/ttyACM0-cam-0x0-0x100000.bin
```

Verify after the write:

```
esptool.py --chip esp32s3 --port /dev/ttyACM0 verify_flash 0x0 \
  <offline-backup>/ttyACM0-cam-0x0-0x100000.bin
```

Then read the partition table and the app descriptor and compare them with
section 3 and section 2. Do not run the original firmware until the table and
descriptor match.

## 7. Residual limits

- The backup is a diagnostic-state backup, not a qualified release artifact.
- It covers flash only. It does not capture eFuse, which is still blank.
- A restore is a flash write and needs its own permission. It is not part of
  the read-only intake and it is not required for Gate 3.
- This backup belongs to Board B only. It says nothing about Board A. Board A
  needs its own backup, with its own verified hash and offset map, before any
  firmware is flashed to it.
