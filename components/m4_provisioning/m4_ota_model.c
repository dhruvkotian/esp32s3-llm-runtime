// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host model of the ESP-IDF OTA selection rules. See m4_ota_model.h and
// docs/M4-I3-OTA-COMPATIBILITY.md.

#include "m4_ota_model.h"

#include <string.h>

const char *m4_ota_state_name(m4_ota_img_state_t state)
{
    switch (state) {
    case M4_OTA_IMG_NEW:
        return "new";
    case M4_OTA_IMG_PENDING_VERIFY:
        return "pending_verify";
    case M4_OTA_IMG_VALID:
        return "valid";
    case M4_OTA_IMG_INVALID:
        return "invalid";
    case M4_OTA_IMG_ABORTED:
        return "aborted";
    case M4_OTA_IMG_UNDEFINED:
        return "undefined";
    }
    return "unknown";
}

const char *m4_ota_transition_name(m4_ota_transition_t step)
{
    switch (step) {
    case M4_OTA_TRANSITION_SELF_TEST:
        return "self_test";
    case M4_OTA_TRANSITION_REPLICATE:
        return "replicate";
    case M4_OTA_TRANSITION_VERIFY_REPLICA:
        return "verify_replica";
    case M4_OTA_TRANSITION_SYMMETRY:
        return "symmetry";
    case M4_OTA_TRANSITION_ADVANCE:
        return "advance";
    case M4_OTA_TRANSITION_MARK_VALID:
        return "mark_valid";
    case M4_OTA_TRANSITION_DONE:
        return "done";
    case M4_OTA_TRANSITION_BLOCKED:
        return "BLOCKED";
    }
    return "unknown";
}

bool m4_ota_check_anti_rollback(const m4_ota_slot_t *slot, unsigned generation)
{
    if (slot == NULL || !slot->present || !slot->desc_ok) {
        return false;
    }
    return slot->secure_version >= generation;
}

bool m4_ota_bootable(const m4_ota_slot_t *slot, unsigned generation)
{
    if (slot == NULL || !slot->present || !slot->desc_ok || !slot->image_ok) {
        return false;
    }
    return slot->secure_version >= generation;
}

unsigned m4_ota_rollback_candidates(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                                    unsigned generation)
{
    unsigned count = 0;
    unsigned i;

    if (slots == NULL) {
        return 0;
    }
    for (i = 0; i < M4_OTA_SLOTS; i++) {
        if (m4_ota_bootable(&slots[i], generation)) {
            count++;
        }
    }
    return count;
}

bool m4_ota_symmetry_ok(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                        unsigned target_g, int active_slot)
{
    unsigned i;

    if (slots == NULL || active_slot < 0 ||
        (unsigned)active_slot >= M4_OTA_SLOTS) {
        return false;
    }
    if (target_g > M4_MAX_GENERATION) {
        return false;
    }
    for (i = 0; i < M4_OTA_SLOTS; i++) {
        if ((int)i == active_slot) {
            continue;
        }
        if (!m4_ota_bootable(&slots[i], target_g)) {
            return false;
        }
        // A higher secure_version would advance the hardware counter to that
        // value when the bootloader selects this VALID entry, so the Option A
        // partner must carry exactly the target generation.
        if (slots[i].secure_version != target_g) {
            return false;
        }
    }
    return true;
}

unsigned m4_ota_first_symmetry_failure(const m4_ota_slot_t slots[M4_OTA_SLOTS],
                                       int active_slot)
{
    unsigned g;

    for (g = 1; g <= M4_MAX_GENERATION; g++) {
        if (!m4_ota_symmetry_ok(slots, g, active_slot)) {
            return g;
        }
    }
    return 0;
}

static bool otadata_valid(const m4_ota_slot_t *slot)
{
    return slot->present && slot->crc_ok && slot->ota_seq != UINT32_MAX &&
           slot->ota_state != M4_OTA_IMG_INVALID &&
           slot->ota_state != M4_OTA_IMG_ABORTED;
}

