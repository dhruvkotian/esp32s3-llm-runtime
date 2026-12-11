# M4: production provisioning, device trust and measurement reporting

<!-- design-revision-2-start -->
Design revision: 2 (amendment A1, section 13). Revision 1 remains frozen and
tagged as `m4-design-baseline-v1`
(`d98aaa5c935afee98a5bbd712673bf458e6d2c05`). Section 13 is additive: it leaves
sections 1 to 12 in place and is authoritative where it differs from them.
Correction A3 at the end supersedes the "No eFuse has been burned" sentence
below and scopes the ALLOW_EFUSE_RD_DIS rejection to the production build.
<!-- design-revision-2-end -->
Status: design. Nothing in this document is implemented, provisioned or
qualified. No eFuse has been burned. M1 to M3 remain the implemented and
measured track. The purpose of M4 is to settle the design and the threat-model
delta before any irreversible provisioning step.

This document answers five questions:

1. What is the device root of trust, and how are device secrets derived or
   provisioned?
2. Which keys sign packages, wrap model keys, authenticate devices and
   authorise updates?
3. How does the version floor survive resets, interrupted updates and factory
   resets?
4. What is the provisioning lifecycle, including rotation, recovery,
   replacement and decommissioning?
5. What can the device authenticate and report, without claiming hardware
   attestation the ESP32-S3 does not provide?

It also records the boundary that matters most for every claim below:
protecting a secret at rest is not the same as protecting it after firmware has
access to it.

Decision summary:

| Question | Decision |
|---|---|
| Device root of trust | `D_ROOT` in eFuse; HMAC derives `K_wrap`, `K_floor` and `K_state`; a separate DS key signs reports |
| Key roles | `P_SB_ACTIVE` and `P_SB_STANDBY` sign firmware; `P_ROOT` certifies `P_REL`; `P_REL` signs packages and releases; `D_UNWRAP` receives the wrapped DEK; `D_SIGN` authenticates the device |
| Rollback protection | eFuse `SECURE_VERSION` security generation and exact floor, plus an HMAC-authenticated A/B NVS floor |
| Provisioning lifecycle | `blank`, `keys_ready`, `provisioned`, `production_pending`, `production_active` |
| Measurement reporting | A device-signed report over firmware, model and floor fields; not vendor attestation |

The claim in one sentence: M4 protects keys at rest and binds packages and
reports to a device. It does not protect plaintext or key use from compromised
firmware.

Corrections in this revision:

- `KEY0` and the standby digest in `KEY4` are write-protected only. They are
  never read-protected, because the bootloader must read the digest.
- The factory preflight burns every secret key and sets every read and write
  protection before `SECURE_BOOT_EN` is burned.
- Secure Boot is enabled before any application executes. The first application
  to run is the signed provisioning image, verified by the ROM and the
  second-stage bootloader. A signed image that runs with `SECURE_BOOT_EN=0` is
  not verified by the hardware and is not a trusted provisioning environment.
- Secure Boot firmware-signing keys are separate from `P_REL`. `P_SB_ACTIVE`
  and `P_SB_STANDBY` sign the bootloader and application images; `P_REL` signs
  only model manifests, release records and provisioning records.
- The provisioning-to-production transition is an OTA selection between two
  pre-staged signed images, with an authenticated state record and a documented
  power-failure recovery path.
- The shared bootloader enables `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` and
  `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`. The provisioning image carries
  `SECURE_VERSION=0`; the production image carries `SECURE_VERSION=1`, the
  retirement generation. While `G=0`, the bootloader still accepts the
  provisioning image if the production image cannot run; after the burn, the
  bootloader rejects the provisioning image.
- The partition table contains no factory application partition. With erased
  `otadata`, the bootloader selects the first OTA slot, `ota_0`, which holds the
  provisioning image.
- Once the production image burns `SECURE_VERSION` to the retirement
  generation, the provisioning image is permanently retired. The provisioning
  image reads the eFuse generation before every key operation and refuses all of
  them when it is at or above the retirement generation. This check does not
  depend on NVS or `otadata`, so a replayed pre-production snapshot cannot
  re-enable provisioning.
- Both factory images keep full UART ROM download mode until the final
  lockdown burn. Secure Download mode and permanent download disable are
  explicitly not selected in either build.
- Decommission is a separate one-way marker in `KEY5` (`BLOCK_KEY5`), not a
  `SECURE_VERSION` value. Every image checks it before `K_wrap` derivation,
  `D_UNWRAP` unsealing, model loading and `D_SIGN` signing. See section 5.4.
- A stale floor fails closed. `anchor_stale` blocks model loading and
  inference, not only updates. The NVS record `security_generation` may lag the
  eFuse generation; the eFuse floor `C = G * 1024` always wins, and a record
  that claims a floor at or above `C + 1024` is stale.
- A generation advance and its NVS commit are staged. A power loss completes
  the staged update or falls back to the eFuse floor `C`; it never falls back to
  a floor below `C`.
- Flash encryption is release mode: `SPI_BOOT_CRYPT_CNT=7` is write-protected,
  the download encryption and cache controls are burned, and every ROM download
  path has an explicit disable bit.
- Two Secure Boot digests are provisioned at factory and digest slot 2 is
  revoked. `KEY4` is not a spare.
- `KEY5` is purpose-locked to `USER`, left blank and writable at the factory,
  and used only for the one-way decommission marker. The reserved
  `BLOCK_SYS_DATA2` block is not repurposed.
- The model anchor is `SECURE_VERSION` in `EFUSE_BLK0`, a 16-bit unary counter
  shared with firmware anti-rollback. It provides at most 16 advances. The
  rollback-first profile uses 1024 versions per advance, so the floor
  `C = G * 1024` bounds the lost-NVS rollback window at 1023 versions and caps
  `model_version` at 16384. The first advance is the production retirement
  generation, so the production model namespace starts at 1024.
- `WR_DIS.DIS_ICACHE` (bit 2) is burned only at final lockdown, after all 14
  fields in its alias group have their final values. `DIS_ICACHE`,
  `DIS_DCACHE`, `DIS_APP_CPU`, `DIS_USB_SERIAL_JTAG`, `STRAP_JTAG_SEL` and
  `USB_PHY_SEL` are deliberately zero.
- `WR_DIS.SECURE_VERSION` (bit 18) and `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE`
  (bit 19) are never burned. Bit 18 would freeze `SECURE_VERSION`; bit 19 would
  freeze the wafer and block version disables. The individual download-disable
  fields are burned directly.
- The `D_UNWRAP` blob has a versioned AES-GCM format with nonce, tag, AAD and
  device-key generation, plus a canonical 16-byte-aligned storage record.

## 1. Scope

In scope for the design:

- The ESP32-S3 root of trust and eFuse allocation.
- Publisher and device key roles, including rotation and revocation.
- Package key delivery to a device.
- The non-rollbackable model version floor and its storage.
- The provisioning lifecycle and its ceremonies.
- A device-signed measurement report and its verification procedure.
- The threat-model delta, non-properties and residual risks.

Out of scope for M4:

- A TEE, secure enclave or runtime memory integrity.
- Protection against physical probing, decapsulation or unrestricted fault
  injection.
- A vendor-rooted attestation CA. The ESP32-S3 does not provide one.
- Per-device model confidentiality. The package DEK remains shared per
  generation.
- Per-expert envelopes and licensing.
- Online licence enforcement, metering or revocation checks at inference time.
- Changes to the M1 to M3 package format. M4 keeps the frozen revision 2
  package and envelope, and adds device-side key protection around it.

Current baseline: the M1c loader reads the device private key and the publisher
public key as PEM files from removable storage. That is a development
convenience, not a production design. M4 is the production replacement. Until
it is implemented and qualified, the runtime does not claim device trust.

## 2. At rest versus runtime

This is the central limit of the design. eFuse improves key protection at rest.
It does not turn the ESP32-S3 into a TEE, and it does not stop compromised
firmware from using a key the hardware makes available.

| Protection | At rest, device powered off or flash read offline | At runtime, firmware executing |
|---|---|---|
| eFuse read protection | The raw key cannot be read by software or JTAG | The key can still be used through the HMAC or DS peripheral on request |
| Secure boot v2 | Only firmware signed by `P_SB_ACTIVE` or `P_SB_STANDBY` boots | Does not prevent a vulnerability in signed firmware from being exploited |
| Flash encryption | Flash contents are ciphertext; PSRAM contents are encrypted through the cache | The cache decrypts transparently, so the CPU sees plaintext |
| Package encryption | SD and flash hold ciphertext | The DEK is in RAM during unwrap; selected tiles are decrypted into SRAM |
| NVS floor HMAC | An offline edit of the record is detected | Code execution can recompute the HMAC or replay a complete older snapshot |
| Device signing key | The private key is not readable from flash or eFuse | Any firmware can ask the DS peripheral to sign a hash |

Consequences for the M4 claims:

- eFuse-backed derivation protects the device unwrap key and the version-floor
  key from offline extraction.
- It does not prevent a compromised firmware from deriving the same keys,
  unwrapping a package addressed to that device, decrypting tiles or signing a
  false report.
- The confidentiality claim against a running compromised device is unchanged
  from M3. M4 does not widen it.
- The honest description is "key extraction resistance and device-bound
  identity", not "runtime confidentiality" and not "hardware attestation".

The design therefore treats the following as accepted residual risks, not
problems to solve with more eFuse bits:

- A compromised firmware can use the HMAC peripheral as a key-derivation
  oracle.
- A compromised firmware can use the DS peripheral as a signing oracle.
- A compromised firmware can read any plaintext that the model pipeline
  decrypts.
- A full device clone, including eFuse contents, is out of scope.

## 3. Device root of trust

### 3.1 Hardware assumptions

The production profile assumes:

- ESP32-S3 with Secure Boot v2 enabled before the first application executes.
  `P_SB_ACTIVE` is the firmware-signing key whose digest is burned in `KEY0`;
  `P_SB_STANDBY` is the cold-standby digest in `KEY4`. Both sign firmware only.
- Flash encryption enabled in release mode, with the key in a read-protected
  eFuse key block. `SPI_BOOT_CRYPT_CNT` is burned to `7` and write-protected
  before the device leaves the station, so a later bit cannot make the count
  even and disable decryption.
- Two OTA application slots. `ota_0` holds the signed provisioning image and
  `ota_1` holds the signed production image. Both are staged before
  `SECURE_BOOT_EN` is burned. The provisioning image runs first, then selects
  `ota_1` through `esp_ota_set_boot_partition()`.
- No factory application partition. ESP-IDF selects a factory app before any
  OTA slot, so a factory partition would bypass the provisioning image. With no
  factory partition and erased `otadata`, the bootloader selects the first OTA
  slot, `ota_0`.
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in the shared bootloader
  configuration. The production image is marked `PENDING_VERIFY` until it
  passes acceptance. A reset before validation marks it `ABORTED`, and the
  bootloader excludes `ABORTED` entries from normal `otadata` selection.
  While `G=0`, the valid `ota_0` entry is selected and the provisioning image
  drives the retry. Once `G=1`, `ota_0` fails anti-rollback, the no-valid-
  `otadata` all-partition fallback loads `ota_1`, and the production image
  re-establishes its `otadata` entry and completes validation. The design never
  relies on an `ABORTED` entry being selected through `otadata`.
- The provisioning image carries `SECURE_VERSION=0`. The production image
  carries `SECURE_VERSION=1`, the retirement generation. Both are built from
  the same bootloader configuration with `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y`
  and `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`. While `G=0`, both images pass
  `check_anti_rollback`, so the bootloader can still fall back to provisioning
  if the production image is unbootable. After the production image burns
  `SECURE_VERSION=1`, the provisioning image is below the eFuse generation and
  is rejected by `check_anti_rollback`.
- Both images select `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y` and leave
  `CONFIG_SECURE_DISABLE_ROM_DL_MODE` and
  `CONFIG_SECURE_ENABLE_SECURE_ROM_DL_MODE` unset until the final lockdown.
  This keeps full UART ROM download mode available to `espefuse.py`.
- Read protection set on `KEY1` to `KEY3`; write protection set on all six key
  blocks and all six purpose fields. The Secure Boot digest blocks stay
  readable.
- Release-mode download controls burned: `DIS_DOWNLOAD_MANUAL_ENCRYPT`,
  `DIS_DOWNLOAD_ICACHE` and `DIS_DOWNLOAD_DCACHE`. `WR_DIS.DIS_ICACHE` (bit 2)
  is burned only at final lockdown, after every field in its alias group has its
  final value; see section 3.1.
- Every ROM download path disabled at the end of the ceremony:
  `DIS_DOWNLOAD_MODE`, `DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` and
  `DIS_USB_OTG_DOWNLOAD_MODE`. `WR_DIS.DIS_DOWNLOAD_MODE` (bit 18) and
  `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19) are deliberately never burned.
- JTAG hard-disabled in production. HMAC-gated JTAG re-enable is not part of
  M4, because it would need a key block that the allocation does not have.
- PSRAM encryption, which the S3 enables automatically when flash encryption is
  enabled, for data at rest in external RAM.

The S3 has six 256-bit key blocks, `BLOCK_KEY0` to `BLOCK_KEY5` (`EFUSE_BLK4`
to `EFUSE_BLK9`), one 256-bit user-data block, `BLOCK_USR_DATA`
(`EFUSE_BLK3`), and one reserved 256-bit system-data block, `BLOCK_SYS_DATA2`
(`EFUSE_BLK10`). It supports three Secure Boot digest slots. Espressif documents
the block-use rules as follows:

| Block | Espressif documented use | This profile |
|---|---|---|
| `EFUSE_BLK3` | User parameters | `BLOCK_USR_DATA`; unused, frozen at step 8 |
| `EFUSE_BLK4..BLK8` | Secure Boot or flash-encryption key blocks; user parameters when unused | `KEY0` to `KEY4`; Secure Boot digests, flash encryption and HMAC keys |
| `EFUSE_BLK9` | Any purpose except flash encryption | `KEY5`; purpose `USER`, one-time decommission marker |
| `EFUSE_BLK10` | Reserved for system parameters | `BLOCK_SYS_DATA2`; unused, never repurposed |

The allocation is:

| Slot | Block | Purpose field | Purpose value | Protection | Use |
|---|---|---|---|---|---|
| `KEY0` | `BLOCK_KEY0` | `KEY_PURPOSE_0` | `SECURE_BOOT_DIGEST0` (9) | Write protected only | `P_SB_ACTIVE` firmware-signing digest |
| `KEY1` | `BLOCK_KEY1` | `KEY_PURPOSE_1` | `XTS_AES_128_KEY` (4) | Read and write protected | Flash and PSRAM encryption |
| `KEY2` | `BLOCK_KEY2` | `KEY_PURPOSE_2` | `HMAC_UP` (8) | Read and write protected | `D_ROOT` |
| `KEY3` | `BLOCK_KEY3` | `KEY_PURPOSE_3` | `HMAC_DOWN_DIGITAL_SIGNATURE` (7) | Read and write protected | DS HMAC key for `D_SIGN` |
| `KEY4` | `BLOCK_KEY4` | `KEY_PURPOSE_4` | `SECURE_BOOT_DIGEST1` (10) | Write protected only | `P_SB_STANDBY` firmware-signing digest |
| `KEY5` | `BLOCK_KEY5` | `KEY_PURPOSE_5` | `USER` (0) | Purpose write protected at factory; data writable until decommission | Decommission marker; digest slot 2 revoked |

`KEY5` is deliberately left unallocated as a key. Its purpose is fixed to
`USER` at the factory so it can never become a Secure Boot, flash-encryption or
other security key, and its data block stays writable for the one-time
decommission marker. `RD_DIS.BLOCK_KEY5` stays 0 so the marker is always
readable. `WR_DIS.BLOCK_KEY5` is burned only at decommission. This uses an
Espressif-documented user-purpose block instead of repurposing the reserved
`BLOCK_SYS_DATA2` system block. The `KEY5` block uses the same Reed-Solomon
coding, so the marker is written once in batch mode.

`KEY0` and `KEY4` hold firmware-signing digests only. They do not hold, and are
not derived from, `P_REL`. `P_REL` signs model data and provisioning records,
not the bootloader or the application.

`KEY0` and `KEY4` must never be read-protected. The ROM and the second-stage
bootloader read the digest to compare it with the public key in the signature
block. `RD_DIS.BLOCK_KEY0` and `RD_DIS.BLOCK_KEY4` stay 0. Read-protecting a
digest block does not hide a secret; it breaks verification and can only cause
a denial of service. This corrects the earlier draft, which incorrectly marked
`KEY0` as both read and write protected.

The exact protection and download-control bits are:

| Field | Block and bits | Meaning |
|---|---|---|
| `RD_DIS.BLOCK_KEY1..3` | `EFUSE_BLK0` bits 33..35 | Read-disable `KEY1`, `KEY2`, `KEY3` |
| `RD_DIS.BLOCK_KEY0`, `KEY4`, `KEY5` | `EFUSE_BLK0` bits 32, 36, 37 | Must remain 0 |
| `WR_DIS.BLOCK_KEY0..4` | `EFUSE_BLK0` bits 23..27 | Write-disable the key data blocks other than `KEY5` |
| `WR_DIS.BLOCK_KEY5` | `EFUSE_BLK0` bit 28 | Must remain 0 until decommission; burned after the `KEY5` marker is written |
| `WR_DIS.KEY_PURPOSE_0..5` | `EFUSE_BLK0` bits 8..13 | Write-disable the purpose fields, including `KEY_PURPOSE_5=USER` |
| `WR_DIS.RD_DIS` | `EFUSE_BLK0` bit 0 | Freeze the read-disable map |
| `WR_DIS.BLOCK_USR_DATA` | `EFUSE_BLK0` bit 22 | Burn at step 8; freezes the unused `BLOCK_USR_DATA` and `CUSTOM_MAC` |
| `WR_DIS.BLOCK_SYS_DATA2` | `EFUSE_BLK0` bit 29 | Must remain 0; the reserved `BLOCK_SYS_DATA2` is never written or locked |
| `RD_DIS.BLOCK_SYS_DATA2` | `EFUSE_BLK0` bit 38 | Must remain 0; the block is unused and readable |
| `SECURE_VERSION` | `EFUSE_BLK0` bits 142..157 | Unary security generation `G`, 0..16; never write-protected |
| `SPI_BOOT_CRYPT_CNT` | `EFUSE_BLK0` bits 82..84 | Burn `7`; three set bits enable flash encryption |
| `WR_DIS.SPI_BOOT_CRYPT_CNT` | `EFUSE_BLK0` bit 4 | Freeze the count after it reads `7` |
| `WR_DIS.SECURE_VERSION` | `EFUSE_BLK0` bit 18 | Must remain 0; same bit as `WR_DIS.DIS_DOWNLOAD_MODE`, protects the bit 18 group including `SECURE_VERSION` |
| `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` | `EFUSE_BLK0` bit 19 | Must remain 0; protects the bit 19 group, including the wafer and block version disables, which must stay writable |
| `WR_DIS.DIS_ICACHE` | `EFUSE_BLK0` bit 2 | Burn at step 18, after the 14-field alias group is final |
| `DIS_DOWNLOAD_MANUAL_ENCRYPT` | `EFUSE_BLK0` bit 52 | Disable flash encryption in ROM download mode |
| `DIS_DOWNLOAD_ICACHE` | `EFUSE_BLK0` bit 42 | Disable download-mode I-cache |
| `DIS_DOWNLOAD_DCACHE` | `EFUSE_BLK0` bit 43 | Disable download-mode D-cache |
| `DIS_DOWNLOAD_MODE` | `EFUSE_BLK0` bit 128 | Disable all ROM download modes |
| `DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` | `EFUSE_BLK0` bit 132 | Disable USB Serial/JTAG download |
| `DIS_USB_OTG_DOWNLOAD_MODE` | `EFUSE_BLK0` bit 159 | Disable USB-OTG download |
| `DIS_PAD_JTAG`, `DIS_USB_JTAG` | `EFUSE_BLK0` bits 51, 118 | Hard-disable JTAG; frozen by `WR_DIS.DIS_ICACHE` |
| `SOFT_DIS_JTAG` | `EFUSE_BLK0` bits 48..50 | Burn `7`; software JTAG disable |
| `DIS_DIRECT_BOOT` | `EFUSE_BLK0` bit 129 | Disable direct boot; `WR_DIS` bit 18 stays 0 |

`WR_DIS.DIS_ICACHE` (bit 2) covers a 14-field alias group. A zero value is a
deliberate final value, not an unset field. The table is the baseline profile; a
product variant that uses USB OTG, CAN or the USB Serial/JTAG peripheral records
the changed final value in the same table before the ceremony. The group is:

| Field | BLK0 bit | Final value | Burn step | Reason |
|---|---:|---:|---|---|
| `DIS_ICACHE` | 40 | 0 | never | Normal execution uses the I-cache |
| `DIS_DCACHE` | 41 | 0 | never | Normal execution uses the D-cache |
| `DIS_DOWNLOAD_ICACHE` | 42 | 1 | 12e | Disable download-mode I-cache |
| `DIS_DOWNLOAD_DCACHE` | 43 | 1 | 12e | Disable download-mode D-cache |
| `DIS_FORCE_DOWNLOAD` | 44 | 1 | 18 | Disable the force-download strap |
| `DIS_USB_OTG` | 45 | 1 | 18 | The product does not use USB OTG |
| `DIS_TWAI` | 46 | 1 | 18 | The product does not use CAN/TWAI |
| `DIS_APP_CPU` | 47 | 0 | never | The application uses both cores |
| `DIS_PAD_JTAG` | 51 | 1 | 9 | Hard-disable pad JTAG |
| `DIS_DOWNLOAD_MANUAL_ENCRYPT` | 52 | 1 | 11d | Disable manual encryption in download mode |
| `DIS_USB_JTAG` | 118 | 1 | 9 | Hard-disable USB JTAG |
| `DIS_USB_SERIAL_JTAG` | 119 | 0 | never | Keep the USB Serial/JTAG peripheral; its download mode is disabled at bit 132 |
| `STRAP_JTAG_SEL` | 120 | 0 | never | JTAG is already hard-disabled; do not select the strap path |
| `USB_PHY_SEL` | 121 | 0 | never | Internal PHY assigned to USB Device |

`WR_DIS.DIS_ICACHE` must be burned at step 18, not step 12f. At step 12f the
group is only partly final: `DIS_FORCE_DOWNLOAD`, `DIS_USB_OTG` and `DIS_TWAI`
reach their final values only at final lockdown. `DIS_ICACHE`, `DIS_DCACHE`,
`DIS_APP_CPU`, `DIS_USB_SERIAL_JTAG`, `STRAP_JTAG_SEL` and `USB_PHY_SEL` are
deliberately 0 and are already final. Step 12f records the group and verifies
the fields that are already final; step 18 burns the remaining fields and then
burns bit 2. If the product uses USB OTG or CAN, set the corresponding value to
0 before step 18. If the product does not use the USB Serial/JTAG peripheral,
set `DIS_USB_SERIAL_JTAG` to 1 before step 18. These are product decisions, not
defaults to leave implicit.

Do not burn `WR_DIS.DIS_DOWNLOAD_MODE` (bit 18). It is the same bit as
`WR_DIS.SECURE_VERSION`. It covers `SECURE_VERSION`, `DIS_DOWNLOAD_MODE`,
`DIS_DIRECT_BOOT`, `DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` and the other fields in
its group. Burning it would freeze the anchor. Do not burn
`WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19). It also covers
`DISABLE_WAFER_VERSION_MAJOR` and `DISABLE_BLK_VERSION_MAJOR`. The individual
one-way download-disable fields need no write protection once set.

