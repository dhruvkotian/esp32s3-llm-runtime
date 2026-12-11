// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host fixture matrix for the provisioning state record.
//
// The probe links only the pure state module and the accepted generation
// policy. It supplies an in-memory two-slot store, a deterministic K_state MAC
// and a power-loss injector. The real K_state comes from the HMAC peripheral in
// a later package; here the MAC only has to distinguish valid, corrupted and
// replayed records.
//
// Usage:
//   m4_provisioning_probe

#include "m4_generation.h"
#include "m4_provisioning_state.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "secure/rt_sec_format.h"

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_RECORD = 0,
    GROUP_LIFECYCLE,
    GROUP_ORDERING,
    GROUP_IDENTITY,
    GROUP_REPLAY,
    GROUP_AUTHORITY,
    GROUP_POWER_LOSS,
    GROUP_REPAIR,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Record encoding",
    "Five-state lifecycle",
    "Transition ordering",
    "Identity adoption and no regeneration",
    "Replay and rollback resistance",
    "Generation authority",
    "Power-loss recovery",
    "Production repair after retirement",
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

// ------------------------------------------------------------- simulator ---

#define SLOTS ((unsigned)M4_STATE_SLOTS)

typedef struct {
    m4_state_record_t slots[SLOTS];
    bool present[SLOTS];
    uint8_t key[M4_STATE_HASH_BYTES];

    bool identity_present;
    uint8_t identity[M4_STATE_IDENTITY_BYTES];

    int crash_point;
    bool fail_writes;

    unsigned write_calls;
    unsigned fail_write_calls;
    unsigned power_loss_hits;
} sim_t;

static void test_mac(const sim_t *sim, const uint8_t *data, size_t len,
                     uint8_t out[M4_STATE_HASH_BYTES])
{
    rt_sec_sha256_t ctx;

    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, sim->key, sizeof(sim->key));
    rt_sec_sha256_update(&ctx, data, len);
    rt_sec_sha256_final(&ctx, out);
}

static bool sim_read_slot(void *ctx, unsigned slot, m4_state_record_t *record)
{
    sim_t *sim = (sim_t *)ctx;

    if (slot >= SLOTS || !sim->present[slot]) {
        return false;
    }
    *record = sim->slots[slot];
    return true;
}

static bool sim_write_slot(void *ctx, unsigned slot,
                           const m4_state_record_t *record)
{
    sim_t *sim = (sim_t *)ctx;

    if (slot >= SLOTS) {
        return false;
    }
    sim->write_calls++;
    if (sim->fail_writes) {
        sim->fail_write_calls++;
        return false;
    }
    sim->slots[slot] = *record;
    sim->present[slot] = true;
    return true;
}

static bool sim_seal_record(void *ctx, m4_state_record_t *record)
{
    uint8_t buffer[M4_STATE_RECORD_BYTES];
    sim_t *sim = (sim_t *)ctx;

    m4_state_record_encode(record, buffer);
    test_mac(sim, buffer, M4_STATE_FIELDS_BYTES, record->hmac);
    memset(buffer, 0, sizeof(buffer));
    return true;
}

static bool sim_verify_record(void *ctx, const m4_state_record_t *record)
{
    uint8_t buffer[M4_STATE_RECORD_BYTES];
    uint8_t mac[M4_STATE_HASH_BYTES];
    uint8_t diff = 0;
    sim_t *sim = (sim_t *)ctx;
    size_t i;

    m4_state_record_encode(record, buffer);
    test_mac(sim, buffer, M4_STATE_FIELDS_BYTES, mac);
    for (i = 0; i < M4_STATE_HASH_BYTES; i++) {
        diff |= (uint8_t)(mac[i] ^ record->hmac[i]);
    }
    memset(buffer, 0, sizeof(buffer));
    memset(mac, 0, sizeof(mac));
    return diff == 0;
}

static bool sim_hash_record(void *ctx, const m4_state_record_t *record,
                            bool include_hmac,
                            uint8_t out[M4_STATE_HASH_BYTES])
{
    uint8_t buffer[M4_STATE_RECORD_BYTES];
    size_t len = include_hmac ? M4_STATE_RECORD_BYTES
                              : M4_STATE_FIELDS_BYTES;

    (void)ctx;
    m4_state_record_encode(record, buffer);
    rt_sec_sha256(buffer, len, out);
    memset(buffer, 0, sizeof(buffer));
    return true;
}

