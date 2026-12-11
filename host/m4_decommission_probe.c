// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host fixture matrix for the KEY5 decommission planner.
//
// The probe links only the pure planner. It models the eFuse KEY5 block, the
// WR_DIS and RD_DIS bits and the capability gate in memory. No eFuse is read or
// written. The capability record is the disabled adapter: the current hardware
// reports every capability as false, and the fixture proves that this yields
// BLOCKED before any irreversible step.
//
// Usage:
//   m4_decommission_probe

#include "m4_decommission.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_MARKER = 0,
    GROUP_CLASSIFY,
    GROUP_KEY_OPS,
    GROUP_ADVANCE,
    GROUP_PLAN,
    GROUP_RETRY,
    GROUP_SEQUENCE,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Marker bytes and block predicates",
    "KEY5 classification",
    "Protected key operations",
    "Terminal advance plan",
    "Decommission plan and capability gate",
    "Retry and quarantine",
    "Ceremony sequence and power loss",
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

static m4_decom_caps_t caps_none(void)
{
    m4_decom_caps_t caps;

    memset(&caps, 0, sizeof(caps));
    return caps;
}

static m4_decom_caps_t caps_all(void)
{
    m4_decom_caps_t caps;

    caps.key5_write = true;
    caps.key5_freeze = true;
    caps.terminal_advance = true;
    return caps;
}

static m4_key5_state_t key5_blank(void)
{
    m4_key5_state_t key5;

    memset(&key5, 0, sizeof(key5));
    key5.read_ok = true;
    key5.purpose_user = true;
    key5.purpose_wr_protected = true;
    return key5;
}

static m4_key5_state_t key5_with_marker(bool frozen)
{
    m4_key5_state_t key5 = key5_blank();

    m4_decom_marker_bytes(key5.data);
    key5.wr_dis_set = frozen;
    return key5;
}

static m4_decom_input_t base_input(void)
{
    m4_decom_input_t in;

    memset(&in, 0, sizeof(in));
    in.key5 = key5_blank();
    in.caps = caps_all();
    in.secure_version_raw = 0xFFFFu;
    in.firmware_secure_version = M4_DECOM_TERMINAL_G;
    return in;
}

// ---------------------------------------------------------------- marker ---

static void group_marker(void)
{
    uint8_t magic[M4_DECOM_MARKER_BYTES];
    uint8_t zeros[M4_DECOM_MARKER_BYTES];
    uint8_t foreign[M4_DECOM_MARKER_BYTES];
    size_t i;

    begin_group(GROUP_MARKER);

    memset(magic, 0xAA, sizeof(magic));
    m4_decom_marker_bytes(magic);
    check(M4_DECOM_MARKER_BYTES == 32, "the marker is 32 bytes", NULL);
    check(M4_DECOM_MARKER_HALF == 16, "the marker half is 16 bytes", NULL);
    check(memcmp(magic, "M4DECOMMISSIONED", 16) == 0,
          "the first half is M4DECOMMISSIONED", NULL);
    check(memcmp(magic + 16, "M4DECOMMISSIONED", 16) == 0,
          "the second half repeats the string", NULL);
    for (i = 0; i < 32; i++) {
        if (magic[i] < 0x20u || magic[i] > 0x7Eu) {
            break;
        }
    }
    check(i == 32, "the marker is printable ASCII", NULL);
    check(m4_decom_marker_matches(magic), "the canonical marker matches", NULL);

    memset(zeros, 0, sizeof(zeros));
    check(m4_decom_block_is_zero(zeros), "an all-zero block is zero", NULL);
    check(!m4_decom_marker_matches(zeros), "an all-zero block is not marked",
          NULL);

    memcpy(foreign, magic, sizeof(foreign));
    foreign[31] ^= 0x01u;
    check(!m4_decom_marker_matches(foreign),
          "a one-bit marker change does not match", NULL);
    check(!m4_decom_block_is_zero(foreign), "a non-zero block is not zero",
          NULL);

    m4_decom_marker_bytes(NULL);
    check(!m4_decom_marker_matches(NULL), "a NULL block does not match", NULL);
    check(!m4_decom_block_is_zero(NULL), "a NULL block is not zero", NULL);
}