m4_ota_boot_result_t m4_ota_boot(m4_ota_bank_t *bank)
{
    m4_ota_boot_result_t result;
    unsigned g;
    bool initial;
    int start;
    int booted = M4_OTA_NO_SLOT;
    unsigned i;

    memset(&result, 0, sizeof(result));
    result.slot = M4_OTA_NO_SLOT;
    result.why = "";
    if (bank == NULL) {
        result.why = "bank is missing";
        return result;
    }

    g = bank->generation;

    // A PENDING_VERIFY entry is marked ABORTED on the next boot.
    for (i = 0; i < M4_OTA_SLOTS; i++) {
        if (bank->slot[i].ota_state == M4_OTA_IMG_PENDING_VERIFY) {
            bank->slot[i].ota_state = M4_OTA_IMG_ABORTED;
        }
    }

    // Both entries are unset or CRC-invalid: the bootloader treats otadata as
    // having initial contents and falls back to the all-partition scan.
    initial = (bank->slot[0].ota_seq == UINT32_MAX ||
               !bank->slot[0].crc_ok) &&
              (bank->slot[1].ota_seq == UINT32_MAX ||
               !bank->slot[1].crc_ok);
    result.initial_otadata = initial;

    if (initial) {
        start = 0;
    } else {
        int active = M4_OTA_NO_SLOT;
        uint32_t best = 0;

        for (i = 0; i < M4_OTA_SLOTS; i++) {
            if (!otadata_valid(&bank->slot[i])) {
                continue;
            }
            if (!m4_ota_check_anti_rollback(&bank->slot[i], g)) {
                continue;
            }
            if (active == M4_OTA_NO_SLOT || bank->slot[i].ota_seq > best) {
                active = (int)i;
                best = bank->slot[i].ota_seq;
            }
        }

        if (active == M4_OTA_NO_SLOT) {
            // No surviving entry: the all-partition fallback starts at ota_0.
            start = 0;
        } else {
            uint32_t seq = bank->slot[active].ota_seq - 1u;
            start = (int)(seq % M4_OTA_SLOTS);

            if (bank->slot[active].ota_state == M4_OTA_IMG_NEW) {
                bank->slot[active].ota_state = M4_OTA_IMG_PENDING_VERIFY;
                result.marked_pending = true;
            }
            if (bank->slot[active].ota_state == M4_OTA_IMG_VALID &&
                bank->slot[active].desc_ok &&
                bank->slot[active].secure_version > g) {
                // update_anti_rollback runs before the image is loaded.
                g = bank->slot[active].secure_version;
                result.burned = true;
            }
        }
    }

    // bootloader_utility_load_boot_image(): down to index 0, then up.
    for (int index = start; index >= 0; index--) {
        if (m4_ota_bootable(&bank->slot[index], g)) {
            booted = index;
            break;
        }
    }
    if (booted == M4_OTA_NO_SLOT) {
        for (int index = start + 1; index < (int)M4_OTA_SLOTS; index++) {
            if (m4_ota_bootable(&bank->slot[index], g)) {
                booted = index;
                break;
            }
        }
    }

    if (booted == M4_OTA_NO_SLOT) {
        result.why = "no bootable app partition in the partition table";
        result.generation_after = g;
        bank->generation = g;
        return result;
    }

    if (initial) {
        // set_actual_ota_seq() writes a VALID entry and burns the generation.
        bank->slot[booted].ota_seq = (uint32_t)booted + 1u;
        bank->slot[booted].ota_state = M4_OTA_IMG_VALID;
        bank->slot[booted].crc_ok = true;
        if (bank->slot[booted].desc_ok &&
            bank->slot[booted].secure_version > g) {
            g = bank->slot[booted].secure_version;
            result.burned = true;
        }
    }

    result.slot = booted;
    result.generation_after = g;
    result.why = "booted";
    bank->generation = g;
    return result;
}