Purpose values are from `esp_efuse_purpose_t` in
`components/efuse/esp32s3/include/esp_efuse_chip.h`. The bootloader maps digest
slots by purpose, not by a fixed block number, so the purpose field for `KEY0`
must be `SECURE_BOOT_DIGEST0` and for `KEY4` must be `SECURE_BOOT_DIGEST1`.

`SPI_BOOT_CRYPT_CNT` must be `7`, not `1`. The field is enabled by an odd
number of set bits. A later bit on a `1` field produces `3` or `5`, both even,
and the device boots with flash encryption disabled. `7` sets all three bits,
so no later bit can change the parity. The write-disable bit then makes the
value immutable.

#### 3.1.1 Unused Secure Boot digest slots

The S3 provides three digest slots. The factory burns two: the active digest in
`KEY0` and a cold-standby digest in `KEY4`. It then burns
`SECURE_BOOT_KEY_REVOKE2` (`EFUSE_BLK0` bit 87) to revoke the empty third slot.

This policy is deliberate:

- If a digest slot is left empty, two code paths revoke it. When the bootloader
  enables Secure Boot during first boot, it revokes every unused slot. On every
  later application start, `esp_secure_boot_init_checks` calls
  `secure_boot_v2_check`, which revokes every slot whose purpose is absent or
  whose block is empty. The only opt-out is
  `CONFIG_SECURE_BOOT_ALLOW_UNUSED_DIGEST_SLOTS`; that option depends on
  `SECURE_BOOT_INSECURE` and is not available in the production secure-boot
  configuration. Relying on `KEY4` remaining available for a later digest is
  therefore not safe.
- The station burns `SECURE_BOOT_EN` itself, after staging both signed images
  and before any application runs, so the factory controls the exact burn order.
  If the bootloader were allowed to enable Secure Boot, its pre-loaded-digest
  path counts every non-revoked eFuse digest block, so the two burned digests
  would still be protected and it would revoke only the empty slot 2. The
  failure mode to avoid is leaving `KEY4` empty, because both the enable path
  and `secure_boot_v2_check` revoke empty slots.
- Burning the standby digest at factory makes `KEY4` a used slot, so no
  revocation path can take it away. The standby private key stays offline in
  the same HSM class as the active key. It is not needed on the device.
- Revoking slot 2 explicitly means an attacker cannot add a trusted key to the
  empty slot even if every other control fails. It also keeps
  `esp_secure_boot_init_checks` from writing an eFuse on the first production
  boot.

The budget is one planned Secure Boot signing-key migration. After the fleet
migrates from `P_SB_ACTIVE` in `KEY0` to `P_SB_STANDBY` in `KEY4`, slot 0 is
revoked and cannot be reused. A second migration needs a third digest slot,
which the S3 does not have, so it requires a different provisioning plan or a
new board revision. Decide that budget before volume production. Do not add a
third digest at factory unless the product deliberately and permanently trusts
three signing keys.

`CONFIG_SECURE_BOOT_ALLOW_UNUSED_DIGEST_SLOTS` is `n` (the default) and is not
used as a control. It cannot be enabled in a production build.

#### 3.1.2 Read-disable lock

`CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS` is `n` (the default) in the
production configuration. The setting is defined in
`components/bootloader/Kconfig.projbuild`. When it is `n`, the bootloader burns
`WR_DIS.RD_DIS` (`EFUSE_BLK0` bit 0) after Secure Boot is enabled, which
prevents any further eFuse block from being read-protected.

M4 does not rely on the bootloader for this lock. The provisioning station
burns `WR_DIS.RD_DIS` itself during the burn sequence, after all
`RD_DIS.BLOCK_KEYn` bits for `KEY1`, `KEY2` and `KEY3` are set and before
`SECURE_BOOT_EN` is burned. The bootloader's later write is then a no-op. The
lock is never burned before the last secret block is read-protected, and never
before `RD_DIS.BLOCK_KEY0` and `RD_DIS.BLOCK_KEY4` are confirmed to be 0.

Setting `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=y` is rejected for M4. It
leaves the read-disable map writable after Secure Boot is enabled. An attacker
could then read-protect `KEY0` or `KEY4`, which holds no secret but breaks
digest verification, producing a denial of service and widening a
fault-injection window. Nothing in M4 needs late read protection.

#### 3.1.3 Partition table and OTA rollback

The M4 partition table has no `factory` application partition. It has exactly
two application slots:

| Slot | Subtype | Contents |
|---|---|---|
| `ota_0` | `ota_0` | Signed provisioning firmware |
| `ota_1` | `ota_1` | Signed production firmware |

ESP-IDF selects a factory app before any OTA slot when a factory partition
exists. Without one, erased or invalid `otadata` makes the bootloader select the
first OTA slot that passes anti-rollback, which is `ota_0` on a blank device at
`G=0`. That behaviour is the reason the factory partition must be absent: it is
what makes the provisioning image run first on a blank device. Once `G=1`, an
invalidated `otadata` no longer selects `ota_0`; the anti-rollback check rejects
it and the all-partition fallback selects `ota_1`.

The shared bootloader configuration for both images sets:

```
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
```

ESP-IDF disables this option by default. Without it, the production image never
enters `ESP_OTA_IMG_PENDING_VERIFY`, and the acceptance retry path is not
observable.

The shared configuration also sets `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y`. The
bootloader accepts an application only when its `secure_version` is at least the
eFuse `SECURE_VERSION`. It does not require equality, and it does not
automatically reject a higher-version image. Both staged images are therefore
built with different values: the provisioning image carries `SECURE_VERSION=0`
and the production image carries `SECURE_VERSION=1`, the retirement generation.
While `G=0`, both pass the check. Once the production image burns `G=1`, the
provisioning image is rejected. A later production firmware update that raises
`SECURE_VERSION` deliberately gives up rollback to every lower-version image,
including the provisioning image and the previous production image. The update
procedure must state that loss before it advances the field.

#### 3.1.4 Factory UART download configuration

ESP-IDF 5.4.4 exposes three UART ROM download choices:

| Kconfig symbol | Effect |
|---|---|
| `CONFIG_SECURE_DISABLE_ROM_DL_MODE` | Permanently disables download mode |
| `CONFIG_SECURE_ENABLE_SECURE_ROM_DL_MODE` | Permanently switches to Secure Download mode |
| `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE` | Keeps full UART ROM download mode |

The first two prevent `espefuse.py` from reading or writing eFuses. Secure
Download mode also restricts the supported ROM commands. The factory ceremony
therefore requires both the provisioning and production builds to resolve the
choice to:

```
CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y
CONFIG_SECURE_DISABLE_ROM_DL_MODE=n
CONFIG_SECURE_ENABLE_SECURE_ROM_DL_MODE=n
```

This is an explicit override, not the default. Under release-mode flash
encryption, `SECURE_ROM_DL_MODE_ENABLED` resolves to `y`, so the choice defaults
to `SECURE_ENABLE_SECURE_ROM_DL_MODE`. A build that leaves the default burns
Secure Download mode on first boot and blocks the remaining eFuse operations.

The bootloader and both applications must not call
`esp_efuse_enable_rom_secure_download_mode()` or
`esp_efuse_disable_rom_download_mode()` before step 18 of section 6.2.2. If the
build selects either auto-burn choice, first boot can burn the eFuse before the
station has finished the ceremony, and the remaining eFuse operations become
impossible.

This is a temporary factory exposure. Full UART ROM download mode is not a
shipping configuration. Step 18 burns `DIS_DOWNLOAD_MODE`,
`DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` and `DIS_USB_OTG_DOWNLOAD_MODE` before the
device leaves controlled manufacturing. After that burn, the device does not
enter ROM download mode even though both images still contain the insecure
Kconfig choice. A device that leaves the station before step 18 is not shipped.

### 3.2 Derived device keys

`D_ROOT` is a 256-bit random value generated in a controlled environment and
burned once. It is never exported, never backed up in plaintext and never read
by software after provisioning; the factory reads it back once to verify the
burn before read protection is applied. The HMAC peripheral uses it to derive:

```
K_wrap  = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")
K_floor = HMAC-SHA256(D_ROOT, "m4/version-floor/v1")
K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1")
```

The labels separate the uses. `D_ROOT` is unique per device, so no public
device identifier is needed in the derivation. Keeping the derivation
independent of `D_ID` means a `D_SIGN` rotation does not invalidate the unwrap
blob or the version floor.

The HMAC output is visible to the caller. That is the at-rest versus runtime
boundary in concrete form: an offline attacker cannot compute `K_wrap`, but a
running firmware can ask the HMAC peripheral for it. Secure Boot limits which
firmware can make that request; it does not make the request harmless.

`K_wrap` protects the device unwrap private key at rest. `K_floor`
authenticates the version-floor record. `K_state` authenticates the
provisioning state record. They are derived on demand and zeroised after use.
They are not stored in NVS, flash or a file.

### 3.3 Device key set

| Key | Where it lives | What it does | At-rest protection | Runtime exposure |
|---|---|---|---|---|
| `D_ROOT` | eFuse `KEY2` | Derives `K_wrap`, `K_floor` and `K_state` | Read and write protected | Usable through the HMAC peripheral |
| `D_UNWRAP` | RSA-3072 private key, encrypted blob in flash | Unwraps the package DEK | AES-256-GCM under `K_wrap` | Decrypted into RAM during unwrap, then zeroised |
| `D_SIGN` | DS RSA-3072 parameters, encrypted in flash, HMAC key in eFuse `KEY3` | Signs reports and device challenges | DS encryption under the eFuse HMAC key | Usable through the DS peripheral |
| `D_ID` | Public key of `D_SIGN` | Device identity | Public | Public |

`D_UNWRAP` is the one key that must exist in software during an operation.
The S3 has no protected RSA decryption peripheral. The RSA accelerator is a
math engine, not a key-isolated unwrap engine. The design accepts that window
and narrows it: decrypt the blob, unwrap the DEK, zeroise the private key and
the intermediate buffers before any inference work starts. Do not keep the
blob decrypted across a request, a model switch or an idle period.

A future format revision could replace the RSA-OAEP envelope with an ECDH-based
scheme, but the S3 has no ECDH peripheral either, so the private key would still
enter RAM. M4 does not pretend that a new curve removes the window. It only
makes the at-rest protection explicit.

### 3.4 `D_UNWRAP` encrypted blob

The `D_UNWRAP` private key is stored as a self-contained AES-256-GCM blob. The
key-encryption key is the 32-byte output of
`HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")`, used directly as the AES-256 key.
The HMAC is requested from the HMAC peripheral with the `HMAC_UP` purpose;
`K_wrap` is not stored.

The blob layout is:

| Offset | Size | Field | Encoding |
|---:|---:|---|---|
| 0 | 4 | `magic` | ASCII `M4UB` (`4D 34 55 42`) |
| 4 | 2 | `format_version` | `1`, big-endian |
| 6 | 2 | `device_key_generation` | `1`, big-endian |
| 8 | 1 | `key_algorithm` | `1` = RSA-3072 PKCS#8 DER |
| 9 | 1 | `flags` | `0` |
| 10 | 12 | `nonce` | 96-bit random from the hardware TRNG |
| 22 | 2 | `reserved` | `0`, big-endian |
| 24 | 4 | `ciphertext_len` | Big-endian, 1 to 2048 |
| 28 | `ciphertext_len` | `ciphertext` | AES-256-GCM output |
| 28 + `ciphertext_len` | 16 | `tag` | AES-256-GCM authentication tag |

The header is bytes 0 to 27. The AAD is the 19-byte ASCII domain string
`m4/d-unwrap-blob/v1` followed by the 28-byte header. The domain string stops a
blob tag from being reused in another M4 protocol. The nonce, algorithm,
generation and ciphertext length are therefore authenticated, not just carried.

The plaintext is the PKCS#8 DER encoding of the RSA-3072 private key. The
loader parses it with mbedTLS, checks that the public key matches the
`D_UNWRAP` public key in the provisioning record, performs the RSA-OAEP-SHA256
unwrap, and zeroises the DER, the private-key context, the intermediate buffers
and `K_wrap` before inference work starts.

Store the blob as one record in a dedicated `m4keys` data partition marked
encrypted in the partition table. The record is padded to a 16-byte boundary as
specified in section 3.4.1, and the loader rejects nonzero padding and any
trailing data, so a stale blob cannot be appended as a fallback.

Sealing rules:

The provisioning firmware runs only after `SECURE_BOOT_EN` is set, so this
sequence executes under firmware verified by the ROM and the second-stage
bootloader. It also runs after flash encryption is enabled, so the `m4keys`
write uses the encrypted-partition path.

1. Generate the RSA-3072 keypair on the device in the provisioning firmware.
   Only the public key leaves the device.
2. Serialise the private key as PKCS#8 DER into a temporary buffer. Do not write
   the DER to flash, SD or NVS.
3. Derive `K_wrap` through the HMAC peripheral. If the station generated
   `D_ROOT`, it may compute the same value once to verify the derivation, then
   zeroise its copy.
4. Draw 12 bytes from the hardware TRNG for the nonce. Reject an all-zero nonce
   and redraw.
5. Encrypt with AES-256-GCM using the AAD above and a 16-byte tag.
6. Write the blob to the `m4keys` partition. Read it back and unseal it once to
   verify before zeroising the plaintext.
7. Zeroise the DER, `K_wrap`, the RSA private-key context and any DEK.

Generation and nonce rules:

- `format_version` changes if the header, the AAD, the cipher, the tag length or
  the plaintext encoding changes. The loader rejects every version it does not
  know.
- `device_key_generation` starts at 1 and identifies the `K_wrap` derivation
  context. It increments only if `D_ROOT` is migrated to a new eFuse block and a
  new `K_wrap` label or generation is defined. The device stores the active
  generation in its provisioning record and rejects a blob whose generation
  does not match. M4 always uses generation 1 because the S3 allocation has no
  spare root block; the field exists so a later board revision can migrate
  without a blob-format break. A `D_SIGN` rotation does not change the
  generation, because `D_SIGN` is not in the derivation or the AAD.
- The nonce is never reused for the same `K_wrap`. Each seal uses a fresh
  nonce, and each re-seal uses a fresh keypair if the old blob cannot be
  removed. The sealer records the seal in the provisioning ledger and refuses
  to exceed 2^20 seals for one generation, far below the GCM birthday bound.
- The blob is device-bound by `K_wrap`, not by a public identifier in the AAD.
  Replacing the blob with another device's blob fails authentication because
  the other device cannot derive this `K_wrap`. Editing the header fails the
  tag check.

#### 3.4.1 Storage record and alignment

The `m4keys` partition is a `data` partition of `0x1000` bytes, marked
encrypted in the partition table. The record starts at offset 0. There is
exactly one record, and the rest of the partition stays erased.

The blob length is not necessarily a multiple of 16:

```
L_blob   = 28 + ciphertext_len + 16
L_stored = align_up(L_blob, 16)
pad_len  = L_stored - L_blob          // 0..15
```

The stored record is:

| Offset | Length | Contents |
|---:|---:|---|
| 0 | `L_blob` | The blob from section 3.4 |
| `L_blob` | `pad_len` | Zero bytes |
| `L_stored` | `partition_size - L_stored` | Erased flash (`0xFF`), no second record |

The padding is not part of the GCM ciphertext, tag or AAD. It is a storage
artifact that makes the encrypted write 16-byte aligned. The loader reads it as
follows:

1. Read the 28-byte header with `esp_partition_read()`. `esp_partition_read()`
   decrypts an encrypted partition; do not use `esp_partition_read_raw()`.
2. Validate the header fields and require `1 <= ciphertext_len <= 2048`.
3. Compute `L_blob` and `L_stored`. Reject the record if `L_stored` exceeds the
   partition size.
4. Read `L_stored` bytes into a 16-byte-aligned buffer.
5. Require every byte in `[L_blob, L_stored)` to be zero.
6. Read `[L_stored, partition_size)` with `esp_partition_read_raw()` and
   require every byte to be `0xFF`. This is a physical erased-state check, not a
   decrypted read: an encrypted read of erased flash returns pseudorandom
   plaintext. Any value other than `0xFF`, including a second record, is
   rejected. This is how the loader distinguishes defined padding from
   arbitrary trailing data.
7. Authenticate and decrypt only the `L_blob` bytes. Never include padding in
   the GCM input.

The writer follows the mirror rule:

1. Build the record in a 16-byte-aligned buffer and zero-fill the padding.
2. Erase the partition with `esp_partition_erase_range(part, 0, part->size)`.
3. Write with `esp_partition_write(part, 0, record, L_stored)`. Offset 0 and
   `L_stored` are multiples of 16. Because the partition is marked encrypted,
   `esp_partition_write()` routes to `esp_flash_write_encrypted()`. Do not use
   `esp_flash_write()`, `spi_flash_write()` or `esp_partition_write_raw()`,
   which bypass encryption.
4. Read back with `esp_partition_read()` and compare all `L_stored` bytes,
   including the zero padding. Read the tail with `esp_partition_read_raw()` and
   confirm it is erased.

`CONFIG_SPI_FLASH_ENABLE_ENCRYPTED_READ_WRITE=y` must be set. The maximum
`ciphertext_len` of 2048 gives `L_blob = 2092` and `L_stored = 2096`, so a
`0x1000` partition holds the record with room for the erased tail.

The DS parameters use a separate encrypted `m4ds` partition. They are not
stored in `m4keys`, so the one-record rule above is not a container format for
two different key objects. Store one fixed-size `esp_ds_data_t` record at offset
0 and write it with `esp_partition_write()`. Let
`L_ds = align_up(sizeof(esp_ds_data_t), 16)`. The loader reads `L_ds` bytes,
treats the first `sizeof(esp_ds_data_t)` as the record, requires the padding to
be zero and the remaining partition tail to be erased, using the same rule as
the `D_UNWRAP` record. With ESP-IDF 5.4.4 on the S3,
`ESP_DS_SIGNATURE_MAX_BIT_LEN` is 4096, so `sizeof(esp_ds_data_t)` is 1604 bytes
and `L_ds` is 1616.

### 3.5 Decision

Use `D_ROOT` in eFuse as the only long-lived device secret, derive `K_wrap`,
`K_floor` and `K_state` through the HMAC peripheral, protect `D_UNWRAP` at rest
under `K_wrap`, and use a separate DS key for non-exportable signing. Do not
escrow `D_ROOT` or `K_wrap` at the publisher. A device that loses `D_ROOT` is
replaced, not recovered.

## 4. Publisher and device key roles

### 4.1 Publisher side

