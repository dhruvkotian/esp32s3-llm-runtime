# Board A flash backup

Status: **captured, verified, unwitnessed**. No restore has been run. This is
preparation for a separately authorised qualification flash.

Board A: dev module, MAC `7c:e8:b1:b0:47:a4`, USB serial `5CE5198681`,
module ESP32-S3-WROOM-1-N16R8.

## Capture

| Field | Value |
|---|---|
| Range | `0x0` to `0x400000` |
| Size | 4,194,304 bytes |
| SHA-256 | `d741a99ede9683053f65d07b6d9ad1e1859f9b3f32d0243be0b956749e228d84` |
| Path | `<offline-backup>/board-a-7ce8b1b047a4-0x0-0x400000.bin` |
| Tool | esptool 4.12.0 |
| Operation | read only |

The whole capture was a flash read. No flash write and no eFuse write was
performed.

## Original layout

| Partition | Offset | Size | End |
|---|---|---|---|
| nvs | `0x9000` | `0x5000` | `0xe000` |
| otadata | `0xe000` | `0x2000` | `0x10000` |
| app0 | `0x10000` | `0x140000` | `0x150000` |
| app1 | `0x150000` | `0x140000` | `0x290000` |
| spiffs | `0x290000` | `0x160000` | `0x3f0000` |
| coredump | `0x3f0000` | `0x10000` | `0x400000` |

The partition table ends at `0x400000`. Nothing above it is referenced by the
original firmware.

## Verification

- The partition table bytes match a separate live read of `0x8000`.
- The bootloader is `0x4e00` bytes at `0x0`; its appended SHA-256 verifies.
- app0 is `0xee290` bytes at `0x10000`, ending at `0xfe290` inside the app0
  partition; its appended SHA-256 verifies. Project `arduino-lib-builder`,
  version `6671d0b`.
- app1 contains no image.
- The backup therefore contains the complete original firmware and its data
  partitions.

## Restore plan, for a separately authorised run

```
esptool.py --chip esp32s3 --port /dev/ttyACM1 -b 460800 \
  write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0 <offline-backup>/board-a-7ce8b1b047a4-0x0-0x400000.bin
```

Then verify:

```
esptool.py --chip esp32s3 --port /dev/ttyACM1 verify_flash 0x0 \
  <offline-backup>/board-a-7ce8b1b047a4-0x0-0x400000.bin
```

Re-read the partition table and the app0 descriptor and compare them with the
tables above.

## Conditions and limits

- Confirm the MAC before writing. Port names can change.
- Re-verify the backup hash immediately before use.
- Restore the full 4 MB, not only the app.
- If the qualification flash writes above `0x400000`, extend this backup to
  cover those sectors first, or erase them after the restore, because the
  original firmware does not reference them.
- Flash encryption is off, so a plain restore is valid.
- This backup belongs to Board A only. It says nothing about Board B.
- A restore is a flash write and needs its own permission.