// -------------------------------------------------------------- classify ---

static void group_classify(void)
{
    m4_key5_state_t key5;
    uint8_t foreign[M4_DECOM_MARKER_BYTES];

    begin_group(GROUP_CLASSIFY);

    key5 = key5_blank();
    check(m4_decom_classify(&key5) == M4_KEY5_ABSENT, "a blank block is absent",
          NULL);

    key5 = key5_with_marker(false);
    check(m4_decom_classify(&key5) == M4_KEY5_UNFROZEN,
          "an unfrozen marker is unfrozen", NULL);

    key5 = key5_with_marker(true);
    check(m4_decom_classify(&key5) == M4_KEY5_MARKED,
          "a set WR_DIS bit is marked", NULL);

    key5 = key5_blank();
    key5.wr_dis_set = true;
    check(m4_decom_classify(&key5) == M4_KEY5_MARKED,
          "WR_DIS set on a zero block is marked", NULL);

    memset(foreign, 0x5A, sizeof(foreign));
    key5 = key5_blank();
    memcpy(key5.data, foreign, sizeof(foreign));
    check(m4_decom_classify(&key5) == M4_KEY5_FOREIGN,
          "a foreign non-zero block is foreign", NULL);

    key5 = key5_blank();
    key5.read_ok = false;
    check(m4_decom_classify(&key5) == M4_KEY5_UNREADABLE,
          "a read error is unreadable", NULL);

    key5 = key5_blank();
    key5.rd_dis_set = true;
    check(m4_decom_classify(&key5) == M4_KEY5_UNREADABLE,
          "RD_DIS set is unreadable", NULL);

    key5 = key5_with_marker(true);
    key5.rd_dis_set = true;
    check(m4_decom_classify(&key5) == M4_KEY5_UNREADABLE,
          "RD_DIS wins over the marker bytes", NULL);

    check(m4_decom_classify(NULL) == M4_KEY5_UNREADABLE,
          "a NULL observation is unreadable", NULL);

    check(strcmp(m4_key5_class_name(M4_KEY5_ABSENT), "absent") == 0,
          "the absent name is stable", NULL);
    check(strcmp(m4_key5_class_name(M4_KEY5_UNREADABLE), "unreadable") == 0,
          "the unreadable name is stable", NULL);
}

// --------------------------------------------------------------- key ops ---

static void group_key_ops(void)
{
    m4_key5_state_t key5;

    begin_group(GROUP_KEY_OPS);

    key5 = key5_blank();
    check(m4_decom_key_ops_permitted(&key5),
          "a blank block permits the protected operations", NULL);

    key5 = key5_with_marker(false);
    check(!m4_decom_key_ops_permitted(&key5),
          "an unfrozen marker refuses the protected operations", NULL);

    key5 = key5_with_marker(true);
    check(!m4_decom_key_ops_permitted(&key5),
          "a frozen marker refuses the protected operations", NULL);

    key5 = key5_blank();
    key5.rd_dis_set = true;
    check(!m4_decom_key_ops_permitted(&key5),
          "RD_DIS refuses the protected operations", NULL);

    key5 = key5_blank();
    key5.read_ok = false;
    check(!m4_decom_key_ops_permitted(&key5),
          "a read error refuses the protected operations", NULL);

    check(!m4_decom_key_ops_permitted(NULL),
          "a NULL observation refuses the protected operations", NULL);
}

// -------------------------------------------------------------- advance ----