| Key | Type | Location | Role |
|---|---|---|---|
| `P_SB_ACTIVE` | RSA-3072 | Offline firmware-signing HSM | Signs the second-stage bootloader and application images; digest in `KEY0` |
| `P_SB_STANDBY` | RSA-3072 | Offline standby HSM | Cold-standby firmware-signing key; digest in `KEY4` |
| `P_ROOT` | RSA-3072 | Offline, HSM or air-gapped | Trust anchor; certifies release keys |
| `P_REL` | RSA-3072 | Offline release station | Signs manifests, release records and provisioning records |
| Package DEK | 256-bit random | Generated per package | Encrypts the payload; wrapped per device |
| `P_LICENSE` | Not defined | Deferred | Per-expert licensing is out of scope |

Secure Boot firmware-signing keys and model-release keys are separate:

- `P_SB_ACTIVE` and `P_SB_STANDBY` sign only the bootloader and application
  images. Their SHA-256 digests are the hardware trust anchor in `KEY0` and
  `KEY4`. They are not certified by `P_ROOT`; eFuse is their trust root.
- `P_REL` signs only model manifests, release records and provisioning records.
  It is certified by `P_ROOT` and never signs a bootloader or application
  image.
- The two roles use separate private keys, separate HSM authorisation policies
  and separate audit ledgers. A compromise of `P_REL` cannot produce a bootable
  image. A compromise of a firmware-signing key cannot authorise a model
  package.

`P_ROOT` signs a small publisher chain that contains the current `P_REL` public
key and a generation number. The chain ships alongside the manifest. The
firmware trusts the `P_ROOT` public-key hash compiled into the signed image.
Secure Boot protects that image. A new `P_REL` is distributed as a chain signed
by `P_ROOT`, with a higher generation number. The device verifies the chain over
the `P_REL` public key, requires the chain generation to equal the release
record's `release_key_generation`, and requires that value to equal the
effective generation `G_target = max(G, release.min_security_generation)`. A
release below `G` is revoked. A release above `G` is anchored only by completing
the staged advance to `G_target`, as in section 5.1.1; it is not run under the
old `G`. The device records the accepted release-key generation in the
authenticated NVS record, but it enforces the eFuse generation `G` as the
minimum once the advance is committed. A rotation therefore requires a `G`
advance and a matching firmware update.

`P_REL` rotation uses the `P_ROOT` chain and a generation increment. The old
and new release keys overlap while the publisher ledger accepts both. The
firmware-signing keys do not rotate with `P_REL`.

`P_SB_ACTIVE` migration uses the one budgeted Secure Boot migration: deploy a
firmware update signed by `P_SB_STANDBY`, verify it in the field, then revoke
`SECURE_BOOT_KEY_REVOKE0` so only the standby key remains trusted. After that
migration the fleet has no further Secure Boot key slot, because slot 2 is
already revoked. A second firmware-signing-key migration requires a new
hardware profile, not another eFuse burn.

`P_ROOT` rotation requires a firmware update signed by the active Secure Boot
key and containing the new `P_ROOT` public-key hash. A quorum transition record
is a possible later extension, not part of M4. If `P_ROOT` is lost or
compromised, the fleet's authenticity claim for model packages is lost; that is
the root-of-trust trade-off, not a device bug. It does not, by itself, allow
unsigned firmware to boot.

### 4.2 Device side

| Key | Type | Role |
|---|---|---|
| `D_UNWRAP` | RSA-3072 | Receives the wrapped package DEK |
| `D_SIGN` | RSA-3072, DS peripheral | Signs measurement reports and provisioning challenges |
| `D_ID` | SHA-256 of the `D_SIGN` public key, truncated to 128 bits | Stable device identity in envelopes, ledgers and reports |

The device generates `D_UNWRAP` locally and sends only the public key to the
provisioning station. The private key is immediately encrypted under
`K_wrap` and the plaintext is zeroised. The station does not retain a private
key. `D_SIGN` is generated and provisioned in the controlled ceremony; its
plaintext private key is destroyed before handover.

### 4.3 Package key delivery

M4 keeps the revision 2 envelope: the package DEK is wrapped to `D_UNWRAP` with
RSA-OAEP-SHA256. This is a deliberate compatibility decision.

- The publisher only needs the device public key, so a package can be built
  offline.
- The signed manifest covers the envelope bytes and binds the package root and
  model identity. The tile AAD binds the model identity and package nonce to
  each tile.
- No new format revision is needed for M4.
- The cost is the `D_UNWRAP` runtime window described in section 3.3.

The alternative, an AES key wrap under a symmetric key derived from `D_ROOT`,
would remove the private-key window but would require the publisher to know a
device secret. That is key escrow, and it makes the publisher a single point of
failure for every device. It is rejected for M4.

An online unwrap service is also rejected for the baseline. It would keep the
DEK off the device until a request, but it requires connectivity, a service
that sees the DEK and a device authentication protocol. It is a deployment
option, not a format requirement, and it does not change the runtime exposure
after the DEK arrives.

### 4.4 Update authorisation

A package is authorised by two signed objects:

1. The manifest, signed by `P_REL`. It binds `model_id`, `model_version`, the
   package root and the artifact hashes.
2. A release record, signed by `P_REL`. It contains `model_id`,
   `model_version`, `package_root`, `min_security_generation` and
   `release_key_generation`. The device checks that the record matches the
   manifest. The `P_ROOT` chain over the `P_REL` public key must have a
   generation equal to `release.release_key_generation`; a chain for a different
   generation is rejected. Expiry is not enforced on-device because there is no
   trusted clock; the publisher can stop distributing a package, and an online
   verifier can apply its own policy.

The publisher maintains `model_version` as a monotonic counter and refuses to
sign a manifest or release record above 16384. That is the M4 production cap
from section 5.1, not a package-format field width. The device applies the same
cap on boot and update. The production model namespace starts at 1024 because
the first security generation is the production retirement generation.

The release record's `min_security_generation` is the generation whose interval
contains `model_version`: `min_security_generation = floor(model_version /
1024)`. The publisher refuses to sign a release where
`min_security_generation != floor(model_version / 1024)` or where
`release_key_generation != min_security_generation`. The device rejects the
same inconsistencies. This keeps `C(G) <= model_version < C(G) + 1024` and makes
the release-key generation and the model floor advance together.

The revision 2 envelope has a single recipient. The device checks that the
release record matches the manifest and that the envelope unwraps with its
`D_UNWRAP` key. The signed manifest is the authorisation; the envelope binds
delivery to the device, and the release record bounds which model the device may
run. M4 uses one envelope per device. A future multi-recipient envelope would
add per-device slots with AAD binding; group delivery and broadcast encryption
are deferred.

### 4.5 Decision

`P_SB_ACTIVE` and `P_SB_STANDBY` sign firmware and nothing else.
`P_ROOT` certifies `P_REL`. `P_REL` signs manifests, release records and
provisioning records and never signs firmware. The package DEK is wrapped to the
device `D_UNWRAP` key. `D_SIGN` authenticates the device and signs reports. The
publisher never holds a device secret.

## 5. Version floor and rollback protection

Integrity and freshness are different properties. A valid HMAC proves that a
record was written by the device and was not modified. It does not prove that
the record is the newest one. The design uses three mechanisms with different
jobs.

| Mechanism | Proves | Does not prove |
|---|---|---|
| NVS floor plus HMAC | The record was written by the device and not modified | The record is the newest one |
| eFuse `SECURE_VERSION` generation `G` | A non-rollbackable lower bound `C = G * 1024` | Freshness between generation advances |
| Signed manifest and release record | The publisher authorised this model and version | The device has not already seen a newer model |

### 5.1 eFuse anchor

The monotonic anchor is `SECURE_VERSION` in `EFUSE_BLK0` bits 142..157. It is
the only documented repeatedly writable monotonic security counter on the S3.
`EFUSE_BLK0` uses the `None` coding scheme, is stored four times in hardware,
and can be written many times. `EFUSE_BLK1` to `EFUSE_BLK10` use Reed-Solomon
coding; a coding unit written at runtime can be written only once.
`BLOCK_USR_DATA` (`EFUSE_BLK3`) therefore cannot hold a repeatedly advanced
anchor. The earlier BLK3 epoch and floor layout is withdrawn.

`SECURE_VERSION` is shared with ESP-IDF application anti-rollback.
`CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y` makes the bootloader reject an
application whose `secure_version` is below the eFuse value and advance the
eFuse value when a `VALID` application boots. M4 uses this deliberately: the
security generation `G` is both the firmware anti-rollback level and the model
anchor. The coupling has two consequences:

- Advancing `G` requires firmware built with a matching or higher
  `SECURE_VERSION`. An older firmware becomes unbootable.
- A `P_REL` rotation is a `G` advance, so it also raises the model floor and
  requires a model at or above the new floor.

Let `G = popcount(SECURE_VERSION)`, with `0 <= G <= 16`. The profile is:

| Quantity | Formula | Range |
|---|---|---|
| Minimum model version | `min_model_version(G) = C(G) = G * 1024` | 0..16384 |
| Model cap | `16384` | fixed |
| Rollback window | `V_nvs - C(G)` under `C(G) <= V_nvs < C(G) + 1024` | at most 1023 |
| Minimum release generation | `min_release_generation(G) = R(G) = G` | 0..16 |
| Provisioning retirement | `G >= G_retire` | `G_retire = 1` at factory |

The capacity is 16 unary advances at 1024 versions per advance. This is the
rollback-first profile: it keeps the 1023-version window and caps
`model_version` at 16384. It cannot also keep 32768. A 32768 cap would need 32
floor advances, which the 16-bit field cannot provide. External monotonic
hardware is the only way to keep both.

The first advance, `G = 0 -> 1`, is the production retirement generation. It is
consumed by the transition from the provisioning image to the production image,
so the usable production model-version range starts at 1024. Versions 0..1023
are below the production floor and are not used. The cap remains 16384, and the
top interval is exact: at `G = 16`, `C = 16384` and the only acceptable version
is 16384.

Why unary: eFuse bits only change from 0 to 1. A binary counter is not monotonic
under partial burns because a carry clears bits. The population count of a unary
thermometer is monotonic by construction: setting one more bit raises the count
by one, and no burn can lower it. `esp_efuse_update_secure_version(v)` burns
`(1 << v) - 1`; `esp_efuse_read_secure_version()` returns the population count.
A partial burn can leave a hole in the prefix. The device must not treat the
popcount of a non-prefix value as the generation: that would undercount and
could accept a model below the intended floor. It derives a lower bound
`G_min = highest_set_bit + 1` and completes the prefix to at least
`max(G_min, staged G_target)` when the running firmware supports that value. If
it cannot, it fails closed. It never guesses a generation above that value.

A prefix is advanced with `esp_efuse_update_secure_version(G_target)`. A
non-prefix field is repaired by writing only the missing low bits with
`esp_efuse_write_field_blob()`, because `esp_efuse_update_secure_version()`
uses the popcount and assumes a prefix. Read the raw 16-bit field, compute
`missing = ((1 << G_repair) - 1) & ~raw_field`, and write `missing` for the
field. Never write a 1 to a bit that is already 1.

`WR_DIS.SECURE_VERSION` (`EFUSE_BLK0` bit 18) must stay 0 forever. It is the
same bit as `WR_DIS.DIS_DOWNLOAD_MODE` and it protects `SECURE_VERSION`,
`DIS_DOWNLOAD_MODE`, `DIS_DIRECT_BOOT`,
`DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` and the other fields in the bit 18 group.
Burning it would freeze the anchor and the download-disable fields. The
individual download-disable fields are burned directly at steps 9, 12 and 18.
The preflight checks bit 18 is 0, and no step burns it.

`BLOCK_USR_DATA` (`EFUSE_BLK3`) is unused. It stays all zero, including bits
200..247 (`USER_DATA.MAC_CUSTOM`). The factory burns `WR_DIS.BLOCK_USR_DATA`
(bit 22) at step 8 to freeze the block. Bit 22 also freezes `CUSTOM_MAC`; the
profile does not use a custom MAC.

`BLOCK_SYS_DATA2` (`EFUSE_BLK10`) is a reserved system-parameter block. It is
not repurposed for application data. It stays all zero, and
`WR_DIS.BLOCK_SYS_DATA2` (bit 29) and `RD_DIS.BLOCK_SYS_DATA2` (bit 38) both
stay 0. The profile never writes to or locks the reserved block without an
explicit Espressif requirement for the target chip revision. Bit 29 has a
single alias, `WR_DIS.SYS_DATA_PART2`, and protects only `BLOCK_SYS_DATA2`.

`KEY5` (`BLOCK_KEY5`, `EFUSE_BLK9`) is the decommission marker block. Espressif
documents `EFUSE_BLK9` for any purpose except flash encryption, and the eFuse
table names it "Key5 or user data". Its purpose is fixed to `USER` (0) at the
factory by burning `WR_DIS.KEY_PURPOSE_5` (bit 13), so it can never become a
security key. Its data block stays writable: `WR_DIS.BLOCK_KEY5` (bit 28) is
not burned at the factory. `RD_DIS.BLOCK_KEY5` (bit 37) stays 0 so the marker
is readable. Section 5.4 defines the marker and the decommission burn of bit 28.

`BLOCK_USR_DATA` is not used as the marker because its write-disable bit 22
also freezes `CUSTOM_MAC`. `BLOCK_SYS_DATA2` is not used because it is reserved
for system parameters. `KEY5` is a documented user-purpose block, so it avoids
both problems.

Advance rules:

1. Read `SECURE_VERSION`. If it is a prefix, let `G = popcount` and reject
   `G > 16`. If it is not, apply the partial-burn rule above before staging an
   advance.
2. To advance to `G_target`, the running firmware must have
   `secure_version >= G_target`. Build and install the firmware first.
3. Stage the NVS floor record for `G_target` and `V_target`, then burn `G` with
   `esp_efuse_update_secure_version(G_target)`. Read `G` back. The burn is
   idempotent: if the field already reads `G_target`, the call is a no-op.
4. Do not burn `G` above the running firmware's `secure_version`. That would
   make the running application fail `check_anti_rollback` on the next boot and
   can leave no bootable slot.
5. Do not advance `G` unless a model at or above `C(G_target)` is ready in the
   same maintenance window. An advance ahead of the installed model makes the
   device reject that model.
6. `G = 16` is terminal. No further advance is possible. A product that needs a
   larger version space must add external monotonic hardware or define a new
   device profile; it must not assume a transparent extension.
7. Decommission is the only exception to rules 3 and 5. Its policy denies every
   model and every key operation, so a device below `G=16` may advance directly
   to 16 without staging a model floor. The decommission marker makes the state
   independent of NVS. Section 5.4 defines the ceremony.

Boot handling:

- `G` is the authoritative security generation when
  `SECURE_VERSION == (1 << G) - 1` and `0 <= G <= 16`. A non-prefix value is a
  partial burn: derive `G_min = highest_set_bit + 1`, refuse any model below
  `C(G_min)`, and complete the prefix to at least `max(G_min, staged G_target)`
  if the running firmware supports that value. Otherwise fail closed with
  `anchor_fault`. Never use the raw popcount of a non-prefix value as `G`.
- Compute `C = G * 1024`. If `C > 16384`, fail closed.
- Read the NVS floor record (section 5.2). The effective floor is
  `max(V_record, C)`. A record below `C` is an older snapshot; the eFuse floor
  wins. A record at or above `C + 1024` is `anchor_stale` and fails closed.
- The minimum release generation is `G`. A release record with
  `release_key_generation < G` is revoked. A release with `> G` is not yet
  anchored and is rejected for execution until the staged advance to its
  generation completes, as in section 5.1.1.
- If `G >= G_retire` and this is the provisioning image, refuse every key
  operation. This check is repeated before generate, unseal, export, wrap and
  sign. It does not rely on NVS or `otadata`.

#### 5.1.1 Generation advance and power-loss recovery

A generation advance and the matching NVS commit are one logical operation. The
device stages the new floor record before it burns `G`, and completes the commit
after the burn.

For an update that requires `G_target > G`:

1. The publisher ships a firmware image with `SECURE_VERSION = G_target` and
   the policy table for `G_target`, together with a model whose version is at or
   above `C(G_target)`.
2. The device installs and boots the firmware. The bootloader accepts it because
   `G_target >= G`. It runs in `ESP_OTA_IMG_PENDING_VERIFY`.
3. The firmware writes the inactive NVS slot with
   `security_generation = G_target`, `model_version = V_target`,
   `release_key_generation = G_target`,
   `flags.anchor_advance_pending = 1`, `counter = active_counter + 1` and
   `prev_hash = SHA-256(active record)`. It reads the record back and verifies
   the HMAC. If the write or readback fails, it does not burn `G`. If a valid
   pending record already names the same `G_target` and `V_target`, the firmware
   reuses it and skips the write, so a retry after a power loss is idempotent.
4. The firmware burns `G` to `G_target` with
   `esp_efuse_update_secure_version(G_target)` and reads it back. If the field
   was not a prefix, it uses the missing-bit repair in section 5.1 instead.
5. The firmware rewrites the same slot with `anchor_advance_pending` cleared,
   the same `counter`, the same `prev_hash` and a recomputed HMAC. It reads back
   and verifies.
6. The firmware selects the committed record and loads the model.
7. After step 5, the firmware confirms the OTA. For the production transition,
   it writes `production_active` durably first. It then checks that
   `esp_ota_get_running_partition()` is the partition named by
   `esp_ota_get_boot_partition()`. A reset marks a pending image `ABORTED`
   and excludes it from `otadata` selection, but the image can still run
   through the no-valid-`otadata` fallback. If the two partitions differ, the
   firmware calls `esp_ota_set_boot_partition()` for its own slot and reboots;
   the next boot performs this step normally. Otherwise it calls
   `esp_ota_mark_app_valid_cancel_rollback()`. This leaves a durable state and
   a bootable production image across a power loss.

Recovery:

- Power loss after step 3 and before step 4: `G` is still at its old value, below
  `G_target`. The bootloader marks the pending application `ABORTED` and
  excludes it from `otadata` selection, so the previous firmware boots. The
  previous firmware must not burn `G_target`. If the other OTA slot holds a
  valid target image with `secure_version >= G_target`, it re-selects that slot
  with `esp_ota_set_boot_partition()` and reboots, and the target firmware
  repeats steps 3 to 7. If the target image is missing or invalid, it leaves the
  pending record, keeps `C(G)` as the floor and reports that the update must be
  re-staged.
- Power loss after step 4 and before step 5: `G = G_target` and the pending
  record matches. On the next boot the bootloader marks the target `ABORTED`
  and excludes it, but the previous image no longer passes anti-rollback, so the
  no-valid-`otadata` fallback runs the target image. The target firmware
  completes steps 5 to 7, including the `otadata` repair in step 7.
- Power loss after step 5: the committed record is used.
- If the pending record is missing, corrupted or fails its HMAC while
  `G = G_target`, the device falls back to `C = G_target * 1024` as the effective
  floor and writes a fresh base record. It does not load a model below `C`. This
  is the NVS-loss case; the exact `V_target` is lost and the window is bounded at
  1023 versions.
- If `G > G_target` and the pending record targets a lower generation, the record
  is behind the anchor. The device uses `C` and writes a base record. It never
  lowers `G` and never accepts a model below `C`.
- If the running firmware has `secure_version < G_target`, it must not stage or
  burn `G_target`. If the other OTA slot holds a valid target image, it
  re-selects that slot and reboots so the target firmware can complete the
  advance. If the target image is missing or invalid, it reports that the update
  must be re-staged.

The NVS record is an optimisation that narrows the window from 1023 to the exact
`V`. The eFuse `G` is the commit point. A power loss can lose the exact `V` but
cannot lower `C` or accept a model below `C`.

The production retirement step is the first instance of this procedure:
`G_target = 1`, `V_target = max(1024, installed model version)`, and the
production firmware writes `production_active` after step 5. The provisioning
image is retired because `G >= 1`; the bootloader also rejects it because its
`secure_version` is 0.

Decommission is the one exception. Because its policy denies every model and
every key operation, a device below `G=16` may advance directly to 16 without
staging a model floor. Section 5.4 defines the order and the marker that makes
the state irreversible.

Retirement burns exactly `G = 1`, so the factory-installed model must be a
generation-1 model: `1024 <= model_version <= 2047`. The station rejects a
factory model below 1024 because it is below `C(1)`, and it rejects a factory
model at or above 2048 because the release record would then need
`release_key_generation = floor(model_version / 1024) >= 2`, which a `G=1`
retirement cannot anchor. A factory model at 2048 or above would require a
production image built with `SECURE_VERSION >= 2` and a correspondingly
different retirement ceremony, which this M4 profile does not define.

This refines frozen decision 4 in the threat model. The refinement replaces the
BLK3 anchor with the shared `SECURE_VERSION` generation, changes the rollback
window to 1023 versions with a 16384 cap, and makes provisioning retirement a
monotonic hardware check. It does not change the signed package bytes.

### 5.2 NVS floor record

Two slots, A and B, hold the same structure in a dedicated NVS partition:

