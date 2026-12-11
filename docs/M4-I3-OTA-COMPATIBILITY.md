# M4-I3: provisioning-to-production OTA compatibility

Status: **APPROVED (Option A)** on 2026-12-08. This note records a
compatibility finding and the approved resolution for the M4-I3 provisioning
milestone. It does **not** edit the frozen design in
[`M4-PROVISIONING.md`](M4-PROVISIONING.md) and does not move the annotated tag
`m4-design-baseline-v1` (`d98aaa5c935afee98a5bbd712673bf458e6d2c05`). It
becomes an amendment only after it is folded into a new design revision.

The factory OTA transition and every eFuse advancement on hardware stay
`BLOCKED` until the separate hardware-qualification gate. The host-side model
of the approved transition may proceed.

## 1. What ESP-IDF 5.4.4 actually does

The finding was checked against the local ESP-IDF 5.4.4 tree, not only against
the guide prose.

| Behaviour | Source |
|---|---|
| An application is bootable only when `app_desc.secure_version >= esp_efuse_read_secure_version()`. | `components/bootloader_support/src/bootloader_utility.c`, `check_anti_rollback()` |
| Candidate `otadata` entries whose application fails the anti-rollback check are removed before selection. | `bootloader_utility.c`, `get_active_otadata_with_check_anti_rollback()` |
| If no `otadata` entry survives, the all-partition fallback still checks every slot with `check_anti_rollback()`; if none passes, the bootloader resets. | `bootloader_utility.c`, `bootloader_utility_load_boot_image()` |
| Selecting a `VALID` application, and the initial-`otadata` fallback, call `update_anti_rollback()`, which calls `esp_efuse_update_secure_version(app_desc.secure_version)`. | `bootloader_utility.c`, `update_anti_rollback()`, `set_actual_ota_seq()` |
| `esp_ota_mark_app_valid_cancel_rollback()` sets the entry `VALID` and calls `esp_ota_set_anti_rollback()`, which burns the running application's `secure_version`. | `components/app_update/esp_ota_ops.c` |
| `esp_ota_set_boot_partition()` erases a target whose `secure_version` is below the eFuse value and returns `ESP_ERR_OTA_SMALL_SEC_VER`. | `esp_ota_ops.c`, `esp_ota_set_boot_partition()` |
| `esp_ota_check_rollback_is_possible()` requires another slot whose application passes the anti-rollback check. | `esp_ota_ops.c` |
| The guide states the rule directly: "rollback is possible only on the security version which is equal or higher than the version in the chip." | `docs/en/api-reference/system/ota.rst`, "Anti-rollback" |

Consequence: once the chip reaches generation `G`, every bootable image and
every rollback target must carry `secure_version >= G`. An image with a lower
`secure_version` is skipped or erased. Rollback is therefore a same-generation
operation, not a cross-generation operation.

## 2. What the frozen design relies on

The frozen design is internally consistent about retirement:

- The provisioning image carries `SECURE_VERSION=0`; the production image
  carries `SECURE_VERSION=1`.
- While `G=0`, both images pass anti-rollback, so a production image that fails
  before the retirement burn can still roll back to provisioning.
- The production image burns `G=1` at acceptance. After that, provisioning is
  retired by design and `ota_0` (SV 0) is no longer a rollback candidate.