static bool sim_identity_present(void *ctx)
{
    sim_t *sim = (sim_t *)ctx;

    return sim->identity_present;
}

static bool sim_identity_digest(void *ctx,
                                uint8_t out[M4_STATE_IDENTITY_BYTES])
{
    sim_t *sim = (sim_t *)ctx;

    if (!sim->identity_present) {
        return false;
    }
    memcpy(out, sim->identity, M4_STATE_IDENTITY_BYTES);
    return true;
}

static bool sim_power_lost(void *ctx, m4_state_point_t point)
{
    sim_t *sim = (sim_t *)ctx;

    if (sim->crash_point >= 0 && (int)point == sim->crash_point) {
        sim->power_loss_hits++;
        return true;
    }
    return false;
}

static m4_state_ops_t sim_ops(sim_t *sim)
{
    m4_state_ops_t ops;

    memset(&ops, 0, sizeof(ops));
    ops.ctx = sim;
    ops.read_slot = sim_read_slot;
    ops.write_slot = sim_write_slot;
    ops.seal_record = sim_seal_record;
    ops.verify_record = sim_verify_record;
    ops.hash_record = sim_hash_record;
    ops.identity_present = sim_identity_present;
    ops.identity_digest = sim_identity_digest;
    ops.power_lost = sim_power_lost;
    return ops;
}

static void set_identity(sim_t *sim, uint8_t seed)
{
    unsigned i;

    sim->identity_present = true;
    for (i = 0; i < M4_STATE_IDENTITY_BYTES; i++) {
        sim->identity[i] = (uint8_t)(seed + i);
    }
}

static void sim_init(sim_t *sim, bool with_identity)
{
    unsigned i;

    memset(sim, 0, sizeof(*sim));
    for (i = 0; i < sizeof(sim->key); i++) {
        sim->key[i] = (uint8_t)(0x22u * (i + 1u));
    }
    sim->crash_point = -1;
    sim->fail_writes = false;
    if (with_identity) {
        set_identity(sim, 0x40u);
    }
}

// A small helper that drives the normal path to a target state.
static m4_state_status_t drive_to(sim_t *sim, m4_state_t target,
                                  uint32_t generation, bool committed)
{
    m4_state_ops_t ops = sim_ops(sim);
    m4_state_result_t result;
    m4_state_status_t status;

    if (target >= M4_STATE_KEYS_READY) {
        status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                                  &result);
        if (status != M4_STATE_STATUS_PASS) {
            return status;
        }
    }
    if (target >= M4_STATE_PROVISIONED) {
        status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 0,
                                  false, &result);
        if (status != M4_STATE_STATUS_PASS) {
            return status;
        }
    }
    if (target >= M4_STATE_PRODUCTION_PENDING) {
        status = m4_state_advance(&ops, M4_STATE_PRODUCTION_PENDING, 1024, 1,
                                  0, false, &result);
        if (status != M4_STATE_STATUS_PASS) {
            return status;
        }
    }
    if (target >= M4_STATE_PRODUCTION_ACTIVE) {
        status = m4_state_advance(&ops, M4_STATE_PRODUCTION_ACTIVE, 1024, 1,
                                  generation, committed, &result);
        if (status != M4_STATE_STATUS_PASS) {
            return status;
        }
    }
    return M4_STATE_STATUS_PASS;
}

// --------------------------------------------------------------- record ----

