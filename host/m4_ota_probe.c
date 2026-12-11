// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host fixture matrix for the OTA selection model and the Option A
// transition.
//
// The probe links only the pure model. It models the otadata entries, the
// anti-rollback filter, the all-partition fallback, the PENDING_VERIFY to
// ABORTED rule, the initial-otadata path and the symmetry predicate. No flash
// or eFuse is read or written.
//
// Usage:
//   m4_ota_probe

#include "m4_ota_model.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_ANTI_ROLLBACK = 0,
    GROUP_SELECT,
    GROUP_SYMMETRY,
    GROUP_SET_MARK,
    GROUP_TRANSITION,
    GROUP_POWER_LOSS,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Anti-rollback predicate",
    "otadata selection and fallback",
    "Option A symmetry and rollback set",
    "Set-boot and mark-valid",
    "Transition order and replica gate",
    "Power-loss checkpoints",
};

static int checks;
static int failures;
static int group_checks[GROUP_COUNT];
static int group_failures[GROUP_COUNT];
static group_t current_group;

static void begin_group(group_t group)
{
    current_group = group;
}

static void ok(const char *name)
{
    checks++;
    group_checks[current_group]++;
    printf("PASS  %s\n", name);
}

static void bad(const char *name, const char *detail)
{
    checks++;
    failures++;
    group_checks[current_group]++;
    group_failures[current_group]++;
    printf("FAIL  %s", name);
    if (detail != NULL) {
        printf(": %s", detail);
    }
    printf("\n");
}

static void check(bool condition, const char *name, const char *detail)
{
    if (condition) {
        ok(name);
    } else {
        bad(name, detail);
    }
}

// --------------------------------------------------------------- helpers ---

static m4_ota_slot_t slot(bool present, bool desc, bool image, uint16_t sv,
                          uint32_t seq, m4_ota_img_state_t state, bool crc)
{
    m4_ota_slot_t s;

    memset(&s, 0, sizeof(s));
    s.present = present;
    s.desc_ok = desc;
    s.image_ok = image;
    s.secure_version = sv;
    s.ota_seq = seq;
    s.ota_state = state;
    s.crc_ok = crc;
    return s;
}

// The factory bank: ota_0 = provisioning SV0, ota_1 = production SV1 pending.
static m4_ota_bank_t factory_bank(void)
{
    m4_ota_bank_t bank;

    memset(&bank, 0, sizeof(bank));
    bank.slot[0] = slot(true, true, true, 0, 1, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 2, M4_OTA_IMG_PENDING_VERIFY,
                        true);
    bank.generation = 0;
    return bank;
}

// The bank after the same-generation replica is written to ota_0.
static m4_ota_bank_t replica_bank(void)
{
    m4_ota_bank_t bank = factory_bank();

    bank.slot[0] = slot(true, true, true, 1, 1, M4_OTA_IMG_VALID, true);
    return bank;
}

// -------------------------------------------------------- anti-rollback ---

static void group_anti_rollback(void)
{
    m4_ota_slot_t s = slot(true, true, true, 1, 1, M4_OTA_IMG_VALID, true);

    begin_group(GROUP_ANTI_ROLLBACK);

    check(m4_ota_check_anti_rollback(&s, 0), "SV1 passes at G=0", NULL);
    check(m4_ota_check_anti_rollback(&s, 1), "SV1 passes at G=1", NULL);
    check(!m4_ota_check_anti_rollback(&s, 2), "SV1 fails at G=2", NULL);
    check(!m4_ota_check_anti_rollback(NULL, 0), "a NULL slot fails", NULL);

    s.desc_ok = false;
    check(!m4_ota_check_anti_rollback(&s, 0),
          "an unreadable descriptor fails", NULL);

    s = slot(true, true, false, 2, 1, M4_OTA_IMG_VALID, true);
    check(m4_ota_check_anti_rollback(&s, 2),
          "anti-rollback depends only on the descriptor", NULL);
    check(!m4_ota_bootable(&s, 2),
          "a corrupt image is not bootable", NULL);

    s.image_ok = true;
    check(m4_ota_bootable(&s, 2), "an intact image is bootable", NULL);

    s.secure_version = 0;
    check(!m4_ota_bootable(&s, 1), "a low SV is not bootable", NULL);
}

// ---------------------------------------------------------------- select ---