```
magic            "M4FL"
record_version   2
flags            bit 0: active hint, bit 1: anchor advance pending, other bits reserved
model_id                16 bytes
model_version           u32
security_generation     u32
release_key_generation  u32
counter                 u64
prev_hash               SHA-256 of the record it replaces
hmac                    HMAC-SHA256 over all preceding fields with K_floor
```

`security_generation` is the `G` value the record was written for. For a
committed record it is at most the eFuse `G`; for a pending record it is the
target `G_target` and may be ahead of the eFuse until the burn completes.
`model_version` is the exact fine floor. `release_key_generation` is the last
accepted release generation; the device enforces `G` as the minimum, not the
recorded value.

`model_version` is stored as a `u32`, but only values up to 16384 are valid.
Values 0..1023 are below the production retirement floor and are not used by the
M4 production profile. `security_generation` and `release_key_generation` are
stored as `u32` for alignment, but only values 0..16 are valid; the upper bits
must be zero. `anchor_advance_pending` marks a record that names the target
generation and version of an in-progress advance. Such a record is never used as
the current floor until the eFuse reaches its target and the flag is cleared, as
in section 5.1.1.

The HMAC is verified before any field is trusted. The `prev_hash` chain lets the
device detect a mixed pair of slots that did not come from the same write
sequence. It does not detect a complete older snapshot with a valid chain; the
eFuse `G` bounds that.

### 5.3 Boot and update rules

On boot:

1. Read `SECURE_VERSION`. If it is a unary prefix, let `G = popcount` and
   require `0 <= G <= 16` and `C = G * 1024 <= 16384`. If it is not a prefix,
   apply the partial-burn rule in section 5.1: derive `G_min` from the highest
   set bit, complete the prefix to at least `max(G_min, staged G_target)`, or
   fail closed with `anchor_fault`. Never use the raw popcount of a non-prefix
   value as `G`.
2. If this is the provisioning image and `G >= 1`, refuse every key operation.
   Do not read or trust NVS first.
3. Read both slots and reject a slot with a bad magic, version or HMAC. Never
   trust a field before the HMAC verifies.
4. Among the valid slots, choose the highest `counter`.
5. If the selected record has `anchor_advance_pending`:
   - If `G >= record.security_generation`, clear the flag, recompute the HMAC
     and verify the readback. Continue with the committed record.
   - If `G < record.security_generation`, the eFuse has not reached the target.
     If the running firmware's `secure_version >= record.security_generation`,
     complete the advance as in section 5.1.1. Otherwise, if the other OTA slot
     holds a valid image with `secure_version >= record.security_generation`,
     call `esp_ota_set_boot_partition()` for that slot and reboot. If neither
     condition holds, set `anchor_pending` and do not load a model, run
     inference or accept an update.
6. For the selected committed record, require
   `record.security_generation <= G`. A record with a higher generation is a
   future record and is rejected.
7. Let `V = max(record.model_version, C)`. If `record.model_version >= C + 1024`,
   set `anchor_stale`, report the fault and do not load a model, run inference
   or accept an update. If `V > 16384`, reject.
8. Enforce `V` as the floor: the installed model must have
   `model_version >= V` and `model_version <= 16384`.
9. Enforce the minimum release generation against the generation that will run
   the model. In normal operation that is `G`: a release with
   `release_key_generation < G` is revoked, and a release with
   `release_key_generation > G` is not run until the staged advance to that
   generation completes. The retirement acceptance in section 6.2 step 17 is
   the defined exception: it verifies the generation-1 factory model with
   `G_target = 1` before the burn.
10. If no slot is valid, use `C` as the floor. This is the documented NVS-loss
    case. If the installed model is below `C` or above 16384, refuse to load it.
    The worst-case rollback is at most 1023 versions.

On update:

1. Validate `G` and the retirement state as above.
2. Verify the manifest, release record, envelope and package root.
3. Verify `release.min_security_generation == floor(release.model_version /
   1024)` and `release.release_key_generation ==
   release.min_security_generation`. Require the `P_ROOT` chain generation over
   the `P_REL` public key to equal `release.release_key_generation`. Reject the
   release otherwise. Reject `release.release_key_generation < G` as revoked.
4. Let `G_target = max(G, release.min_security_generation)`. Reject if
   `G_target > 16` or `C(G_target) > 16384`.
5. Reject `release.release_key_generation != G_target`. A higher value is not
   yet anchored.
6. If `G_target > G`, the update requires a firmware image with
   `SECURE_VERSION >= G_target`. Reject the model-only update and require the
   firmware update first. The firmware update follows section 5.1.1.
7. Let `V_target = max(release.model_version, C(G_target))`. Reject if
   `V_target > 16384`, `V_target < C(G_target)`, or
   `V_target >= C(G_target) + 1024`.
8. Check the new model version is at least the current effective floor and above
   the current exact `V`, or equal with the same package root for a repair.
9. If `G_target > G`, stage the inactive slot and advance as in section 5.1.1.
   Otherwise write the inactive slot with `counter + 1`,
   `prev_hash = SHA-256(active slot)`, the new `V_target`,
   `security_generation = G` and `release_key_generation = G`.
10. Read back and verify the HMAC before selecting the record.
11. Boot the new model and run an inference smoke test.
12. Keep the previous slot as the fallback. Overwrite it on the next update, or
    erase it during decommissioning when the new slot is known good.

A generation advance is a separate operation from a package update. It follows
the burn procedure in section 5.1 and the staged commit in section 5.1.1, and is
recorded in the provisioning ledger before and after the burn. The device
refuses to load the new model until the eFuse generation and the NVS record
agree, so the invariant `C <= V_nvs < C + 1024` is maintained.

An interrupted write leaves the inactive slot invalid and the active slot
intact. A power loss after the new slot is committed leaves both slots valid,
and the higher counter wins. A power loss after the eFuse burn but before the
NVS commit leaves a pending record, and section 5.1.1 completes it. The device
must never erase the last valid slot before the new one is committed.

### 5.4 Reset, factory reset and decommissioning

- A power reset preserves the NVS slots and the eFuse generation.
- A factory reset clears user data and model packages but preserves `D_ROOT`,
  `D_SIGN`, `D_ID` and the security generation. A reset is not a decommission.
- Production retirement is `G >= 1`, as in section 5.1.1. It permanently
  disables the provisioning path. It is not a decommission.
- Decommission is a separate, irreversible state. It permanently prevents
  `K_wrap` derivation, `D_UNWRAP` unsealing, model loading and `D_SIGN`
  signing, even after an earlier encrypted flash snapshot is restored. Those
  four operations check the marker immediately before use, not only at boot.
- The decommission state is a dedicated eFuse marker in `BLOCK_KEY5`
  (`EFUSE_BLK9`). Espressif documents `EFUSE_BLK9` for any purpose except flash
  encryption, and the eFuse table names it "Key5 or user data". The factory
  fixes `KEY_PURPOSE_5` to `USER` (0) with `WR_DIS.KEY_PURPOSE_5` (bit 13), so
  the block can never become a security key. The data block is readable and
  zero at the factory. Decommission writes a fixed 32-byte magic, reads it
  back, and burns `WR_DIS.BLOCK_KEY5` (bit 28) to freeze it. The magic is the
  16-byte ASCII string `M4DECOMMISSIONED` repeated twice, which fills all 256
  bits. The block uses the Reed-Solomon block coding, so it is a one-write
  block: the encoded codeword for the magic is burned once and the block is
  never rewritten. The write uses eFuse batch writing mode: one
  `esp_efuse_write_field_blob(ESP_EFUSE_KEY5, ...)` call covers all 256 bits
  between `esp_efuse_batch_write_begin()` and
  `esp_efuse_batch_write_commit()`, so the whole block is programmed in a
  single coding unit. The device treats any non-zero block, any read error or
  write or verify failure, or a set bit 28 as decommissioned. The marker is
  independent of NVS and flash. `RD_DIS.BLOCK_KEY5` (bit 37) stays 0 so the
  marker is always readable.
- Marker sequence:
  1. Confirm `KEY5` is blank, readable, `USER`-purpose and writable.
  2. Call `esp_efuse_batch_write_begin()`.
  3. Write all 256 bits with `esp_efuse_write_field_blob(ESP_EFUSE_KEY5, ...)`.
  4. Call `esp_efuse_batch_write_commit()` once.
  5. Read the block back and compare it with the magic.
  6. Call `esp_efuse_set_key_dis_write(EFUSE_BLK_KEY5)`.
  7. Verify `esp_efuse_get_key_dis_write(EFUSE_BLK_KEY5)` is true and
     `esp_efuse_get_key_dis_read(EFUSE_BLK_KEY5)` is false.
  Do not use `esp_efuse_set_write_protect()` for this block. In ESP-IDF 5.4
  the documented contract for that generic API covers only `EFUSE_BLK1`,
  `EFUSE_BLK2` and `EFUSE_BLK3`; the key-specific API explicitly supports
  `KEY0` to `KEY5`.
- The decommission command runs from a dedicated signed firmware image. It
  checks the marker at boot and immediately before `K_wrap` derivation,
  `D_UNWRAP` unsealing, model loading and `D_SIGN` signing. The decommission
  image carries `SECURE_VERSION=16`. If `G < 16`, it advances the generation
  to 16, using the partial-burn repair in section 5.1, so every lower-version
  image fails anti-rollback. It does not use the model update path, because
  its policy denies all models. The advance to 16
  is a terminal decommission advance, not a model-floor advance: it does not
  stage an NVS record and does not require a model at `C(16)`. On the next
  boot the record is either repaired to a base record at `C=16384` or left
  stale. The floor is then at the model cap, and the marker blocks every key
  operation, so the device stays decommissioned either way.
  If `G = 16` already, it only writes the marker.
- Every firmware image checks the decommission marker before the same four
  operations. The station rejects any image that does not. In addition, every
  image with `SECURE_VERSION=16`, including the terminal operational image,
  carries the check, so an attacker cannot restore a lower-generation image
  without it after the advance to 16.
- Order: install and boot the decommission image, advance `G` to 16 if it is
  lower, attempt the `BLOCK_KEY5` magic, read it back, burn and verify
  `WR_DIS.BLOCK_KEY5`, then erase `m4keys`, `m4ds`, the NVS floor and the
  model packages. The marker is retried only if it reads all zero and bit 28
  is still 0. Record the event in the provisioning ledger. The
  image re-selects its own slot and reboots before marking itself valid, as in
  section 5.1.1 step 7.
- If power fails after the `G` advance and before the marker, only the
  decommission image can boot; it resumes and never loads a model. If power
  fails during the marker ceremony, the station still attempts the bit 28
  burn. A non-zero block, a read error, a write or verify failure, or a set
  bit 28 is decommissioned. If the marker reads zero and bit 28 is 0, the
  ceremony is retried once. If the marker write and the bit 28 burn both fail,
  the device is quarantined and scrapped: its marker state is ambiguous and it
  must not return to service. If the decommission image cannot complete after
  the advance to 16, the device stays on the decommission policy, performs no
  key operation and is scrapped.
- The marker is one-way. An attacker with physical access can burn it early
  and cause an irreversible denial of service. That does not expose keys or
  models. High-assurance decommissioning is physical destruction.

### 5.5 Decision

Use `SECURE_VERSION` as the single monotonic security generation. It is shared
with firmware anti-rollback and read as a 16-step unary counter. The model floor
is `C = G * 1024`; the profile keeps the 1023-version window and caps
`model_version` at 16384. The first generation is the production retirement
generation, so the production model namespace starts at 1024. The NVS floor
record plus HMAC narrows the window to the exact version. A stale floor is
reported as `anchor_stale` and fails closed. A generation advance and its NVS
commit are staged; a power loss completes the advance or falls back to `C`,
never below it. The minimum accepted `P_REL` generation is `G`, so a replayed NVS
snapshot cannot lower it. Preserve the generation across resets and factory
resets. Make decommissioning an explicit, irreversible operation that is
separate from a factory reset and from production retirement.

## 6. Provisioning lifecycle

### 6.1 States

The authenticated provisioning state record uses five states. The wider
lifecycle stages (rooted, identified, authorised, active, updating, revoked,
scrapped) are ledger and operational descriptions, not NVS states.

| State | Meaning | Next action |
|---|---|---|
| `blank` | No committed identity | Generate and write both key records |
| `keys_ready` | `m4keys` and `m4ds` verified and durable; identity may be exported | Export; station records it |
| `provisioned` | Station recorded the identity and signed the provisioning record | Set OTA to `ota_1` |
| `production_pending` | OTA selection written or being written | Boot production |
| `production_active` | Production passed acceptance; provisioning is retired | Final lockdown |

The state record is authenticated with `K_state`; section 6.2.3 defines the
recovery rules. The eFuse security generation, not this record, is the
authoritative retirement signal. Decommission is a separate `KEY5`
(`BLOCK_KEY5`) marker, as in section 5.4.

### 6.2 Factory ceremony

This ceremony is irreversible. Run it only on a device that is meant for
production. The station logs every burn before and after it happens. Two
operators authorise the step that enables Secure Boot.

The order is not cosmetic. Before Secure Boot is enabled, every secret key must
already be burned, every secret block read-protected, every key block and
purpose write-protected except the `KEY5` marker data, the Secure Boot digest
programmed and write-protected without read protection, and both signed images
staged. Secure Boot is then
burned before either application runs. Once `SECURE_BOOT_EN` is set, the device
only boots signed firmware and some later eFuse options are gone.

#### 6.2.1 Preflight gates (no burns)

The station records all of the following and stops on any mismatch:

1. The chip is an ESP32-S3 with the expected wafer and block versions, flash
   size and MAC. `SECURE_VERSION=0`, so `G=0`.
2. `SECURE_BOOT_EN=0`, `SECURE_BOOT_KEY_REVOKE0..2=0`, every `KEY_PURPOSE_n=0`,
   `SPI_BOOT_CRYPT_CNT=0`, `RD_DIS.BLOCK_KEY0..5=0`,
   `WR_DIS.BLOCK_KEY0..4=0`, `WR_DIS.BLOCK_KEY5=0`,
   `WR_DIS.KEY_PURPOSE_0..5=0`,
   `WR_DIS.RD_DIS=0`, `WR_DIS.BLOCK_USR_DATA=0`,
   `WR_DIS.BLOCK_SYS_DATA2=0`, `WR_DIS.SPI_BOOT_CRYPT_CNT=0`,
   `WR_DIS.DIS_ICACHE=0`, `WR_DIS.SECURE_VERSION=0`,
   `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE=0`, `DIS_PAD_JTAG=0`,
   `DIS_USB_JTAG=0`, `DIS_DOWNLOAD_MANUAL_ENCRYPT=0`,
   `DIS_DOWNLOAD_ICACHE=0`, `DIS_DOWNLOAD_DCACHE=0`, `DIS_DOWNLOAD_MODE=0`,
   `DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE=0`, `DIS_USB_OTG_DOWNLOAD_MODE=0` and
   `DIS_DIRECT_BOOT=0`. The 14 fields in the `WR_DIS.DIS_ICACHE` bit 2 alias
   group are all 0 on the blank device: `DIS_ICACHE`, `DIS_DCACHE`,
   `DIS_DOWNLOAD_ICACHE`, `DIS_DOWNLOAD_DCACHE`, `DIS_FORCE_DOWNLOAD`,
   `DIS_USB_OTG`, `DIS_TWAI`, `DIS_APP_CPU`, `DIS_PAD_JTAG`,
   `DIS_DOWNLOAD_MANUAL_ENCRYPT`, `DIS_USB_JTAG`, `DIS_USB_SERIAL_JTAG`,
   `STRAP_JTAG_SEL` and `USB_PHY_SEL`. For the fields whose final profile value
   is 0, that zero is deliberate, not an unset field. Other factory `WR_DIS`
   bits may already be set by Espressif and are not part of this check.
   `WR_DIS.SECURE_VERSION` (bit 18) must be 0 because burning it would freeze
   `SECURE_VERSION`. `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19) must be 0
   because it also freezes `DISABLE_WAFER_VERSION_MAJOR` and
   `DISABLE_BLK_VERSION_MAJOR`; those fields must stay writable for a silicon
   revision that needs them. The download-disable bit itself is one-way and
   needs no write protection, so bit 19 is deliberately never burned. Neither
   bit 18 nor bit 19 is burned at any step.
3. `BLOCK_USR_DATA` (`EFUSE_BLK3`) is all zero, including bits 200..247.
   `BLOCK_SYS_DATA2` (`EFUSE_BLK10`) is all zero, with
   `WR_DIS.BLOCK_SYS_DATA2` (bit 29) and `RD_DIS.BLOCK_SYS_DATA2` (bit 38) both
   0. `BLOCK_USR_DATA` is frozen at step 8; the reserved `BLOCK_SYS_DATA2` is
   left untouched.
   `BLOCK_KEY5` (`EFUSE_BLK9`) is all zero. `KEY_PURPOSE_5` is `USER` (0),
   `RD_DIS.BLOCK_KEY5` (bit 37) is 0 and `WR_DIS.BLOCK_KEY5` (bit 28) is 0.
   The station records that `BLOCK_KEY5` is the one key data block whose write
   protection stays unset at the factory so it can hold the one-time
   decommission marker.
4. The `P_SB_ACTIVE` and `P_SB_STANDBY` firmware-signing public keys are in the
   offline firmware-signing HSM. Their 32-byte SHA-256 digests are computed with
   the same encoding the Secure Boot signature block uses. `P_REL` is separate
   and is not used for firmware signing.
5. The flash encryption key, `D_ROOT` and the DS HMAC key are generated in the
   secure environment and exist only in volatile memory or the HSM.
6. The provisioning and production images are built and signed with
   `P_SB_ACTIVE`, encrypted with the flash encryption key, and recorded with
   their plaintext and ciphertext hashes. Both images use the same final
   partition table, including the `ota_0`, `ota_1`, `m4keys`, `m4ds` and state
   NVS partitions.
7. The `D_UNWRAP` provisioning firmware and the DS parameter generator are
   ready, with recorded hashes.
8. A negative-test fixture exists: an unsigned image and an envelope for a
   different device.
9. The partition table contains no `factory` application partition. It has
   exactly `ota_0` for the provisioning image and `ota_1` for the production
   image, with erased `otadata`, so the first boot selects `ota_0`.
10. Both images are built from the same bootloader configuration with
    `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`,
    `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y` and
    `CONFIG_BOOTLOADER_APP_SEC_VER_SIZE_EFUSE_FIELD=16`. The provisioning image
    carries `SECURE_VERSION=0`; the production image carries
    `SECURE_VERSION=1`, the retirement generation. The station records both
    values and stops unless the production value is exactly the provisioning
    value plus one. The production image is the only image that may burn the
    retirement generation.
11. Both images resolve the UART ROM download choice to
    `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y`, with
    `CONFIG_SECURE_DISABLE_ROM_DL_MODE=n` and
    `CONFIG_SECURE_ENABLE_SECURE_ROM_DL_MODE=n`. Neither image calls a runtime
    download-disable function before step 18.
12. The signed firmware policy table maps `G=0..16` to
    `min_model_version(G)=C(G)=G*1024`,
    `min_release_generation(G)=R(G)=G` and
    `provisioning_retired(G)=(G>=1)`. The station records the table hash and
    the model-version cap `16384`. A mismatch between the table and the device
    profile stops the ceremony.
13. The factory model package is a generation-1 release:
    `1024 <= model_version <= 2047`, `min_security_generation = 1` and
    `release_key_generation = 1`. The station rejects a factory model outside
    that range because the retirement burn is exactly `G=1`.

#### 6.2.2 Secure-boot-first burns and staging

The ceremony has three phases. Steps 1 to 10 establish the hardware root.
Step 11 enables flash encryption. Step 12 stages both signed, encrypted images.
Step 13 enables Secure Boot. From step 14 onward, only verified firmware
executes.

A signed image that executes while `SECURE_BOOT_EN=0` is not verified by the
hardware. The provisioning application creates and exports device keys, so it
must not run in that state. Flash encryption gives confidentiality, not firmware
authenticity.

1. **Flash encryption key.** Write the 256-bit key to `BLOCK_KEY1`
   (`EFUSE_BLK5`). Set `KEY_PURPOSE_1=4` (`XTS_AES_128_KEY`). Read the block
   back, because read protection is not set yet, and compare. Record a key
   fingerprint, never the key.
2. **`D_ROOT`.** Write 256 bits from the hardware TRNG to `BLOCK_KEY2`
   (`EFUSE_BLK6`). Set `KEY_PURPOSE_2=8` (`HMAC_UP`). Read the block back and
   compare. Ask the HMAC peripheral for
   `HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")` and compare with the station's
   computation to prove that the purpose and key are correct. Zeroise the
   station copy.
3. **DS HMAC key.** Write 256 bits from the TRNG to `BLOCK_KEY3`
   (`EFUSE_BLK7`). Set `KEY_PURPOSE_3=7`
   (`HMAC_DOWN_DIGITAL_SIGNATURE`). Read back and compare.