static void group_advance(void)
{
    m4_decom_advance_t plan;

    begin_group(GROUP_ADVANCE);

    m4_decom_advance_plan(0x0000u, 16, &plan);
    check(plan.target_g == 16, "the target generation is 16", NULL);
    check(plan.can_advance, "a 16 image can advance from 0", NULL);
    check(plan.needs_advance, "raw 0 needs an advance", NULL);
    check(plan.advance_mask == 0xFFFFu, "raw 0 writes all 16 bits", NULL);

    m4_decom_advance_plan(0x0001u, 16, &plan);
    check(plan.advance_mask == 0xFFFEu, "G=1 writes bits 2..16", NULL);

    m4_decom_advance_plan(0x00FFu, 16, &plan);
    check(plan.advance_mask == 0xFF00u, "G=8 writes bits 9..16", NULL);

    m4_decom_advance_plan(0x7FFFu, 16, &plan);
    check(plan.advance_mask == 0x8000u, "G=15 writes the final bit", NULL);

    m4_decom_advance_plan(0xFFFFu, 16, &plan);
    check(!plan.needs_advance, "G=16 needs no advance", NULL);
    check(plan.advance_mask == 0, "G=16 writes no bits", NULL);

    m4_decom_advance_plan(0x8000u, 16, &plan);
    check(plan.needs_advance, "a non-prefix field needs repair", NULL);
    check(plan.advance_mask == 0x7FFFu,
          "a non-prefix field keeps its holes", NULL);

    m4_decom_advance_plan(0x0000u, 15, &plan);
    check(!plan.can_advance, "a 15 image cannot advance to 16", NULL);
    check(plan.needs_advance, "the mask is still reported", NULL);

    m4_decom_advance_plan(0x0000u, 17, &plan);
    check(!plan.can_advance, "a generation above 16 is not a valid image",
          NULL);

    m4_decom_advance_plan(0x1234u, 16, &plan);
    check(plan.advance_mask == (uint16_t)(~0x1234u),
          "an arbitrary hole pattern is completed", NULL);

    m4_decom_advance_plan(0x0000u, 16, NULL);
    ok("a NULL advance plan is ignored");
}

// ----------------------------------------------------------------- plan ----

