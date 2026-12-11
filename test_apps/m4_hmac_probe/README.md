# M4 H1 HMAC probe

A read-only ESP32-S3 probe for the qualification `KEY2`. It reproduces the
provisioning-state port's `K_state` composition on silicon:

```text
K_state = HMAC-SHA256(KEY2, "m4/provisioning-state/v1")
tag     = HMAC-SHA256(K_state, first 96 field bytes)
```

- The first HMAC uses `esp_hmac_calculate()` in upstream mode. The eFuse key
  must carry purpose `HMAC_UP` (value 8).
- The second uses mbedTLS, the same primitive the port uses.
- The field vector is produced by the real `m4_state_record_encode()`.

## What it checks

| Line | Meaning |
| --- | --- |
| `H1-DETERMINISM: PASS` | three derivations of the same input agree |
| `H1-SEPARATION: PASS` | a different 24-byte domain changes the tag |
| `H1-PURPOSE-GATE: PASS` | `HMAC_KEY0` at purpose `USER` is refused |
| `H1-HMAC: PASS` | all of the above passed and no step errored |

The probe prints the domain, the field vector and the tag, never the root or
`K_state`. The station recomputes the expected tag from the root that is
actually burned into `KEY2` and compares. On Board A that root is the public
qualification vector `0x00..0x1f`, so pass `--kat-root`:

## Safety boundary

- Opens no NVS, writes no flash, generates no key, burns no eFuse.
- Only reads the HMAC peripheral and the chip revision.
- The expected tag is computed on the station; the device has no expected
  value and cannot self-certify.

## Run

```sh
source "$IDF_PATH/export.sh"
cd test_apps/m4_hmac_probe
idf.py -B build set-target esp32s3 build
idf.py -B build -p /dev/ttyACM0 flash
idf.py -B build -p /dev/ttyACM0 monitor
```

Capture the monitor output to an evidence file. Verify the tag on the station
with `tools/m4_h1_hmac_verify.py`:

```sh
tools/m4_h1_hmac_verify.py --kat-root --transcript hmac-probe.txt
```

## Restore

The probe replaces the application image. Snapshot the full board flash before
flashing and restore it afterwards with:

```sh
python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 write_flash 0x0 \
    <local-full-flash-backup.bin>
```