static void group_select(void)
{
    m4_ota_bank_t bank;
    m4_ota_boot_result_t result;

    begin_group(GROUP_SELECT);

    // The pending production entry becomes ABORTED; the provisioning entry
    // is selected and boots. This is the rollback-to-provisioning path.
    bank = factory_bank();
    result = m4_ota_boot(&bank);
    check(bank.slot[1].ota_state == M4_OTA_IMG_ABORTED,
          "PENDING_VERIFY becomes ABORTED on boot", NULL);
    check(result.slot == 0, "the provisioning slot boots after the abort",
          result.why);
    check(!result.burned && result.generation_after == 0,
          "the rollback does not burn G", NULL);
    check(!result.initial_otadata, "a stored otadata is not initial", NULL);

    // A selected VALID production entry burns its SV before loading.
    bank = factory_bank();
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    result = m4_ota_boot(&bank);
    check(result.slot == 1, "the production slot boots", result.why);
    check(result.burned && result.generation_after == 1,
          "a selected VALID entry burns SV1", NULL);
    check(bank.generation == 1, "the bank generation is updated", NULL);

    // At G=1 the SV0 provisioning entry is filtered out.
    bank = factory_bank();
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    bank.generation = 1;
    result = m4_ota_boot(&bank);
    check(result.slot == 1, "G=1 filters the SV0 slot", result.why);
    check(result.generation_after == 1, "G=1 is not raised again", NULL);

    // A NEW entry becomes PENDING_VERIFY.
    bank = factory_bank();
    bank.slot[1].ota_state = M4_OTA_IMG_NEW;
    result = m4_ota_boot(&bank);
    check(result.marked_pending, "a NEW entry becomes PENDING_VERIFY", NULL);
    check(bank.slot[1].ota_state == M4_OTA_IMG_PENDING_VERIFY,
          "the pending state is persisted", NULL);
    check(result.slot == 1, "the NEW production slot boots", result.why);

    // Higher sequence wins among surviving entries.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 7, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 8, M4_OTA_IMG_VALID, true);
    result = m4_ota_boot(&bank);
    check(result.slot == 1, "the higher sequence is selected", NULL);

    // The sequence maps modulo two slots.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 9, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 8, M4_OTA_IMG_VALID, true);
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "seq 9 maps to slot 0", NULL);

    // An ABORTED entry with the highest sequence is skipped.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 1, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 2, M4_OTA_IMG_ABORTED, true);
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "an aborted high sequence is skipped", NULL);

    // An INVALID entry is skipped.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 1, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 2, M4_OTA_IMG_INVALID, true);
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "an invalid high sequence is skipped", NULL);

    // A bad CRC is skipped.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 1, M4_OTA_IMG_VALID, true);
    bank.slot[1] = slot(true, true, true, 1, 2, M4_OTA_IMG_VALID, false);
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "a bad CRC is skipped", NULL);

    // No surviving entry: the all-partition fallback still boots a slot.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 1, 1, M4_OTA_IMG_ABORTED, true);
    bank.slot[1] = slot(true, true, true, 1, 2, M4_OTA_IMG_ABORTED, true);
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "the fallback boots ota_0", result.why);

    // Initial otadata: the first bootable slot is selected and recorded.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, true, 0, UINT32_MAX, M4_OTA_IMG_UNDEFINED,
                        false);
    bank.slot[1] = slot(true, true, true, 1, UINT32_MAX, M4_OTA_IMG_UNDEFINED,
                        false);
    bank.generation = 1;
    result = m4_ota_boot(&bank);
    check(result.initial_otadata, "both unset entries are initial", NULL);
    check(result.slot == 1, "the fallback skips the low SV0 slot", result.why);
    check(bank.slot[1].ota_seq == 2 && bank.slot[1].ota_state ==
          M4_OTA_IMG_VALID, "the fallback writes seq 2 as VALID", NULL);
    check(!result.burned, "the fallback does not burn below G", NULL);

    // The initial fallback burns the selected SV when it is above G.
    bank = factory_bank();
    bank.slot[0] = slot(true, true, false, 0, UINT32_MAX,
                        M4_OTA_IMG_UNDEFINED, false);
    bank.slot[1] = slot(true, true, true, 1, UINT32_MAX, M4_OTA_IMG_UNDEFINED,
                        false);
    bank.generation = 0;
    result = m4_ota_boot(&bank);
    check(result.initial_otadata && result.slot == 1,
          "the fallback skips the corrupt slot", result.why);
    check(result.burned && result.generation_after == 1,
          "the fallback burns the selected SV1", NULL);

    // No bootable slot returns NO_SLOT.
    bank = factory_bank();
    bank.slot[0].secure_version = 0;
    bank.slot[1].secure_version = 0;
    bank.generation = 1;
    result = m4_ota_boot(&bank);
    check(result.slot == M4_OTA_NO_SLOT, "no bootable slot is reported",
          result.why);
    check(result.generation_after == 1, "the generation is unchanged", NULL);

    check(m4_ota_boot(NULL).slot == M4_OTA_NO_SLOT, "a NULL bank fails", NULL);

    // State names are stable.
    check(strcmp(m4_ota_state_name(M4_OTA_IMG_PENDING_VERIFY),
                 "pending_verify") == 0, "the pending name is stable", NULL);
    check(strcmp(m4_ota_state_name(M4_OTA_IMG_ABORTED), "aborted") == 0,
          "the aborted name is stable", NULL);
}