static void group_plan(void)
{
    m4_decom_input_t in;
    m4_decom_plan_t plan;
    m4_decom_state_t state;

    begin_group(GROUP_PLAN);

    // The disabled adapter on the current hardware: every capability false.
    in = base_input();
    in.caps = caps_none();
    in.secure_version_raw = 0x0000u;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED,
          "a disabled adapter is BLOCKED before the advance", plan.why);
    check(!plan.need_marker && !plan.need_freeze && !plan.need_erase,
          "a blocked plan asks for no step", NULL);
    check(!plan.quarantine, "a blocked plan is not quarantined", NULL);
    check(strcmp(m4_decom_state_name(state), "BLOCKED") == 0,
          "the state name is BLOCKED", NULL);

    // All capabilities enabled, G=0: advance first.
    in = base_input();
    in.secure_version_raw = 0x0000u;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ADVANCE, "G=0 plans the terminal advance",
          plan.why);
    check(plan.advance.needs_advance && plan.advance.can_advance,
          "the advance is runnable", NULL);
    check(plan.advance.advance_mask == 0xFFFFu, "the advance mask is full",
          NULL);
    check(!plan.need_marker && !plan.need_freeze,
          "the advance comes before the marker", NULL);
    check(!plan.decommissioned, "G=0 is not yet decommissioned", NULL);

    // A 15 image cannot advance.
    in = base_input();
    in.secure_version_raw = 0x0000u;
    in.firmware_secure_version = 15;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED, "a 15 image is BLOCKED", plan.why);

    // G=16, all capabilities: write the marker.
    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_MARKER, "G=16 plans the marker", plan.why);
    check(plan.need_marker, "the marker step is requested", NULL);
    check(!plan.need_freeze, "the freeze is not yet requested", NULL);
    check(!plan.need_erase, "the erase comes after the freeze", NULL);

    // G=16 but the write adapter is disabled.
    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    in.caps.key5_write = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED,
          "a disabled KEY5 writer is BLOCKED at the marker", plan.why);

    // The terminal advance is disabled.
    in = base_input();
    in.secure_version_raw = 0x0000u;
    in.caps.terminal_advance = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED,
          "a disabled terminal advance is BLOCKED", plan.why);

    // An unfrozen marker: freeze.
    in = base_input();
    in.key5 = key5_with_marker(false);
    in.secure_version_raw = 0xFFFFu;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_FREEZE, "an unfrozen marker plans the freeze",
          plan.why);
    check(plan.need_freeze, "the freeze step is requested", NULL);
    check(plan.decommissioned, "an unfrozen marker is decommissioned", NULL);
    check(!plan.need_erase, "the erase waits for the freeze", NULL);

    // The freeze adapter is disabled.
    in = base_input();
    in.key5 = key5_with_marker(false);
    in.caps.key5_freeze = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED,
          "a disabled freezer is BLOCKED but still decommissioned", plan.why);
    check(plan.decommissioned, "the marker is authoritative when blocked",
          NULL);

    // A frozen marker: already decommissioned, erase the residue.
    in = base_input();
    in.key5 = key5_with_marker(true);
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY, "a frozen marker is already",
          plan.why);
    check(plan.decommissioned, "a frozen marker is decommissioned", NULL);
    check(plan.need_erase, "a frozen marker requests the erase", NULL);
    check(!plan.need_freeze && !plan.need_marker,
          "a frozen marker needs no burn", NULL);

    // A foreign block is treated as marked.
    in = base_input();
    memset(in.key5.data, 0x7E, sizeof(in.key5.data));
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY, "a foreign block is already", plan.why);
    check(plan.decommissioned, "a foreign block is decommissioned", NULL);

    // A read error is treated as marked.
    in = base_input();
    in.key5.read_ok = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY, "a read error is already", plan.why);

    // A zero block with WR_DIS set is marked.
    in = base_input();
    in.key5.wr_dis_set = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY, "a set bit 28 is already", plan.why);

    // Purpose preconditions.
    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    in.key5.purpose_user = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED, "a non-USER purpose is BLOCKED", plan.why);
    check(!plan.need_marker, "a non-USER purpose writes no marker", NULL);

    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    in.key5.purpose_wr_protected = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_BLOCKED,
          "an unlocked purpose is BLOCKED", plan.why);

    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    in.key5.read_ok = false;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY,
          "an unreadable block is already, not writable", plan.why);

    check(m4_decom_plan(NULL, &plan) == M4_DECOM_BLOCKED,
          "a NULL input is BLOCKED", NULL);
    check(m4_decom_plan(&in, NULL) == M4_DECOM_BLOCKED,
          "a NULL plan is BLOCKED", NULL);
}

// ---------------------------------------------------------------- retry ----

static void group_retry(void)
{
    m4_decom_input_t in;
    m4_decom_plan_t plan;
    m4_decom_state_t state;

    begin_group(GROUP_RETRY);

    // The first marker write failed; the block still reads zero and bit 28 is
    // clear, so one retry is allowed.
    in = base_input();
    in.secure_version_raw = 0xFFFFu;
    in.marker_attempts = 1;
    in.last_marker_write_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_MARKER, "a first failed write is retried",
          plan.why);
    check(plan.retry, "the plan is marked as a retry", NULL);

    // A second failed write is terminal.
    in.marker_attempts = 2;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_QUARANTINE, "a second failed write quarantines",
          plan.why);
    check(plan.quarantine, "the plan is quarantined", NULL);
    check(!plan.decommissioned,
          "a quarantined unwritten block is not marked", NULL);

    // A failed write and a failed freeze quarantine.
    in.marker_attempts = 1;
    in.last_freeze_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_QUARANTINE,
          "a failed write and freeze quarantine", plan.why);

    // An unfrozen marker whose freeze failed once is retried.
    in = base_input();
    in.key5 = key5_with_marker(false);
    in.freeze_attempts = 1;
    in.last_freeze_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_FREEZE, "a first failed freeze is retried",
          plan.why);
    check(plan.retry, "the freeze retry is marked", NULL);

    // A second failed freeze quarantines.
    in.freeze_attempts = 2;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_QUARANTINE,
          "a second failed freeze quarantines", plan.why);
    check(plan.decommissioned,
          "a quarantined unfrozen marker is decommissioned", NULL);

    // A successful write followed by a failed freeze is not a write failure.
    in = base_input();
    in.key5 = key5_with_marker(false);
    in.freeze_attempts = 1;
    in.last_marker_write_failed = false;
    in.last_freeze_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_FREEZE, "a clean write retries the freeze",
          plan.why);
}