4. **Secure Boot digests.** Write the `P_SB_ACTIVE` digest to `BLOCK_KEY0`
   (`EFUSE_BLK4`) and set `KEY_PURPOSE_0=9` (`SECURE_BOOT_DIGEST0`). Write the
   `P_SB_STANDBY` digest to `BLOCK_KEY4` (`EFUSE_BLK8`) and set `KEY_PURPOSE_4=10`
   (`SECURE_BOOT_DIGEST1`). Read both back and compare. Do not set
   `RD_DIS.BLOCK_KEY0` or `RD_DIS.BLOCK_KEY4`. These digests are the
   firmware-signing trust anchor, not `P_REL`.
5. **Revoke digest slot 2.** Burn `SECURE_BOOT_KEY_REVOKE2`
   (`EFUSE_BLK0` bit 87). Verify the bit.
6. **Read-protect the secret key blocks.** Burn `RD_DIS.BLOCK_KEY1` (bit 33),
   `RD_DIS.BLOCK_KEY2` (bit 34) and `RD_DIS.BLOCK_KEY3` (bit 35). Verify each
   bit is 1. Attempt to read `BLOCK_KEY1`, `BLOCK_KEY2` and `BLOCK_KEY3`
   through the eFuse API and confirm the reads are blocked or return zeros.
   Record the result. Confirm that `RD_DIS.BLOCK_KEY0` (bit 32),
   `RD_DIS.BLOCK_KEY4` (bit 36) and `RD_DIS.BLOCK_KEY5` (bit 37) are 0.
7. **Write-protect key data and purposes.** Burn `WR_DIS.KEY_PURPOSE_0..5`
   (`EFUSE_BLK0` bits 8..13) and `WR_DIS.BLOCK_KEY0..4` (bits 23..27). Verify.
   This locks `KEY_PURPOSE_5` to `USER` (0). Do not burn
   `WR_DIS.BLOCK_KEY5` (bit 28): `BLOCK_KEY5` stays writable for the one-time
   decommission marker. Verify bit 28 is 0, `KEY_PURPOSE_5` reads 0 and
   `BLOCK_KEY5` is blank. No other key block value or purpose can change after
   this step.
8. **Freeze the unused user-data block and leave the reserved block untouched.**
   Read `SECURE_VERSION` and require `G=0`. Do not burn it at factory; the
   production image burns the retirement generation. Verify `BLOCK_USR_DATA`
   (`EFUSE_BLK3`) is all zero. Burn `WR_DIS.BLOCK_USR_DATA` (`EFUSE_BLK0` bit
   22) to freeze it. Verify. Bit 22 also freezes `CUSTOM_MAC`; the profile does
   not use a custom MAC. Verify `BLOCK_SYS_DATA2` (`EFUSE_BLK10`) is all zero,
   `WR_DIS.BLOCK_SYS_DATA2` (bit 29) is 0 and `RD_DIS.BLOCK_SYS_DATA2` (bit 38)
   is 0. Do not write to or lock the reserved block. Do not burn
   `WR_DIS.SECURE_VERSION` (bit 18).
9. **Disable debug and direct boot.** Burn `SOFT_DIS_JTAG=7`
   (`EFUSE_BLK0` bits 48..50), `DIS_PAD_JTAG` (`HARD_DIS_JTAG`, bit 51),
   `DIS_USB_JTAG` (bit 118) and `DIS_DIRECT_BOOT` (bit 129). Verify.
   HMAC-gated JTAG is not part of M4; no key block is reserved for a JTAG HMAC
   key.
10. **Freeze the read-disable map.** Burn `WR_DIS.RD_DIS` (`EFUSE_BLK0` bit 0).
    Verify. This is safe because step 6 already set every read-protection bit
    the design needs, and because
    `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=n`. It is burned before
    `SECURE_BOOT_EN` as required.
11. **Enable flash encryption and protect the count.**
    a. Burn `SPI_BOOT_CRYPT_CNT` (`EFUSE_BLK0` bits 82..84) to `7`. All three
       bits set is an odd count, enables flash encryption, and leaves no zero
       bit that a later write could set to make the count even. Do not use `1`:
       a later bit would produce `3` or `5`, both even, and the device would
       boot with flash encryption disabled.
    b. Read back and require exactly `7`.
    c. Burn `WR_DIS.SPI_BOOT_CRYPT_CNT` (`EFUSE_BLK0` bit 4). Read it back.
       Attempt a second `SPI_BOOT_CRYPT_CNT` write and confirm the eFuse
       controller rejects it. The count is now immutable.
    d. Burn `DIS_DOWNLOAD_MANUAL_ENCRYPT` (bit 52) and read it back. It must be
       set before any host-encrypted ciphertext is written, or the ROM download
       path would encrypt that ciphertext a second time. ESP-IDF documents the
       same rule: once this bit is programmed, only pre-encrypted ciphertext may
       be flashed.
12. **Stage both signed, encrypted images.** Build the provisioning image and
    the production image, then write them:
    a. Build both images from the shared bootloader configuration. Require
       `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`,
       `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y` and
       `CONFIG_BOOTLOADER_APP_SEC_VER_SIZE_EFUSE_FIELD=16`. The provisioning
       image carries `SECURE_VERSION=0`; the production image carries
       `SECURE_VERSION=1`, the retirement generation. Both images must resolve
       the UART ROM download choice to
       `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y`. Sign the second-stage
       bootloader and the application of both images with `P_SB_ACTIVE`.
       Secure Boot signing precedes host encryption.
    b. Encrypt the signed binaries on the host with the flash encryption key at
       their actual flash offsets. Record the ciphertext hashes.
    c. Use one partition table with no factory application partition and two
       OTA application slots: `ota_0` for the provisioning image and `ota_1`
       for the production image. Keep the `m4keys`, `m4ds` and state NVS
       partitions at fixed addresses in both images.
    d. Write the bootloader, partition table, `ota_0`, `ota_1` and the initial
       `otadata` as ciphertext. ESP-IDF encrypts the bootloader, the partition
       table and `otadata` by default. The initial `otadata` plaintext is all
       `0xFF`, so it decrypts to the erased state and the bootloader selects
       `ota_0`. Verify every ciphertext hash. Do not boot yet.
    e. Burn `DIS_DOWNLOAD_ICACHE` (bit 42) and `DIS_DOWNLOAD_DCACHE` (bit 43).
       Read them back. These bits constrain the ROM download path, not the
       normal boot path.
    f. Record the `WR_DIS.DIS_ICACHE` bit 2 alias group and verify the fields
       that are already final. For the baseline profile, at this point
       `DIS_DOWNLOAD_ICACHE` (42), `DIS_DOWNLOAD_DCACHE` (43),
       `DIS_DOWNLOAD_MANUAL_ENCRYPT` (52), `DIS_PAD_JTAG` (51) and
       `DIS_USB_JTAG` (118) are 1. `DIS_ICACHE` (40), `DIS_DCACHE` (41),
       `DIS_APP_CPU` (47), `DIS_USB_SERIAL_JTAG` (119), `STRAP_JTAG_SEL` (120)
       and `USB_PHY_SEL` (121) are 0 and are deliberate final values.
       `DIS_FORCE_DOWNLOAD` (44), `DIS_USB_OTG` (45) and `DIS_TWAI` (46) are
       still 0 and are burned at step 18. A product variant records any changed
       final value in the same table before the ceremony. Do not burn
       `WR_DIS.DIS_ICACHE` (bit 2) yet: the group is not final. Do not burn
       `WR_DIS.DIS_DOWNLOAD_MODE` (bit 18) or
       `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19).
13. **Enable Secure Boot before execution.** Burn `SECURE_BOOT_EN`
    (`EFUSE_BLK0` bit 116). This is the last irreversible security gate and
    requires dual control. Verify the bit. Do not burn
    `SECURE_BOOT_AGGRESSIVE_REVOKE` unless the profile explicitly selects it;
    the baseline leaves it 0.
14. **Boot the verified provisioning image.** Reset normally. The ROM verifies
    the second-stage bootloader against the digest in `KEY0`; the bootloader
    verifies the application in `ota_0`. Only the signed provisioning image
    executes. The provisioning application has not run with
    `SECURE_BOOT_EN=0`.
15. **Seal device key material under Secure Boot.** The provisioning firmware
    first reads `SECURE_VERSION`. If `G >= 1`, it performs no key operation and
    follows section 6.2.3 rule 7: it selects `ota_1` only when that image's
    `secure_version` is at least `G`, and otherwise reports `FAIL` and stays
    inert. This check does not depend on NVS. It then reads
    the authenticated provisioning state; if the state is `production_active`,
    it also performs no key operation. Otherwise it reads `SECURE_BOOT_EN` and
    the flash encryption state.
    If `SECURE_BOOT_EN=0`, `SPI_BOOT_CRYPT_CNT` is even, or the
    encrypted-partition read/write path is unavailable, it reports `FAIL` and
    stops without generating a key. It then generates `D_UNWRAP` and `D_SIGN`, derives
    `K_wrap` through the HMAC peripheral, writes the AES-256-GCM record from
    section 3.4 to `m4keys`, and writes the DS-encrypted `D_SIGN` parameters to
    `m4ds`. Both partitions are marked encrypted and both writes use
    `esp_partition_write()` with the alignment rule in section 3.4.1. It reads
    both records back with `esp_partition_read()`, unseals the `D_UNWRAP` blob
    once and signs a test hash with `D_SIGN` through the DS peripheral. It
    writes the `keys_ready` state record from section 6.2.3 only after both
    records verify. It then exports the `D_UNWRAP` public key, the `D_SIGN`
    public key, `D_ID` and the record hashes. Zeroise every plaintext.
16. **Record the identity and commit.** The station verifies the exported keys,
    the `D_UNWRAP` blob hash and the DS test signature, creates the signed
    provisioning record and writes `D_ID` into the publisher ledger. It sends a
    `commit` command. The provisioning firmware writes the `provisioned` state
    record.
17. **Transition to production through OTA.** The provisioning firmware writes
    `production_pending`, calls `esp_ota_set_boot_partition()` for `ota_1` and
    reboots. `ota_1` is the already staged, signed production image. The
    bootloader verifies it under Secure Boot and starts it in
    `ESP_OTA_IMG_PENDING_VERIFY`. The production firmware runs its acceptance
    checks. Acceptance verifies the factory model with the update-path checks
    for `G_target = 1` (rules 1 to 8, without writing the floor), so the
    generation-1 release is checked against `G_target`, not against the
    pre-retirement `G=0`. On success it:
    a. Verifies the factory model version is in `1024..2047`, so the
       retirement record is a generation-1 record. Writes the inactive NVS
       floor slot with `security_generation=1`,
       `model_version=max(1024, installed model version)`,
       `release_key_generation=1`, `flags.anchor_advance_pending=1`,
       `counter=active_counter+1` and `prev_hash=SHA-256(active record)`. It
       reads back and verifies the HMAC. The write is rejected if the resulting
       `release_key_generation` would not equal
       `floor(model_version / 1024)`.
    b. Burns `SECURE_VERSION` to `1` with
       `esp_efuse_update_secure_version(1)` and reads it back. This is the
       retirement generation. The production image remains bootable because its
       own `secure_version` is 1.
    c. Rewrites the same slot with `anchor_advance_pending` cleared and a
       recomputed HMAC, reads back and verifies.
    d. Writes `production_active` durably.
    e. Calls `esp_ota_mark_app_valid_cancel_rollback()` after the check in
       section 5.1.1 step 7. That call sets a `PENDING_VERIFY` OTA state to
       `VALID` and, on that transition, repeats the idempotent secure-version
       update. If a reset left `ota_1` `ABORTED` and the fallback selected it,
       the check re-selects `ota_1` and reboots first, and the next boot reaches
       e normally.
    No unsigned intermediate image is used. Once `G=1`, the bootloader rejects
    `ota_0` because its `secure_version` is 0, and the provisioning image
    refuses every key operation because `G >= 1`. A power loss between d and e
    is covered by section 6.2.3.
18. **Final lockdown.** After the production image passes acceptance, reset
    into download mode, which is still enabled. Burn `DIS_FORCE_DOWNLOAD`
    (bit 44). Burn `DIS_USB_OTG` (bit 45) and `DIS_TWAI` (bit 46) only if the
    product does not use USB OTG or CAN. Burn `DIS_DOWNLOAD_MODE` (bit 128),
    `DIS_USB_SERIAL_JTAG_DOWNLOAD_MODE` (bit 132) and
    `DIS_USB_OTG_DOWNLOAD_MODE` (bit 159). Verify every bit that was burned.
    `DIS_DOWNLOAD_MODE` covers the UART and SPI download boot modes; the two USB
    bits close the USB Serial/JTAG and USB-OTG paths.
    Then verify the full 14-field `WR_DIS.DIS_ICACHE` alias group against the
    final values recorded at step 12f. For the baseline profile, `DIS_ICACHE`
    (40), `DIS_DCACHE` (41), `DIS_APP_CPU` (47), `DIS_USB_SERIAL_JTAG` (119),
    `STRAP_JTAG_SEL` (120) and `USB_PHY_SEL` (121) are 0, and the other eight
    fields are 1. A product variant records any changed final value in the same
    table before the ceremony. Burn `WR_DIS.DIS_ICACHE` (bit 2) to freeze the
    group. Verify.
    Do not burn `WR_DIS.DIS_DOWNLOAD_MODE` (bit 18) or
    `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19); both protect fields that must
    remain writable. The one-way download-disable bits need no write protection
    once set. `WR_DIS.BLOCK_KEY5` (bit 28) also stays 0; it is reserved for the
    decommission marker. `WR_DIS.BLOCK_SYS_DATA2` (bit 29) and
    `RD_DIS.BLOCK_SYS_DATA2` (bit 38) stay 0; the reserved system block is never
    written or locked.
    Reboot and confirm the production image still boots, reads `G=1`, and passes
    acceptance. On that boot, `esp_secure_boot_init_checks` must find no unused
    digest slot and no missing key write protection. The app logs `G`, `C`, the
    key purposes, the flash encryption mode and the download-disable bits.
    The eFuse burn, not the Kconfig choice, is the shipping control. Both
    images still contain `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y`, but the
    burned `DIS_DOWNLOAD_MODE` and USB disable bits prevent the ROM from
    entering download mode.
    M4 does not retain serial ROM recovery for field operation. This step is
    mandatory before the device leaves controlled manufacturing. Recovery in
    the field is by signed OTA only. A device that cannot recover through the
    supported OTA process follows the documented RMA or replacement path. A
    device that stops before this step is not shipped.

#### 6.2.3 Provisioning state and power-failure recovery

The provisioning firmware and the production firmware share a small
authenticated state record in NVS. NVS provides the power-failure-safe
two-sector update. The record is authenticated with
`K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1")`, so a corrupted or
edited state cannot silently force key regeneration.

| State | Meaning | Next action |
|---|---|---|
| `blank` | No committed identity | Generate and write both records |
| `keys_ready` | `m4keys` and `m4ds` verified and durable; identity may be exported | Export, station records it |
| `provisioned` | Station has recorded the identity and signed the provisioning record | Set OTA to `ota_1` |
| `production_pending` | OTA selection written or being written | Boot production |
| `production_active` | Production image passed acceptance; provisioning is retired | Final lockdown |

Rules:

1. The provisioning firmware does not export an identity before `keys_ready`
   is durable. Before that point, a partial `m4keys` or `m4ds` record may be
   discarded and regenerated, because no public key has left the device.
2. Once `keys_ready` is durable, the firmware never regenerates `D_UNWRAP` or
   `D_SIGN`. On reboot it unseals the existing blob and re-exports the same
   public keys. If a committed record is missing or fails authentication, the
   device reports `FAIL` and stays in provisioning; it does not mint a new
   identity.
3. If a valid identity record exists but the state is `blank`, and the device
   has not yet reached production activation, the firmware adopts the existing
   record and repairs the state to `keys_ready`. This covers a power loss
   between the record write and the state write. After `production_active` is
   durable, this repair path must not export an identity; see rule 7.
4. If power fails after `provisioned` but before the OTA selection is durable,
   the provisioning firmware retries the transition from `provisioned` or
   `production_pending` on the next boot: it writes `production_pending` if
   needed and calls `esp_ota_set_boot_partition()` again. The OTA selection is
   itself atomic: `otadata` has two sectors with a sequence number and CRC, and
   the bootloader uses the valid one.