static void group_record(void)
{
    m4_state_record_t record;
    m4_state_record_t decoded;
    uint8_t buffer[M4_STATE_RECORD_BYTES];
    unsigned i;

    begin_group(GROUP_RECORD);

    memset(&record, 0, sizeof(record));
    record.magic[0] = M4_STATE_MAGIC0;
    record.magic[1] = M4_STATE_MAGIC1;
    record.magic[2] = M4_STATE_MAGIC2;
    record.magic[3] = M4_STATE_MAGIC3;
    record.record_version = M4_STATE_RECORD_VERSION;
    record.state = M4_STATE_PRODUCTION_PENDING;
    record.flags = M4_STATE_FLAG_ACTIVE;
    record.reserved = 0;
    record.security_generation = 0;
    record.model_version = 1024;
    record.release_key_generation = 1;
    record.counter = 0x0102030405060708ull;
    for (i = 0; i < M4_STATE_IDENTITY_BYTES; i++) {
        record.identity_digest[i] = (uint8_t)i;
    }
    for (i = 0; i < M4_STATE_HASH_BYTES; i++) {
        record.prev_hash[i] = (uint8_t)(0x80u + i);
        record.hmac[i] = (uint8_t)(0x40u + i);
    }

    m4_state_record_encode(&record, buffer);
    m4_state_record_decode(buffer, &decoded);

    check(memcmp(&record, &decoded, sizeof(record)) == 0,
          "encode/decode round trip", NULL);
    check(memcmp(buffer, "M4ST", 4) == 0, "record magic is M4ST", NULL);
    check(M4_STATE_FIELDS_BYTES == 96, "fields are 96 bytes", NULL);
    check(M4_STATE_RECORD_BYTES == 128, "record is 128 bytes", NULL);
    check(buffer[4] == 1 && buffer[5] == 0, "record version is little-endian",
          NULL);
    check(buffer[6] == 3 && buffer[7] == 0, "state is little-endian", NULL);
    check(buffer[24] == 0x08, "counter low byte is at offset 24", NULL);
    check(buffer[32] == 0, "identity digest starts at offset 32", NULL);
    check(buffer[64] == 0x80, "prev_hash starts at offset 64", NULL);
    check(buffer[96] == 0x40, "hmac starts at offset 96", NULL);

    m4_state_record_encode(NULL, buffer);
    for (i = 0; i < M4_STATE_RECORD_BYTES; i++) {
        if (buffer[i] != 0) {
            break;
        }
    }
    check(i == M4_STATE_RECORD_BYTES, "encode of NULL zeroes the record", NULL);
}

// ------------------------------------------------------------ lifecycle ----

static void group_lifecycle(void)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_result_t result;
    m4_state_status_t status;

    begin_group(GROUP_LIFECYCLE);

    sim_init(&sim, false);
    ops = sim_ops(&sim);

    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_PASS, "blank boot is PASS", NULL);
    check(decision.state == M4_STATE_BLANK, "blank device resolves to blank",
          NULL);
    check(decision.keys_allowed, "blank device may generate keys", NULL);
    check(!decision.model_loadable, "blank device does not load a model", NULL);
    check(!decision.production_retired, "blank device is not retired", NULL);

    status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_FAIL,
          "keys_ready without an identity fails", NULL);

    set_identity(&sim, 0x40u);
    status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_PASS && result.committed,
          "blank to keys_ready commits", NULL);
    check(result.from_state == M4_STATE_BLANK &&
              result.to_state == M4_STATE_KEYS_READY,
          "blank to keys_ready records both states", NULL);

    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_KEYS_READY,
          "boot resolves keys_ready", NULL);
    check(decision.keys_allowed && !decision.model_loadable,
          "keys_ready may export but does not load a model", NULL);

    status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_PASS && result.committed,
          "keys_ready to provisioned commits", NULL);
    status = m4_state_boot(&ops, 0, &decision);
    check(decision.state == M4_STATE_PROVISIONED && decision.needs_ota_select,
          "provisioned requests the OTA selection", NULL);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_PENDING, 1024, 1, 0,
                              false, &result);
    check(status == M4_STATE_STATUS_PASS && result.committed,
          "provisioned to production_pending commits", NULL);
    status = m4_state_boot(&ops, 0, &decision);
    check(decision.state == M4_STATE_PRODUCTION_PENDING &&
              decision.needs_ota_select,
          "production_pending requests the OTA selection", NULL);
    check(decision.keys_allowed,
          "production_pending still allows provisioning key use", NULL);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_ACTIVE, 1024, 1, 0,
                              true, &result);
    check(status == M4_STATE_STATUS_FAIL,
          "production_active at G=0 is refused", NULL);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_ACTIVE, 1024, 1, 1,
                              false, &result);
    check(status == M4_STATE_STATUS_FAIL,
          "production_active without a committed generation is refused", NULL);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_ACTIVE, 1024, 1, 1,
                              true, &result);
    check(status == M4_STATE_STATUS_PASS && result.committed,
          "production_active at G=1 commits", NULL);

    status = m4_state_boot(&ops, 1, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_ACTIVE,
          "boot resolves production_active", NULL);
    check(!decision.keys_allowed, "production_active refuses all key use", NULL);
    check(decision.model_loadable, "production_active may load the model", NULL);
    check(decision.production_retired, "production_active is retired", NULL);

    check(m4_generation_floor(1, NULL) == 1024,
          "eFuse floor C(1) is 1024", NULL);
}