// -------------------------------------------------------------- symmetry ---

static void group_symmetry(void)
{
    m4_ota_slot_t slots[M4_OTA_SLOTS];
    m4_ota_bank_t bank;

    begin_group(GROUP_SYMMETRY);

    bank = replica_bank();
    slots[0] = bank.slot[0];
    slots[1] = bank.slot[1];
    check(m4_ota_symmetry_ok(slots, 1, 1),
          "SV1 in the inactive slot satisfies G=1", NULL);
    check(m4_ota_rollback_candidates(slots, 1) == 2,
          "both slots are candidates at G=1", NULL);

    slots[0].secure_version = 0;
    check(!m4_ota_symmetry_ok(slots, 1, 1),
          "SV0 in the inactive slot fails G=1", NULL);
    check(m4_ota_rollback_candidates(slots, 1) == 1,
          "only one candidate remains at G=1", NULL);

    slots[0].secure_version = 16;
    check(!m4_ota_symmetry_ok(slots, 1, 1),
          "a higher-SV inactive image fails G=1", NULL);
    check(m4_ota_rollback_candidates(slots, 1) == 2,
          "the higher-SV image is still bootable at G=1", NULL);
    check(m4_ota_first_symmetry_failure(slots, 1) == 1,
          "a higher-SV inactive image first fails at G=1", NULL);

    slots[0].secure_version = 1;
    check(m4_ota_symmetry_ok(slots, 1, 1),
          "an exact SV1 image satisfies G=1", NULL);
    check(m4_ota_first_symmetry_failure(slots, 1) == 2,
          "SV1 first fails at G=2", NULL);

    slots[0].secure_version = 0;
    check(m4_ota_first_symmetry_failure(slots, 1) == 1,
          "SV0 first fails at G=1", NULL);

    slots[0] = bank.slot[0];
    slots[0].image_ok = false;
    check(!m4_ota_symmetry_ok(slots, 1, 1),
          "a corrupt inactive image fails", NULL);
    slots[0] = bank.slot[0];
    slots[0].desc_ok = false;
    check(!m4_ota_symmetry_ok(slots, 1, 1),
          "an unreadable inactive descriptor fails", NULL);

    check(!m4_ota_symmetry_ok(slots, 1, -1), "no active slot fails", NULL);
    check(!m4_ota_symmetry_ok(slots, 1, 2), "an out-of-range active fails",
          NULL);
    check(!m4_ota_symmetry_ok(slots, 0, 1), "G=0 is not a valid target", NULL);
    check(!m4_ota_symmetry_ok(slots, 17, 1), "G=17 is not a valid target",
          NULL);
    check(!m4_ota_symmetry_ok(NULL, 1, 1), "a NULL slot set fails", NULL);

    // A selected VALID slot with a corrupt body burns its SV before the load
    // fails. Without symmetry the device has no bootable slot; with symmetry
    // it falls back to the inactive slot.
    bank = factory_bank();
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    bank.slot[1].image_ok = false;
    {
        m4_ota_boot_result_t result = m4_ota_boot(&bank);
        check(result.slot == M4_OTA_NO_SLOT,
              "a corrupt VALID slot can strand the device", result.why);
        check(result.generation_after == 1,
              "the stranded boot still burned SV1", NULL);
    }
    bank = replica_bank();
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    bank.slot[1].image_ok = false;
    {
        m4_ota_boot_result_t result = m4_ota_boot(&bank);
        check(result.slot == 0, "symmetry falls back to the replica",
              result.why);
        check(result.generation_after == 1,
              "the symmetric boot burns SV1", NULL);
    }

    // The generation cap is enforced by the predicate.
    check(!m4_ota_symmetry_ok(slots, 17, 1), "the predicate caps at 16", NULL);

    // The Option A replica write copies the running production image into the
    // inactive slot, which is where the provisioning image is retired.
    bank = factory_bank();
    check(!m4_ota_symmetry_ok(bank.slot, 1, 1),
          "the factory bank is not symmetric before the replica", NULL);
    check(m4_ota_replicate(&bank, 1),
          "the production image replicates into the inactive slot", NULL);
    check(bank.slot[0].secure_version == 1 && bank.slot[0].image_ok,
          "the replica carries the active generation and image", NULL);
    check(bank.slot[0].ota_state == M4_OTA_IMG_VALID,
          "the replica entry is VALID", NULL);
    check(m4_ota_symmetry_ok(bank.slot, 1, 1),
          "the replica satisfies the G=1 symmetry rule", NULL);
    check(m4_ota_rollback_candidates(bank.slot, 1) == 2,
          "the replica adds the second rollback candidate", NULL);

    check(!m4_ota_replicate(&bank, -1), "replicate rejects a bad index", NULL);
    check(!m4_ota_replicate(NULL, 0), "replicate rejects a NULL bank", NULL);
    bank.slot[1].image_ok = false;
    check(!m4_ota_replicate(&bank, 1),
          "replicate rejects an unbootable source", NULL);
}