5. If power fails after the OTA selection is durable, the bootloader boots
   `ota_1`. The production image is `PENDING_VERIFY` because
   `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; its `SECURE_VERSION` is 1 and the
   eFuse generation is still 0, so `check_anti_rollback` accepts it. It runs
   acceptance and burns `G=1` only after acceptance. If it resets before the
   burn, the bootloader marks `ota_1` `ABORTED` and excludes it from
   `otadata` selection. The `ota_0` entry is still valid and passes
   anti-rollback at `G=0`, so the provisioning image runs. The provisioning
   image reads the `ota_1` state from `otadata` before it acts. If the state is
   `ABORTED`, it reads `production_pending`, re-selects `ota_1` with
   `esp_ota_set_boot_partition()` and reboots, and the production image retries.
   If the production image fails acceptance, it marks `ota_1` `INVALID`; on the
   next boot the provisioning image reads `INVALID`, reports `FAIL` and waits
   for the station to re-stage instead of retrying automatically. It must not
   call `esp_ota_set_boot_partition()` for an `INVALID` target, because that
   call would write a fresh `NEW` entry and restart the failed image. The
   identity is never rewritten.
6. The station may re-stage `ota_1` through download mode until final lockdown,
   because `DIS_DOWNLOAD_MODE` is not burned until step 18. After that, only
   signed OTA is available.
7. Once `G >= 1`, the provisioning image is permanently retired. On every boot,
   and again immediately before each key operation, the provisioning image reads
   `SECURE_VERSION`. If `G >= 1`, it must not generate, unseal, export, wrap or
   sign anything. It reads the `ota_1` app description. If `ota_1`'s
   `secure_version` is at least `G`, it selects `ota_1` and reboots. If it is
   lower, it reports `FAIL` and stays inert; it must not call
   `esp_ota_set_boot_partition()` on a lower-version target, because that call
   erases the target. The bootloader also rejects `ota_0` because its
   `secure_version` is 0. This check does not depend on NVS, so a replayed
   pre-production snapshot cannot re-enable provisioning. The provisioning image
   must not treat an invalid or missing state record as `blank` when a committed
   identity exists.
8. Power loss after `production_active` is durable but before
   `esp_ota_mark_app_valid_cancel_rollback()`: `G` is already 1 and
   `production_active` is durable. On the next boot the bootloader marks
   `ota_1` `ABORTED` and excludes it from `otadata` selection. The `ota_0`
   entry is still valid but its `secure_version` is 0, so it fails
   anti-rollback. No entry passes both checks, and the no-valid-`otadata`
   fallback loads `ota_1` because its `secure_version` is 1 >= `G`. The
   production firmware detects that `esp_ota_get_running_partition()` is
   `ota_1` while `esp_ota_get_boot_partition()` is not, re-selects `ota_1`
   and reboots. The next boot selects `ota_1` normally and
   `esp_ota_mark_app_valid_cancel_rollback()` reaches `VALID`. The provisioning
   image cannot run because `G >= 1` and its `secure_version` is 0. If `ota_1`
   cannot be loaded, the device is `FAIL`; provisioning is already retired and
   cannot be used to recover it.

A power loss after the `m4keys` write but before `keys_ready` is safe: the
device either adopts the verified blob or regenerates it, and the station has
not recorded any public key. A power loss after `keys_ready` is recoverable
because the blob and the DS parameters are durable and the device re-exports
the same identity. A power loss after `G=1` but before `production_active` is
recoverable: the production image remains bootable and completes the state
write, while the provisioning image cannot run. A power loss after
`production_active` but before the OTA mark-valid is also recoverable: the
no-valid-`otadata` fallback reselects the production image, which re-establishes
its `otadata` entry and completes the mark-valid, and the provisioning image is
already retired by `G=1`.

The station must not retain `D_ROOT`, `K_wrap`, `D_UNWRAP` plaintext, the
`D_SIGN` plaintext private key or the flash encryption key after the batch. The
flash encryption key may exist inside the HSM or the secure image builder, but
it must not appear in logs, the ledger or the provisioning record. The station
may retain public keys, device IDs, the encrypted blobs, the blob header and the
signed record.

### 6.3 Identity and authorisation

1. The device proves possession of `D_SIGN` by signing a station nonce.
2. The station reads the `D_UNWRAP` public key, the blob header
   (`format_version`, `device_key_generation`), the blob hash, `D_ID`, the
   `P_SB_ACTIVE` digest index and the `P_SB_STANDBY` digest index.
3. The station verifies the exported keys and the DS test signature, writes a
   provisioning record with the device class, eFuse summary hash, security
   generation `G`, floor `C`, Secure Boot digest indices, public keys, blob
   header and hash,
   and provisioning time, and signs it with `P_REL`.
4. The publisher ledger adds `D_ID` to the allowed set and records the model
   IDs and versions the device may run.
5. The station sends a `commit` command. The device writes the `provisioned`
   state record and selects the already staged production image through OTA.
   After acceptance, the production image burns `G=1` and writes
   `production_active`; the generation retires the provisioning image. An
   interrupted transition is retried without regenerating the identity, as in
   section 6.2.3.
6. The publisher wraps the package DEK to `D_UNWRAP` and emits the envelope.
7. The device verifies the release record and the envelope, checks the blob
   generation, sets the initial floor and loads the model.

The record must state that the firmware was signed by `P_SB_ACTIVE` in digest
slot 0 and that slot 1 is the `P_SB_STANDBY` cold standby. A verifier that later
sees firmware signed by slot 1 knows the fleet has migrated, and can apply the
revocation policy for slot 0. The provisioning record itself is signed by
`P_REL`, which is a different key from either firmware-signing key.

### 6.4 Rotation

| Key | Rotation | Effect |
|---|---|---|
| `P_REL` | New chain signed by `P_ROOT` with a higher generation; requires a firmware release with `SECURE_VERSION` equal to the new generation | Old release key rejected once `G` reaches the new generation; firmware-signing keys are unaffected |
| `P_ROOT` | Firmware update signed by `P_SB_ACTIVE`, containing the new `P_ROOT` public-key hash | Required for every device; quorum transition is deferred |
| Package DEK | Fresh DEK and new ciphertext per package | Old package remains readable only where its DEK is still wrapped |
| `D_UNWRAP` | New keypair, fresh nonce, new blob under the same `K_wrap`, new public key in the ledger | Publisher re-wraps DEKs; old public key retired; `device_key_generation` stays 1 |
| `D_SIGN` | New DS parameters and a new provisioning record | Verifier pins both keys during overlap; the `KEY3` HMAC key is unchanged |
| `P_SB_ACTIVE` to `P_SB_STANDBY` | Sign firmware with the standby key, deploy it, confirm it, then revoke slot 0 | One migration only; slot 2 is already revoked |
| `D_ROOT` | No rotation; no spare key block remains | Replace the device |

A Secure Boot migration must replace the bootloader and the application
together, boot the new pair and confirm it, and only then revoke the old digest.
Revoking slot 0 while the bootloader is still signed with digest 0 leaves the
device unable to boot. The firmware-signing key and `P_REL` have independent
rotation policies; rotating one does not rotate the other.

The publisher keeps an overlap window for verifier keys. A device runs a
release record only when its generation equals the effective generation: `G`
in normal operation, or `G_target` while it completes the staged advance to
that generation. The fleet-wide overlap comes from the staggered firmware
rollout: devices that have not reached the new generation still accept the old
key, and devices that have reached it accept only the new key. The generation
counter is the only clock.

A `P_REL` compromise cannot be revoked at the same generation, because the
device accepts any chain at the generation it enforces. Revocation requires
advancing `G`, which also raises the model floor and consumes one of the 16
advances. The publisher must treat a release-key compromise as a
generation-consuming event.

### 6.5 Recovery and replacement

- Lost or corrupt `D_UNWRAP` blob, eFuse intact: this is an explicit
  station-authorised recovery, not a boot-time action. Generate a new keypair,
  seal a new blob under the same `K_wrap` with a fresh nonce, retire the old
  public key in the ledger and record the new one. `device_key_generation` does
  not change.
- Lost `D_SIGN` parameters, eFuse intact: re-provision with new DS parameters
  under the same `KEY3` HMAC key and update the ledger. The old identity is
  retired. This is an explicit station-authorised recovery.
- Lost DS HMAC key, eFuse intact: the DS peripheral cannot sign with a new key
  and there is no spare key block. Replace the device.
- Lost NVS floor: recover from the other slot. If both slots are lost, fall
  back to the eFuse floor `C`. Record the event; the accepted 1023-version
  window applies.
- Anchor anomaly: a non-prefix `SECURE_VERSION` is a partial burn. Complete it
  to at least the higher of the highest-bit lower bound and the staged target as
  in section 5.1. If the staged target is missing or the running firmware cannot
  reach that value, do not ship or recover the device. Scrap it, because the
  true generation is ambiguous and a repair would change the rollback policy.
- Lost `D_ROOT`: the device cannot decrypt its `D_UNWRAP` blob. Replace the
  device.
- Decommissioned device: the `KEY5` marker and `G=16` advance are one-way.
  There is no recovery and no return to service. Replace or physically destroy
  the device.
- Device replacement: provision the new device, authorise it, wrap the
  packages, then revoke the old one.
- Publisher key loss: restore from offline backup or HSM. If `P_ROOT` is lost
  without a backup, the fleet cannot accept new releases.

### 6.6 Decision

Use an explicit state machine with a logged, dual-control factory ceremony.
Never back up `D_ROOT`. Treat device-root loss as replacement. Keep production
retirement, factory reset and decommissioning separate. Production retirement is
`G >= 1`; decommission is the one-way `KEY5` (`BLOCK_KEY5`) marker plus
`G = 16`.
Record every irreversible action in the provisioning ledger before and after it
happens.

## 7. Measurement reporting

### 7.1 What the device can sign

The device signs a report with `D_SIGN` through the DS peripheral. The
signature is RSA-3072 PKCS#1 v1.5 over SHA-256, matching the `P_REL`
package-signature profile.

Report fields:

| Tag | Field | Source |
|---|---|---|
| `0x01` | Report version | Firmware constant |
| `0x02` | `device_id` | Hash of the `D_SIGN` public key |
| `0x03` | Verifier nonce | Supplied by the verifier |
| `0x04` | Boot counter | NVS, authenticated |
| `0x05` | Reset reason | Bootloader |
| `0x06` | Firmware image SHA-256 | Running app partition |
| `0x07` | Secure Boot digest | eFuse |
| `0x08` | Security generation `G` | eFuse `SECURE_VERSION` |
| `0x09` | Flash encryption mode | eFuse and bootloader |
| `0x0A` | JTAG disabled | eFuse |
| `0x0B` | Model manifest SHA-256 | Manifest |
| `0x0C` | `model_id` | Manifest |
| `0x0D` | `model_version` | Manifest |
| `0x0E` | Package root | Manifest |
| `0x0F` | Runtime version | Firmware |
| `0x10` | NVS model floor | NVS record |
| `0x11` | eFuse floor `C = G * 1024` | eFuse |
| `0x12` | Tile size | Runtime configuration |
| `0x13` | Top-k | Runtime configuration |
| `0x14` | Measured peak plaintext bytes | Runtime counter |
| `0x15` | Measured integrated exposure, byte-microseconds | Runtime counter |
| `0x16` | Device time, optional | RTC, zero if unset |
| `0xFF` | Signature | DS peripheral |

The canonical encoding is a deterministic tag-length-value sequence with tags
in ascending order, big-endian lengths and big-endian integer fields. The signature covers
`SHA-256("m4-report-v1" || report_without_signature)`. The domain string
prevents a report signature from being reused as a package or challenge
signature.

The exposure fields are software counters. They are useful telemetry, but they
are not hardware measurements. Label them that way in every report.

### 7.2 What the report proves

- The device possesses the private key corresponding to the `D_SIGN` public
  key whose hash is the pinned `D_ID`.
- The signed bytes include the firmware hash, eFuse security state, model
  identity and version floor that the firmware reported.
- With Secure Boot and flash encryption enabled, the firmware image was signed
  by a firmware-signing key trusted in eFuse and the flash was encrypted at
  rest.
- The nonce binds the report to a fresh verifier challenge.

### 7.3 What the report does not prove

- That the code currently executing is the same code that Secure Boot verified.
  A runtime exploit can change behaviour after boot.
- That the model was actually executed, or executed correctly.
- That the device is free of a debugger, a probe or a physical implant.
- That the reported exposure counters are true. They are software-reported.
- That the device has a trusted clock.
- That the device is genuine in a vendor-rooted sense. There is no ESP32-S3
  attestation CA. The trust anchor is the publisher's provisioning record.

Call the result a "device-signed measurement report", not hardware attestation.

### 7.4 Verification procedure

1. The verifier sends a 32-byte nonce over an authenticated channel.
2. The device returns the report and signature.
3. The verifier looks up `D_ID` in the provisioning ledger and pins the
   `D_SIGN` public key.
4. The verifier checks the nonce, the report version and the signature.
5. The verifier checks the firmware hash against an allowlist, the Secure Boot
   and flash-encryption flags, and the model hash and version against policy.
6. The verifier checks `boot_counter` against the last value it saw for that
   device, if it keeps state.
7. The verifier rejects a report whose floor is below policy or whose release
   key generation is stale.

The nonce is the primary freshness mechanism. A timestamp is optional and
untrusted. A verifier that cannot keep per-device state can still use the nonce
and a short acceptance window.

### 7.5 Decision

Sign a canonical measurement report with a non-exportable DS key, pin the
device public key in the provisioning ledger, and describe the result as a
device-signed report. Do not claim vendor attestation, runtime integrity or
trusted time.

## 8. Threat-model delta

### 8.1 New assets

- `D_ROOT`, `K_wrap`, `K_floor`, `K_state`.
- `D_UNWRAP` private key and its encrypted blob.
- `D_SIGN` private key parameters and the DS HMAC key.
- The firmware-signing keys `P_SB_ACTIVE` and `P_SB_STANDBY`.
- The publisher `P_ROOT` and `P_REL` keys.
- The provisioning ledger, the authenticated provisioning state and the device
  authorisation set.
- The NVS floor and the eFuse security generation `G`.

### 8.2 New adversary capabilities

| Capability | In scope | Notes |
|---|---|---|
| Read flash or SD offline | Yes | Flash encryption and package encryption must hide plaintext |
| Read eFuse through software or JTAG | Yes | Read protection and JTAG disable must prevent it |
| Replay an older package | Yes | NVS floor plus the eFuse `SECURE_VERSION` generation |
| Restore an older NVS snapshot | Yes | The eFuse floor `C = G * 1024` wins; the exact floor is bounded at 1023 versions while the invariant holds; a stale floor fails closed. The minimum release generation is `G`, so a replay cannot lower it |
| Erase or invalidate `otadata` after production | Yes | Once `G=1`, the bootloader rejects `ota_0`; if it runs anyway, the provisioning image reads `G` and performs no key operation |
| Erase the NVS state after production | Partial | A missing or invalid state with a committed identity fails closed; the provisioning image does not treat it as `blank` |
| Clone a package to another device | Yes | Envelope binds the device key |
| Substitute a device | Yes | Verifier pins `D_ID` |
| Compromise the provisioning station | Partial | Dual control and logging reduce the window; it is a high-value target |
| Compromise `P_REL` | No | Out of scope; it authorises model packages but cannot sign bootable firmware |
| Compromise a firmware-signing key | No | Out of scope; it can sign firmware but cannot authorise a model package. The standby key and one-migration budget bound the response |
| Execute arbitrary code at runtime | No | Already out of scope; eFuse does not help |
| Probe or decapsulate the package | No | Out of scope |
| Glitch the boot or the eFuse read | No | Out of scope |

### 8.3 New properties

- **P8 Key extraction resistance at rest.** A protected eFuse key cannot be
  read by software or JTAG, and the device private key blob cannot be decrypted
  without the device root.
- **P9 Device-bound delivery.** A package envelope can only be unwrapped by the
  device whose `D_UNWRAP` key it names.
- **P10 Anchored model floor.** A model below the eFuse floor
  `C = G * 1024` is rejected, the NVS floor narrows the window to the exact
  version, and the minimum accepted `P_REL` generation is `G`.
- **P11 Device-signed report.** A verifier holding the pinned `D_SIGN` public
  key can check a fresh report over firmware, model and floor fields.
- **P12 Verified provisioning execution.** Device keys are created and exported
  only by firmware that the ROM and second-stage bootloader verified under
  Secure Boot. A signed image running with `SECURE_BOOT_EN=0` is not accepted as
  a provisioning environment.
- **P13 Power-failure-safe identity.** Once the `keys_ready` state is durable,
  a power loss before production is active does not regenerate or corrupt the
  device identity.
- **P14 Monotonic provisioning retirement.** Once `G >= 1`, the provisioning
  image performs no key operation, even if NVS is replayed to a pre-production
  snapshot or `otadata` selects `ota_0`. The bootloader also rejects `ota_0`
  because its `secure_version` is below the eFuse generation.
- **P15 Anchored release generation.** A release record is accepted only when
  its `release_key_generation` equals `G`. A replayed NVS snapshot cannot lower
  the minimum generation.

### 8.4 New non-properties

- **N7** No runtime confidentiality or integrity against compromised firmware.
- **N8** No vendor-rooted hardware attestation.
- **N9** No anti-tamper, probing or fault-injection resistance.
- **N10** No per-device model confidentiality. The shared DEK remains.
- **N11** No trusted time.
- **N12** No recovery from `P_ROOT` compromise.
- **N13** No proof that a report reflects the model actually executed.

### 8.5 Residual risk table

| Risk | Why it remains | Mitigation |
|---|---|---|
| Compromised firmware derives `K_wrap` | HMAC upstream is a software-usable oracle | Secure Boot, minimal attack surface, zeroise derived keys |
| Compromised firmware signs a false report | DS signs any hash the firmware supplies | Pin `D_ID`, require nonce, treat report as evidence not proof |
| Compromised firmware reads plaintext tiles | Decryption happens in the same address space | Bounded residency, wipe after use; runtime compromise is out of scope |
| Full NVS snapshot replay | HMAC is valid for any record the device once wrote | The eFuse generation `G` bounds the floor at `C = G * 1024`; the window is at most 1023 versions; the minimum release generation is `G`; a stale floor is `anchor_stale` and blocks model loading, inference and updates |
| Provisioning image reselected after production | Erased or invalid `otadata` can select `ota_0` | Once `G >= 1`, the bootloader rejects `ota_0`; if it runs, it reads `G` before every key operation and refuses all of them. NVS replay cannot lower `G` |
| Factory download mode left enabled | Full UART ROM download is required until step 18 | The device is not shipped before the step 18 eFuse burn; the burn is recorded and verified |
| Power loss during a generation advance | The eFuse burn and the NVS commit are separate | The staged record completes the commit when `G` reaches the target; if the exact record is lost, the device falls back to `C`, never below it |
| Generation advanced but the staged model is unavailable | eFuse cannot be lowered and the previous floor is no longer acceptable | Fail closed; the station re-stages the exact signed model or the device is replaced |
| Running code raises `G` | The counter must stay writable for legitimate advances | Upward-only tampering causes denial of service; it cannot lower `G`. `G=16` is terminal. Scrap anomalous devices. |
| `P_REL` rotation consumes a generation | `R(G)=G`, so a rotation also raises the model floor | Plan the firmware and model release together; each rotation needs a model at or above the new floor. Use external monotonic hardware if more generations are needed. |
| Anchor capacity exhausted | The 16-bit unary counter has at most 16 advances | The profile fixes the cap at 16384 and the window at 1023. A larger version space needs a new device profile or external hardware, not a reinterpretation of the field. |
| Device root loss | eFuse is one-way; no backup allowed | Replace the device |
| eFuse provisioning mistake | Irreversible | Dual control, dry run, readback, partial-burn procedure, spare boards |
| Firmware-signing key compromise | The digest is in eFuse and cannot be removed without a migration | Offline HSM, one standby key, one-migration budget, fleet revocation policy |
| `P_REL` compromise | It signs model packages and provisioning records | Offline HSM, `P_ROOT` chain, generation counter, ledger revocation |
| Power loss during provisioning | The identity records and OTA selection are updated separately | `K_state`-authenticated state record, NVS two-sector commit, atomic `otadata`, idempotent transition |
| Publisher root compromise | Root of trust | Offline HSM, backups, rotation plan |
| Provisioning station compromise | It sees public keys and can authorise devices | Dual control, logging, offline operation, minimal retention |
| Physical device theft | Device contains wrapped keys | Revoke, erase, decommission; physical destruction for high assurance |
| Restored flash snapshot after decommission | Erasing `m4keys` and `m4ds` is not irreversible if an earlier encrypted image is restored | The `KEY5` marker and its `WR_DIS` bit are outside flash; `G=16` rejects every lower-generation image, every version-16 image checks the marker, and all four key operations check it immediately before use |
| Decommission marker write failure | A one-write Reed-Solomon block can be left partially programmed | Any non-zero or unreadable block, or a set `WR_DIS.BLOCK_KEY5` bit 28, is decommissioned; a device where both the marker and bit 28 fail is quarantined and scrapped |

## 9. Acceptance criteria for the M4 design milestone

- [x] The five design questions are answered with a decision.
- [x] The at-rest versus runtime boundary is stated with concrete examples.
- [x] The eFuse allocation and device root derivation are defined.
- [x] Publisher and device key roles are separated.
- [x] Package key delivery is chosen and its runtime window is documented.
- [x] Update authorisation is defined by a signed manifest, release record and
      device-bound envelope.
- [x] The version floor covers reset, interrupted update and factory reset.
- [x] The provisioning lifecycle covers initial, rotation, recovery,
      replacement and decommissioning.
- [x] The measurement report schema, verification and claim limits are defined.
- [x] The threat-model delta, non-properties and residual risks are recorded.
- [x] The eFuse allocation marks `KEY0` write-protected only and keeps every
      Secure Boot digest block readable.
- [x] The factory preflight establishes every secret key and protection before
      Secure Boot is enabled, and `SECURE_BOOT_EN` is burned before any
      application executes.
- [x] Firmware-signing keys `P_SB_ACTIVE` and `P_SB_STANDBY` are separated from
      the model-release key `P_REL`, with independent rotation policies.
- [x] The provisioning-to-production transition uses two pre-staged signed
      images and an OTA selection, not an unsigned intermediate image.
- [x] The shared bootloader enables `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` and
      `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`; the provisioning image carries
      `SECURE_VERSION=0` and the production image carries `SECURE_VERSION=1`.
- [x] The partition table has no factory application partition, so erased
      `otadata` selects `ota_0` and the provisioning image.
- [x] The provisioning image is permanently retired once `G >= 1` and performs
      no key operation if `otadata` selects it again; a replayed NVS snapshot
      cannot lower `G`.
- [x] Both factory images keep full UART ROM download mode until the final
      lockdown burn, with the effective Kconfig symbols recorded.
- [x] A power-failure-safe provisioning state machine defines recovery after
      the key records are written and before production is active, without
      silently regenerating a committed device identity.
- [x] `anchor_stale` fails closed by blocking model loading and inference, not
      only updates. The eFuse floor `C = G * 1024` always wins, and a record at
      or above `C + 1024` is stale.
- [x] A generation advance and its NVS commit are staged, and recovery completes
      the staged update or falls back to `C` after a power loss.
- [x] The unused Secure Boot digest policy is decided: two digests burned at
      factory and slot 2 revoked.
- [x] The anchor is `SECURE_VERSION`, a 16-bit unary counter, with advance
      limits, partial-burn handling and the terminal `G=16` state documented.
- [x] The `D_UNWRAP` blob has a versioned AES-GCM format with nonce, tag, AAD
      and device-key generation rules.
- [x] The `D_UNWRAP` record has a canonical 16-byte-aligned storage form with
      zero padding, an erased tail and an encrypted-partition write path.
- [x] Flash encryption is release mode: `SPI_BOOT_CRYPT_CNT=7` is
      write-protected, the download encryption and cache controls are burned,
      and every ROM download path has an explicit disable bit.
- [x] The `SECURE_VERSION` floor's 1023-version rollback window, the
      `anchor_stale` rule and the 16384 model-version cap are stated as
      production constraints.
- [x] `WR_DIS.DIS_ICACHE` (bit 2) is burned only at step 18, after the 14-field
      alias group is final, and `WR_DIS.SECURE_VERSION` (bit 18) and
      `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19) are never burned.
- [x] `BLOCK_USR_DATA` is unused and frozen at step 8. `BLOCK_SYS_DATA2`
      remains zero with `WR_DIS` bit 29 and `RD_DIS` bit 38 both 0, because the
      reserved system block is never written or locked. `KEY5` is
      purpose-locked to `USER` at the factory, stays blank and writable, and
      holds the one-way decommission marker.

Implementation is a separate milestone. None of the following is claimed yet:

- [ ] eFuse provisioning tool and factory ceremony.
- [ ] Two-image staging tool for `ota_0` and `ota_1`, including host encryption
      after Secure Boot signing.
- [ ] Provisioning firmware, production firmware and the authenticated
      provisioning state machine.
- [ ] `D_UNWRAP` on-device sealing, blob loader integration and key partition.
- [ ] DS report signer.
- [ ] NVS floor module with A/B slots.
- [ ] Release record and release-key generation.
- [ ] Hardware negative tests for Secure Boot, flash encryption and JTAG.
- [ ] Provisioning ledger and rotation tooling.

## 10. Implementation test plan

Every test uses `PASS`, `FAIL`, `BLOCKED` or `SKIPPED`. A test that cannot run
because a spare board, a key or an instrument is absent is `BLOCKED`, never a
pass.