// ------------------------------------------------------------- ordering ----

static void group_ordering(void)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_result_t result;
    m4_state_status_t status;

    begin_group(GROUP_ORDERING);

    sim_init(&sim, true);
    ops = sim_ops(&sim);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_PENDING, 1024, 1, 0,
                              false, &result);
    check(status == M4_STATE_STATUS_FAIL, "blank cannot skip to pending", NULL);

    status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_PASS, "keys_ready from blank", NULL);

    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_PENDING, 1024, 1, 0,
                              false, &result);
    check(status == M4_STATE_STATUS_FAIL,
          "keys_ready cannot skip provisioned", NULL);

    status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_PASS && result.noop,
          "same-state advance is a no-op", NULL);

    status = m4_state_advance(&ops, M4_STATE_COUNT, 0, 0, 0, false, &result);
    check(status == M4_STATE_STATUS_FAIL, "state 5 is not writable", NULL);

    status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 17, false,
                              &result);
    check(status == M4_STATE_STATUS_FAIL, "G=17 is refused", NULL);

    status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 2048, 1, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_FAIL,
          "release generation must match the model", NULL);

    (void)m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 0, false,
                           &result);
    status = m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_FAIL, "a state cannot be lowered", NULL);
}

// ------------------------------------------------------------- identity ----

static void group_identity(void)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_result_t result;
    m4_state_status_t status;
    uint8_t original[M4_STATE_IDENTITY_BYTES];

    begin_group(GROUP_IDENTITY);

    // Identity written, power lost before the state record: adopt it.
    sim_init(&sim, true);
    ops = sim_ops(&sim);
    memcpy(original, sim.identity, sizeof(original));

    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_PASS, "identity-only boot is PASS", NULL);
    check(decision.state == M4_STATE_BLANK && decision.identity_present,
          "identity-only boot is blank with an identity", NULL);
    check(decision.needs_state_repair, "identity-only boot requests repair",
          NULL);
    check(decision.keys_allowed, "identity-only boot may use the keys", NULL);

    status = m4_state_resume(&ops, 0, false, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_KEYS_READY,
          "resume adopts the durable identity", NULL);

    status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 0, false,
                              &result);
    check(status == M4_STATE_STATUS_PASS, "adopted identity advances", NULL);

    // A different identity must not be accepted for the same record.
    set_identity(&sim, 0x90u);
    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_BLOCKED,
          "boot rejects a substituted identity", NULL);
    status = m4_state_advance(&ops, M4_STATE_PRODUCTION_PENDING, 1024, 1, 0,
                              false, &result);
    check(status == M4_STATE_STATUS_BLOCKED,
          "advance rejects a substituted identity", NULL);

    // Restoring the original identity resumes, and the recorded digest is the
    // same one written at adoption: the identity was never regenerated.
    memcpy(sim.identity, original, sizeof(original));
    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PROVISIONED,
          "restoring the identity restores the record", NULL);
    {
        unsigned i;
        bool found = false;
        bool same = true;

        for (i = 0; i < SLOTS; i++) {
            if (sim.present[i]) {
                found = true;
                if (memcmp(sim.slots[i].identity_digest, original,
                           sizeof(original)) != 0) {
                    same = false;
                }
            }
        }
        check(found && same,
              "the recorded identity digest never changes", NULL);
    }
}

// --------------------------------------------------------------- replay ----

