// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 provisioning state record and recovery. See
// m4_provisioning_state.h and docs/M4-PROVISIONING.md section 6.2.3.
//
// The module is pure. It owns the five-state provisioning lifecycle but never
// touches NVS, flash or eFuse. G and C always come from the caller, which reads
// the accepted M4-I2 anchor. The record only says where the identity is.

#include "m4_provisioning_state.h"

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

void m4_state_record_encode(const m4_state_record_t *record,
                            uint8_t out[M4_STATE_RECORD_BYTES])
{
    uint8_t *p = out;

    memset(out, 0, M4_STATE_RECORD_BYTES);
    if (record == NULL) {
        return;
    }
    memcpy(p, record->magic, 4);
    p += 4;
    put_u16(p, record->record_version);
    p += 2;
    put_u16(p, record->state);
    p += 2;
    put_u16(p, record->flags);
    p += 2;
    put_u16(p, record->reserved);
    p += 2;
    put_u32(p, record->security_generation);
    p += 4;
    put_u32(p, record->model_version);
    p += 4;
    put_u32(p, record->release_key_generation);
    p += 4;
    put_u64(p, record->counter);
    p += 8;
    memcpy(p, record->identity_digest, M4_STATE_IDENTITY_BYTES);
    p += M4_STATE_IDENTITY_BYTES;
    memcpy(p, record->prev_hash, M4_STATE_HASH_BYTES);
    p += M4_STATE_HASH_BYTES;
    memcpy(p, record->hmac, M4_STATE_HASH_BYTES);
}

void m4_state_record_decode(const uint8_t in[M4_STATE_RECORD_BYTES],
                            m4_state_record_t *record)
{
    const uint8_t *p = in;

    if (record == NULL) {
        return;
    }
    memset(record, 0, sizeof(*record));
    memcpy(record->magic, p, 4);
    p += 4;
    record->record_version = get_u16(p);
    p += 2;
    record->state = get_u16(p);
    p += 2;
    record->flags = get_u16(p);
    p += 2;
    record->reserved = get_u16(p);
    p += 2;
    record->security_generation = get_u32(p);
    p += 4;
    record->model_version = get_u32(p);
    p += 4;
    record->release_key_generation = get_u32(p);
    p += 4;
    record->counter = get_u64(p);
    p += 8;
    memcpy(record->identity_digest, p, M4_STATE_IDENTITY_BYTES);
    p += M4_STATE_IDENTITY_BYTES;
    memcpy(record->prev_hash, p, M4_STATE_HASH_BYTES);
    p += M4_STATE_HASH_BYTES;
    memcpy(record->hmac, p, M4_STATE_HASH_BYTES);
}

const char *m4_state_name(m4_state_t state)
{
    switch (state) {
    case M4_STATE_BLANK:
        return "blank";
    case M4_STATE_KEYS_READY:
        return "keys_ready";
    case M4_STATE_PROVISIONED:
        return "provisioned";
    case M4_STATE_PRODUCTION_PENDING:
        return "production_pending";
    case M4_STATE_PRODUCTION_ACTIVE:
        return "production_active";
    case M4_STATE_COUNT:
        break;
    }
    return "invalid";
}