| Test | Check | Expected |
|---|---|---|
| M4-P1 | Blank device provisions the keys and protections in section 6.2 | `PASS` when readback matches, digest blocks stay readable, secret-block reads fail, and `SECURE_VERSION` still reads `G=0` |
| M4-P2 | Unsigned image on a Secure Boot device | `PASS` when the image is rejected |
| M4-P3 | Offline flash and SD dump | `PASS` when no model or key plaintext is present |
| M4-P4 | Envelope unwrap on the named device | `PASS` when it succeeds and a different device fails |
| M4-P5 | Tampered envelope or manifest bytes | `PASS` when unwrap or manifest verification fails closed |
| M4-P6 | Model below the NVS floor | `PASS` when it is rejected |
| M4-P7 | Same version, different package root | `PASS` when it is rejected |
| M4-P8 | Power loss during floor commit without a generation advance | `PASS` when the previous model still loads |
| M4-P9 | Full NVS snapshot replay within the current generation interval | `PASS` when the documented 1023-version window is observed |
| M4-P10 | Full NVS snapshot replay after a generation advance | `PASS` when it is rejected |
| M4-P11 | Factory reset | `PASS` when the floor and identity survive |
| M4-P12 | Decommission | `PASS` when the device is revoked and the report is rejected |
| M4-P13 | Report with a fresh nonce | `PASS` when the signature and fields verify |
| M4-P14 | Replayed or altered report | `PASS` when it is rejected |
| M4-P15 | `P_REL` rotation | `PASS` when the new generation is accepted only after a firmware release at the new `G`, and the old one is rejected |
| M4-P16 | Lost NVS slot | `PASS` when the other slot recovers the floor |
| M4-P17 | Lost both NVS slots | `PASS` when the eFuse floor `C` is enforced and the rollback is at most 1023 versions |
| M4-P18 | Runtime compromise simulation | `SKIPPED`: runtime confidentiality is out of scope; document the oracle result |
| M4-P19 | Digest block readability | `PASS` when `KEY0` and `KEY4` read back their digests and `KEY1` to `KEY3` reads are blocked |
| M4-P20 | Unused digest slot | `PASS` when `SECURE_BOOT_KEY_REVOKE2=1` and a digest cannot be added to slot 2 |
| M4-P21 | `SECURE_VERSION` partial burn | `PASS` when a partial unary burn leaves the popcount below the target, the staged record is not accepted as committed, and the next boot completes the prefix or fails closed |
| M4-P22 | Generation advance and power loss | `PASS` when the popcount advances, readback matches, and an interrupted burn is retried or the device fails closed |
| M4-P23 | `D_UNWRAP` blob tamper | `PASS` when a header, nonce, tag, ciphertext or length change fails closed |
| M4-P24 | `D_UNWRAP` blob from another device | `PASS` when authentication fails |
| M4-P25 | Late read-protect attempt | `PASS` when `WR_DIS.RD_DIS` is set before Secure Boot and a later `RD_DIS` write is rejected |
| M4-P26 | `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=n` | `PASS` when the built configuration has the option unset and the read-disable lock is already burned |
| M4-P27 | Flash encryption count | `PASS` when `SPI_BOOT_CRYPT_CNT=7`, `WR_DIS.SPI_BOOT_CRYPT_CNT=1`, a later write is rejected and decryption still works |
| M4-P28 | Release-mode download controls | `PASS` when manual encryption and both download caches are set, `WR_DIS.DIS_ICACHE` is still 0 before step 18, and the ROM path cannot decrypt |
| M4-P29 | USB-OTG download disable | `PASS` when `DIS_USB_OTG_DOWNLOAD_MODE=1` and USB-OTG download fails |
| M4-P30 | Blob storage alignment | `PASS` when nonzero padding, trailing data and a second record are rejected and the encrypted-partition write path is used |
| M4-P31 | Generation floor window | `PASS` when a replay within the current interval rolls back at most 1023 versions and one below `C` is rejected |
| M4-P32 | Stale generation floor | `PASS` when `V_nvs >= C + 1024` sets `anchor_stale` and blocks model loading, inference and updates |
| M4-P33 | Model-version cap | `PASS` when the publisher and device reject a `model_version` above 16384 |
| M4-P34 | `SECURE_VERSION` writability | `PASS` when `WR_DIS` bit 18 stays 0 and the field can still be advanced from `G=0` to `G=16` |
| M4-P35 | Secure Boot before provisioning | `PASS` when the provisioning image only runs after `SECURE_BOOT_EN=1`, an unsigned provisioning image is rejected, and the provisioning firmware refuses to generate keys when the bit reads 0 |
| M4-P36 | Separate firmware and release keys | `PASS` when a `P_REL`-signed image fails Secure Boot and a `P_SB_ACTIVE`-signed manifest fails release verification |
| M4-P37 | Power loss before `keys_ready` | `PASS` when the device adopts or regenerates the unexported identity and never loses a station-recorded key |
| M4-P38 | Power loss after `keys_ready` | `PASS` when the device re-exports the same `D_UNWRAP` and `D_SIGN` keys and does not regenerate them |
| M4-P39 | Power loss during OTA transition | `PASS` when the bootloader selects a valid `otadata` slot, the device retries the transition and the identity is unchanged |
| M4-P40 | Production acceptance rollback | `PASS` when a production image that fails acceptance is marked `INVALID` and the bootloader rolls back to `ota_0` while `G=0`, and an unbootable `ota_1` falls back to `ota_0` without regenerating the identity |
| M4-P41 | OTA rollback enabled | `PASS` when the shared bootloader has `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` and `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y`, `ota_1` enters `ESP_OTA_IMG_PENDING_VERIFY`, a reset before validation marks it `ABORTED` and excludes it from `otadata` selection, and the device recovers through the provisioning retry or the no-valid-`otadata` fallback |
| M4-P42 | Firmware security-version staging | `PASS` when the provisioning image carries 0, the production image carries 1, and any other pair is rejected at staging |
| M4-P43 | No factory application partition | `PASS` when the partition table has no `factory` app, erased `otadata` boots `ota_0`, and adding a factory partition fails the staging check |
| M4-P44 | Provisioning retirement | `PASS` when `G=1` makes the bootloader reject `ota_0`, and a forced `ota_0` run performs no key generation, unsealing, export or signing |
| M4-P45 | Factory UART download configuration | `PASS` when both images resolve to `CONFIG_SECURE_INSECURE_ALLOW_DL_MODE=y`, neither auto-burn choice is selected, and `espefuse.py` works before step 18 |
| M4-P46 | NVS record ahead of eFuse | `PASS` when a committed record with `security_generation > G` is rejected as a future record |
| M4-P47 | Generation advance power loss | `PASS` when power is lost after the eFuse burn and before the NVS commit, the next boot reaches the target through the no-valid-`otadata` fallback, completes the staged record, repairs its `otadata` entry, and does not accept the previous floor |
| M4-P48 | Missing or invalid provisioning state | `PASS` when a committed identity with a missing or unauthenticated state record performs no key generation, unsealing or export and fails closed |
| M4-P49 | NVS replay cannot re-enable provisioning | `PASS` when a replayed pre-production NVS snapshot on a device with `G=1` performs no provisioning key generation, unsealing, export, wrap or signing |
| M4-P50 | OTA power failure after `production_active` | `PASS` when power is lost after `production_active` is durable but before `esp_ota_mark_app_valid_cancel_rollback()`, the bootloader marks `ota_1` `ABORTED` and excludes it, `ota_0` fails anti-rollback at `G=1`, the fallback loads `ota_1`, the production firmware re-selects `ota_1` and reboots, the next boot reaches `VALID`, and `ota_0` cannot run |
| M4-P51 | Terminal generation | `PASS` when `G=16`, `C=16384`, only `model_version=16384` is accepted, and a further advance is rejected |
| M4-P52 | Anchored release generation | `PASS` when a release with `release_key_generation < G` is revoked, one with `> G` is not run until the staged advance completes, and a rotation requires a firmware release at the new `G` |
| M4-P53 | `DIS_ICACHE` alias group finalisation | `PASS` when step 12f leaves `WR_DIS` bit 2 at 0, step 18 burns it only after all 14 fields are final, and a premature burn is rejected by the station check |
| M4-P54 | Protected write-disable bits | `PASS` when `WR_DIS.SECURE_VERSION` (bit 18) and `WR_DIS.DIS_USB_OTG_DOWNLOAD_MODE` (bit 19) read 0 after final lockdown and `SECURE_VERSION` remains writable |
| M4-P55 | Unused user-data block freeze | `PASS` when step 8 burns `WR_DIS.BLOCK_USR_DATA` (bit 22), `BLOCK_USR_DATA` reads zero and a later write is rejected, `BLOCK_SYS_DATA2` reads zero with `WR_DIS.BLOCK_SYS_DATA2` (bit 29) and `RD_DIS.BLOCK_SYS_DATA2` (bit 38) both 0, and `KEY5` still reads zero with `WR_DIS.BLOCK_KEY5` (bit 28) and `RD_DIS.BLOCK_KEY5` (bit 37) both 0 |
| M4-P56 | Factory model generation | `PASS` when a generation-1 factory model in `1024..2047` retires at `G=1`, and a model below 1024 or at or above 2048 is rejected at staging before the burn |
| M4-P57 | Decommission marker | `PASS` when a decommission image writes the `KEY5` magic (advancing `G` to 16 if lower), the device rejects `K_wrap` derivation, `D_UNWRAP` unsealing, model loading and `D_SIGN` signing, and after `WR_DIS.BLOCK_KEY5` bit 28 is burned the block is write-protected and a different marker value cannot be programmed |
| M4-P58 | Decommission survives flash restore | `PASS` when an earlier encrypted flash snapshot is restored after decommission and the `KEY5` marker still prevents `K_wrap` derivation, `D_UNWRAP` unsealing, model loading and `D_SIGN` signing |
| M4-P59 | Decommission write failure is fail-closed | `PASS` when a simulated power loss during the marker ceremony leaves a non-zero or unreadable `KEY5` block or a set `WR_DIS.BLOCK_KEY5` bit 28, the device reports decommissioned and performs no key operation, and a zero marker with a failed bit 28 burn is quarantined rather than returned to service |
| M4-P60 | Terminal generation is not decommission | `PASS` when a device at `G=16` with a zero `KEY5` marker and `WR_DIS.BLOCK_KEY5` bit 28 clear still loads a model at version 16384 and signs reports, while the same device with the marker set performs no key operation |
| M4-P61 | KEY5 marker allocation | `PASS` when step 7 burns `WR_DIS.KEY_PURPOSE_5` (bit 13), `KEY_PURPOSE_5` reads `USER` (0), `BLOCK_KEY5` is blank and writable, and `WR_DIS.BLOCK_KEY5` (bit 28) and `RD_DIS.BLOCK_KEY5` (bit 37) are both 0 |

M4-P18 is deliberately not run as a confidentiality pass criterion. It is a
demonstration that the at-rest claim does not become a runtime claim.

## 11. What would change the design

- **Per-device model confidentiality.** The shared DEK would have to go. That
  means per-device ciphertext, a different distribution model and a new format
  revision.
- **Runtime code-execution resistance.** No eFuse configuration provides it.
  It needs a TEE, an external secure element or a different SoC.
- **Hardware attestation with a vendor CA.** The ESP32-S3 has no such chain.
  It needs an external secure element or a different platform.
- **A large fleet.** Per-device envelopes do not scale to millions.
  A provisioning service, group keys or broadcast encryption would be needed.
- **A strict no-rollback policy.** The eFuse security generation would have to
  advance on every release, with a finite 16-step budget and a provisioning cost
  per release.
- **A requirement that the unwrap key never enters RAM.** The S3 has no
  protected RSA decryption peripheral. It would need an external secure
  element.
- **A requirement for trusted time.** The device has no trusted clock. It would
  need an RTC with an authenticated source or an online verifier.

## 12. References

- [`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md): M0 assets,
  trust boundaries, properties and the frozen v1 decisions.
- [`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md): revision 2 package,
  envelope and AAD.
- [`docs/CONFIDENTIAL-LOADER.md`](CONFIDENTIAL-LOADER.md): M1c loader and the
  current development key handling.