static void group_replay(void)
{
    sim_t sim;
    sim_t stale;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_status_t status;

    begin_group(GROUP_REPLAY);

    // Capture a valid pre-production record from a fresh device.
    sim_init(&stale, true);
    ops = sim_ops(&stale);
    (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                           &(m4_state_result_t){0});

    // Build a retired device at G=1, then replay the stale record over both
    // slots. The counter is lower, but the attacker also removes the newer
    // slot, which is the strongest replay a torn NVS could produce.
    sim_init(&sim, true);
    ops = sim_ops(&sim);
    if (drive_to(&sim, M4_STATE_PRODUCTION_ACTIVE, 1, true) !=
        M4_STATE_STATUS_PASS) {
        bad("build production_active fixture", NULL);
        return;
    }
    sim.slots[0] = stale.slots[0];
    sim.present[0] = true;
    sim.present[1] = false;

    status = m4_state_boot(&ops, 1, &decision);
    check(status == M4_STATE_STATUS_PASS, "replayed record at G=1 is PASS",
          NULL);
    check(decision.state == M4_STATE_KEYS_READY,
          "the replay lowers only the recorded state", NULL);
    check(!decision.keys_allowed,
          "a replayed record cannot re-enable provisioning at G=1", NULL);
    check(decision.model_loadable,
          "a replayed record still lets the production image run", NULL);
    check(decision.generation == 1 && decision.floor == 1024,
          "the replay cannot lower G or C(G)", NULL);
    check(decision.needs_state_repair,
          "the replay is repaired, not trusted", NULL);

    status = m4_state_resume(&ops, 1, true, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_ACTIVE,
          "resume repairs the replayed record", NULL);

    // A tampered HMAC is not a valid slot.
    sim_init(&stale, true);
    ops = sim_ops(&stale);
    (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                           &(m4_state_result_t){0});
    stale.slots[0].hmac[0] ^= 0x01u;
    status = m4_state_boot(&ops, 0, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_BLANK &&
              decision.needs_state_repair,
          "a tampered record is discarded and repaired", NULL);
}

// ------------------------------------------------------------ authority ----

static void group_authority(void)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_status_t status;
    unsigned i;

    begin_group(GROUP_AUTHORITY);

    sim_init(&sim, true);
    ops = sim_ops(&sim);
    (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                           &(m4_state_result_t){0});

    status = m4_state_boot(&ops, 2, &decision);
    check(status == M4_STATE_STATUS_PASS, "keys_ready record at G=2 is PASS",
          NULL);
    check(decision.generation == 2, "the eFuse generation is authoritative",
          NULL);
    check(decision.floor == 2048, "the floor is C(2)=2048, not the record", NULL);
    check(decision.production_retired && !decision.keys_allowed,
          "G=2 retires provisioning", NULL);

    status = m4_state_boot(&ops, 16, &decision);
    check(status == M4_STATE_STATUS_PASS, "G=16 boot is PASS", NULL);
    check(decision.floor == M4_MODEL_CAP, "G=16 floor is 16384", NULL);

    // A record that claims a future generation is rejected.
    sim_init(&sim, true);
    ops = sim_ops(&sim);
    (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                           &(m4_state_result_t){0});
    for (i = 0; i < SLOTS; i++) {
        if (sim.present[i]) {
            sim.slots[i].security_generation = 3;
            sim_seal_record(&sim, &sim.slots[i]);
        }
    }
    status = m4_state_boot(&ops, 2, &decision);
    check(status == M4_STATE_STATUS_BLOCKED,
          "a record ahead of the eFuse is rejected", NULL);

    status = m4_state_boot(&ops, 17, &decision);
    check(status == M4_STATE_STATUS_BLOCKED, "G=17 boot is blocked", NULL);
}

// ----------------------------------------------------------- power loss ----

static void power_case(m4_state_t target, m4_state_point_t point,
                       bool generation_committed)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_result_t result;
    m4_state_status_t status;
    unsigned generation = target == M4_STATE_PRODUCTION_ACTIVE ? 1u : 0u;
    char name[128];

    sim_init(&sim, true);
    ops = sim_ops(&sim);
    if (target > M4_STATE_KEYS_READY) {
        if (drive_to(&sim, (m4_state_t)(target - 1), generation,
                     generation_committed) != M4_STATE_STATUS_PASS) {
            snprintf(name, sizeof(name), "power loss %s/%s setup",
                     m4_state_name(target), m4_state_point_name(point));
            bad(name, NULL);
            return;
        }
    }

    sim.crash_point = (int)point;
    status = m4_state_advance(&ops, target, 1024, 1, generation,
                              generation_committed, &result);
    snprintf(name, sizeof(name), "power loss %s/%s advances",
             m4_state_name(target), m4_state_point_name(point));
    check(status == M4_STATE_STATUS_PASS,
          name, result.why);
    check(sim.power_loss_hits == 1, "the fixture reached the power-loss point",
          NULL);

    sim.crash_point = -1;
    status = m4_state_resume(&ops, generation, generation_committed,
                             &decision);
    snprintf(name, sizeof(name), "power loss %s/%s resumes to the target",
             m4_state_name(target), m4_state_point_name(point));
    check(status == M4_STATE_STATUS_PASS && decision.state == target,
          name, decision.why);
}

