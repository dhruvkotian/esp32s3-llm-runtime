// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host model of the ESP-IDF OTA selection rules and the approved
// Option A transition.
//
// This module is pure. It has no flash, eFuse, NVS or OTA dependency. It models
// the behaviour recorded in docs/M4-I3-OTA-COMPATIBILITY.md against the local
// ESP-IDF 5.4.4 sources:
//
//   - get_active_otadata_with_check_anti_rollback() drops an otadata entry
//     whose target application fails check_anti_rollback(), which requires
//     app_desc.secure_version >= esp_efuse_read_secure_version();
//   - bootloader_common_select_otadata() picks the highest surviving sequence;
//   - bootloader_utility_load_boot_image() scans down to index 0 and then up
//     from start_index + 1, and resets when no slot boots;
//   - a PENDING_VERIFY entry becomes ABORTED on the next boot;
//   - a selected NEW entry becomes PENDING_VERIFY, and a selected VALID entry
//     calls update_anti_rollback(), which burns the application's
//     secure_version before the image is loaded;
//   - esp_ota_set_boot_partition() rejects a target whose secure_version is
//     below the eFuse value.
//
// The approved Option A rule is that before any advance to G_target the
// inactive OTA slot holds a bootable image with secure_version exactly
// G_target. Exact equality is the safety refinement recorded in
// docs/M4-I3-REPLICA-IMAGE.md: a higher value would advance the hardware
// counter when the bootloader selects the VALID entry. The module exposes the
// symmetry predicate and a loop over every generation so a host fixture can
// assert that the post-burn rollback set is never empty.
//
// No device flash write is implemented here. The transition plan is a host
// model; the device path stays BLOCKED until the hardware-qualification gate.

#ifndef M4_OTA_MODEL_H
#define M4_OTA_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "m4_generation.h"

#define M4_OTA_SLOTS 2u
#define M4_OTA_FACTORY_INDEX (-1)
#define M4_OTA_NO_SLOT (-1)

// Mirror of esp_ota_img_states_t from the IDF.
typedef enum {
    M4_OTA_IMG_NEW = 0,
    M4_OTA_IMG_PENDING_VERIFY,
    M4_OTA_IMG_VALID,
    M4_OTA_IMG_INVALID,
    M4_OTA_IMG_ABORTED,
    M4_OTA_IMG_UNDEFINED
} m4_ota_img_state_t;

const char *m4_ota_state_name(m4_ota_img_state_t state);

// One OTA slot and its otadata entry.
typedef struct {
    bool present;            // the partition exists
    bool desc_ok;            // the app descriptor is readable
    bool image_ok;           // the image passes signature and integrity checks
    uint16_t secure_version; // app_desc.secure_version
    uint32_t ota_seq;        // otadata.ota_seq; UINT32_MAX means unset
    m4_ota_img_state_t ota_state;
    bool crc_ok;             // the otadata CRC matches
} m4_ota_slot_t;

typedef struct {
    m4_ota_slot_t slot[M4_OTA_SLOTS];
    unsigned generation;
} m4_ota_bank_t;

// True when app_desc.secure_version >= generation.
bool m4_ota_check_anti_rollback(const m4_ota_slot_t *slot, unsigned generation);

// True when the slot is a bootable image at `generation` (descriptor and
// integrity checks pass, and anti-rollback passes).
bool m4_ota_bootable(const m4_ota_slot_t *slot, unsigned generation);

// Count the slots that are bootable at `generation`. Option A requires this to
// be at least 1 after every advance, and 2 when the symmetry rule holds.
unsigned m4_ota_rollback_candidates(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                                    unsigned generation);

// The Option A predicate: the inactive slot holds a bootable image whose
// secure_version is exactly target_g. Exact equality matters: a selected VALID
// slot makes the bootloader call update_anti_rollback(), which advances the
// hardware counter to app_desc.secure_version. A higher-SV image would jump G
// on first selection, so only an exact-generation partner is accepted.
// `active_slot` is the running slot.
bool m4_ota_symmetry_ok(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                        unsigned target_g, int active_slot);

// Checks the predicate for every target generation 1..16. Returns the first
// failing target, or 0 when all pass. An inactive image whose secure_version
// differs from the target is rejected even though the bootloader would still
// accept it under anti-rollback.
unsigned m4_ota_first_symmetry_failure(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                                       int active_slot);

typedef struct {
    int slot;                // the slot that booted, or M4_OTA_NO_SLOT
    bool initial_otadata;    // both entries were unset or CRC-invalid
    bool marked_pending;     // a NEW entry became PENDING_VERIFY
    bool burned;             // update_anti_rollback raised the generation
    unsigned generation_after;
    const char *why;
} m4_ota_boot_result_t;

// Model one boot. The function mutates the bank exactly as the bootloader
// would: PENDING_VERIFY becomes ABORTED, a selected NEW entry becomes
// PENDING_VERIFY, a selected VALID entry burns its secure_version, and the
// initial-otadata fallback writes a VALID entry and burns.
m4_ota_boot_result_t m4_ota_boot(m4_ota_bank_t *bank);

// Model esp_ota_set_boot_partition(): reject a target below the eFuse
// generation, then write a NEW otadata entry with seq + 1.
bool m4_ota_set_boot(m4_ota_bank_t *bank, unsigned slot);

// Model esp_ota_mark_app_valid_cancel_rollback(): set the running entry VALID
// and burn the running application's secure_version.
bool m4_ota_mark_valid(m4_ota_bank_t *bank, unsigned slot, bool *burned);

// Model the approved Option A replica write: copy the active slot's image
// metadata into the inactive slot so both slots carry the same secure_version.
// This is the step that overwrites the provisioning image, so the caller gates
// it on the production self-test. The inactive otadata entry is left in place;
// the replica is a rollback partner, not a fresh OTA target. Returns false for
// a missing or unbootable source.
bool m4_ota_replicate(m4_ota_bank_t *bank, int active_slot);

// The ordered Option A transition. Each step is host-only.
typedef enum {
    M4_OTA_TRANSITION_SELF_TEST = 0, // wait for the production self-test
    M4_OTA_TRANSITION_REPLICATE,     // write the same-generation image into
                                     // the inactive slot; this overwrites the
                                     // provisioning image, so it is gated on
                                     // the self-test
    M4_OTA_TRANSITION_VERIFY_REPLICA,
    M4_OTA_TRANSITION_SYMMETRY,      // confirm both slots qualify
    M4_OTA_TRANSITION_ADVANCE,       // the M4-I2 staged advance
    M4_OTA_TRANSITION_MARK_VALID,
    M4_OTA_TRANSITION_DONE,
    M4_OTA_TRANSITION_BLOCKED
} m4_ota_transition_t;

const char *m4_ota_transition_name(m4_ota_transition_t step);

typedef struct {
    bool self_test_passed;
    bool replica_written;
    bool replica_verified;
    bool symmetry_confirmed;
    bool advance_committed;
    bool mark_valid_done;
} m4_ota_progress_t;

// Returns the next step. The replica write into the inactive slot is refused
// until the self-test passes, so the provisioning image is never overwritten
// early. A missing or low-generation inactive slot blocks the advance.
m4_ota_transition_t m4_ota_transition_next(
    const m4_ota_progress_t *progress,
    const m4_ota_slot_t slots[M4_OTA_SLOTS], unsigned target_g, int active_slot,
    const char **why);

#ifdef __cplusplus
}
#endif

#endif