const char *m4_state_action_name(m4_state_action_t action)
{
    switch (action) {
    case M4_STATE_ACTION_OK:
        return "OK";
    case M4_STATE_ACTION_ADOPT_IDENTITY:
        return "ADOPT_IDENTITY";
    case M4_STATE_ACTION_RETRY_TRANSITION:
        return "RETRY_TRANSITION";
    case M4_STATE_ACTION_PRODUCTION_ACTIVE:
        return "PRODUCTION_ACTIVE";
    case M4_STATE_ACTION_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

const char *m4_state_status_name(m4_state_status_t status)
{
    switch (status) {
    case M4_STATE_STATUS_PASS:
        return "PASS";
    case M4_STATE_STATUS_FAIL:
        return "FAIL";
    case M4_STATE_STATUS_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

const char *m4_state_point_name(m4_state_point_t point)
{
    switch (point) {
    case M4_STATE_POINT_PENDING_WRITTEN:
        return "state-record-written";
    case M4_STATE_POINT_PENDING_VERIFIED:
        return "state-record-verified";
    case M4_STATE_POINT_COMMITTED:
        return "state-record-committed";
    case M4_STATE_POINT_COUNT:
        break;
    }
    return "unknown";
}

// --------------------------------------------------------------- slots -----

typedef struct {
    bool valid;
    m4_state_record_t record;
} m4_state_slot_t;

static bool record_ranges_ok(const m4_state_record_t *record)
{
    if (record->state > M4_STATE_COUNT) {
        return false;
    }
    if ((record->flags & ~(M4_STATE_FLAG_ACTIVE | M4_STATE_FLAG_PENDING)) != 0) {
        return false;
    }
    if (record->reserved != 0) {
        return false;
    }
    if (record->security_generation > M4_MAX_GENERATION) {
        return false;
    }
    if (record->model_version > M4_MODEL_CAP) {
        return false;
    }
    if (record->release_key_generation > M4_MAX_GENERATION) {
        return false;
    }
    return true;
}

static void load_slots(const m4_state_ops_t *ops,
                       m4_state_slot_t slots[M4_STATE_SLOTS])
{
    unsigned i;

    for (i = 0; i < M4_STATE_SLOTS; i++) {
        m4_state_record_t record;

        memset(&record, 0, sizeof(record));
        slots[i].valid = false;
        memset(&slots[i].record, 0, sizeof(slots[i].record));
        if (ops->read_slot == NULL || !ops->read_slot(ops->ctx, i, &record)) {
            continue;
        }
        if (memcmp(record.magic, "M4ST", 4) != 0 ||
            record.record_version != M4_STATE_RECORD_VERSION ||
            record.state == M4_STATE_BLANK ||
            !record_ranges_ok(&record) ||
            ops->verify_record == NULL ||
            !ops->verify_record(ops->ctx, &record)) {
            continue;
        }
        slots[i].record = record;
        slots[i].valid = true;
    }
}

static m4_state_status_t select_slot(const m4_state_ops_t *ops,
                                     const m4_state_slot_t slots[M4_STATE_SLOTS],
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
        return M4_STATE_STATUS_PASS;
    }
    if (a < 0) {
        *index = b;
        return M4_STATE_STATUS_PASS;
    }
    if (b < 0) {
        *index = a;
        return M4_STATE_STATUS_PASS;
    }

    if (slots[0].record.counter == slots[1].record.counter) {
        bool active0 = (slots[0].record.flags & M4_STATE_FLAG_ACTIVE) != 0;
        bool active1 = (slots[1].record.flags & M4_STATE_FLAG_ACTIVE) != 0;

        if (active0 == active1) {
            if (why != NULL) {
                *why = "two state slots share a counter and cannot be ordered";
            }
            return M4_STATE_STATUS_BLOCKED;
        }
        *index = active0 ? 0 : 1;
        return M4_STATE_STATUS_PASS;
    }

    hi = slots[0].record.counter > slots[1].record.counter ? 0 : 1;
    lo = hi == 0 ? 1 : 0;
    if (slots[hi].record.counter == slots[lo].record.counter + 1u) {
        uint8_t digest[M4_STATE_HASH_BYTES];

        if (ops->hash_record == NULL ||
            !ops->hash_record(ops->ctx, &slots[lo].record, true, digest)) {
            if (why != NULL) {
                *why = "cannot hash the lower state slot";
            }
            return M4_STATE_STATUS_BLOCKED;
        }
        if (memcmp(digest, slots[hi].record.prev_hash,
                   M4_STATE_HASH_BYTES) != 0) {
            if (why != NULL) {
                *why = "mixed state pair: prev_hash does not match the other slot";
            }
            return M4_STATE_STATUS_BLOCKED;
        }
    }
    *index = hi;
    return M4_STATE_STATUS_PASS;
}

static bool identity_available(const m4_state_ops_t *ops, bool *present,
                               uint8_t digest[M4_STATE_IDENTITY_BYTES])
{
    unsigned i;
    bool nonzero = false;

    *present = false;
    memset(digest, 0, M4_STATE_IDENTITY_BYTES);
    if (ops->identity_present != NULL) {
        *present = ops->identity_present(ops->ctx);
    }
    if (!*present) {
        return true;
    }
    if (ops->identity_digest == NULL ||
        !ops->identity_digest(ops->ctx, digest)) {
        return false;
    }
    for (i = 0; i < M4_STATE_IDENTITY_BYTES; i++) {
        if (digest[i] != 0) {
            nonzero = true;
        }
    }
    return nonzero;
}

static m4_state_t slot_state(const m4_state_slot_t *slot)
{
    if (slot == NULL || !slot->valid) {
        return M4_STATE_BLANK;
    }
    return (m4_state_t)slot->record.state;
}

// ---------------------------------------------------------------- boot ------

m4_state_status_t m4_state_boot(const m4_state_ops_t *ops, uint32_t generation,
                                m4_state_decision_t *decision)
{
    m4_state_slot_t slots[M4_STATE_SLOTS];
    uint8_t identity_digest[M4_STATE_IDENTITY_BYTES];
    bool identity_present = false;
    bool identity_ok;
    int index = -1;
    const char *why = NULL;
    m4_state_status_t status;

    if (decision == NULL) {
        return M4_STATE_STATUS_BLOCKED;
    }
    memset(decision, 0, sizeof(*decision));
    decision->state = M4_STATE_BLANK;
    decision->why = "uninitialised";

    if (ops == NULL || ops->read_slot == NULL ||
        ops->verify_record == NULL) {
        decision->why = "missing read operations";
        return M4_STATE_STATUS_BLOCKED;
    }
    if (generation > M4_MAX_GENERATION) {
        decision->generation = generation;
        decision->why = "SECURE_VERSION generation is above 16";
        return M4_STATE_STATUS_BLOCKED;
    }

    identity_ok = identity_available(ops, &identity_present, identity_digest);
    load_slots(ops, slots);
    status = select_slot(ops, slots, &index, &why);
    if (status != M4_STATE_STATUS_PASS) {
        decision->identity_present = identity_present;
        decision->generation = generation;
        decision->floor = m4_generation_floor(generation, NULL);
        decision->production_retired = generation >= 1;
        decision->why = why;
        return status;
    }

    decision->generation = generation;
    decision->floor = m4_generation_floor(generation, NULL);
    decision->production_retired = generation >= 1;
    decision->identity_present = identity_present;

    if (index < 0) {
        // No durable state record.
        decision->state = M4_STATE_BLANK;
        decision->counter = 0;
        if (!identity_ok && identity_present) {
            decision->keys_allowed = false;
            decision->model_loadable = false;
            decision->why = "identity exists but its digest is unavailable";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (generation >= 1) {
            // SECURE_VERSION already retired provisioning. The production image
            // may run, but no key operation is permitted.
            decision->keys_allowed = false;
            decision->model_loadable = identity_present;
            decision->needs_state_repair = identity_present;
            decision->state = M4_STATE_PRODUCTION_PENDING;
            if (identity_present) {
                decision->why =
                    "G>=1 with no state record; repair to production_active";
                return M4_STATE_STATUS_PASS;
            }
            decision->why =
                "G>=1 with no state record and no committed identity";
            return M4_STATE_STATUS_BLOCKED;
        }
        // G=0. A durable identity means the state write was lost.
        decision->keys_allowed = true;
        decision->model_loadable = false;
        decision->needs_state_repair = identity_present;
        if (identity_present) {
            decision->why =
                "identity is durable but the state is blank; adopt to keys_ready";
        } else {
            decision->why = "blank device; write both records";
        }
        return M4_STATE_STATUS_PASS;
    }

    {
        const m4_state_record_t *record = &slots[index].record;

        decision->state = slot_state(&slots[index]);
        decision->counter = record->counter;

        if (record->security_generation > generation) {
            decision->keys_allowed = false;
            decision->model_loadable = false;
            decision->why =
                "state record generation is ahead of SECURE_VERSION";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (!identity_ok && identity_present) {
            decision->keys_allowed = false;
            decision->model_loadable = false;
            decision->why = "identity exists but its digest is unavailable";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (identity_present &&
            memcmp(identity_digest, record->identity_digest,
                   M4_STATE_IDENTITY_BYTES) != 0) {
            decision->keys_allowed = false;
            decision->model_loadable = false;
            decision->why =
                "committed identity does not match the state record";
            return M4_STATE_STATUS_BLOCKED;
        }

        if (decision->state == M4_STATE_BLANK) {
            decision->needs_state_repair = true;
            decision->keys_allowed = generation == 0;
            decision->model_loadable = generation >= 1;
            decision->why = "a written state record cannot be blank; repair";
            return M4_STATE_STATUS_PASS;
        }

        if (generation >= 1) {
            decision->keys_allowed = false;
            decision->model_loadable = true;
            if (decision->state == M4_STATE_PRODUCTION_ACTIVE) {
                decision->why = "production_active at G>=1; provisioning retired";
            } else {
                decision->needs_state_repair = true;
                decision->why =
                    "G>=1 but the state is behind production_active; repair";
            }
            return M4_STATE_STATUS_PASS;
        }

        // G=0: provisioning is still allowed.
        decision->keys_allowed = true;
        decision->model_loadable = false;
        if (decision->state == M4_STATE_PRODUCTION_ACTIVE) {
            decision->keys_allowed = false;
            decision->why =
                "production_active record at G=0 contradicts the eFuse";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (decision->state == M4_STATE_PROVISIONED ||
            decision->state == M4_STATE_PRODUCTION_PENDING) {
            decision->needs_ota_select = true;
        }
        decision->why = "state is consistent with G=0";
        return M4_STATE_STATUS_PASS;
    }
}

// ------------------------------------------------------------- advance -----

static void result_reset(m4_state_result_t *result)
{
    memset(result, 0, sizeof(*result));
    result->from_state = M4_STATE_BLANK;
    result->to_state = M4_STATE_BLANK;
    result->why = "";
}

static bool release_fields_ok(uint32_t model_version,
                              uint32_t release_key_generation)
{
    if (model_version > M4_MODEL_CAP) {
        return false;
    }
    if (release_key_generation > M4_MAX_GENERATION) {
        return false;
    }
    return release_key_generation == model_version / M4_VERSIONS_PER_GENERATION;
}

static bool record_hash(const m4_state_ops_t *ops,
                        const m4_state_record_t *record, bool include_hmac,
                        uint8_t out[M4_STATE_HASH_BYTES])
{
    return ops->hash_record != NULL &&
           ops->hash_record(ops->ctx, record, include_hmac, out);
}

static bool write_and_verify(const m4_state_ops_t *ops, unsigned slot,
                             m4_state_record_t *record)
{
    m4_state_record_t readback;

    if (ops->write_slot == NULL || ops->seal_record == NULL) {
        return false;
    }
    if (!ops->seal_record(ops->ctx, record)) {
        return false;
    }
    if (!ops->write_slot(ops->ctx, slot, record)) {
        return false;
    }
    memset(&readback, 0, sizeof(readback));
    if (ops->read_slot == NULL || !ops->read_slot(ops->ctx, slot, &readback)) {
        return false;
    }
    if (memcmp(readback.magic, "M4ST", 4) != 0 ||
        readback.record_version != M4_STATE_RECORD_VERSION ||
        readback.state != record->state ||
        readback.flags != record->flags ||
        readback.reserved != record->reserved ||
        readback.security_generation != record->security_generation ||
        readback.model_version != record->model_version ||
        readback.release_key_generation != record->release_key_generation ||
        readback.counter != record->counter ||
        memcmp(readback.identity_digest, record->identity_digest,
               M4_STATE_IDENTITY_BYTES) != 0 ||
        memcmp(readback.prev_hash, record->prev_hash,
               M4_STATE_HASH_BYTES) != 0) {
        return false;
    }
    return ops->verify_record != NULL &&
           ops->verify_record(ops->ctx, &readback);
}

static m4_state_status_t write_state(
    const m4_state_ops_t *ops, int index,
    const m4_state_slot_t slots[M4_STATE_SLOTS], m4_state_t target,
    uint32_t model_version, uint32_t release_key_generation,
    uint32_t generation, const uint8_t live_digest[M4_STATE_IDENTITY_BYTES],
    bool live_identity, m4_state_result_t *result)
{
    m4_state_record_t record;
    unsigned slot;

    memset(&record, 0, sizeof(record));
    record.magic[0] = M4_STATE_MAGIC0;
    record.magic[1] = M4_STATE_MAGIC1;
    record.magic[2] = M4_STATE_MAGIC2;
    record.magic[3] = M4_STATE_MAGIC3;
    record.record_version = M4_STATE_RECORD_VERSION;
    record.state = (uint16_t)target;
    record.flags = M4_STATE_FLAG_ACTIVE;
    record.reserved = 0;
    record.security_generation =
        target == M4_STATE_PRODUCTION_ACTIVE ? generation : 0;
    record.model_version = model_version;
    record.release_key_generation = release_key_generation;

    if (index >= 0) {
        uint8_t digest[M4_STATE_HASH_BYTES];

        record.counter = slots[index].record.counter + 1u;
        memcpy(record.identity_digest, slots[index].record.identity_digest,
               M4_STATE_IDENTITY_BYTES);
        if (target == M4_STATE_KEYS_READY) {
            memcpy(record.identity_digest, live_digest,
                   M4_STATE_IDENTITY_BYTES);
        }
        if (!record_hash(ops, &slots[index].record, true, digest)) {
            result->why = "cannot hash the active state record";
            return M4_STATE_STATUS_BLOCKED;
        }
        memcpy(record.prev_hash, digest, M4_STATE_HASH_BYTES);
        slot = index == 0 ? 1u : 0u;
    } else {
        record.counter = 1u;
        memcpy(record.identity_digest, live_digest,
               M4_STATE_IDENTITY_BYTES);
        slot = 0u;
    }
    (void)live_identity;

    if (!write_and_verify(ops, slot, &record)) {
        result->why = "state record write or readback failed";
        return M4_STATE_STATUS_FAIL;
    }
    result->staged = true;
    result->to_state = target;
    result->generation = generation;
    memcpy(result->identity_digest, record.identity_digest,
           M4_STATE_IDENTITY_BYTES);

    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_STATE_POINT_PENDING_WRITTEN)) {
        result->why = "power lost after writing the state record";
        return M4_STATE_STATUS_PASS;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_STATE_POINT_PENDING_VERIFIED)) {
        result->why = "power lost after verifying the state record";
        return M4_STATE_STATUS_PASS;
    }
    result->committed = true;
    result->repaired = index < 0 && target == M4_STATE_KEYS_READY &&
                       generation == 0;
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_STATE_POINT_COMMITTED)) {
        result->why = "power lost after committing the state record";
        return M4_STATE_STATUS_PASS;
    }
    result->why = "state advanced";
    return M4_STATE_STATUS_PASS;
}

m4_state_status_t m4_state_advance(const m4_state_ops_t *ops,
                                   m4_state_t target,
                                   uint32_t model_version,
                                   uint32_t release_key_generation,
                                   uint32_t generation,
                                   bool generation_committed,
                                   m4_state_result_t *result)
{
    m4_state_slot_t slots[M4_STATE_SLOTS];
    uint8_t identity_digest[M4_STATE_IDENTITY_BYTES];
    bool identity_present = false;
    bool identity_ok;
    m4_state_t current;
    int index = -1;
    const char *why = NULL;
    m4_state_status_t status;

    if (result == NULL) {
        return M4_STATE_STATUS_BLOCKED;
    }
    result_reset(result);

    if (ops == NULL || ops->read_slot == NULL || ops->write_slot == NULL ||
        ops->seal_record == NULL || ops->verify_record == NULL ||
        ops->hash_record == NULL) {
        result->why = "missing operations";
        return M4_STATE_STATUS_BLOCKED;
    }
    if (target >= M4_STATE_COUNT) {
        result->why = "target state is invalid";
        return M4_STATE_STATUS_FAIL;
    }
    if (generation > M4_MAX_GENERATION) {
        result->why = "SECURE_VERSION generation is above 16";
        return M4_STATE_STATUS_FAIL;
    }
    if (m4_generation_floor(generation, NULL) == 0 && generation != 0) {
        result->why = "generation floor is unavailable";
        return M4_STATE_STATUS_FAIL;
    }

    identity_ok = identity_available(ops, &identity_present, identity_digest);
    if (!identity_ok && identity_present) {
        result->why = "identity exists but its digest is unavailable";
        return M4_STATE_STATUS_BLOCKED;
    }

    load_slots(ops, slots);
    status = select_slot(ops, slots, &index, &why);
    if (status != M4_STATE_STATUS_PASS) {
        result->why = why;
        return status;
    }

    current = index < 0 ? M4_STATE_BLANK : slot_state(&slots[index]);
    result->from_state = current;

    if (target == current) {
        result->to_state = current;
        result->noop = true;
        result->generation = generation;
        result->why = "target state already reached";
        return M4_STATE_STATUS_PASS;
    }

    // The only allowed forward step is the immediate successor. Adoption is
    // blank -> keys_ready, which is the same successor.
    if ((unsigned)target != (unsigned)current + 1u) {
        result->why = "state transitions may only advance by one step";
        return M4_STATE_STATUS_FAIL;
    }

    if (index >= 0) {
        const m4_state_record_t *base = &slots[index].record;

        if (identity_present &&
            memcmp(identity_digest, base->identity_digest,
                   M4_STATE_IDENTITY_BYTES) != 0) {
            result->why =
                "committed identity does not match the state record";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (base->security_generation > generation) {
            result->why =
                "state record generation is ahead of SECURE_VERSION";
            return M4_STATE_STATUS_BLOCKED;
        }
    }

    // Preconditions per transition (section 6.2.3).
    switch (target) {
    case M4_STATE_KEYS_READY:
        if (generation != 0) {
            result->why = "keys_ready is only reachable before any advance";
            return M4_STATE_STATUS_FAIL;
        }
        if (!identity_present) {
            result->why =
                "keys_ready requires a durable m4keys/m4ds identity";
            return M4_STATE_STATUS_FAIL;
        }
        break;
    case M4_STATE_PROVISIONED:
        if (generation != 0) {
            result->why = "provisioned is only reachable at G=0";
            return M4_STATE_STATUS_FAIL;
        }
        if (!release_fields_ok(model_version, release_key_generation)) {
            result->why =
                "model_version and release_key_generation are inconsistent";
            return M4_STATE_STATUS_FAIL;
        }
        break;
    case M4_STATE_PRODUCTION_PENDING:
        if (generation != 0) {
            result->why = "production_pending is only reachable at G=0";
            return M4_STATE_STATUS_FAIL;
        }
        if (!release_fields_ok(model_version, release_key_generation)) {
            result->why =
                "model_version and release_key_generation are inconsistent";
            return M4_STATE_STATUS_FAIL;
        }
        break;
    case M4_STATE_PRODUCTION_ACTIVE:
        if (generation < 1) {
            result->why = "production_active requires G>=1";
            return M4_STATE_STATUS_FAIL;
        }
        if (!generation_committed) {
            result->why =
                "production_active requires a committed generation record";
            return M4_STATE_STATUS_FAIL;
        }
        if (!release_fields_ok(model_version, release_key_generation) ||
            m4_model_floor_check(generation, model_version, NULL) !=
                M4_GEN_PASS) {
            result->why =
                "model_version is outside the interval for the committed G";
            return M4_STATE_STATUS_FAIL;
        }
        break;
    default:
        result->why = "target state is not writable";
        return M4_STATE_STATUS_FAIL;
    }

    if (!identity_present) {
        result->why = "no committed identity to record";
        return M4_STATE_STATUS_FAIL;
    }

    return write_state(ops, index, slots, target, model_version,
                       release_key_generation, generation, identity_digest,
                       identity_present, result);
}

// -------------------------------------------------------------- resume -----

m4_state_status_t m4_state_resume(const m4_state_ops_t *ops,
                                  uint32_t generation,
                                  bool generation_committed,
                                  m4_state_decision_t *decision)
{
    m4_state_decision_t first;
    m4_state_result_t result;
    m4_state_status_t status;

    status = m4_state_boot(ops, generation, &first);
    if (decision == NULL) {
        return M4_STATE_STATUS_BLOCKED;
    }
    if (status != M4_STATE_STATUS_PASS) {
        *decision = first;
        return status;
    }

    if (first.needs_state_repair && generation == 0 &&
        first.state == M4_STATE_BLANK && first.identity_present) {
        status = m4_state_advance(ops, M4_STATE_KEYS_READY, 0, 0, generation,
                                  generation_committed, &result);
        if (status != M4_STATE_STATUS_PASS) {
            *decision = first;
            decision->why = result.why != NULL ? result.why
                                               : "identity adoption failed";
            return status;
        }
    } else if (first.needs_state_repair && generation >= 1 &&
               first.state != M4_STATE_PRODUCTION_ACTIVE &&
               first.identity_present) {
        m4_state_slot_t slots[M4_STATE_SLOTS];
        uint8_t identity_digest[M4_STATE_IDENTITY_BYTES];
        bool identity_present = false;
        uint32_t model_version = 0;
        int index = -1;
        const char *why = NULL;

        // The production image repairs its state after G>=1 even if the record
        // is stale. This is not a normal forward step: after the retirement
        // burn the production image is the only one that can run, and the keys
        // stay refused regardless of the recorded state. Reuse the record's
        // model when readable, otherwise fall back to C(G).
        (void)identity_available(ops, &identity_present, identity_digest);
        load_slots(ops, slots);
        if (select_slot(ops, slots, &index, &why) != M4_STATE_STATUS_PASS) {
            *decision = first;
            decision->why = why != NULL ? why : "cannot select the state slot";
            return M4_STATE_STATUS_BLOCKED;
        }
        if (index >= 0) {
            model_version = slots[index].record.model_version;
            if (memcmp(identity_digest, slots[index].record.identity_digest,
                       M4_STATE_IDENTITY_BYTES) != 0) {
                *decision = first;
                decision->why =
                    "committed identity does not match the state record";
                return M4_STATE_STATUS_BLOCKED;
            }
        }
        if (model_version < m4_generation_floor(generation, NULL)) {
            model_version = m4_generation_floor(generation, NULL);
        }
        if (m4_model_floor_check(generation, model_version, NULL) !=
            M4_GEN_PASS) {
            // C(G) <= model < C(G) + 1024 unless at the cap, so clamp into the
            // interval when the recorded model is stale.
            model_version = m4_generation_floor(generation, NULL);
        }
        status = write_state(ops, index, slots, M4_STATE_PRODUCTION_ACTIVE,
                             model_version,
                             model_version / M4_VERSIONS_PER_GENERATION,
                             generation, identity_digest, identity_present,
                             &result);
        if (status != M4_STATE_STATUS_PASS) {
            *decision = first;
            decision->why = result.why != NULL
                                ? result.why
                                : "production_active repair failed";
            return status;
        }
    }

    return m4_state_boot(ops, generation, decision);
}
