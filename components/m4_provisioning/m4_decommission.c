// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 KEY5 decommission planner. See m4_decommission.h and
// docs/M4-PROVISIONING.md section 5.4.

#include "m4_decommission.h"

#include <string.h>

#include "m4_generation.h"

static const char marker_half[M4_DECOM_MARKER_HALF] = {
    'M', '4', 'D', 'E', 'C', 'O', 'M', 'M',
    'I', 'S', 'S', 'I', 'O', 'N', 'E', 'D',
};

const char *m4_decom_erase_name(m4_decom_erase_t target)
{
    switch (target) {
    case M4_DECOM_ERASE_KEYS:
        return "erase the m4keys partition";
    case M4_DECOM_ERASE_DS:
        return "erase the m4ds partition";
    case M4_DECOM_ERASE_NVS:
        return "erase the NVS floor record";
    case M4_DECOM_ERASE_MODELS:
        return "erase the model packages";
    case M4_DECOM_ERASE_COUNT:
        break;
    }
    return "unknown erase target";
}

const char *m4_key5_class_name(m4_key5_class_t klass)
{
    switch (klass) {
    case M4_KEY5_ABSENT:
        return "absent";
    case M4_KEY5_UNFROZEN:
        return "unfrozen";
    case M4_KEY5_MARKED:
        return "marked";
    case M4_KEY5_FOREIGN:
        return "foreign";
    case M4_KEY5_UNREADABLE:
        return "unreadable";
    }
    return "unknown";
}

const char *m4_decom_state_name(m4_decom_state_t state)
{
    switch (state) {
    case M4_DECOM_BLOCKED:
        return "BLOCKED";
    case M4_DECOM_ALREADY:
        return "ALREADY";
    case M4_DECOM_ADVANCE:
        return "ADVANCE";
    case M4_DECOM_MARKER:
        return "MARKER";
    case M4_DECOM_FREEZE:
        return "FREEZE";
    case M4_DECOM_ERASE:
        return "ERASE";
    case M4_DECOM_QUARANTINE:
        return "QUARANTINE";
    }
    return "UNKNOWN";
}

void m4_decom_marker_bytes(uint8_t out[M4_DECOM_MARKER_BYTES])
{
    if (out == NULL) {
        return;
    }
    memcpy(out, marker_half, M4_DECOM_MARKER_HALF);
    memcpy(out + M4_DECOM_MARKER_HALF, marker_half, M4_DECOM_MARKER_HALF);
}

bool m4_decom_marker_matches(const uint8_t data[M4_DECOM_MARKER_BYTES])
{
    uint8_t expect[M4_DECOM_MARKER_BYTES];

    if (data == NULL) {
        return false;
    }
    m4_decom_marker_bytes(expect);
    return memcmp(data, expect, M4_DECOM_MARKER_BYTES) == 0;
}

bool m4_decom_block_is_zero(const uint8_t data[M4_DECOM_MARKER_BYTES])
{
    size_t i;

    if (data == NULL) {
        return false;
    }
    for (i = 0; i < M4_DECOM_MARKER_BYTES; i++) {
        if (data[i] != 0) {
            return false;
        }
    }
    return true;
}

m4_key5_class_t m4_decom_classify(const m4_key5_state_t *key5)
{
    if (key5 == NULL) {
        return M4_KEY5_UNREADABLE;
    }
    if (!key5->read_ok || key5->rd_dis_set) {
        return M4_KEY5_UNREADABLE;
    }
    if (key5->wr_dis_set) {
        return M4_KEY5_MARKED;
    }
    if (m4_decom_marker_matches(key5->data)) {
        return M4_KEY5_UNFROZEN;
    }
    if (m4_decom_block_is_zero(key5->data)) {
        return M4_KEY5_ABSENT;
    }
    return M4_KEY5_FOREIGN;
}

bool m4_decom_key_ops_permitted(const m4_key5_state_t *key5)
{
    return m4_decom_classify(key5) == M4_KEY5_ABSENT;
}

void m4_decom_advance_plan(uint16_t secure_version_raw,
                           unsigned firmware_secure_version,
                           m4_decom_advance_t *plan)
{
    m4_anchor_t anchor;
    uint16_t mask;

    if (plan == NULL) {
        return;
    }
    memset(plan, 0, sizeof(*plan));
    plan->target_g = M4_DECOM_TERMINAL_G;
    plan->can_advance = firmware_secure_version == M4_DECOM_TERMINAL_G;

    m4_anchor_decode(secure_version_raw, &anchor);
    if (anchor.prefix) {
        if (anchor.g >= M4_DECOM_TERMINAL_G) {
            plan->needs_advance = false;
            plan->advance_mask = 0;
            return;
        }
        plan->needs_advance = true;
        // Every bit from the current generation up to bit 15 is still zero.
        mask = (uint16_t)(((1u << M4_DECOM_TERMINAL_G) - 1u) &
                          ~((1u << anchor.g) - 1u));
        plan->advance_mask = mask;
        return;
    }

    // A non-prefix field keeps its holes. Completing to the terminal target
    // writes every zero bit, which is exactly what the section 5.1 repair does
    // with staged_target = 16.
    plan->needs_advance = true;
    plan->advance_mask = (uint16_t)(~secure_version_raw);
}