static void group_power_loss(void)
{
    m4_state_t target;
    int point;

    begin_group(GROUP_POWER_LOSS);

    for (target = M4_STATE_KEYS_READY; target < M4_STATE_COUNT; target++) {
        bool committed = target == M4_STATE_PRODUCTION_ACTIVE;
        for (point = 0; point < (int)M4_STATE_POINT_COUNT; point++) {
            power_case(target, (m4_state_point_t)point, committed);
        }
    }

    // A failed write leaves the previous state intact.
    {
        sim_t sim;
        m4_state_ops_t ops;
        m4_state_decision_t decision;
        m4_state_result_t result;
        m4_state_status_t status;

        sim_init(&sim, true);
        ops = sim_ops(&sim);
        (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                               &result);
        sim.fail_writes = true;
        status = m4_state_advance(&ops, M4_STATE_PROVISIONED, 1024, 1, 0,
                                  false, &result);
        check(status == M4_STATE_STATUS_FAIL, "a failed write is FAIL", NULL);
        check(sim.fail_write_calls > 0, "the write failure was exercised", NULL);
        status = m4_state_boot(&ops, 0, &decision);
        check(status == M4_STATE_STATUS_PASS &&
                  decision.state == M4_STATE_KEYS_READY,
              "a failed write does not advance the state", NULL);
    }
}

// --------------------------------------------------------------- repair ----

static void group_repair(void)
{
    sim_t sim;
    m4_state_ops_t ops;
    m4_state_decision_t decision;
    m4_state_status_t status;

    begin_group(GROUP_REPAIR);

    // G=1 with a stale production_pending record: the production image repairs
    // the state to production_active.
    sim_init(&sim, true);
    ops = sim_ops(&sim);
    if (drive_to(&sim, M4_STATE_PRODUCTION_PENDING, 0, false) !=
        M4_STATE_STATUS_PASS) {
        bad("build production_pending fixture", NULL);
        return;
    }

    status = m4_state_boot(&ops, 1, &decision);
    check(status == M4_STATE_STATUS_PASS, "stale record at G=1 is PASS", NULL);
    check(decision.state == M4_STATE_PRODUCTION_PENDING,
          "stale record keeps its state until repaired", NULL);
    check(decision.needs_state_repair, "stale record requests repair", NULL);
    check(!decision.keys_allowed && decision.model_loadable,
          "stale record still refuses keys and loads the model", NULL);

    status = m4_state_resume(&ops, 0, true, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_PENDING,
          "resume at G=0 does not invent a production state", NULL);

    status = m4_state_resume(&ops, 1, true, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_ACTIVE,
          "resume at G=1 repairs production_active", NULL);
    check(!decision.keys_allowed,
          "the repaired state still refuses all key use", NULL);

    // A replayed keys_ready record cannot re-enable provisioning at G=1.
    sim_init(&sim, true);
    ops = sim_ops(&sim);
    (void)m4_state_advance(&ops, M4_STATE_KEYS_READY, 0, 0, 0, false,
                           &(m4_state_result_t){0});
    status = m4_state_boot(&ops, 1, &decision);
    check(status == M4_STATE_STATUS_PASS, "replayed keys_ready at G=1 is PASS",
          NULL);
    check(!decision.keys_allowed,
          "replayed keys_ready cannot re-enable provisioning", NULL);
    check(decision.model_loadable,
          "replayed keys_ready still lets the production image run", NULL);

    status = m4_state_resume(&ops, 1, true, &decision);
    check(status == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_ACTIVE,
          "repair promotes the replayed record to production_active", NULL);
}

// ------------------------------------------------------------------ main ---

int main(void)
{
    unsigned i;
    int failed_groups = 0;

    group_record();
    group_lifecycle();
    group_ordering();
    group_identity();
    group_replay();
    group_authority();
    group_power_loss();
    group_repair();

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
