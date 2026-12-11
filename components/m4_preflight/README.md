# M4-I1 read-only eFuse preflight

This component answers one question before any irreversible M4 operation: does
the attached ESP32-S3 match the frozen factory baseline closely enough to be
provisioned? It reads the chip, flash and eFuse state and produces `PASS`,
`FAIL` or `BLOCKED`. It never writes an eFuse.

The design is in [`docs/M4-PROVISIONING.md`](../../docs/M4-PROVISIONING.md),
section 6.2.1. This component is implementation, not a change to that design.

## Guarantees

- **No write path.** The only eFuse functions in the component are
  `esp_efuse_read_field_blob()` and `esp_efuse_read_block()`. There is no
  write, batch-write, commit, read-protect, write-protect or secure-version
  update call. `host/check_m4_preflight.sh` fails the build if one appears.
- **Separate from provisioning.** The component does not depend on, include or
  link a provisioning component. No burn code is present to call by accident.
- **Protection before content.** A read-protected key block is never read. Its
  content is reported as unknown, never as zero, and a manifest that requires a
  protected block to be blank is `BLOCKED`, not `PASS`.
- **Fail closed.** An unreadable field is `BLOCKED`. A mismatch is `FAIL`. A
  missing, unknown or out-of-range manifest field is `BLOCKED`. The overall
  verdict is `FAIL` if any check fails, otherwise `BLOCKED` if any check could
  not be decided, otherwise `PASS`.
- **No secret output.** Key blocks are read only to decide blank or programmed.
  The read buffer is zeroised and no key bytes or digest are printed.

## Files

| File | Role |
|---|---|
| `include/m4_preflight_facts.h` | Shared list of inspected single-bit fields |
| `include/m4_preflight_manifest.h` | Manifest parser and schema types |
| `include/m4_preflight.h` | Snapshot, findings and evaluator API |
| `m4_preflight_manifest.c` | Line-oriented manifest parser |
| `m4_preflight_schema.c` | Schema, defaults and canonical emitter |
| `m4_preflight_eval.c` | Pure evaluator, no hardware access |
| `m4_preflight_s3.c` | ESP32-S3 read-only capture layer |

## Manifest

The manifest is the frozen station expectation. The format is intentionally
small and diffable:

```
# comment
name = value
```

Values are decimal, `0x` hex, `0b` binary, or `true`/`false`. Unknown names,
duplicate names and overlong lines are rejected. The evaluator requires every
schema field, so a truncated manifest checks less and fails closed instead of
silently passing.

The schema covers:

- chip model, revision, wafer version and block version
- flash size and `SPI_BOOT_CRYPT_CNT`
- `SECURE_VERSION` as a 16-bit unary prefix
- `SECURE_BOOT_EN`, the three revocation bits and `WR_DIS` for them
- every key purpose, read-disable and write-disable bit for `KEY0` to `KEY5`
- the `BLOCK_USR_DATA`, `BLOCK_SYS_DATA2` and `KEY5` blank state
- the full `WR_DIS.DIS_ICACHE` alias group and every download/JTAG control bit

`key.N.empty = 1` means "must be blank and verifiably readable". If the block is
read-protected, the verdict is `BLOCKED`; a read that returns zeros is not
accepted as evidence.

### Freezing a manifest

1. Run the read-only preflight on the board.
2. Record the actual chip revision, wafer version, block version and flash size
   from the report.
3. Write them into a manifest and freeze it with the board batch.
4. Run again. `PASS` means the board matches the frozen baseline.

The checked-in
[`factory.manifest`](../../examples/m4_preflight/main/manifest/factory.manifest)
is the blank development baseline. It is a template, not a claim about every
S3 batch. A production station must freeze the values from its own silicon
record.

## Running

Host tests need no board:

```sh
cd host
make check-m4-preflight
```

Device build and flash:

```sh
idf.py -C examples/m4_preflight set-target esp32s3
idf.py -C examples/m4_preflight build
idf.py -C examples/m4_preflight -p /dev/ttyACM0 flash monitor
```

The firmware prints the manifest SHA-256, the observed chip and flash state,
one line per finding, and a final `RESULT` line. It does not reboot and does
not write anything.

`CONFIG_EFUSE_VIRTUAL=y` makes the eFuse reads simulated, so the firmware
reports `BLOCKED` instead of certifying a virtual device.

## Limitation

This milestone covers a blank or factory-baseline device. It does not inspect
provisioned key fingerprints, because a manifest cannot carry secret key
material and this profile has no key-fingerprint field yet. A provisioned-device
inventory is a later implementation revision, not a change to the frozen
design.