// -------------------------------------------------------------- set/mark ---

static void group_set_mark(void)
{
    m4_ota_bank_t bank;
    bool burned = false;

    begin_group(GROUP_SET_MARK);

    bank = replica_bank();
    bank.generation = 1;
    check(m4_ota_set_boot(&bank, 1), "set boot to an SV1 slot at G=1", NULL);
    check(bank.slot[1].ota_seq == 3, "the new sequence is max + 1", NULL);
    check(bank.slot[1].ota_state == M4_OTA_IMG_NEW,
          "the new entry is NEW", NULL);

    bank = replica_bank();
    bank.generation = 1;
    bank.slot[0].secure_version = 0;
    check(!m4_ota_set_boot(&bank, 0),
          "set boot rejects an SV0 slot at G=1", NULL);
    check(!bank.slot[0].desc_ok && !bank.slot[0].image_ok,
          "the rejected target is erased", NULL);
    check(bank.slot[0].ota_seq == UINT32_MAX,
          "the rejected target has no sequence", NULL);

    check(!m4_ota_set_boot(&bank, 2), "set boot rejects a bad index", NULL);
    check(!m4_ota_set_boot(NULL, 0), "set boot rejects a NULL bank", NULL);

    bank = replica_bank();
    bank.generation = 0;
    check(m4_ota_mark_valid(&bank, 1, &burned),
          "mark valid on the production slot", NULL);
    check(burned, "mark valid burns SV1", NULL);
    check(bank.generation == 1, "the bank generation is 1", NULL);
    check(bank.slot[1].ota_state == M4_OTA_IMG_VALID,
          "the entry is VALID", NULL);

    burned = true;
    check(m4_ota_mark_valid(&bank, 1, &burned),
          "mark valid again", NULL);
    check(!burned, "a second mark valid does not burn again", NULL);

    bank.slot[1].desc_ok = false;
    check(!m4_ota_mark_valid(&bank, 1, &burned),
          "mark valid needs an app descriptor", NULL);

    bank = replica_bank();
    check(!m4_ota_mark_valid(&bank, 2, &burned),
          "mark valid rejects a bad index", NULL);
    check(!m4_ota_mark_valid(NULL, 0, &burned),
          "mark valid rejects a NULL bank", NULL);
    check(m4_ota_mark_valid(&bank, 1, NULL),
          "mark valid accepts a NULL burn output", NULL);
}

// ------------------------------------------------------------- transition ---

