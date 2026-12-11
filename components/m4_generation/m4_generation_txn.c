// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 generation transaction and recovery state machine. See
// m4_generation_txn.h and docs/M4-PROVISIONING.md sections 5.1.1 and 5.3.

#include "m4_generation_txn.h"

#include <string.h>

// ------------------------------------------------------------- encoding -----

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xffffffffu));
    put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

void m4_floor_record_encode(const m4_floor_record_t *record, bool include_hmac,
                            uint8_t out[M4_FLOOR_RECORD_BYTES])
{
    uint8_t *p = out;

    memset(out, 0, M4_FLOOR_RECORD_BYTES);
    if (record == NULL) {
        return;
    }
    memcpy(p, record->magic, 4);
    p += 4;
    put_u16(p, record->record_version);
    p += 2;
    put_u16(p, record->flags);
    p += 2;
    memcpy(p, record->model_id, M4_MODEL_ID_BYTES);
    p += M4_MODEL_ID_BYTES;
    put_u32(p, record->model_version);
    p += 4;
    put_u32(p, record->security_generation);
    p += 4;
    put_u32(p, record->release_key_generation);
    p += 4;
    put_u64(p, record->counter);
    p += 8;
    memcpy(p, record->prev_hash, M4_HASH_BYTES);
    p += M4_HASH_BYTES;
    if (include_hmac) {
        memcpy(p, record->hmac, M4_HASH_BYTES);
    }
}

void m4_floor_record_decode(const uint8_t in[M4_FLOOR_RECORD_BYTES],
                            m4_floor_record_t *record)
{
    const uint8_t *p = in;

    if (record == NULL) {
        return;
    }
    memcpy(record->magic, p, 4);
    p += 4;
    record->record_version = get_u16(p);
    p += 2;
    record->flags = get_u16(p);
    p += 2;
    memcpy(record->model_id, p, M4_MODEL_ID_BYTES);
    p += M4_MODEL_ID_BYTES;
    record->model_version = get_u32(p);
    p += 4;
    record->security_generation = get_u32(p);
    p += 4;
    record->release_key_generation = get_u32(p);
    p += 4;
    record->counter = get_u64(p);
    p += 8;
    memcpy(record->prev_hash, p, M4_HASH_BYTES);
    p += M4_HASH_BYTES;
    memcpy(record->hmac, p, M4_HASH_BYTES);
}

const char *m4_txn_point_name(m4_txn_point_t point)
{
    switch (point) {
    case M4_TXN_POINT_PENDING_WRITTEN:
        return "pending-record-written";
    case M4_TXN_POINT_PENDING_VERIFIED:
        return "pending-record-verified";
    case M4_TXN_POINT_ADVANCE_REQUESTED:
        return "advance-requested";
    case M4_TXN_POINT_PARTIAL_BURN:
        return "partial-burn";
    case M4_TXN_POINT_READBACK_DONE:
        return "efuse-readback-done";
    case M4_TXN_POINT_NVS_COMMITTED:
        return "nvs-generation-committed";
    case M4_TXN_POINT_OTA_CONFIRMED:
        return "ota-confirmed";
    case M4_TXN_POINT_COUNT:
        break;
    }
    return "unknown";
}

