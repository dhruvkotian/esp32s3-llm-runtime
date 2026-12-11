# Hardware probe evidence, Board B (S3-CAM)

Status: **diagnostic, unwitnessed**. This is not intake completion, not the
qualification firmware and not Gate 3 progress.

## What was run

A throwaway ESP-IDF 5.4.4 application, built outside the frozen tree, was
flashed once on the S3-CAM to answer two questions without any eFuse write:

1. Does the SD card work with the runtime's validated 1-bit pin profile?
2. Is a camera present, and which sensor is it?

The probe does not mount a filesystem and does not write to the card. It
initialises the raw `sdmmc` driver, reads the MBR and the FAT boot sector, and
scans the camera SCCB bus.

## Result

| Item | Result |
|---|---|
| chip | ESP32-S3, 2 cores, rev v0.2 |
| MAC | `3c:dc:75:6f:09:ac` |
| SD init | PASS, 40 MHz, 54 ms |
| SD card | `SK32G`, SDHC, 30436 MB |
| SD partition | MBR, type `0x0c`, LBA 2048, 62330880 sectors |
| SD filesystem | FAT32, 512 B sectors, 32 sectors per cluster, 31913410560 bytes |
| camera SCCB | one device at `0x3c` on SDA 4 / SCL 5 |
| camera sensor | OV3660, id `0x3660`, XCLK on GPIO 15 |

The SD pins match the runtime's documented S3-CAM profile: CMD 38, CLK 39,
D0 40, 1-bit.

## Artifacts

- `results.json`: machine-readable result.
- `cam-serial.txt`: the captured serial log, printable characters only.
- `probe.c`, `sdkconfig.defaults`: the exact source and configuration used.

Hashes:

- source `sha256 6df5f69156be5745f2e17f49bc6c27c66dc206bb0c326e983da9fcbaa3c88df3`
- ELF `sha256 5aff69fcf6cec5a2686f7aed6f86d7c4dc5d105eb6cb0961293d7c61303304c5`
- app image `sha256 6e6d9d8a1a9a2ea3e341dcff09f6658b2740cada610b71df3cf31dfd137cd78f`

## Board state change

The board previously ran `network_adapter 55a9703-dirty`. The first 1 MB was
backed up before flashing:

- range `0x0-0x100000`
- `sha256 3db35dac11f3d9dd43ee8d22d69ee670c6d7c4fdf2c9bd275f54d955a5db65a2`
- path `/tmp/opencode/backups/ttyACM0-cam-0x0-0x100000.bin`

The backup can restore the previous firmware. Only flash content changed. No
eFuse was written, so the board is still blank for the qualification path.

## Restore analysis

The backup was checked before it is relied on:

- the probe wrote `0x0` to `0x51c0`, `0x8000` to `0x8c00` and `0x10000` to
  `0x4f050`, so the highest written boundary is `0x50000`;
- the original bootloader is `0x4580` bytes at `0x0` and its appended SHA-256
  verifies;
- the original app is `0xa6fa0` bytes at `0x10000`, ends at `0xb6fa0` inside the
  original `0xc0000` factory partition, and its appended SHA-256 verifies;
- every written byte is below `0x100000`, so the 1 MB backup covers all of it;
- nothing above `0x100000` was written, so the `etc`, `linux`, `rootfs` and
  `home` partitions are untouched and need no backup.

The previous firmware is therefore fully restorable by writing the whole 1 MB
back at `0x0`. A second copy is at
`<offline-backup>/ttyACM0-cam-0x0-0x100000.bin`, same hash. The full
analysis and the conditions are in `docs/M4-I3-BOARD-B-FLASH-RESTORE.md`. No
restore has been executed.

## Limits

- Unwitnessed. The operator and the agent are the same party here.
- The probe is not the qualification build. It proves the card and camera are
  electrically functional, not that the runtime mounts or uses them.
- No image capture was attempted. A camera image test needs the camera driver
  and the module's full pin map.
- This does not satisfy the `Board allocation` or `Authorization` readiness
  items, and it does not authorise any burn.