static void group_transition(void)
{
    m4_ota_progress_t progress;
    m4_ota_slot_t slots[M4_OTA_SLOTS];
    m4_ota_bank_t bank = replica_bank();
    const char *why = NULL;
    m4_ota_transition_t step;

    begin_group(GROUP_TRANSITION);

    slots[0] = bank.slot[0];
    slots[1] = bank.slot[1];

    memset(&progress, 0, sizeof(progress));
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_SELF_TEST, "the first step is self-test",
          why);

    progress.self_test_passed = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_REPLICATE,
          "the second step is the replica write", why);

    progress.replica_written = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_VERIFY_REPLICA,
          "the third step is the replica check", why);

    progress.replica_verified = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_SYMMETRY,
          "the fourth step is the symmetry check", why);

    progress.symmetry_confirmed = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_ADVANCE,
          "the fifth step is the generation advance", why);
    check(slots[0].ota_state == M4_OTA_IMG_VALID,
          "the provisioning slot is already overwritten at this point", NULL);

    progress.advance_committed = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_MARK_VALID,
          "the sixth step marks the image valid", why);

    progress.mark_valid_done = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_DONE, "the final step is done", why);

    // Without a self-test the replica is never written.
    memset(&progress, 0, sizeof(progress));
    progress.replica_written = true;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_SELF_TEST,
          "a written replica cannot bypass the self-test", why);

    // A non-symmetric inactive slot blocks the advance.
    memset(&progress, 0, sizeof(progress));
    progress.self_test_passed = true;
    progress.replica_written = true;
    progress.replica_verified = true;
    slots[0].secure_version = 0;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_BLOCKED,
          "an SV0 inactive slot blocks the advance", why);
    check(why != NULL && why[0] != '\0', "the block carries a reason", NULL);

    // A higher-SV inactive slot also blocks, so a selected VALID entry cannot
    // jump the hardware counter past the target.
    slots[0].secure_version = 2;
    step = m4_ota_transition_next(&progress, slots, 1, 1, &why);
    check(step == M4_OTA_TRANSITION_BLOCKED,
          "an SV2 inactive slot blocks the G=1 advance", why);

    // Out-of-range targets are blocked.
    slots[0] = bank.slot[0];
    check(m4_ota_transition_next(&progress, slots, 0, 1, &why) ==
          M4_OTA_TRANSITION_BLOCKED, "target 0 is blocked", why);
    check(m4_ota_transition_next(&progress, slots, 17, 1, &why) ==
          M4_OTA_TRANSITION_BLOCKED, "target 17 is blocked", why);
    check(m4_ota_transition_next(NULL, slots, 1, 1, &why) ==
          M4_OTA_TRANSITION_BLOCKED, "a NULL progress is blocked", why);

    check(strcmp(m4_ota_transition_name(M4_OTA_TRANSITION_REPLICATE),
                 "replicate") == 0, "the replicate name is stable", NULL);
    check(strcmp(m4_ota_transition_name(M4_OTA_TRANSITION_BLOCKED),
                 "BLOCKED") == 0, "the blocked name is stable", NULL);
}

// ------------------------------------------------------------ power loss ---