// ------------------------------------------------------------- sequence ----

static void group_sequence(void)
{
    m4_decom_input_t in;
    m4_decom_plan_t plan;
    m4_decom_state_t state;
    unsigned steps = 0;

    begin_group(GROUP_SEQUENCE);

    in = base_input();
    in.secure_version_raw = 0x0000u;

    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ADVANCE, "step 1 is the terminal advance", NULL);
    steps++;

    // Power loss after the advance: the field is now a full prefix.
    in.secure_version_raw = 0xFFFFu;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_MARKER, "step 2 is the marker", NULL);
    steps++;

    // Power loss during the marker write: the block reads all zero and bit 28
    // is clear, so the write is retried once.
    in.marker_attempts = 1;
    in.last_marker_write_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_MARKER, "step 2 is retried once", NULL);
    check(plan.retry, "the retry is marked", NULL);

    // The retry succeeds.
    in.last_marker_write_failed = false;
    in.key5 = key5_with_marker(false);
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_FREEZE, "step 3 is the freeze", NULL);
    steps++;

    // Power loss during the freeze: an unfrozen marker is retried.
    in.freeze_attempts = 1;
    in.last_freeze_failed = true;
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_FREEZE, "step 3 is retried once", NULL);
    check(plan.retry, "the freeze retry is marked", NULL);

    // The freeze succeeds.
    in.last_freeze_failed = false;
    in.key5 = key5_with_marker(true);
    state = m4_decom_plan(&in, &plan);
    check(state == M4_DECOM_ALREADY, "step 4 is already decommissioned",
          NULL);
    check(plan.need_erase, "step 4 erases the residue", NULL);
    check(plan.decommissioned, "the marker is authoritative at the end", NULL);
    steps++;

    check(steps == 4, "the happy path has four planned steps", NULL);

    // Every protected operation is refused from the unfrozen marker onward.
    {
        m4_key5_state_t key5 = key5_with_marker(false);
        check(!m4_decom_key_ops_permitted(&key5),
              "the unfrozen marker refuses keys for good", NULL);
        key5 = key5_with_marker(true);
        check(!m4_decom_key_ops_permitted(&key5),
              "the frozen marker refuses keys for good", NULL);
    }

    // The erase order is fixed.
    check(strcmp(m4_decom_erase_name(M4_DECOM_ERASE_KEYS),
                 "erase the m4keys partition") == 0,
          "the first erase target is m4keys", NULL);
    check(strcmp(m4_decom_erase_name(M4_DECOM_ERASE_DS),
                 "erase the m4ds partition") == 0,
          "the second erase target is m4ds", NULL);
    check(strcmp(m4_decom_erase_name(M4_DECOM_ERASE_NVS),
                 "erase the NVS floor record") == 0,
          "the third erase target is NVS", NULL);
    check(strcmp(m4_decom_erase_name(M4_DECOM_ERASE_MODELS),
                 "erase the model packages") == 0,
          "the fourth erase target is models", NULL);
    check(strcmp(m4_decom_erase_name(M4_DECOM_ERASE_COUNT),
                 "unknown erase target") == 0,
          "the erase count is not a target", NULL);
}

// ------------------------------------------------------------------ main ---

int main(void)
{
    unsigned i;
    int failed_groups = 0;

    group_marker();
    group_classify();
    group_key_ops();
    group_advance();
    group_plan();
    group_retry();
    group_sequence();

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
