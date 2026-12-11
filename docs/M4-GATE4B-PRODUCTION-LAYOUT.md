# M4 Gate 4B production partition layout (proposal)

Status: **PROPOSED, NOT AUTHORISED**. This is a design proposal for the later
Gate 4B work. It is not a build input, it is not selected by
`sdkconfig.secure.defaults`, and it does not change the Phase 1 package or the
frozen milestone `7681495`.

The qualification build keeps `partitions.secure.csv`: one `factory` slot and no
OTA partitions. That layout is correct for the D_SIGN pilot but cannot support a
conventional dual-slot OTA arrangement. ESP-IDF needs `otadata` and at least two
OTA application slots. Gate 4B therefore needs its own table.

## 1. Proposed table

Target: 16 MiB flash, Secure Boot v2, flash encryption, same key-record
offsets as the pilot. Bootloader at `0x0` and the partition table at `0xC000`
are fixed locations, not CSV rows.

| Partition | Type | Subtype | Offset | Size | Flags |
| --- | --- | --- | --- | --- | --- |
| partition table | special | | `0xC000` | `0xc00` | not a CSV row |
| `nvs` | data | `nvs` | `0xD000` | `0x4000` | |
| `phy_init` | data | `phy` | `0x11000` | `0x1000` | |
| `m4keys` | data | `undefined` | `0x12000` | `0x1000` | `encrypted` |
| `m4ds` | data | `undefined` | `0x13000` | `0x1000` | `encrypted` |
| `otadata` | data | `ota` | `0x14000` | `0x2000` | |
| `ota_0` | app | `ota_0` | `0x20000` | `0x300000` | |
| `ota_1` | app | `ota_1` | `0x320000` | `0x300000` | |

`0x620000` to `0xFFFFFF` (`0x9E0000`, about 9.9 MiB) stays unallocated until a
Gate 4B storage decision. Do not add partitions for a model cache or logs
without a separate sizing decision.

## 2. Why this shape

- No `factory` partition. The frozen design requires `ota_0` to hold the
  provisioning image and `ota_1` the production image, with no factory app to
  pre-empt OTA selection. See `M4-PROVISIONING.md` section 3.1.3.
- `otadata` is `0x2000` bytes, two sectors, as ESP-IDF expects.
- `ota_0` and `ota_1` are equal, `64 KiB` aligned, and 3 MiB each. The measured
  secure application is about 388 KiB, so 3 MiB leaves room for growth while
  matching the pilot's application limit.
- `m4keys` and `m4ds` keep the pilot offsets `0x12000` and `0x13000`, so the
  factory transition does not move a provisioned identity. Both stay one
  `0x1000` encrypted record.
- The bootloader margin rule from Phase 1 section 6.1.2 still applies: the
  partition table at `0xC000` must leave at least `0x1000` bytes above the signed
  bootloader.

## 3. Differences from the qualification layout

| Property | Qualification `partitions.secure.csv` | Gate 4B proposal |
| --- | --- | --- |
| Application slots | one `factory` | `ota_0` and `ota_1`, no `factory` |
| `otadata` | absent | present, `0x2000` |
| OTA capable | no | intended, pending validation |
| `m4keys` / `m4ds` | `0x12000` / `0x13000` | unchanged |
| Partition table | `0xC000` | `0xC000` |
| App limit | 3 MiB | 3 MiB per slot |

## 4. Required validation before Gate 4B

This proposal is not validated. Before it may be used:

1. generate the table with `gen_esp32part.py` and confirm it rejects no row;
2. run `check_sizes.py` with the real signed bootloader and require the
   `0x1000` margin;
3. confirm the exact-generation replica and anti-rollback rules in
   `M4-I3-OTA-COMPATIBILITY.md` Option A and `M4-I3-REPLICA-IMAGE.md`;
4. confirm both OTA slots hold images with the required `secure_version`;
5. record the table hash and a `build-record` layout and margin record;
6. keep the disarmed build, `partitions.csv`, `partitions.secure.csv`, the
   Phase 1 package, and the frozen milestone untouched.

No Gate 4B build, flash, OTA transition, or eFuse operation is authorised by
this document.