The gap is what remains after retirement. `ota_0` still holds the provisioning
image, which is now unbootable. The only bootable image is `ota_1`. The design
handles an invalid `otadata` by the all-partition fallback, but that fallback
still needs `ota_1` to be intact. If `ota_1` is corrupt or cannot be verified,
the bootloader resets: there is no second bootable image. Section 6.2.3 rule 8
states this outcome explicitly ("If `ota_1` cannot be loaded, the device is
`FAIL`").

So the conflict is not that the design misuses an API. It is that the design
accepts a **single-image retirement state** whose only recovery path is the one
image it just retired everything else in favour of. That is the condition to
resolve before the factory OTA transition is implemented.

There is also a wording hazard: `esp_ota_mark_app_valid_cancel_rollback()`
itself burns the running application's `secure_version`. "Burn `G=1` only after
acceptance" must therefore mean "the first boot that confirms a `VALID` SV 1
application burns `G=1`", not "no eFuse write happens until an M4-specific
step." The two paths must be treated as one commit point.

## 3. Options

### Option A: same-generation slot symmetry before each advance (recommended)

Keep the frozen versions and the hardware floor: provisioning is SV 0,
production is SV 1, retirement burns `G=1`, `C(G)=G*1024`. Change the
transition so that the post-burn rollback set is never empty.

1. Factory stages `ota_0` = provisioning (SV 0) and `ota_1` = production
   (SV 1), both signed and encrypted.
2. Provisioning selects `ota_1`. Production boots `PENDING_VERIFY` at `G=0`.
3. Production self-tests. A failure or reset before the retirement burn rolls
   back to provisioning, because both images pass at `G=0`.
4. After self-test passes, production writes a **same-generation (SV 1)
   production image** into `ota_0` and makes it a valid rollback candidate.
   This is the symmetry step.
5. Only then does production complete the M4 generation transaction: stage and
   verify the pending NVS record, burn `G=1`, read it back, commit the record,
   then confirm the OTA image.
6. Both slots now hold SV 1 at `G=1`. Every later OTA rollback is between
   same-generation images, which ESP-IDF supports. The provisioning image is
   gone and is no longer needed.

Generalise the rule: **before any advance to `G_target`, the inactive OTA slot
must hold a valid image with `secure_version >= G_target`.** That keeps the
post-burn rollback set non-empty for every generation, not only the first.

Costs:

- An image replication step and careful `otadata` handling are required.
- The factory preflight must confirm the inactive slot holds a qualifying
  image before the burn.
- No new eFuse allocation. `C(G)=G*1024`, the 16-advance budget, the `KEY5`
  decommission marker and every freeze constraint stay unchanged.
- The provisioning image is overwritten only after production has passed
  self-test, so the rollback-to-provisioning window is preserved exactly where
  it is still useful.

### Option B: same staging version plus a separate retirement marker

Build both staging images with `SECURE_VERSION=0`. After production passes
self-test, burn a separate irreversible production-retirement marker. The
provisioning image reads the marker and refuses every key operation once it is
set.

Effects:

- Rollback between provisioning and production remains possible until the
  marker is burned, because both images are SV 0 at `G=0`.
- No automatic anti-rollback burn occurs at the transition; `G` stays 0.
- The production model floor at `G=0` is no longer hardware-enforced.
  `C(0)=0`, so the 1024 production floor must come from the signed production
  firmware plus the NVS record. The non-rollbackable hardware lower bound does
  not exist until the first real security advance.
- The bootloader does not enforce retirement. Every provisioning image from
  the first release must contain the marker check, or an older signed
  provisioning image can be selected again.
- A new eFuse allocation is required. `KEY5` is reserved for decommission,
  `BLOCK_USR_DATA` is frozen at step 8, and `BLOCK_SYS_DATA2` must remain zero.
  There is no clean documented allocation left; the remaining candidates are
  undocumented `BLK0` bits or a change to the frozen burn order. Both need a
  separate allocation review.
- The 16-advance budget is preserved, but `G=1` is no longer consumed by
  retirement, so the production namespace can start at 0 unless policy raises
  it.

### Option C: keep the frozen design and accept single-image operation

No new work. After `G=1` the device relies on `ota_1` and the all-partition
fallback. If `ota_1` is corrupt, the bootloader resets. Not recommended for a
first production profile.

## 4. Recommendation

**Option A.** It preserves the frozen eFuse budget and the hardware floor, and
it makes every post-retirement rollback a same-generation operation, which is
exactly the ESP-IDF constraint. The only new mechanism is a same-generation
image in the inactive slot before the burn.

Option B is preferable only if the factory cannot reliably replicate the
production image and the product accepts a software-enforced first-generation
floor plus a new, reviewed eFuse allocation.

## 4.1 Decision

On 2026-12-08 the maintainer approved **Option A: same-generation slot
symmetry before every advance**. M4-I3 WP5 may be designed and tested on the
host against this rule. The device-side factory OTA transition and every eFuse
burn remain `BLOCKED` until the separate hardware-qualification review.

## 5. Amendments required if Option A is approved

The next design revision, not the frozen tag, applies these changes:

1. Section 3.1.3: state that rollback is same-generation and that the inactive
   slot must hold a qualifying image before each advance.
2. Section 5.1.1: add the symmetry requirement to the staged-advance procedure
   before step 4 (the burn), for every `G_target`, not only `G=1`.
3. Section 6.2.1: add a preflight check that the inactive slot will hold an
   image with `secure_version >= G_retire` before the retirement burn.
4. Section 6.2.2 and 6.2.3: add the image-replication step, its power-loss
   rules, and the rule that the provisioning image is only overwritten after
   production self-test passes.
5. Section 9: update the two-image acceptance line from "two pre-staged
   images" to "two pre-staged images plus a same-generation image in the
   inactive slot before each advance".
6. Host tests: model the bootloader's anti-rollback selection and assert that
   the post-burn rollback set is non-empty at every generation.

No change is made to `DEPLOYED` eFuse fields, the `KEY5` marker, the
`WR_DIS`/`RD_DIS` constraints, or the `G=16` terminal rule.

## 6. Gate

Option A is approved. The following stay `BLOCKED`:

- Every physical eFuse advancement, including the retirement burn.
- The device-side factory OTA transition and any image replication into the
  inactive slot, until the hardware-qualification review.
- `m4-design-baseline-v1` stays frozen.

The following may proceed on the host:

- The provisioning manifest and key-generation tooling.
- The `D_UNWRAP` sealing record.
- The NVS provisioning and generation records.
- Device identity and publisher authorization.
- The `KEY5` decommission planner with a disabled device adapter.
- A host model of the bootloader's anti-rollback selection and the
  same-generation slot rule.

## 7. Verification performed for this note

- Read `docs/en/api-reference/system/ota.rst` sections "Rollback Process" and
  "Anti-rollback" in the local ESP-IDF 5.4.4 tree.
- Read `components/bootloader_support/src/bootloader_utility.c`
  (`check_anti_rollback`, `update_anti_rollback`,
  `get_active_otadata_with_check_anti_rollback`,
  `bootloader_utility_load_boot_image`, `set_actual_ota_seq`).
- Read `components/app_update/esp_ota_ops.c`
  (`esp_ota_set_anti_rollback`, `esp_ota_check_rollback_is_possible`,
  `esp_ota_current_ota_is_workable`, `esp_ota_set_boot_partition`).
- Confirmed the local guide sentence: "rollback is possible only on the
  security version which is equal or higher than the version in the chip."

## 8. Addendum: exact-generation replica

The `>= G_target` wording above is the bootloader's anti-rollback predicate. It
is not the Option A partner rule. A `VALID` inactive image with
`SECURE_VERSION > G_target` would advance the hardware counter to that value
when the bootloader selects it. The Option A partner is therefore the
production application stamped with exactly `SECURE_VERSION = G_target`, and
the planner rejects any other value. The analysis, the counter-jump proof and
the hardware gate are in
[`M4-I3-REPLICA-IMAGE.md`](M4-I3-REPLICA-IMAGE.md). The frozen design and the
tag `m4-design-baseline-v1` are still untouched.