- [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md): M3 selective expert streaming.
- [`docs/PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md): M3
  performance and routing evidence.
- ESP-IDF 5.4.4, `docs/en/security/secure-boot-v2.rst`: digest slots,
  read-protected versus non-read-protected keys, unused-slot revocation and
  `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS`.
- ESP-IDF 5.4.4, `components/efuse/esp32s3/esp_efuse_table.csv`: key blocks,
  `RD_DIS`, `WR_DIS`, key purposes, `SECURE_VERSION` and `BLOCK_USR_DATA`.
- ESP-IDF 5.4.4, `components/efuse/src/esp_efuse_fields.c`:
  `esp_efuse_read_secure_version()` and
  `esp_efuse_update_secure_version()`: the unary popcount read and prefix
  write.
- ESP-IDF 5.4.4, `components/app_update/esp_ota_ops.c`:
  `esp_ota_mark_app_valid_cancel_rollback()` and
  `esp_ota_set_anti_rollback()`: the immediate `SECURE_VERSION` burn at
  acceptance.
- ESP-IDF 5.4.4, `components/bootloader_support/src/bootloader_utility.c`:
  `check_anti_rollback()` and `update_anti_rollback()`: the
  `secure_version >= eFuse` rule, `ABORTED` exclusion and the no-valid-
  `otadata` all-partition fallback.
- ESP-IDF 5.4.4, `docs/en/api-reference/system/efuse.rst`: `None` versus
  Reed-Solomon coding and the one-write coding-unit restriction.
- ESP-IDF 5.4.4, `components/efuse/esp32s3/include/esp_efuse_chip.h`: purpose
  values used in the allocation table.
- ESP-IDF 5.4.4, `docs/en/security/flash-encryption.rst`: release-mode flash
  encryption and the Secure Boot ordering constraint.
- ESP-IDF 5.4.4, `components/bootloader/Kconfig.projbuild`:
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`,
  `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`,
  `CONFIG_BOOTLOADER_APP_SECURE_VERSION` and the
  `CONFIG_SECURE_UART_ROM_DL_MODE` choice.
- ESP-IDF 5.4.4, `docs/en/api-guides/partition-tables.rst`: factory and OTA
  application selection with erased `otadata`.
- ESP-IDF 5.4.4, `docs/en/api-reference/system/efuse.rst`,
  `docs/en/api-reference/peripherals/hmac.rst` and
  `docs/en/api-reference/peripherals/ds.rst`: eFuse, HMAC-upstream and
  Digital Signature behaviour.
- ESP-IDF 5.4.4, `docs/en/api-guides/external-ram.rst`: PSRAM encryption
  behaviour.
<!-- design-amendment-a1-start -->
## 13. Amendment A1: device-generated D_SIGN and the amended eFuse order

This section is design revision 2. It amends the frozen revision 1 in place
without rewriting it. Where this section and an earlier clause differ, this
section governs M4-I3. The tag `m4-design-baseline-v1` stays on revision 1 and
does not move.

Amended clauses: 3.1.2, 3.3, 4.2, 6.2.1 items 5 and 7, 6.2.2 steps 3, 6, 7, 10
and 15, 6.2.3, 6.3, 6.4, 6.5 and 8.3 to 8.4.

### 13.1 Decision

`D_SIGN` is generated on the device by the verified provisioning firmware
(Option A). The device draws a temporary 32-byte DS HMAC key, encrypts its own
`esp_ds_p_data_t` with that key, and burns the key into `KEY3` with
`esp_efuse_write_key()`. The station never sees the `D_SIGN` private key or the
DS HMAC key. There is no manufacturing escrow.

The consequence is deliberate and permanent: `D_SIGN` cannot be rotated and
cannot be recovered after the HMAC key is burned. A lost or compromised
`D_SIGN` is a device replacement, not a re-provisioning step. Section 13.7
records this as a device-identity limitation, not an implementation detail.

### 13.2 Why the frozen order cannot execute

Revision 1 burns `KEY3` at step 3, read-protects it at step 6, and write-protects
the block, the purpose and the read-disable map at steps 7 and 10. The
provisioning firmware only runs at step 15 under Secure Boot.

That order cannot produce the DS record. `esp_ds_encrypt_params()` needs the
32-byte HMAC key in RAM. After step 6 the key is read-protected, so no software
can obtain it. The station cannot create the record instead, because the
`D_SIGN` private key must not leave the device. The frozen rotation and recovery
rows in 6.4 and 6.5 have the same defect: re-encrypting new parameters under a
read-protected `KEY3` requires the key in software.

The amended order closes the contradiction by moving the `KEY3` burn into the
verified provisioning firmware and leaving the block writable and readable
until that firmware protects it.

### 13.3 Bootloader read-disable ownership

The frozen 3.1.2 rule is superseded for M4-I3. The station no longer burns
`WR_DIS.RD_DIS`, and the shared bootloader is built with
`CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=y`.

The reasons are explicit:

- With the default `n`, the bootloader can execute
  `esp_efuse_write_field_bit(ESP_EFUSE_WR_DIS_RD_DIS)` once Secure Boot and
  flash encryption are active. That would freeze the read-disable map before
  the provisioning application can set `RD_DIS.BLOCK_KEY3`. The later
  `esp_efuse_write_key()` call would fail because its batch write includes a
  read-disable bit that is no longer writable.
- The station pre-burns `SECURE_BOOT_EN` at step 13.
  `esp_secure_boot_v2_permanently_enable()` therefore early-returns on the
  first verified boot and does not reach the freeze code. The `y` setting is a
  second, explicit guarantee that does not rely on that early return.
- The production image shares the same bootloader. Its `y` value is inert
  because `WR_DIS.RD_DIS` is already 1 before the production image runs. The
  shipping control is the burned eFuse bit, not the Kconfig value.
- The temporary window is bounded: it opens only after Secure Boot is active,
  only signed firmware runs in it, and the firmware burns `WR_DIS.RD_DIS` before
  it writes `keys_ready` or exports any public key.
- If the firmware cannot burn `WR_DIS.RD_DIS`, the device stays in
  provisioning and is quarantined. It is never shipped with a writable
  read-disable map.

The preflight must therefore record `RD_DIS.BLOCK_KEY0..5 = 0`,
`WR_DIS.RD_DIS = 0`, `WR_DIS.BLOCK_KEY3 = 0`, `WR_DIS.KEY_PURPOSE_3 = 0`,
`KEY_PURPOSE_3 = USER (0)` and a blank `BLOCK_KEY3` before any burn. It must
also record the provisioning image `sdkconfig` and require
`CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=y` in the built bootloader. A station
that cannot prove the setting from the built image does not start the ceremony.

### 13.4 Amended factory eFuse order

The frozen step numbers are kept. Only the listed steps change.

| Step | Actor | Amended action | `KEY3` state | Read-disable map |
|---:|---|---|---|---|
| Preflight | Station | Record the fields in 13.3; require `SECURE_VERSION` raw `0x0000` | Blank, readable, writable | Writable |
| 1 | Station | Burn `KEY1` flash-encryption key; purpose 4 | Unchanged | Unchanged |
| 2 | Station | Burn `KEY2` `D_ROOT`; purpose 8 (`HMAC_UP`); verify `K_wrap` KAT | Unchanged | Unchanged |
| 3 | Station | **Do not burn `KEY3`.** | Blank, readable, writable | Writable |
| 4 | Station | Burn `KEY0` and `KEY4` Secure Boot digests; purposes 9 and 10 | Unchanged | Unchanged |
| 5 | Station | Revoke digest slot 2; verify the bit | Unchanged | Unchanged |
| 6 | Station | Read-protect `KEY1` and `KEY2` only: `RD_DIS` bits 33 and 34 | `RD_DIS` bit 35 stays 0 | `WR_DIS.RD_DIS` bit 0 stays 0 |
| 7 | Station | Write-protect `KEY0`, `KEY1`, `KEY2`, `KEY4` (bits 23, 24, 25, 27) and purposes 0, 1, 2, 4, 5 (bits 8, 9, 10, 12, 13) | `WR_DIS` bit 26 and `WR_DIS.KEY_PURPOSE_3` bit 11 stay 0 | `WR_DIS.RD_DIS` stays 0 |
| 8 | Station | Freeze `BLOCK_USR_DATA`; leave `BLOCK_SYS_DATA2` untouched | Unchanged | Unchanged |
| 9 | Station | Disable debug and direct boot | Unchanged | Unchanged |
| 10 | Station | **Do not burn `WR_DIS.RD_DIS` (bit 0).** | Unchanged | Writable |
| 11 | Station | Enable flash encryption and protect the count | Unchanged | Writable |
| 12 | Station | Stage both signed, encrypted images | Unchanged | Writable |
| 13 | Station | Burn `SECURE_BOOT_EN` (bit 116) | Unchanged | Writable |
| 14 | Station | Boot the verified provisioning image; no key operation outside it | Unchanged | Writable |
| 15 | Device | Generate and seal `D_UNWRAP`; run the section 13.5 `D_SIGN` sequence | Burned and protected at 13.5 | Frozen after `KEY3` protection |
| 16 | Station | Verify exports and DS self-test; sign the record; commit | Protected | Frozen |
| 17 | Device | Retire provisioning with `G = 1` through the OTA transition | Protected | Frozen |
| 18 | Station | Final lockdown; never burn `WR_DIS.RD_DIS` again | Protected | Frozen |

No station step may set `RD_DIS.BLOCK_KEY3`, `WR_DIS.BLOCK_KEY3` or
`WR_DIS.KEY_PURPOSE_3`. If any of them is already set at preflight, the board
is not eligible for this profile.

### 13.5 Device D_SIGN generation sequence

The provisioning firmware runs under Secure Boot with flash encryption active
and `G_hw = 0`. It performs these steps in order. Step 15 of 6.2.2 is replaced
by this sequence.

1. Refuse to run if `G_hw >= 1`, if `SECURE_BOOT_EN` is 0, if
   `SPI_BOOT_CRYPT_CNT` is even, if the encrypted-partition path is unavailable,
   or if the authenticated state is `production_active`.
2. Verify `esp_efuse_key_block_unused(EFUSE_BLK_KEY3)` is true. That requires a
   blank block, `KEY_PURPOSE_3 = USER (0)`, and all of `RD_DIS.BLOCK_KEY3`,
   `WR_DIS.BLOCK_KEY3` and `WR_DIS.KEY_PURPOSE_3` at 0. Verify
   `WR_DIS.RD_DIS = 0`. Stop if any check fails.
3. Generate and seal `D_UNWRAP` exactly as section 3.4 requires: generate the
   keypair, derive `K_wrap`, seal the blob, write `m4keys`, read it back and
   unseal once, then zeroise. This step is independent of `D_SIGN`.
4. Generate an RSA-3072 `D_SIGN` keypair from the hardware TRNG or mbedTLS
   entropy. Only the public key may leave the device.
5. Derive the `esp_ds_p_data_t` Montgomery parameters from the private key.
   ESP-IDF 5.4.4 has no public RSA-to-DS helper. The conversion is an
   implementation item and must pass a known-answer test before it is used.
6. Generate a fresh 32-byte DS HMAC key and a fresh 16-byte IV from the
   hardware TRNG. Do not reuse an IV for a given HMAC key.
7. Call `esp_ds_encrypt_params()` while the HMAC key and the plaintext DS
   parameters are in RAM. The result is the 1604-byte `esp_ds_data_t`.
8. Erase `m4ds`, write the 1604-byte record plus zero padding with the 3.4.1
   alignment rule, read it back, and verify the zero padding and the erased
   `0xFF` tail. This durable write precedes the `KEY3` burn on purpose: a reset
   before the burn leaves `KEY3` blank and the record can be replaced.
9. Write the authenticated `dsign_pending` state record: the `D_SIGN` public
   key hash, the `m4ds` record hash over the stored bytes including the zero
   padding, a 32-byte `attempt_id`, the HMAC and the usual counter and
   `prev_hash`. Read it back and verify. This record tells the next boot that it
   is inside the `KEY3` hazard window.
10. Call
    `esp_efuse_write_key(EFUSE_BLK_KEY3, ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE, key, 32)`.
    In ESP-IDF 5.4.4 this writes the key, sets `WR_DIS.BLOCK_KEY3` (bit 26), sets
    `RD_DIS.BLOCK_KEY3` (bit 35) because the purpose is 7, sets
    `KEY_PURPOSE_3 = 7` and sets `WR_DIS.KEY_PURPOSE_3` (bit 11), then commits
    the batch. It does not touch `WR_DIS.RD_DIS` (bit 0). If the call returns an
    error, stop and follow 13.6.
11. Verify `KEY_PURPOSE_3 = 7`, `RD_DIS.BLOCK_KEY3 = 1`,
    `WR_DIS.BLOCK_KEY3 = 1` and `WR_DIS.KEY_PURPOSE_3 = 1`. Do not read the key
    back; a read-disabled block cannot be read, and
    `esp_efuse_key_block_unused()` is false after the call. Verify the key by
    use in step 13.
12. Burn `WR_DIS.RD_DIS` (bit 0) and verify it reads 1. The read-disable map is
    now frozen with `RD_DIS.BLOCK_KEY0`, `BLOCK_KEY4` and `BLOCK_KEY5` at 0.
13. Sign a fixed self-test digest through the DS peripheral. The digest is
    `SHA-256(ASCII("m4/ds-selftest/v1") || device_mac[6] || attempt_id[32])`.
    Encode it with EMSA-PKCS1-v1_5 SHA-256 into the 384-byte little-endian
    block that `esp_ds_sign()` expects, using the same wrapper as the runtime
    report path. Verify the signature with the `D_SIGN` public key and
    RSASSA-PKCS1-v1_5 SHA-256 in software. A DS failure is `FAIL`. There is no
    software signing fallback.
14. Zeroise the HMAC key, the RSA private key, the `esp_ds_p_data_t`, the IV,
    the plaintext buffers and every intermediate on every exit path.
15. Write the `keys_ready` state record only after steps 11, 12 and 13 pass.
    Clear `dsign_pending` in the same authenticated update. Export the public
    key, `D_ID` and the record hashes only after `keys_ready` is durable.

Do not call `esp_efuse_set_read_protect()`, `esp_efuse_set_write_protect()` or a
raw block-write API for `KEY3`. The supported `esp_efuse_write_key()` call is
the only permitted path. `esp_efuse_write_key()` refuses a block that is not
`esp_efuse_key_block_unused()`, so a second attempt on a non-empty block is
rejected.

### 13.6 Power-loss and partial KEY3 burn behaviour

The following matrix is mandatory. A reset is any loss of power or software
control. The next boot reads the authenticated state and the raw `KEY3` fields
before it does anything else.

| Point of reset | `KEY3` | Required behaviour |
|---|---|---|
| Before 13.5 step 8 completes | Blank | No identity exists. Erase and rewrite `m4ds`, then restart from step 4. |
| During step 8 | Blank | The `m4ds` record may be partial. Erase and rewrite it, then restart from step 4. |
| After step 8, before step 9 is durable | Blank | `m4ds` is under a key that is no longer in RAM. Discard it, rewrite it, restart from step 4. No identity was exported. |
| During or after step 9, before step 10 | Blank | `dsign_pending` may be durable. Verify the block is still unused, discard `m4ds`, generate a new keypair and HMAC key, rewrite `m4ds` and `dsign_pending`, then attempt step 10. |
| During step 10, block still unused | Blank | Treat as "before step 10" and retry the sequence. |
| During step 10, purpose 7 and all three protection bits 1 | Burned, protected | The batch committed. Attempt step 13. If the signature verifies, burn `WR_DIS.RD_DIS` if it is still 0, write `keys_ready`, and continue. If it fails, quarantine. |
| During step 10, purpose 7 but one or more protection bits 0 | Burned, partly protected | Complete only the missing one-way protection bits, then attempt step 13. If it verifies, burn `WR_DIS.RD_DIS` if needed, write `keys_ready`. If it fails, quarantine. |
| During step 10, block non-empty and purpose is not 7 | Partial key | Quarantine. Do not set a purpose on a non-empty block and do not use a lower-level write API. The HMAC key is unrecoverable. |
| After step 11, before step 12 | Burned, protected | Attempt step 13. If it verifies, burn `WR_DIS.RD_DIS`, write `keys_ready`. If it fails, quarantine. |
| After step 12, before step 15 | Burned, protected, map frozen | Attempt step 13. If it verifies, write `keys_ready`. If it fails, quarantine. `D_SIGN` is not recoverable because the map and the key are already closed. |
| After `keys_ready` | Burned, protected | Never regenerate. Re-export the same identity if the records verify; otherwise `FAIL`. |

A `dsign_fault` state is written for every terminal case. If `KEY3` is still
`esp_efuse_key_block_unused()`, the station may clear the fault with a signed
command and authorise one full restart; no identity has left the device. If
`KEY3` is non-empty, the fault is terminal and the unit is scrapped. The station
records the raw purpose, the three disable bits and whether the block is blank
before it scraps the unit.

A device must never be shipped with a non-empty `KEY3` that is not purpose 7 and
not fully read-disabled, write-disabled and purpose-frozen.

### 13.7 Permanent D_SIGN limitation

`D_SIGN` is fixed for the device lifetime. This is a property of the identity
model, not an implementation gap:

- There is no in-field `D_SIGN` rotation. The HMAC key cannot be recovered, so
  new DS parameters cannot be encrypted for the same `KEY3`.
- Lost or corrupt `m4ds` is not recoverable under the same `KEY3`. The device is
  replaced, exactly as for lost `D_ROOT`.
- A compromised `D_SIGN` is handled by replacement and by revoking the old
  `D_ID` in the publisher ledger.
- `D_ID` is therefore a permanent device identifier. The ledger keeps the old
  `D_ID` as retired and records the replacement.
- `D_UNWRAP` rotation remains possible because it uses `K_wrap` and
  `device_key_generation`, not `KEY3`. A `D_UNWRAP` rotation does not change
  `D_ID`.
- `D_ROOT` loss remains a replacement. No spare root block exists.

If in-field `D_SIGN` rotation is ever a hard requirement, the project must
choose the station-generated Option B, state the per-device HMAC escrow in the
threat model, and keep the revision 1 burn order. There is no third sequence
that both keeps the HMAC key unrecoverable and re-encrypts parameters later.

### 13.8 Threat-model delta for revision 2

- New asset: the temporary DS HMAC key and the plaintext DS parameters in the
  provisioning firmware's RAM. They exist only between 13.5 steps 6 and 14 and
  are zeroised on every exit path.
- Removed asset: a station or HSM escrow of the per-device DS HMAC key. Option B
  would have created a fleet-wide decryption capability. Revision 2 does not.
- New property P16: the `D_SIGN` private key and its DS HMAC key are generated
  and sealed by firmware that Secure Boot verified. The station never holds
  either.
- New risk: the window between Secure Boot and the `KEY3` protection burn.
  Mitigation: only signed firmware runs, the window is bounded by 13.5, and
  `keys_ready` and the identity export follow the protection burn.
- New risk: a reset or partial burn inside 13.5 step 10 leaves a non-empty
  `KEY3` without a usable key. Mitigation: the 13.6 matrix, authenticated
  `dsign_pending` and `dsign_fault` records, and mandatory quarantine plus
  scrapping.
- New non-property N14: no `D_SIGN` rotation and no recovery from lost
  `D_SIGN` parameters. Replacement is the only remedy.

### 13.9 Qualification mapping

- Gate 1, `HQ-1.5`, records the blank and writable `KEY3` fields in 13.3.
- Gate 2 stays software-only. A software HMAC KAT, AES-GCM, RSA and identity
  test does not qualify the HMAC or DS peripheral and cannot satisfy `HQ-3.9`
  or `HQ-3.10`.
- Gate 3, `HQ-3.9`, proves the HMAC peripheral with the burned test `KEY2`.
- Gate 3, `HQ-3.10`, proves the 13.5 sequence, the `KEY3` burn, the protection
  closure and the DS signing path.
- Gate 3, `HQ-3.11`, executes the 13.6 power-loss and partial-burn matrix on
  the sacrificial board.
- Gate 3, `HQ-3.8`, proves the final readback, including `KEY_PURPOSE_3 = 7`,
  `RD_DIS.BLOCK_KEY3 = 1`, `WR_DIS.BLOCK_KEY3 = 1`,
  `WR_DIS.KEY_PURPOSE_3 = 1` and `WR_DIS.RD_DIS = 1` only after `KEY3` is
  protected.
- Gate 4, `HQ-4.5`, proves the retired provisioning image performs no key
  operation, including `D_SIGN`.
- Gate 4, `HQ-4.6`, proves the exact-generation replica remains eligible
  without advancing the counter past the target.

Executing Gate 2 and Gate 3 on a disposable qualification device is required
before any production provisioning. A missing board, key, tool or readback
instrument is `BLOCKED`. A wrong disable bit, a DS verification failure, a
writable `KEY3` after step 12, or a shipped partial-burn unit is `FAIL`.

### 13.10 What revision 2 does not change

- It does not change the revision 2 model-package format and does not introduce
  a new package revision.
- It does not add an eFuse field, a key block, a partition or a key purpose.
- It does not change `D_ROOT`, `K_wrap`, `K_floor`, `K_state`, `D_UNWRAP`,
  `D_ID` derivation or the report signature algorithm.
- It does not move the tag `m4-design-baseline-v1`.
- It does not authorize a burn. Every physical step stays `BLOCKED` until
  Gate 2 and Gate 3 pass on a disposable qualification device.
<!-- design-amendment-a1-end -->

<!-- design-amendment-a2-start -->
## 14. Amendment A2: Secure Boot application signature policy

Date: 2026-12-10. This amendment clarifies item 12a of section 6.2.2. It does
not change the revision 1 text or Amendment A1.

- The second-stage bootloader is signed with `P_SB_ACTIVE` and also carries the
  `P_SB_STANDBY` signature.
- The initial application of each image is signed with `P_SB_ACTIVE` only.
- Before any future revocation of slot 0, install and boot an application
  signed with `P_SB_STANDBY`, then revoke slot 0.
- The original sentence in item 12a remains the historical design record.

This follows the ESP-IDF Programming Guide v5.4.4 Secure Boot v2 guidance that
the bootloader carry every key needed for the life of the device while
applications are signed with one key at a time.
<!-- design-amendment-a2-end -->

<!-- design-amendment-a3-start -->
## 15. Amendment A3: status and ALLOW_EFUSE_RD_DIS scope

Date: 2026-12-11. This amendment corrects two statements without changing the
design. It does not change revision 1, Amendment A1, or Amendment A2.

### 15.1 Status

The status block above says "No eFuse has been burned." That was true when
written and is now false for the pilot. Decision 2 burned `KEY2` on Board A on
2026-12-10 at 11:57:15Z, before Decision 3A. It is a qualification-only test
`D_ROOT`, not production material. The evidence is
`logs/m4/gate3-readiness/dsign-qualification/key2-burn-7ce8b1b047a4.json`.
Nothing else is burned. This does not authorise Decision 3B.

### 15.2 ALLOW_EFUSE_RD_DIS

Section 3.1.2 says `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS=y` is rejected
for M4. That rejection applies to the production build. Section 13.3 defines
the separate, bounded qualification exception that lets the verified
provisioning firmware burn `KEY3` after Secure Boot is active. The exception is
not a production setting and must be closed by `WR_DIS.RD_DIS` in the same
campaign.
<!-- design-amendment-a3-end -->

<!-- design-amendment-a4-start -->
## 16. Amendment A4: entropy window and bootloader read-protection evidence

Date: 2026-12-11. This amendment is additive. It does not change revision 1,
Amendment A1, Amendment A2, or Amendment A3.

### 16.1 Entropy for D_SIGN key material

ESP-IDF 5.4.4 only guarantees true random output from the ESP32-S3 HWRNG while
the RF subsystem or the internal entropy source is active. The second-stage
bootloader enables an ADC-based source and disables it before handing control
to the application. Calling `esp_random()` or `esp_fill_random()` in the
application without another source is therefore not sufficient evidence of
continuous true entropy for the `D_SIGN` keypair.

The device adapter in `components/m4_dsign_qual/m4_dsign_device.c` and the
qualification application in `test_apps/m4_dsign_qualification` must:

1. Call `bootloader_random_enable()` before the first key material is generated.
2. Generate the RSA-3072 keypair, the 32-byte temporary DS HMAC key, the 16-byte
   IV and the attempt identifier inside that window.
3. Call `bootloader_random_disable()` after the last random draw and before any
   ADC or RF user runs.
4. Keep the window out of every path that does not generate key material.

The adapter brackets `m4_dsign_run()`. The qualification application brackets
stage 5. Neither path keeps the source enabled across a console command
boundary. A build that calls `esp_fill_random()` for the keypair or the HMAC key
outside the window is not compliant with this section.

#### 16.1.1 Ownership check

`bootloader_random_enable()` is not reference counted. On the ESP32-S3 it starts
the SAR ADC and the 8 MHz entropy source; `bootloader_random_disable()` powers
the ADC down unconditionally. Nesting two windows is therefore unsafe: an inner
disable would remove the source from the outer operation.

The call graph was checked on 2026-12-11:

- `m4q_engine_identity()` enables the source, calls `identity_run()`, then
  disables it. `identity_run()` calls `m4q_flash_seal_unwrap()` (the `D_UNWRAP`
  RSA keypair and GCM nonce), `m4q_key_generate()` (the `D_SIGN` RSA keypair)
  and `m4q_random()` (the temporary HMAC key, IV and attempt id).
- `m4_dsign_device_run()` enables the source, calls `m4_dsign_run()`, then
  disables it. The core reaches the RSA keygen and the random draws only through
  the private operations table.
- The qualification application does not call `m4_dsign_device_run()` or
  `m4_dsign_run()`. The two paths are disjoint, so there is no nested window.
- The only caller of `m4_dsign_device_run()` in this repository is the
  compile-only `test_apps/m4_dsign_device` checker.
- Each path has exactly one enable and one disable. The disable is after the
  call and before the return, so every normal error return still closes the
  window.
- The RSA callbacks call `esp_fill_random()` directly. No `mbedtls_ctr_drbg`,
  `mbedtls_entropy` or `mbedtls_hardware_poll` context is created or reseeded in
  either path, so there is no DRBG seed outside the window.
- The qualification application and the adapter sources contain no Wi-Fi,
  Bluetooth, ADC or I2S call. The adapter header states the caller contract: do
  not wrap the entry point and do not have RF, ADC or I2S active.

The structural check enforces these properties: one enable and one disable per
file, no adapter or core call from stage 5, no other entropy owner, no RF, ADC
or I2S caller, no DRBG context, and the enable/work/disable order.

The ESP-IDF 5.4.4 `bootloader_random.h` warning is explicit: the enable call is
"not safe to use if any other subsystem is accessing the RF subsystem or the
ADC at the same time", and the disable call must happen "before RF subsystem
features, ADC, or I2S ... are initialized." The current paths satisfy that. Any
future caller that initializes Wi-Fi, Bluetooth, ADC or I2S before the adapter
must not use this entry point without a new review.

### 16.2 Bootloader read-protection evidence

Section 13.3 depends on the bootloader, not the application, retaining the
ability to write `WR_DIS.RD_DIS` after Secure Boot is enabled. The generated
bootloader configuration is the artifact that decides this. Checking only the
application `sdkconfig` is not sufficient.

`test_apps/m4_dsign_qualification/scripts/build_record.sh` secure mode now
requires the generated `build-secure/bootloader/config/sdkconfig.h` to define
all of the following as 1:

- `CONFIG_SECURE_BOOT`
- `CONFIG_SECURE_BOOT_V2_ENABLED`
- `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS`
- `CONFIG_SECURE_FLASH_ENC_ENABLED`

The file is hashed into the build record and into the JSON provenance under
`configuration.bootloader_effective_sdkconfig`, together with the four resolved
values. A missing file or a disabled option fails the record before it is
written. The test suite tampers with the generated header and proves the
refusal. This does not replace the 3B and 3D state checks; it closes the gap
between a correct overlay and the image the ROM actually loads.

### 16.3 D_SIGN acceptance test

The self-test signature remains a hardware-generated RSASSA-PKCS1-v1_5
signature over SHA-256 with the 19-byte `DigestInfo` prefix. Stage 10 now
performs a negative control in addition to the positive verification: a
one-bit change to the digest must be rejected by the same verifier. The host
probe keeps the independent known-answer hash of the little-endian EMSA block.
A 384-byte signature alone is not accepted as evidence.

### 16.4 Decision split for the read-disable freeze

The 13.4 table row 15 says the read-disable map is "Frozen after `KEY3`
protection." Read together with row 16 and section 13.5 step 10, the intended
split is:

- Decision 3C runs section 13.5 steps 1 to 11. It generates the identity,
  writes the parameter record, burns `KEY3`, sets `RD_DIS.BLOCK_KEY3`, and
  leaves `WR_DIS.RD_DIS` at 0.
- Decision 3D runs section 13.5 step 12. It burns `WR_DIS.RD_DIS` and verifies
  the map is frozen. Nothing else is burned.
- Decision 3E runs section 13.5 steps 13 to 15 and accepts the hardware
  signature.

`docs/M4-I3-DSIGN-SEQUENCE.md` compresses the same sequence into 13 steps: its
step 8 is the `KEY3` burn, step 9 is the protection check, step 10 is the
`WR_DIS.RD_DIS` freeze and step 11 is the self-test. The decision split is the
same: 3C ends after step 9, 3D is step 10, and 3E is step 11 onward.

In the qualification application, 3C authorises stage 8 (`key3 burn`) and 3D
authorises stage 9 (`protect burn`). Stage 9 verifies that `KEY3` is purpose 7
and fully protected, completes only a missing one-way protection bit under the
13.6 partial-burn rule, then burns `WR_DIS.RD_DIS`. It never creates or
replaces `KEY3`. A stage 9 that finds a non-purpose-7 block refuses.

Row 15's "Frozen" means the read-disable entries for `KEY1`, `KEY2` and `KEY3`
are complete. It does not mean `WR_DIS.RD_DIS` is already burned. Closing the
window inside 3C would make 3D empty and would hide the final freeze inside the
`KEY3` burn. The 3D step exists so the last writable window is a separately
authorised, separately verified operation.
<!-- design-amendment-a4-end -->