const char *m4_boot_action_name(m4_boot_action_t action)
{
    switch (action) {
    case M4_BOOT_OK:
        return "OK";
    case M4_BOOT_NVS_LOSS:
        return "NVS_LOSS";
    case M4_BOOT_NEEDS_REPAIR:
        return "NEEDS_REPAIR";
    case M4_BOOT_NEEDS_ADVANCE:
        return "NEEDS_ADVANCE";
    case M4_BOOT_COMMIT_PENDING:
        return "COMMIT_PENDING";
    case M4_BOOT_RESELECT_OTA:
        return "RESELECT_OTA";
    case M4_BOOT_REJECT_FUTURE:
        return "REJECT_FUTURE";
    case M4_BOOT_ANCHOR_STALE:
        return "ANCHOR_STALE";
    case M4_BOOT_RELEASE_REVOKED:
        return "RELEASE_REVOKED";
    case M4_BOOT_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

const char *m4_adv_status_name(m4_adv_status_t status)
{
    switch (status) {
    case M4_ADV_COMPLETE:
        return "COMPLETE";
    case M4_ADV_NOOP:
        return "NOOP";
    case M4_ADV_POWER_LOST:
        return "POWER_LOST";
    case M4_ADV_PARTIAL:
        return "PARTIAL";
    case M4_ADV_DISABLED:
        return "DISABLED";
    case M4_ADV_REJECTED:
        return "REJECTED";
    }
    return "REJECTED";
}

// --------------------------------------------------------------- slots -----

typedef struct {
    bool valid;
    m4_floor_record_t record;
} m4_slot_t;

static void load_slots(const m4_gen_ops_t *ops, m4_slot_t slots[M4_FLOOR_SLOTS])
{
    unsigned i;

    for (i = 0; i < M4_FLOOR_SLOTS; i++) {
        m4_floor_record_t record;

        memset(&record, 0, sizeof(record));
        slots[i].valid = false;
        memset(&slots[i].record, 0, sizeof(slots[i].record));
        if (ops->read_slot == NULL || !ops->read_slot(ops->ctx, i, &record)) {
            continue;
        }
        slots[i].record = record;
        if (memcmp(record.magic, "M4FL", 4) != 0 ||
            record.record_version != M4_FLOOR_RECORD_VERSION ||
            (record.flags & ~(M4_FLOOR_FLAG_ACTIVE | M4_FLOOR_FLAG_PENDING)) !=
                0 ||
            ops->verify_record == NULL ||
            !ops->verify_record(ops->ctx, &record)) {
            continue;
        }
        {
            m4_floor_fields_t fields;

            fields.model_version = record.model_version;
            fields.security_generation = record.security_generation;
            fields.release_key_generation = record.release_key_generation;
            fields.anchor_advance_pending =
                (record.flags & M4_FLOOR_FLAG_PENDING) != 0;
            if (m4_floor_fields_validate(&fields, NULL) != M4_GEN_PASS) {
                continue;
            }
        }
        slots[i].valid = true;
    }
}

static m4_gen_status_t select_slot(const m4_gen_ops_t *ops,
                                   const m4_slot_t slots[M4_FLOOR_SLOTS],
                                   int *index, const char **why)
{
    int a = -1;
    int b = -1;
    int hi;
    int lo;

    *index = -1;
    if (slots[0].valid) {
        a = 0;
    }
    if (slots[1].valid) {
        b = 1;
    }
    if (a < 0 && b < 0) {
        return M4_GEN_PASS;
    }
    if (a < 0) {
        *index = b;
        return M4_GEN_PASS;
    }
    if (b < 0) {
        *index = a;
        return M4_GEN_PASS;
    }

    if (slots[0].record.counter == slots[1].record.counter) {
        bool active0 =
            (slots[0].record.flags & M4_FLOOR_FLAG_ACTIVE) != 0;
        bool active1 =
            (slots[1].record.flags & M4_FLOOR_FLAG_ACTIVE) != 0;

        if (active0 == active1) {
            if (why != NULL) {
                *why = "two slots share a counter and cannot be ordered";
            }
            return M4_GEN_BLOCKED;
        }
        *index = active0 ? 0 : 1;
        return M4_GEN_PASS;
    }

    hi = slots[0].record.counter > slots[1].record.counter ? 0 : 1;
    lo = hi == 0 ? 1 : 0;
    if (slots[hi].record.counter == slots[lo].record.counter + 1u) {
        uint8_t digest[M4_HASH_BYTES];

        if (ops->hash_record == NULL ||
            !ops->hash_record(ops->ctx, &slots[lo].record, true, digest)) {
            if (why != NULL) {
                *why = "cannot hash the lower NVS slot";
            }
            return M4_GEN_BLOCKED;
        }
        if (memcmp(digest, slots[hi].record.prev_hash, M4_HASH_BYTES) != 0) {
            if (why != NULL) {
                *why = "mixed NVS pair: prev_hash does not match the other slot";
            }
            return M4_GEN_BLOCKED;
        }
    }
    *index = hi;
    return M4_GEN_PASS;
}

static unsigned highest_pending(const m4_slot_t slots[M4_FLOOR_SLOTS],
                                bool *found)
{
    unsigned best = 0;
    uint64_t best_counter = 0;
    unsigned i;

    *found = false;
    for (i = 0; i < M4_FLOOR_SLOTS; i++) {
        if (!slots[i].valid ||
            (slots[i].record.flags & M4_FLOOR_FLAG_PENDING) == 0) {
            continue;
        }
        if (!*found || slots[i].record.counter >= best_counter) {
            best = slots[i].record.security_generation;
            best_counter = slots[i].record.counter;
            *found = true;
        }
    }
    return best;
}

static void record_template(m4_floor_record_t *record,
                            const m4_floor_record_t *base, unsigned generation,
                            uint32_t model_version, bool pending)
{
    memset(record, 0, sizeof(*record));
    record->magic[0] = M4_FLOOR_MAGIC0;
    record->magic[1] = M4_FLOOR_MAGIC1;
    record->magic[2] = M4_FLOOR_MAGIC2;
    record->magic[3] = M4_FLOOR_MAGIC3;
    record->record_version = M4_FLOOR_RECORD_VERSION;
    record->flags = pending ? M4_FLOOR_FLAG_PENDING : M4_FLOOR_FLAG_ACTIVE;
    if (base != NULL) {
        memcpy(record->model_id, base->model_id, M4_MODEL_ID_BYTES);
        record->counter = base->counter + 1u;
    } else {
        record->counter = 1u;
    }
    record->model_version = model_version;
    record->security_generation = generation;
    record->release_key_generation = generation;
}

static bool write_record(const m4_gen_ops_t *ops, unsigned slot,
                         m4_floor_record_t *record)
{
    if (ops->write_slot == NULL || ops->seal_record == NULL) {
        return false;
    }
    if (!ops->seal_record(ops->ctx, record)) {
        return false;
    }
    return ops->write_slot(ops->ctx, slot, record);
}

static bool verify_written(const m4_gen_ops_t *ops, unsigned slot,
                           const m4_floor_record_t *record)
{
    m4_floor_record_t readback;

    memset(&readback, 0, sizeof(readback));
    if (ops->read_slot == NULL || !ops->read_slot(ops->ctx, slot, &readback)) {
        return false;
    }
    if (memcmp(readback.magic, "M4FL", 4) != 0 ||
        readback.record_version != M4_FLOOR_RECORD_VERSION ||
        readback.counter != record->counter ||
        readback.model_version != record->model_version ||
        readback.security_generation != record->security_generation ||
        readback.release_key_generation != record->release_key_generation ||
        readback.flags != record->flags ||
        memcmp(readback.model_id, record->model_id, M4_MODEL_ID_BYTES) != 0 ||
        memcmp(readback.prev_hash, record->prev_hash, M4_HASH_BYTES) != 0) {
        return false;
    }
    return ops->verify_record != NULL &&
           ops->verify_record(ops->ctx, &readback);
}

static bool write_and_verify(const m4_gen_ops_t *ops, unsigned slot,
                             m4_floor_record_t *record)
{
    return write_record(ops, slot, record) &&
           verify_written(ops, slot, record);
}

static bool commit_pending(const m4_gen_ops_t *ops, unsigned slot,
                           m4_floor_record_t *record)
{
    record->flags &= (uint16_t)~M4_FLOOR_FLAG_PENDING;
    record->flags |= M4_FLOOR_FLAG_ACTIVE;
    return write_and_verify(ops, slot, record);
}

static bool write_base_record(const m4_gen_ops_t *ops, unsigned slot,
                              const m4_floor_record_t *base,
                              unsigned generation)
{
    m4_floor_record_t record;
    uint8_t digest[M4_HASH_BYTES];
    uint32_t floor = m4_generation_floor(generation, NULL);

    record_template(&record, base, generation, floor, false);
    if (base != NULL) {
        if (ops->hash_record == NULL ||
            !ops->hash_record(ops->ctx, base, true, digest)) {
            return false;
        }
        memcpy(record.prev_hash, digest, M4_HASH_BYTES);
    }
    return write_and_verify(ops, slot, &record);
}

// --------------------------------------------------------------- boot ------

m4_gen_status_t m4_txn_boot(const m4_gen_ops_t *ops,
                            unsigned firmware_secure_version,
                            m4_boot_decision_t *decision)
{
    m4_slot_t slots[M4_FLOOR_SLOTS];
    m4_anchor_t anchor;
    uint16_t raw = 0;
    bool have_pending;
    unsigned pending_target;
    unsigned generation;
    uint32_t floor;
    int index = -1;
    const char *why = NULL;
    m4_gen_status_t status;

    if (decision == NULL) {
        return M4_GEN_BLOCKED;
    }
    memset(decision, 0, sizeof(*decision));
    decision->action = M4_BOOT_BLOCKED;
    decision->why = "uninitialised";

    if (ops == NULL || ops->read_anchor == NULL || ops->read_slot == NULL ||
        ops->verify_record == NULL) {
        decision->why = "missing read operations";
        return M4_GEN_BLOCKED;
    }
    if (!ops->read_anchor(ops->ctx, &raw)) {
        decision->why = "SECURE_VERSION is unreadable";
        return M4_GEN_BLOCKED;
    }

    load_slots(ops, slots);
    pending_target = highest_pending(slots, &have_pending);

    m4_anchor_decode(raw, &anchor);
    if (!anchor.prefix) {
        m4_repair_plan_t plan;

        status = m4_anchor_repair_plan(raw, have_pending ? pending_target : 0,
                                       firmware_secure_version, &plan);
        decision->needs_repair = true;
        decision->anchor_advance_pending = have_pending;
        decision->repair_generation = plan.repair_g;
        decision->repair_mask = plan.repair_mask;
        decision->generation = plan.repair_g;
        decision->anchor_floor = m4_generation_floor(plan.repair_g, NULL);
        decision->floor = decision->anchor_floor;
        if (status != M4_GEN_PASS || !plan.can_repair) {
            decision->action = M4_BOOT_BLOCKED;
            decision->why = "SECURE_VERSION is not a prefix and cannot be repaired";
            return M4_GEN_BLOCKED;
        }
        decision->action = M4_BOOT_NEEDS_REPAIR;
        decision->why = "SECURE_VERSION is not a unary prefix; repair required";
        return M4_GEN_PASS;
    }

    generation = anchor.popcount;
    floor = m4_generation_floor(generation, NULL);
    decision->generation = generation;
    decision->anchor_floor = floor;
    decision->floor = floor;
    decision->anchor_advance_pending = have_pending;

    status = select_slot(ops, slots, &index, &why);
    if (status != M4_GEN_PASS) {
        decision->action = M4_BOOT_BLOCKED;
        decision->why = why;
        return status;
    }
    if (index < 0) {
        decision->action = M4_BOOT_NVS_LOSS;
        decision->nvs_loss = true;
        decision->model_loadable = true;
        decision->floor = floor;
        decision->why = "no valid NVS slot; floor falls back to C(G)";
        return M4_GEN_PASS;
    }

    const m4_floor_record_t *record = &slots[index].record;
    if ((record->flags & M4_FLOOR_FLAG_PENDING) != 0) {
        if (generation >= record->security_generation) {
            if (record->security_generation < generation) {
                decision->action = M4_BOOT_COMMIT_PENDING;
                decision->floor = floor;
                decision->model_loadable = false;
                decision->release_revoked = true;
                decision->why =
                    "pending record is behind the anchor; a base record is required";
                return M4_GEN_PASS;
            }
            decision->action = M4_BOOT_COMMIT_PENDING;
            decision->floor = record->model_version > floor
                                  ? record->model_version
                                  : floor;
            if (record->model_version >= floor + M4_VERSIONS_PER_GENERATION) {
                decision->action = M4_BOOT_ANCHOR_STALE;
                decision->anchor_stale = true;
                decision->model_loadable = false;
                decision->why =
                    "pending record model is at or above C(G) + 1024";
                return M4_GEN_PASS;
            }
            decision->model_loadable = true;
            decision->why = "anchor reached the pending target; clear the flag";
            return M4_GEN_PASS;
        }

        generation = record->security_generation;
        floor = m4_generation_floor(generation, NULL);
        decision->generation = generation;
        decision->anchor_floor = floor;
        decision->floor =
            record->model_version > floor ? record->model_version : floor;
        decision->model_loadable = false;
        if (firmware_secure_version >= generation) {
            decision->action = M4_BOOT_NEEDS_ADVANCE;
            decision->why =
                "pending advance; running firmware supports the target";
        } else {
            decision->action = M4_BOOT_RESELECT_OTA;
            decision->why =
                "pending advance; running firmware is below the target";
        }
        return M4_GEN_PASS;
    }

    if (record->security_generation > generation) {
        decision->action = M4_BOOT_REJECT_FUTURE;
        decision->floor = floor;
        decision->model_loadable = false;
        decision->why =
            "record generation is ahead of SECURE_VERSION; rejecting";
        return M4_GEN_PASS;
    }

    if (record->model_version >=
        floor + M4_VERSIONS_PER_GENERATION) {
        decision->action = M4_BOOT_ANCHOR_STALE;
        decision->anchor_stale = true;
        decision->floor = record->model_version;
        decision->model_loadable = false;
        decision->why =
            "record model_version is at or above C(G) + 1024; anchor stale";
        return M4_GEN_PASS;
    }

    if (record->model_version > floor) {
        decision->floor = record->model_version;
    } else {
        decision->floor = floor;
    }
    if (decision->floor > M4_MODEL_CAP) {
        decision->action = M4_BOOT_BLOCKED;
        decision->model_loadable = false;
        decision->why = "effective floor is above the 16384 cap";
        return M4_GEN_BLOCKED;
    }

    if (record->release_key_generation < generation) {
        decision->action = M4_BOOT_RELEASE_REVOKED;
        decision->release_revoked = true;
        decision->model_loadable = false;
        decision->why = "release generation is below G; the release is revoked";
        return M4_GEN_PASS;
    }
    if (record->release_key_generation > generation) {
        decision->action = M4_BOOT_BLOCKED;
        decision->model_loadable = false;
        decision->why =
            "release generation is ahead of the anchor but no advance is pending";
        return M4_GEN_BLOCKED;
    }

    decision->action = M4_BOOT_OK;
    decision->model_loadable = true;
    decision->why = "committed record is consistent with the anchor";
    return M4_GEN_PASS;
}

// ------------------------------------------------------------- advance -----

m4_adv_status_t m4_txn_advance(const m4_gen_ops_t *ops, unsigned target_g,
                               uint32_t target_model,
                               unsigned firmware_secure_version,
                               m4_advance_result_t *result)
{
    m4_slot_t slots[M4_FLOOR_SLOTS];
    m4_anchor_t anchor;
    m4_floor_record_t pending;
    uint16_t raw = 0;
    unsigned start_g;
    unsigned pending_slot = 0;
    bool need_burn;
    bool have_pending = false;
    bool staged = false;
    int index = -1;
    const char *why = NULL;
    m4_gen_status_t status;

    if (result == NULL) {
        return M4_ADV_REJECTED;
    }
    memset(result, 0, sizeof(*result));
    result->status = M4_ADV_REJECTED;
    result->target_g = target_g;
    result->why = "";

    if (ops == NULL || ops->read_anchor == NULL || ops->read_slot == NULL ||
        ops->write_slot == NULL || ops->verify_record == NULL ||
        ops->hash_record == NULL || ops->seal_record == NULL) {
        result->why = "missing operations";
        return M4_ADV_REJECTED;
    }
    if (!ops->read_anchor(ops->ctx, &raw)) {
        result->why = "SECURE_VERSION is unreadable";
        return M4_ADV_REJECTED;
    }
    m4_anchor_decode(raw, &anchor);
    if (!anchor.prefix) {
        m4_repair_plan_t plan;

        status = m4_anchor_repair_plan(raw, target_g,
                                       firmware_secure_version, &plan);
        if (status != M4_GEN_PASS || !plan.can_repair ||
            ops->burn_anchor == NULL) {
            result->why = "anchor is not a prefix and cannot be repaired now";
            return M4_ADV_REJECTED;
        }
        if (!ops->burn_anchor(ops->ctx, plan.repair_g)) {
            result->why = "anchor repair burn failed";
            return M4_ADV_REJECTED;
        }
        if (!ops->read_anchor(ops->ctx, &raw)) {
            result->partial_burn = true;
            result->why = "anchor readback failed after repair";
            return M4_ADV_PARTIAL;
        }
        m4_anchor_decode(raw, &anchor);
        if (!anchor.prefix || anchor.popcount < plan.repair_g) {
            result->partial_burn = true;
            result->why = "anchor repair did not complete the prefix";
            return M4_ADV_PARTIAL;
        }
    }
    start_g = anchor.popcount;
    result->start_g = start_g;

    if (target_g > M4_MAX_GENERATION) {
        result->why = "target generation above 16; refusing to advance";
        return M4_ADV_REJECTED;
    }
    if (target_g < start_g) {
        result->why = "refusing to lower the generation";
        return M4_ADV_REJECTED;
    }
    status = m4_model_floor_check(target_g, target_model, &why);
    if (status != M4_GEN_PASS) {
        result->why = why;
        return M4_ADV_REJECTED;
    }
    if (firmware_secure_version < target_g) {
        result->why = "running firmware secure_version is below the target";
        return M4_ADV_REJECTED;
    }

    load_slots(ops, slots);
    status = select_slot(ops, slots, &index, &why);
    if (status != M4_GEN_PASS) {
        result->why = why;
        return M4_ADV_REJECTED;
    }

    // Reuse a pending record that already names this target and model.
    {
        unsigned i;

        for (i = 0; i < M4_FLOOR_SLOTS; i++) {
            if (slots[i].valid &&
                (slots[i].record.flags & M4_FLOOR_FLAG_PENDING) != 0 &&
                slots[i].record.security_generation == target_g &&
                slots[i].record.model_version == target_model) {
                pending = slots[i].record;
                pending_slot = i;
                have_pending = true;
                staged = true;
                break;
            }
        }
    }

    need_burn = start_g < target_g;
    if (!need_burn && !have_pending) {
        result->status = M4_ADV_NOOP;
        result->start_g = start_g;
        result->why = "target generation already reached";
        return M4_ADV_NOOP;
    }
    if (need_burn && ops->burn_anchor == NULL) {
        result->status = M4_ADV_DISABLED;
        result->why = "generation advancement is disabled on this platform";
        return M4_ADV_DISABLED;
    }

    if (!have_pending) {
        m4_floor_record_t *base = index >= 0 ? &slots[index].record : NULL;
        uint8_t digest[M4_HASH_BYTES];

        pending_slot = index == 0 ? 1u : 0u;
        record_template(&pending, base, target_g, target_model, true);
        if (base != NULL &&
            !ops->hash_record(ops->ctx, base, true, digest)) {
            result->why = "cannot hash the active NVS record";
            return M4_ADV_REJECTED;
        }
        if (base != NULL) {
            memcpy(pending.prev_hash, digest, M4_HASH_BYTES);
        }
        if (!write_record(ops, pending_slot, &pending)) {
            result->why = "pending record write failed";
            return M4_ADV_REJECTED;
        }
        staged = true;
    }
    result->staged = staged;

    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_PENDING_WRITTEN)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost after writing the pending record";
        return M4_ADV_POWER_LOST;
    }
    if (!verify_written(ops, pending_slot, &pending)) {
        result->why = "pending record readback verification failed";
        return M4_ADV_REJECTED;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_PENDING_VERIFIED)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost after verifying the pending record";
        return M4_ADV_POWER_LOST;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_ADVANCE_REQUESTED)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost before the SECURE_VERSION burn";
        return M4_ADV_POWER_LOST;
    }

    if (need_burn) {
        if (!ops->burn_anchor(ops->ctx, target_g)) {
            result->why = "SECURE_VERSION burn failed";
            return M4_ADV_REJECTED;
        }
        result->burned = true;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_PARTIAL_BURN)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost during the SECURE_VERSION burn";
        return M4_ADV_POWER_LOST;
    }

    if (!ops->read_anchor(ops->ctx, &raw)) {
        result->partial_burn = true;
        result->why = "SECURE_VERSION readback failed after the burn";
        return M4_ADV_PARTIAL;
    }
    m4_anchor_decode(raw, &anchor);
    if (!anchor.prefix || anchor.popcount < target_g) {
        result->partial_burn = true;
        result->why = "SECURE_VERSION readback is a partial prefix";
        return M4_ADV_PARTIAL;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_READBACK_DONE)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost after the SECURE_VERSION readback";
        return M4_ADV_POWER_LOST;
    }

    if (!commit_pending(ops, pending_slot, &pending)) {
        result->why = "NVS commit write or readback failed";
        return M4_ADV_REJECTED;
    }
    result->committed = true;
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_NVS_COMMITTED)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost after committing the NVS generation";
        return M4_ADV_POWER_LOST;
    }

    if (ops->ota_confirm != NULL) {
        if (!ops->ota_confirm(ops->ctx)) {
            result->why = "OTA confirmation failed";
            return M4_ADV_REJECTED;
        }
        result->ota_confirmed = true;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_TXN_POINT_OTA_CONFIRMED)) {
        result->status = M4_ADV_POWER_LOST;
        result->why = "power lost after OTA confirmation";
        return M4_ADV_POWER_LOST;
    }

    result->status = M4_ADV_COMPLETE;
    result->why = "generation advance committed";
    return M4_ADV_COMPLETE;
}

