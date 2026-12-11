# M4-I3 D_SIGN qualification application

This is a separate, disarmed ESP-IDF application for the limited two-board
D_SIGN pilot. It implements the observable eleven-stage sequence from
`docs/M4-PROVISIONING.md` section 13.5 on top of the same authenticated store,
partition layout and cryptographic primitives that the frozen core expects.

It is not a release, it is not the production provisioning app, and it does not
change commit `7681495`, tag `m4-design-baseline-v1`, or any committed adapter.
The committed `m4_dsign_device.c` and `m4_dsign.c` remain authoritative for the
ordering and semantics that this app mirrors.

## Scope and stop line

The build is disarmed by default:

```
CONFIG M4Q_ALLOW_IRREVERSIBLE=0
CONFIG M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=0
```

Every irreversible handler checks that flag first and refuses before it reads
or writes an eFuse. The app never provisions on boot. Each eFuse burn is a
separate console command with:

- the exact board MAC repeated on the command line,
- a non-zero 32-byte hex authorisation token,
- a fresh before snapshot,
- a comparison against the expected prior state,
- a fresh after snapshot that must read back the intended purpose and
  protection bits.

The token is a local interlock, not the authorisation itself. The real
authorisation is a separate written decision for each burn.

Nothing in this directory has been flashed to a board and no eFuse operation
has been run.

## Build

```sh
. /home/dhruvk/esp/esp-idf-v5.4.4/export.sh
idf.py -B build-disarmed build
scripts/structural_check.sh build-disarmed
scripts/build_record.sh build-disarmed
```

`build_record.sh` writes `artifacts/build-record.txt` with the source manifest,
toolchain, configuration and output image hashes. `scripts/repro_check.sh`
rebuilds into two fresh directories and compares the images byte for byte.

For a secure build, run the record in secure mode after the build:

```sh
BUILD_RECORD_SECURE=1 \
BUILD_RECORD_OVERLAY="$SIGN_WORK/sdkconfig.secure" \
BUILD_RECORD_CONFIG_JSON="$SIGN_WORK/build-record.config.json" \
    scripts/build_record.sh build-secure "$SIGN_WORK/build-record.txt"
```

Secure mode requires `sdkconfig.secure.defaults`, the explicit
`sdkconfig.secure`, and the effective `build-secure/sdkconfig`. It fails if any
is missing, checks the effective options against
`scripts/secure_config_expectations.txt`, and writes the three configuration
hashes plus the image hashes to `build-record.config.json`.

The secure build uses `partitions.secure.csv`, the Candidate A layout recorded
on 2026-12-10: partition table at `0xC000`, factory application at `0x20000`,
`m4keys` at `0x12000`, and `m4ds` at `0x13000`. `sdkconfig.secure.defaults`
selects that file and offset. The record adds `partition_layout` to
`build-record.config.json` with the offset, CSV path, and CSV SHA-256, and
includes the CSV in the source manifest and in `sha256sums`. A missing or
non-existent CSV is rejected.

Secure mode also fails if the signed bootloader leaves less than `0x1000` bytes
below the partition table. The record writes a `bootloader_margin` block with
the bootloader size, offset, margin, and the required minimum. A larger
bootloader fails the record instead of consuming the reserve.

`partitions.secure.csv` holds data and application partitions only. The primary
bootloader at `0x0` and the primary partition table at the configured offset are
special locations, not CSV entries. This layout is qualification-only: one
`factory` slot, no `otadata`, `ota_0`, or `ota_1`. Gate 4B keeps the separate
proposal in `docs/M4-GATE4B-PRODUCTION-LAYOUT.md`.

`scripts/test_build_record.sh` exercises this path with the real secure layout,
build signing disabled, and no production keys. It checks that the offset, CSV
hash, and margin are reproducible and recorded, and that a margin below `0x1000`
is rejected. The test build is armed so the record uses the secure structural
profile.

## Structural checks

There are two independent profiles:

| Profile | Checker | Regression test |
| --- | --- | --- |
| Disarmed | `scripts/structural_check.sh` | covered by the disarmed build |
| Secure | `scripts/structural_check_secure.sh` | `scripts/test_structural_check_secure.sh` |

The disarmed checker is frozen and unchanged. The secure checker understands
the armed build, the Candidate A layout, and every option in
`scripts/secure_config_expectations.txt`. The frozen record generator still
embeds the disarmed checker, so secure records go through
`scripts/build_record_secure.sh`: it runs the frozen generator, replaces only
the structural section with the secure result, and refuses to write the record
unless the secure checker passes with zero failures. The frozen script is not
modified.

```sh
BUILD_RECORD_DEFAULTS=sdkconfig.secure.defaults \
BUILD_RECORD_OVERLAY="$SIGN_WORK/sdkconfig.secure" \
BUILD_RECORD_CONFIG_JSON="$SIGN_WORK/build-record.config.json" \
    scripts/build_record_secure.sh build-secure "$SIGN_WORK/build-record.txt"
```

The secure regression test builds a hermetic fixture, proves it passes with
zero failures, then mutates each enforced property and proves the checker
rejects it: every mandatory and forbidden configuration option, the armed
macros, the bootloader header options, the partition offsets and encrypted
flags, a stray OTA partition, the bootloader margin, the application size, and
the partition-table geometry.

The last local run produced:

- application image `dfd3372e99dcd48f58f911e26b8cc03ea3fc7bbf706647225918eb276a59dd3e`
- bootloader image `75c187d6e8957f6b43d3e93e488994dd2623e3bc5f1dd065a24ecde6e7ace95e`
- partition table `b0df7ecccca440b6abf839df8680c9c82edc9839a31922ae5440ed6805a4cb73`

