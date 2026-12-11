# M4 entropy probe

A disarmed ESP32-S3 test app for the hardware entropy experiment. It exercises
the same RNG integration the D_SIGN path uses, without generating a key,
writing an eFuse or touching a flash partition.

## What it measures

Two phases, 4096 bytes each:

1. `early`: `esp_fill_random()` with no RF and no bootloader entropy window.
   This is diagnostic. A cold-boot early RNG is not expected to be fully
   conditioned, so a failure here is recorded, not enforced.
2. `window`: `esp_fill_random()` inside
   `bootloader_random_enable()` / `bootloader_random_disable()`. This is the
   required path. It runs three times and every run must pass.

Each sample is checked for:

| Test | Bound |
| --- | --- |
| Bit balance | 0.49 to 0.51 |
| Byte chi-square (255 df) | below 330 |
| Lag-1 serial correlation | between -0.05 and 0.05 |
| Duplicate 32-bit words | at most 1 in 1024 |
| Bit-run z score | between -4 and 4 |

The app prints `ENTROPY-PROBE: PASS` or `ENTROPY-PROBE: FAIL`.

## Safety boundary

- No secure boot, flash encryption or eFuse operation.
- No partition is written by the app.
- Snapshot the full board flash before the experiment and restore it
  afterwards. Use your own local backup path; do not commit it.
- The app prints no secret and no board identifier.

## Run

```sh
source "$IDF_PATH/export.sh"
cd test_apps/m4_entropy_probe
idf.py -B build set-target esp32s3 build
idf.py -B build -p /dev/ttyACM0 flash
idf.py -B build -p /dev/ttyACM0 monitor
```

Capture the monitor output to an evidence file. The expected evidence is the
full boot log, all five phase lines and the final verdict.

## Restore

```sh
python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 write_flash 0x0 \
    <local-full-flash-backup.bin>
```