bool m4_ota_set_boot(m4_ota_bank_t *bank, unsigned slot)
{
    uint32_t max_seq = 0;
    unsigned i;

    if (bank == NULL || slot >= M4_OTA_SLOTS) {
        return false;
    }
    if (!bank->slot[slot].present) {
        return false;
    }
    if (!bank->slot[slot].desc_ok ||
        bank->slot[slot].secure_version < bank->generation) {
        // esp_ota_set_boot_partition() erases the target and fails.
        bank->slot[slot].ota_state = M4_OTA_IMG_UNDEFINED;
        bank->slot[slot].ota_seq = UINT32_MAX;
        bank->slot[slot].crc_ok = false;
        bank->slot[slot].image_ok = false;
        bank->slot[slot].desc_ok = false;
        return false;
    }
    for (i = 0; i < M4_OTA_SLOTS; i++) {
        if (bank->slot[i].ota_seq != UINT32_MAX &&
            bank->slot[i].ota_seq > max_seq) {
            max_seq = bank->slot[i].ota_seq;
        }
    }
    bank->slot[slot].ota_seq = max_seq + 1u;
    bank->slot[slot].ota_state = M4_OTA_IMG_NEW;
    bank->slot[slot].crc_ok = true;
    return true;
}

bool m4_ota_mark_valid(m4_ota_bank_t *bank, unsigned slot, bool *burned)
{
    if (burned != NULL) {
        *burned = false;
    }
    if (bank == NULL || slot >= M4_OTA_SLOTS) {
        return false;
    }
    if (!bank->slot[slot].present || !bank->slot[slot].desc_ok) {
        return false;
    }
    bank->slot[slot].ota_state = M4_OTA_IMG_VALID;
    bank->slot[slot].crc_ok = true;
    if (bank->slot[slot].secure_version > bank->generation) {
        bank->generation = bank->slot[slot].secure_version;
        if (burned != NULL) {
            *burned = true;
        }
    }
    return true;
}

bool m4_ota_replicate(m4_ota_bank_t *bank, int active_slot)
{
    unsigned i;

    if (bank == NULL || active_slot < 0 ||
        (unsigned)active_slot >= M4_OTA_SLOTS) {
        return false;
    }
    if (!m4_ota_bootable(&bank->slot[active_slot], bank->generation)) {
        return false;
    }
    for (i = 0; i < M4_OTA_SLOTS; i++) {
        if ((int)i == active_slot) {
            continue;
        }
        // The inactive slot is overwritten with the running image. This is the
        // point where the provisioning image is retired.
        bank->slot[i].present = true;
        bank->slot[i].desc_ok = true;
        bank->slot[i].image_ok = true;
        bank->slot[i].secure_version =
            bank->slot[active_slot].secure_version;
        bank->slot[i].ota_state = M4_OTA_IMG_VALID;
        bank->slot[i].crc_ok = true;
    }
    return true;
}

m4_ota_transition_t m4_ota_transition_next(
    const m4_ota_progress_t *progress,
    const m4_ota_slot_t slots[M4_OTA_SLOTS], unsigned target_g, int active_slot,
    const char **why)
{
    if (why != NULL) {
        *why = "";
    }
    if (progress == NULL) {
        if (why != NULL) {
            *why = "progress is missing";
        }
        return M4_OTA_TRANSITION_BLOCKED;
    }
    if (target_g == 0 || target_g > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "the target generation is outside 1..16";
        }
        return M4_OTA_TRANSITION_BLOCKED;
    }

    // The provisioning image is only touched after the production self-test
    // passes.
    if (!progress->self_test_passed) {
        return M4_OTA_TRANSITION_SELF_TEST;
    }
    if (!progress->replica_written) {
        return M4_OTA_TRANSITION_REPLICATE;
    }
    if (!progress->replica_verified) {
        return M4_OTA_TRANSITION_VERIFY_REPLICA;
    }

    // The predicate is recomputed before every advance; a caller cannot assert
    // it. Once the advance is committed the record, not the slot snapshot,
    // carries the decision.
    if (!progress->advance_committed) {
        if (!m4_ota_symmetry_ok(slots, target_g, active_slot)) {
            if (why != NULL) {
                *why = "the inactive slot does not hold an image at the target "
                       "generation";
            }
            return M4_OTA_TRANSITION_BLOCKED;
        }
        if (!progress->symmetry_confirmed) {
            return M4_OTA_TRANSITION_SYMMETRY;
        }
        return M4_OTA_TRANSITION_ADVANCE;
    }
    if (!progress->mark_valid_done) {
        return M4_OTA_TRANSITION_MARK_VALID;
    }
    return M4_OTA_TRANSITION_DONE;
}