// -------------------------------------------------------------- resume -----

static void decision_blocked(m4_boot_decision_t *decision, const char *why)
{
    decision->action = M4_BOOT_BLOCKED;
    decision->model_loadable = false;
    decision->why = why;
}

m4_gen_status_t m4_txn_resume(const m4_gen_ops_t *ops,
                              unsigned firmware_secure_version,
                              m4_boot_decision_t *decision)
{
    m4_slot_t slots[M4_FLOOR_SLOTS];
    m4_anchor_t anchor;
    uint16_t raw = 0;
    unsigned generation;
    bool have_pending;
    unsigned pending_target;
    int index = -1;
    const char *why = NULL;
    m4_gen_status_t status;

    if (ops == NULL || decision == NULL) {
        return M4_GEN_BLOCKED;
    }
    memset(decision, 0, sizeof(*decision));
    decision->action = M4_BOOT_BLOCKED;
    decision->why = "resume failed";

    if (ops->read_anchor == NULL || ops->read_slot == NULL ||
        ops->verify_record == NULL) {
        decision_blocked(decision, "missing read operations");
        return M4_GEN_BLOCKED;
    }
    if (!ops->read_anchor(ops->ctx, &raw)) {
        decision_blocked(decision, "SECURE_VERSION is unreadable");
        return M4_GEN_BLOCKED;
    }

    load_slots(ops, slots);
    pending_target = highest_pending(slots, &have_pending);
    m4_anchor_decode(raw, &anchor);

    if (!anchor.prefix) {
        m4_repair_plan_t plan;

        status = m4_anchor_repair_plan(raw, have_pending ? pending_target : 0,
                                       firmware_secure_version, &plan);
        if (status != M4_GEN_PASS || !plan.can_repair) {
            decision_blocked(
                decision,
                "SECURE_VERSION is not a prefix and the firmware cannot repair it");
            return M4_GEN_BLOCKED;
        }
        if (ops->burn_anchor == NULL) {
            decision_blocked(
                decision,
                "SECURE_VERSION needs repair but advancement is disabled");
            return M4_GEN_BLOCKED;
        }
        if (!ops->burn_anchor(ops->ctx, plan.repair_g)) {
            decision_blocked(decision, "SECURE_VERSION repair burn failed");
            return M4_GEN_BLOCKED;
        }
        if (!ops->read_anchor(ops->ctx, &raw)) {
            decision_blocked(decision, "SECURE_VERSION readback failed");
            return M4_GEN_BLOCKED;
        }
        m4_anchor_decode(raw, &anchor);
        if (!anchor.prefix || anchor.popcount < plan.repair_g) {
            decision_blocked(decision,
                             "SECURE_VERSION repair did not complete the prefix");
            return M4_GEN_BLOCKED;
        }
    }

    generation = anchor.popcount;
    if (have_pending) {
        status = select_slot(ops, slots, &index, &why);
        if (status != M4_GEN_PASS || index < 0) {
            decision_blocked(decision,
                             why != NULL ? why : "cannot select the pending slot");
            return M4_GEN_BLOCKED;
        }
        if ((slots[index].record.flags & M4_FLOOR_FLAG_PENDING) != 0) {
            m4_floor_record_t pending = slots[index].record;

            if (pending.security_generation < generation) {
                if (!write_base_record(ops, (unsigned)index, &pending,
                                       generation)) {
                    decision_blocked(decision,
                                     "failed to rewrite a base record after NVS loss");
                    return M4_GEN_BLOCKED;
                }
            } else if (pending.security_generation == generation) {
                if (!commit_pending(ops, (unsigned)index, &pending)) {
                    decision_blocked(decision,
                                     "failed to commit the pending record");
                    return M4_GEN_BLOCKED;
                }
            } else {
                if (firmware_secure_version <
                    pending.security_generation) {
                    decision_blocked(
                        decision,
                        "pending generation is ahead of the running firmware");
                    return M4_GEN_BLOCKED;
                }
                if (ops->burn_anchor == NULL) {
                    decision_blocked(
                        decision,
                        "pending generation needs a burn but advancement is disabled");
                    return M4_GEN_BLOCKED;
                }
                if (!ops->burn_anchor(ops->ctx,
                                      pending.security_generation)) {
                    decision_blocked(decision,
                                     "pending SECURE_VERSION burn failed");
                    return M4_GEN_BLOCKED;
                }
                if (!ops->read_anchor(ops->ctx, &raw)) {
                    decision_blocked(decision,
                                     "SECURE_VERSION readback failed after resume");
                    return M4_GEN_BLOCKED;
                }
                m4_anchor_decode(raw, &anchor);
                if (!anchor.prefix ||
                    anchor.popcount < pending.security_generation) {
                    decision_blocked(decision,
                                     "resumed burn did not reach the target");
                    return M4_GEN_BLOCKED;
                }
                if (!commit_pending(ops, (unsigned)index, &pending)) {
                    decision_blocked(decision,
                                     "failed to commit the resumed record");
                    return M4_GEN_BLOCKED;
                }
            }
        }
    }

    if (ops->ota_confirm != NULL) {
        (void)ops->ota_confirm(ops->ctx);
    }
    return m4_txn_boot(ops, firmware_secure_version, decision);
}