The image hash changes whenever a source file changes; use the values in the
current `artifacts/build-record.txt`, not the values in this paragraph.

## Commands and stages

| Stage | Command | What it does |
| --- | --- | --- |
| 1 | `inspect` | read-only eFuse, partition and store view |
| 2 | `preflight <mac>` | exact MAC match, initial snapshot, gate report |
| 3 | `key2 burn <mac> <token>` | burn KEY2 as HMAC_UP with the public test root |
| 4 | `kat` | HMAC known-answer test for K_wrap, K_floor, K_state |
| 5 | `identity` | seal D_UNWRAP, generate RSA-3072, temporary DS HMAC key |
| 6 | `encrypt` | `esp_ds_encrypt_params()`, write and verify m4ds |
| 7 | `pending` | write and authenticate `dsign_pending` before KEY3 |
| 8 | `key3 burn <mac> <token>` | burn KEY3 as purpose 7 |
| 9 | `protect burn <mac> <token>` | finish the protection bits and WR_DIS.RD_DIS |
| 10 | `sign` | DS self-test signature and on-device verification |
| 11 | `ready` | authenticated `keys_ready`, pending removed atomically |

`status`, `resume`, `reset <mac>` and `export` are support commands. Stage
aliases `stage1` .. `stage11` are accepted with the same arguments.

Stage 5 must be followed by 6, 7 and 8 in the same boot. The temporary DS HMAC
key exists only in RAM and is never stored. A reset before stage 8 restarts
from stage 5. After stage 8 the app only resumes from the stored m4ds record
and never regenerates the key or the DS parameters.

## Persistent records

The store lives in the `nvs` partition and is authenticated, not encrypted.
Every state record is sealed with `HMAC-SHA256(K_state)`, where
`K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1")` and `D_ROOT` is
KEY2.

- `dsign_pending`: the frozen 172-byte layout, HMAC over the first 140 bytes.
- `keys_ready`: a 140-byte sealed record with counter, public key hash, DS
  record hash and the previous record hash.
- `fault`: a sealed terminal record carrying status, failed step, KEY3 state,
  policy and the available hashes.
- `pem`: the public key only. The private key never leaves RAM.
- `prod`: the production-active marker. Any non-zero value blocks the app.

The m4ds and m4keys partitions are `data/undefined`, exactly 4096 bytes,
encrypted and not read-only. The m4ds record is 1604 bytes plus zero padding
to 1616; the raw tail must be physically erased. The D_UNWRAP record is the
sealed AES-256-GCM blob from section 3.4.1 under
`K_wrap = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")`.

## Interruption and recovery

| Observed state | Resume | Reset |
| --- | --- | --- |
| KEY3 blank, no pending | nothing to resume | erase and restart at stage 5 |
| KEY3 blank, pending present | restart at stage 5 | allowed |
| KEY3 purpose 7, protection partial | run `protect burn` | refused |
| KEY3 purpose 7, WR_DIS.RD_DIS clear | run `protect burn` | refused |
| KEY3 purpose 7, fully protected | `resume` signs and writes ready | refused |
| KEY3 purpose not 7 | scrap | refused |
| ready present | export only | refused |

A missing, unauthenticated or mismatched pending record after KEY3 is treated
as quarantine, never as a retry.

## Independent verification on the workstation

Stage 10 prints the public PEM, the 32-byte self-test digest and the 384-byte
little-endian DS signature. The station can reproduce the digest with

```
SHA256("m4/ds-selftest/v1" || mac[6] || attempt_id[32])
```

then reverse the signature to big-endian and verify it with

```sh
openssl pkeyutl -verify -pubin -inkey public.pem \
    -pkeyopt digest:sha256 -in digest.bin -sigfile signature_be.bin
```

The same PEM and signature are enough to repeat the check on a second host.
Stage 10 also changes one bit of the self-test digest and requires the same
verifier to reject it, so a verifier that always returns true cannot pass.
Stage 5 generates the RSA-3072 key, the temporary DS HMAC key and the IV inside
an explicit `bootloader_random_enable()` window; the ESP32-S3 HWRNG is not a
guaranteed true source in application context without it.

## The real gate on Board A

The frozen core requires `SECURE_BOOT_EN=1` and `SPI_BOOT_CRYPT_CNT` in
`{1,3}` before it runs. The qualification app keeps that precondition: stages 5
to 11 refuse while Secure Boot and flash encryption are off. Board A already
has the qualification `KEY2` burned under Decision 2 and is otherwise blank for
this sequence, so the current firmware can run stage 1, stage 2, a read-only
stage 3 verification (do not burn `KEY2` again) and stage 4 (KAT), and must
then stop.

Enabling Secure Boot and flash encryption is a separate irreversible decision
with its own provisioning, key custody and recovery story. It is not part of
this app and it is not authorised here. If that decision is not taken, the DS
stages remain formally blocked and the pilot cannot produce a hardware DS
signature on Board A.

Hardware status on 2026-12-10: Board A has the disarmed image flashed, then the
armed image, and KEY2 is burned as `HMAC_UP` with read and write protection. The
three KAT values match and survive a reset. `SECURE_BOOT_EN` and
`SPI_BOOT_CRYPT_CNT` remain 0, so stages 5 to 11 are still blocked. Evidence is
under `logs/m4/gate3-readiness/dsign-qualification/`.

## Decision points

1. Review this app and its build record before any flash.
2. `KEY2` is already burned on Board A under Decision 2. Verify it read-only;
   do not burn it again.
3. Authorise the KEY3 burn separately.

No flash, no Secure Boot and no flash encryption operation has been performed
by this work. The only eFuse burn on Board A is `KEY2`, under Decision 2.