m4_decom_state_t m4_decom_plan(const m4_decom_input_t *input,
                               m4_decom_plan_t *plan)
{
    bool purpose_ok;

    if (plan == NULL) {
        return M4_DECOM_BLOCKED;
    }
    memset(plan, 0, sizeof(*plan));
    plan->why = "";

    if (input == NULL) {
        plan->state = M4_DECOM_BLOCKED;
        plan->why = "input is missing";
        return plan->state;
    }

    plan->key5 = m4_decom_classify(&input->key5);
    m4_decom_advance_plan(input->secure_version_raw,
                          input->firmware_secure_version, &plan->advance);

    switch (plan->key5) {
    case M4_KEY5_UNREADABLE:
    case M4_KEY5_MARKED:
    case M4_KEY5_FOREIGN:
        // Any non-zero block, read error or set bit 28 is already
        // decommissioned. Residual erasure is still reported so the station
        // can scrub an earlier snapshot.
        plan->state = M4_DECOM_ALREADY;
        plan->decommissioned = true;
        plan->need_erase = true;
        plan->why = "the KEY5 marker is present or unreadable";
        return plan->state;

    case M4_KEY5_UNFROZEN:
        // The marker is written but WR_DIS.BLOCK_KEY5 is still clear.
        if (input->last_marker_write_failed && input->last_freeze_failed) {
            plan->state = M4_DECOM_QUARANTINE;
            plan->quarantine = true;
            plan->decommissioned = true;
            plan->why = "the marker write and the freeze both failed";
            return plan->state;
        }
        if (input->last_freeze_failed && input->freeze_attempts >= 2) {
            plan->state = M4_DECOM_QUARANTINE;
            plan->quarantine = true;
            plan->decommissioned = true;
            plan->why = "the freeze failed twice";
            return plan->state;
        }
        if (!input->caps.key5_freeze) {
            plan->state = M4_DECOM_BLOCKED;
            plan->decommissioned = true;
            plan->why = "the KEY5 freeze adapter is disabled";
            return plan->state;
        }
        plan->state = M4_DECOM_FREEZE;
        plan->need_freeze = true;
        plan->retry = input->last_freeze_failed;
        plan->decommissioned = true;
        plan->why = "the marker is written but not frozen";
        return plan->state;

    case M4_KEY5_ABSENT:
        break;
    }

    // The block is blank. Only a healthy, USER-purpose, purpose-locked block
    // may receive the marker.
    purpose_ok = input->key5.read_ok && input->key5.purpose_user &&
                 input->key5.purpose_wr_protected && !input->key5.rd_dis_set;
    if (!purpose_ok) {
        plan->state = M4_DECOM_BLOCKED;
        plan->why =
            "KEY5 is not a readable, USER-purpose, write-protected block";
        return plan->state;
    }

    // A failed marker write and a failed freeze quarantine the device: the
    // marker state is ambiguous and it must not return to service.
    if (input->last_marker_write_failed && input->last_freeze_failed) {
        plan->state = M4_DECOM_QUARANTINE;
        plan->quarantine = true;
        plan->why = "the marker write and the freeze both failed";
        return plan->state;
    }
    if (input->last_marker_write_failed && input->marker_attempts >= 2) {
        plan->state = M4_DECOM_QUARANTINE;
        plan->quarantine = true;
        plan->why = "the marker write failed twice";
        return plan->state;
    }
    plan->retry = input->last_marker_write_failed;

    if (plan->advance.needs_advance) {
        if (!plan->advance.can_advance) {
            plan->state = M4_DECOM_BLOCKED;
            plan->why = "the image cannot advance SECURE_VERSION to 16";
            return plan->state;
        }
        if (!input->caps.terminal_advance) {
            plan->state = M4_DECOM_BLOCKED;
            plan->why = "the terminal advance adapter is disabled";
            return plan->state;
        }
        plan->state = M4_DECOM_ADVANCE;
        plan->why =
            "advance SECURE_VERSION to 16 before the marker";
        return plan->state;
    }

    if (!input->caps.key5_write) {
        plan->state = M4_DECOM_BLOCKED;
        plan->why = "the KEY5 write adapter is disabled";
        return plan->state;
    }
    plan->state = M4_DECOM_MARKER;
    plan->need_marker = true;
    plan->why = "write the 32-byte marker, then read it back";
    return plan->state;
}
