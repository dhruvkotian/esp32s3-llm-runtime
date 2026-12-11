# M4-I3 replica image and SECURE_VERSION safety

Status: **DECISION RECORD**. This note resolves the open question about the
inactive-slot image used by the approved Option A transition. It refines the
wording of [`M4-I3-OTA-COMPATIBILITY.md`](M4-I3-OTA-COMPATIBILITY.md) but does
not edit the frozen design in [`M4-PROVISIONING.md`](M4-PROVISIONING.md) and
does not move the tag `m4-design-baseline-v1`
(`d98aaa5c935afee98a5bbd712673bf458e6d2c05`).

## 1. The question

The Option A transition keeps a second bootable image in the inactive OTA slot
before a generation advance. The host fixture once used a
`SECURE_VERSION = 16` image to show that the slot stays bootable under every
generation from 1 to 16. That fixture proved bootability, not safety.

The question is whether that image is:

- a minimal recovery image that cannot load models, unwrap keys, sign reports
  or perform provisioning operations, or
- a replica of the production application.

The distinction is load-bearing. An image with
`SECURE_VERSION = 16` remains eligible under every lower generation, so it must
not become a permanent route to older application functionality or advance the
hardware counter unexpectedly.

## 2. What the bootloader does with the image

The finding was checked against the local ESP-IDF 5.4.4 tree.

`bootloader_utility_get_selected_boot_partition()` selects a surviving
`otadata` entry. When the selected entry is `ESP_OTA_IMG_VALID`, and
`CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK` is enabled, it calls
`update_anti_rollback(&bs->ota[boot_index])`. That function reads
`app_desc.secure_version` and calls
`esp_efuse_update_secure_version(app_desc.secure_version)` before loading the
image.

The burn is monotonic. It raises the counter to the application's
`secure_version`, and the bootloader's `check_anti_rollback()` accepts any
image with `app_desc.secure_version >= esp_efuse_read_secure_version()`.

Two consequences follow:

1. A `VALID` inactive image with `SECURE_VERSION > G_target` is not a benign
   rollback partner. The first time the bootloader selects it, the hardware
   counter advances to that value. An `SV16` partner is therefore a latent
   one-way jump to the terminal generation, which is irreversible and
   disqualifying.
2. A `VALID` inactive image with `SECURE_VERSION = G_target` is safe. Selecting
   it burns the same value that the advance was about to commit anyway, so the
   counter does not move past the target.

The `m4_ota_boot()` host model reproduces both cases. The fixture asserts that a
selected `VALID` `SV16` slot jumps `G` from 0 to 16, and that an
exact-generation pair keeps `G` at the target.

In this note, `G` is the raw eFuse `SECURE_VERSION` counter. `G_target` is the
release target defined in
[`M4-I3-DEVICE-PACKAGES.md`](M4-I3-DEVICE-PACKAGES.md) section 7.4.

## 3. Decision

The Option A partner is **the production application itself**, stamped with
`SECURE_VERSION = G_target` exactly. It is not a separate persistent minimal
recovery image.

Reasons:

- A persistent minimal recovery image that remains bootable across generations
  would need a high `SECURE_VERSION`, which creates the counter-jump hazard
  above. A recovery image with `SECURE_VERSION = G_target` is not bootable below
  that generation, so it does not provide cross-generation recovery either.
- A second application image would add a second signing chain, a second policy
  surface and a second provisioning path. The production application already
  enforces the generation-gated policy from eFuse, refuses every key operation
  at `G >= 1`, and cannot provision after retirement.
- Same-generation symmetry is the property Option A needs. Two copies of the
  same production build satisfy it without a new image class.

The provisioning image remains the `SECURE_VERSION = 0` factory image. It is
retired by the `G = 1` advance and rejected by anti-rollback. The replica write
replaces it before the burn, so the rollback set is never empty.

The terminal `SECURE_VERSION = 16` image is reserved for the deliberate
decommission ceremony in section 5.4 and WP6. It is never an Option A replica,
and the planner returns `BLOCKED` on current hardware before any step.

## 4. Encoding and enforcement

- `m4_ota_symmetry_ok()` requires the inactive slot to be bootable and to carry
  `secure_version == target_g`. A higher or lower value fails the predicate.
- The bootloader's own anti-rollback predicate stays
  `secure_version >= generation`. This note does not change the bootloader; it
  narrows what the Option A planner will accept as a partner.
- `m4_ota_replicate()` copies the running production image metadata into the
  inactive slot. The image builder must stamp both copies with the same
  `SECURE_VERSION = G_target`.
- The transition refuses the replica write until the production self-test
  passes, and refuses the advance until the exact-generation predicate holds.

## 5. Hardware-qualification gate

This decision is a named gate in
[`M4-I3-HARDWARE-QUALIFICATION.md`](M4-I3-HARDWARE-QUALIFICATION.md), gate
`HQ-3.4` and lifecycle check `HQ-4.6`. The gate must prove on a disposable
board:

1. The inactive image's `app_desc.secure_version` reads exactly `G_target`, not
   a higher value.
2. The inactive image hash equals the active production build hash, so it is a
   replica and not a second application.
3. Booting the inactive slot at `G_target` does not raise `G` above
   `G_target`. The raw `SECURE_VERSION` field is read back and compared.
4. The replica refuses keys, model load, report signing and provisioning
   operations once `G >= 1`.
5. An intentionally higher-SV image is refused by the planner before any burn,
   and by the bench procedure before it is written.

A failure of any item is `FAIL`, not `SKIPPED`. A missing board, image or
readback instrument is `BLOCKED`.

## 6. What this note does not change

It does not add an eFuse field, a partition, a key or a package revision. It
does not change the revision 2 model package. It does not authorize a burn. It
only fixes the `SECURE_VERSION` value and the image identity of the Option A
rollback partner.