static void group_power_loss(void)
{
    m4_ota_bank_t bank;
    m4_ota_boot_result_t result;
    m4_ota_progress_t progress;

    begin_group(GROUP_POWER_LOSS);

    // Cut before the self-test completes. The production entry is pending and
    // rolls back to the provisioning image at G=0.
    bank = factory_bank();
    result = m4_ota_boot(&bank);
    check(result.slot == 0 && result.generation_after == 0,
          "a cut before self-test rolls back to provisioning", NULL);
    check(m4_ota_rollback_candidates(bank.slot, 0) == 2,
          "both images qualify at G=0", NULL);

    // Cut after the self-test but before the replica: the self-test result is
    // lost, so the transition restarts at SELF_TEST. The images are unchanged.
    memset(&progress, 0, sizeof(progress));
    check(m4_ota_transition_next(&progress, bank.slot, 1, 0, NULL) ==
          M4_OTA_TRANSITION_SELF_TEST,
          "a reset loses the self-test result", NULL);

    // Cut during the replica write. The inactive slot is not yet the same
    // generation, so the symmetry check blocks the advance.
    bank = factory_bank();
    bank.slot[0].image_ok = false;
    bank.slot[0].secure_version = 1;
    bank.slot[0].ota_state = M4_OTA_IMG_UNDEFINED;
    check(!m4_ota_symmetry_ok(bank.slot, 1, 1),
          "an unwritten replica is not symmetric", NULL);

    // Cut after the replica write, before the advance. A boot selects the
    // VALID replica at G=0, burns SV1 and stays bootable.
    bank = replica_bank();
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "the replica boots after the production abort",
          result.why);
    check(result.generation_after == 1,
          "the replica boot burns SV1", NULL);
    check(m4_ota_rollback_candidates(bank.slot, 1) == 2,
          "both same-generation images qualify at G=1", NULL);

    // Cut after the burn but before the NVS record commit. The bootloader
    // still finds a slot and the M4 transaction resumes.
    bank = replica_bank();
    bank.generation = 1;
    bank.slot[0].ota_state = M4_OTA_IMG_VALID;
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    result = m4_ota_boot(&bank);
    check(result.slot == 1, "the committed-generation boot finds a slot",
          result.why);
    check(result.generation_after == 1, "the resumed boot keeps G=1", NULL);

    // Cut after mark-valid. The replica already overwrote the provisioning
    // image, so the transition reports done.
    bank = replica_bank();
    bank.generation = 1;
    bank.slot[0].ota_state = M4_OTA_IMG_VALID;
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    memset(&progress, 0, sizeof(progress));
    progress.self_test_passed = true;
    progress.replica_written = true;
    progress.replica_verified = true;
    progress.symmetry_confirmed = true;
    progress.advance_committed = true;
    progress.mark_valid_done = true;
    check(m4_ota_transition_next(&progress, bank.slot, 1, 1, NULL) ==
          M4_OTA_TRANSITION_DONE,
          "a cut after mark-valid resumes at done", NULL);

    // Every target generation has a non-empty post-burn set when both slots
    // carry exactly that generation. A higher-SV image is rejected by the
    // symmetry predicate, and a selected VALID higher-SV image would jump G,
    // so the fixture builds the exact-generation pair for each target.
    for (unsigned g = 1; g <= 16; g++) {
        bank = replica_bank();
        bank.slot[0].secure_version = (uint16_t)g;
        bank.slot[1].secure_version = (uint16_t)g;
        bank.generation = g;
        bank.slot[0].ota_state = M4_OTA_IMG_VALID;
        bank.slot[1].ota_state = M4_OTA_IMG_VALID;
        if (!(m4_ota_symmetry_ok(bank.slot, g, 1) &&
              m4_ota_rollback_candidates(bank.slot, g) >= 2)) {
            bad("every generation has an exact rollback pair",
                "a generation failed");
            return;
        }
        {
            m4_ota_boot_result_t result = m4_ota_boot(&bank);
            if (result.slot == M4_OTA_NO_SLOT ||
                result.generation_after != g) {
                bad("an exact-generation boot keeps G",
                    "a boot changed the generation");
                return;
            }
        }
    }
    ok("every generation 1..16 has an exact-generation rollback pair");

    // An SV16 VALID slot selected at G=0 advances the counter to 16. This is
    // the hazard the exact-equality rule prevents.
    bank = replica_bank();
    bank.slot[0].secure_version = 16;
    bank.slot[1].secure_version = 16;
    bank.generation = 0;
    bank.slot[1].ota_state = M4_OTA_IMG_VALID;
    {
        m4_ota_boot_result_t result = m4_ota_boot(&bank);
        check(result.burned && result.generation_after == 16,
              "an SV16 VALID slot jumps G to 16", NULL);
    }
}

// ------------------------------------------------------------------ main ---

int main(void)
{
    unsigned i;
    int failed_groups = 0;

    group_anti_rollback();
    group_select();
    group_symmetry();
    group_set_mark();
    group_transition();
    group_power_loss();

    printf("\n");
    for (i = 0; i < GROUP_COUNT; i++) {
        const char *verdict = group_failures[i] == 0 ? "PASS" : "FAIL";
        printf("%s  %-42s %3d checks\n", verdict, group_names[i],
               group_checks[i]);
        if (group_failures[i] != 0) {
            failed_groups++;
        }
    }
    printf("\n%d checks, %d failures, %d groups, %d group failures\n", checks,
           failures, (int)GROUP_COUNT, failed_groups);
    return failures == 0 ? 0 : 1;
}
