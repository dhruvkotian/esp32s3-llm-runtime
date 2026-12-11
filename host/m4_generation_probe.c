// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 host fixture matrix for the security-generation state machine.
//
// The probe links only the pure policy and transaction sources. It supplies an
// in-memory NVS store, a simulated SECURE_VERSION field and a deterministic
// test MAC. The real HMAC key (K_floor) belongs to a later milestone; here the
// MAC only has to distinguish valid, corrupted and replayed records.
//
// Usage:
//   m4_generation_probe

#include "m4_generation.h"
#include "m4_generation_txn.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "secure/rt_sec_format.h"

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_UNARY = 0,
    GROUP_GENERATIONS,
    GROUP_NON_PREFIX,
    GROUP_PARTIAL,
    GROUP_NVS_REPLAY,
    GROUP_FUTURE,
    GROUP_STALE,
    GROUP_POWER_LOSS,
    GROUP_COMPAT,
    GROUP_NO_WRITES,
    GROUP_NO_OVER16,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Unary encoding",
    "Generations 0, 1, 15 and 16",
    "Non-prefix detection",
    "Partial advancement recovery",
    "NVS replay",
    "Future-generation rejection",
    "Stale-floor rejection",
    "Power-loss simulation",
    "Firmware/model generation compatibility",
    "No unintended eFuse writes",
    "No advance beyond G=16",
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

#define SLOTS ((unsigned)M4_FLOOR_SLOTS)

typedef struct {
    uint16_t raw;
    m4_floor_record_t slots[SLOTS];
    bool present[SLOTS];
    uint8_t key[32];

    int crash_point;      // -1 for no injected power loss
    bool partial_burn;    // burn leaves a hole in the unary prefix
    bool burn_enabled;

    unsigned burn_calls;
    unsigned burn_over_16;
    unsigned max_burn_target;
    unsigned write_calls;
    unsigned ota_calls;
    unsigned power_loss_hits;
} sim_t;

static void test_mac(const sim_t *sim, const uint8_t *data, size_t len,
                     uint8_t out[32])
{
    rt_sec_sha256_t ctx;

    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, sim->key, sizeof(sim->key));
    rt_sec_sha256_update(&ctx, data, len);
    rt_sec_sha256_final(&ctx, out);
}

static bool sim_read_slot(void *ctx, unsigned slot, m4_floor_record_t *record)
{
    sim_t *sim = (sim_t *)ctx;

    if (slot >= SLOTS || !sim->present[slot]) {
        return false;
    }
    *record = sim->slots[slot];
    return true;
}

static bool sim_write_slot(void *ctx, unsigned slot,
                           const m4_floor_record_t *record)
{
    sim_t *sim = (sim_t *)ctx;

    if (slot >= SLOTS) {
        return false;
    }
    sim->slots[slot] = *record;
    sim->present[slot] = true;
    sim->write_calls++;
    return true;
}

static bool sim_read_anchor(void *ctx, uint16_t *raw)
{
    sim_t *sim = (sim_t *)ctx;

    *raw = sim->raw;
    return true;
}

static bool sim_burn_anchor(void *ctx, unsigned target)
{
    sim_t *sim = (sim_t *)ctx;
    uint32_t value;

    sim->burn_calls++;
    if (target > M4_MAX_GENERATION) {
        sim->burn_over_16++;
    }
    if (target > sim->max_burn_target) {
        sim->max_burn_target = target;
    }
    if (!sim->burn_enabled) {
        return false;
    }
    if (target == 0) {
        sim->raw = 0;
        return true;
    }
    value = (1u << target) - 1u;
    if (sim->partial_burn) {
        value &= value - 1u; // clear the lowest set bit: leaves a hole
    }
    sim->raw = (uint16_t)value;
    return true;
}

static bool sim_hash_record(void *ctx, const m4_floor_record_t *record,
                            bool include_hmac, uint8_t out[M4_HASH_BYTES])
{
    uint8_t buffer[M4_FLOOR_RECORD_BYTES];
    size_t len = include_hmac ? M4_FLOOR_RECORD_BYTES : M4_FLOOR_FIELDS_BYTES;
    sim_t *sim = (sim_t *)ctx;

    m4_floor_record_encode(record, include_hmac, buffer);
    rt_sec_sha256(buffer, len, out);
    memset(buffer, 0, sizeof(buffer));
    (void)sim;
    return true;
}

static bool sim_seal_record(void *ctx, m4_floor_record_t *record)
{
    uint8_t buffer[M4_FLOOR_RECORD_BYTES];
    sim_t *sim = (sim_t *)ctx;

    m4_floor_record_encode(record, false, buffer);
    test_mac(sim, buffer, M4_FLOOR_FIELDS_BYTES, record->hmac);
    memset(buffer, 0, sizeof(buffer));
    return true;
}

static bool sim_verify_record(void *ctx, const m4_floor_record_t *record)
{
    uint8_t buffer[M4_FLOOR_RECORD_BYTES];
    uint8_t mac[M4_HASH_BYTES];
    uint8_t diff = 0;
    sim_t *sim = (sim_t *)ctx;
    size_t i;

    m4_floor_record_encode(record, false, buffer);
    test_mac(sim, buffer, M4_FLOOR_FIELDS_BYTES, mac);
    for (i = 0; i < M4_HASH_BYTES; i++) {
        diff |= (uint8_t)(mac[i] ^ record->hmac[i]);
    }
    memset(buffer, 0, sizeof(buffer));
    memset(mac, 0, sizeof(mac));
    return diff == 0;
}

static bool sim_power_lost(void *ctx, m4_txn_point_t point)
{
    sim_t *sim = (sim_t *)ctx;

    if (sim->crash_point >= 0 && (int)point == sim->crash_point) {
        sim->power_loss_hits++;
        return true;
    }
    return false;
}

static bool sim_ota_confirm(void *ctx)
{
    sim_t *sim = (sim_t *)ctx;

    sim->ota_calls++;
    return true;
}

static m4_gen_ops_t sim_ops(sim_t *sim)
{
    m4_gen_ops_t ops;

    memset(&ops, 0, sizeof(ops));
    ops.ctx = sim;
    ops.read_slot = sim_read_slot;
    ops.write_slot = sim_write_slot;
    ops.read_anchor = sim_read_anchor;
    ops.burn_anchor = sim_burn_anchor;
    ops.hash_record = sim_hash_record;
    ops.seal_record = sim_seal_record;
    ops.verify_record = sim_verify_record;
    ops.power_lost = sim_power_lost;
    ops.ota_confirm = sim_ota_confirm;
    return ops;
}

static void sim_init(sim_t *sim, unsigned generation)
{
    unsigned i;

    memset(sim, 0, sizeof(*sim));
    for (i = 0; i < sizeof(sim->key); i++) {
        sim->key[i] = (uint8_t)(0x11u * (i + 1u));
    }
    sim->raw = (uint16_t)((1u << generation) - 1u);
    sim->crash_point = -1;
    sim->burn_enabled = true;
    for (i = 0; i < SLOTS; i++) {
        sim->present[i] = false;
    }
}

static void make_record(sim_t *sim, unsigned slot, unsigned generation,
                        uint32_t model_version, uint64_t counter,
                        const m4_floor_record_t *previous, bool pending,
                        bool active)
{
    m4_floor_record_t record;
    uint8_t digest[M4_HASH_BYTES];
    unsigned i;

    memset(&record, 0, sizeof(record));
    record.magic[0] = 'M';
    record.magic[1] = '4';
    record.magic[2] = 'F';
    record.magic[3] = 'L';
    record.record_version = M4_FLOOR_RECORD_VERSION;
    record.flags = 0;
    if (pending) {
        record.flags |= M4_FLOOR_FLAG_PENDING;
    }
    if (active) {
        record.flags |= M4_FLOOR_FLAG_ACTIVE;
    }
    for (i = 0; i < M4_MODEL_ID_BYTES; i++) {
        record.model_id[i] = (uint8_t)(0x40u + slot + i);
    }
    record.model_version = model_version;
    record.security_generation = generation;
    record.release_key_generation = model_version / M4_VERSIONS_PER_GENERATION;
    record.counter = counter;
    if (previous != NULL) {
        sim_hash_record(sim, previous, true, digest);
        memcpy(record.prev_hash, digest, M4_HASH_BYTES);
    }
    sim_seal_record(sim, &record);
    sim->slots[slot] = record;
    sim->present[slot] = true;
    sim->write_calls++;
}

static m4_boot_decision_t boot(const sim_t *sim, unsigned firmware)
{
    m4_gen_ops_t ops = sim_ops((sim_t *)sim);
    m4_boot_decision_t decision;

    memset(&decision, 0, sizeof(decision));
    m4_txn_boot(&ops, firmware, &decision);
    return decision;
}

static m4_boot_decision_t resume(sim_t *sim, unsigned firmware)
{
    m4_gen_ops_t ops = sim_ops(sim);
    m4_boot_decision_t decision;

    memset(&decision, 0, sizeof(decision));
    m4_txn_resume(&ops, firmware, &decision);
    return decision;
}

// ---------------------------------------------------------------- tests ----

static void test_unary_encoding(void)
{
    unsigned g;
    char name[64];

    begin_group(GROUP_UNARY);
    for (g = 0; g <= M4_MAX_GENERATION; g++) {
        uint16_t raw = (uint16_t)((1u << g) - 1u);
        m4_anchor_t anchor;
        unsigned generation = 99;
        bool floor_ok = false;
        uint32_t floor;

        m4_anchor_decode(raw, &anchor);
        snprintf(name, sizeof(name), "unary G=%u is a prefix", g);
        check(anchor.prefix && anchor.popcount == g && anchor.g == g &&
                  anchor.g_min == g,
              name, "prefix or popcount mismatch");
        snprintf(name, sizeof(name), "unary G=%u decodes as a generation", g);
        check(m4_anchor_generation(raw, &generation) == M4_GEN_PASS &&
                  generation == g,
              name, "generation mismatch");
        floor = m4_generation_floor(g, &floor_ok);
        snprintf(name, sizeof(name), "unary G=%u floor is %u", g, g * 1024u);
        check(floor_ok && floor == g * 1024u, name, "floor mismatch");
    }
}

static void test_generations(void)
{
    const char *why = NULL;

    begin_group(GROUP_GENERATIONS);

    check(m4_generation_floor(0, NULL) == 0, "G=0 floor is 0",
          "floor mismatch");
    check(m4_generation_can_advance(0), "G=0 can advance", "terminal");
    check(m4_model_floor_check(0, 0, &why) == M4_GEN_PASS,
          "G=0 model 0 is valid", why);
    check(m4_model_floor_check(0, 1024, &why) == M4_GEN_FAIL,
          "G=0 model 1024 is above the interval", why);

    check(m4_generation_floor(1, NULL) == 1024, "G=1 floor is 1024",
          "floor mismatch");
    check(m4_model_floor_check(1, 1024, &why) == M4_GEN_PASS,
          "G=1 model 1024 is valid", why);
    check(m4_model_floor_check(1, 1023, &why) == M4_GEN_FAIL,
          "G=1 model 1023 is below the floor", why);
    check(m4_model_floor_check(1, 2048, &why) == M4_GEN_FAIL,
          "G=1 model 2048 is above the interval", why);

    check(m4_generation_floor(15, NULL) == 15360, "G=15 floor is 15360",
          "floor mismatch");
    check(m4_model_floor_check(15, 15360, &why) == M4_GEN_PASS,
          "G=15 model 15360 is valid", why);
    check(m4_model_floor_check(15, 16384, &why) == M4_GEN_FAIL,
          "G=15 model 16384 is above the interval", why);

    check(m4_generation_floor(16, NULL) == 16384, "G=16 floor is 16384",
          "floor mismatch");
    check(m4_generation_is_terminal(16), "G=16 is terminal", "not terminal");
    check(!m4_generation_can_advance(16), "G=16 cannot advance", "advanced");
    check(m4_model_floor_check(16, 16384, &why) == M4_GEN_PASS,
          "G=16 model 16384 is the only valid model", why);
    check(m4_model_floor_check(16, 16383, &why) == M4_GEN_FAIL,
          "G=16 model 16383 is below the floor", why);
    check(m4_generation_terminal_policy() != NULL,
          "terminal policy is described", "missing text");
}

static void test_non_prefix(void)
{
    static const uint16_t values[] = {0x0002, 0x0005, 0x0006, 0x8000, 0xAAAA};
    size_t i;
    m4_repair_plan_t plan;

    begin_group(GROUP_NON_PREFIX);
    for (i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        m4_anchor_t anchor;
        unsigned generation = 99;
        char name[64];

        m4_anchor_decode(values[i], &anchor);
        snprintf(name, sizeof(name), "0x%04x is non-prefix", values[i]);
        check(!anchor.prefix && anchor.g == anchor.g_min &&
                  anchor.g_min == m4_anchor_highest_bit(values[i]),
              name, "prefix or lower bound mismatch");
        snprintf(name, sizeof(name), "0x%04x is not a generation", values[i]);
        check(m4_anchor_generation(values[i], &generation) == M4_GEN_FAIL,
              name, "accepted as a prefix");
    }

    check(m4_anchor_repair_plan(0x0005, 0, 16, &plan) == M4_GEN_PASS &&
              plan.needs_repair && plan.repair_g == 3 &&
              plan.repair_mask == 0x0002 && plan.can_repair,
          "repair plan completes 0x0005 to G=3", "wrong repair plan");

    check(m4_anchor_repair_plan(0x0005, 5, 5, &plan) == M4_GEN_PASS &&
              plan.repair_g == 5 && plan.repair_mask == 0x001a &&
              plan.can_repair,
          "repair plan honours a staged target of 5", "wrong staged plan");

    check(m4_anchor_repair_plan(0x0005, 5, 4, &plan) == M4_GEN_BLOCKED &&
              !plan.can_repair,
          "repair is blocked when firmware cannot support the target",
          "did not fail closed");
}

static void test_partial_recovery(void)
{
    sim_t sim;
    m4_floor_record_t base;
    m4_boot_decision_t decision;

    begin_group(GROUP_PARTIAL);

    // A hole below the highest set bit must not be read as popcount.
    sim_init(&sim, 0);
    make_record(&sim, 0, 0, 0, 1, NULL, false, true);
    base = sim.slots[0];
    make_record(&sim, 1, 3, 3072, 2, &base, true, false);
    sim.raw = 0x0005; // 0b101: highest bit 3, hole at bit 1
    sim.burn_enabled = true;

    decision = boot(&sim, 3);
    check(decision.action == M4_BOOT_NEEDS_REPAIR &&
              !decision.model_loadable && decision.generation == 3 &&
              decision.floor == 3072,
          "partial prefix is not loadable and does not use popcount",
          "partial prefix undercounted or loaded");

    decision = resume(&sim, 3);
    check(decision.action == M4_BOOT_OK && decision.model_loadable &&
              decision.generation == 3 && decision.floor == 3072,
          "partial prefix is repaired and committed", decision.why);
    check(sim.raw == 0x0007, "repair completed the unary prefix to G=3",
          "raw is not 0x0007");
    check((sim.slots[1].flags & M4_FLOOR_FLAG_PENDING) == 0,
          "pending flag is cleared after repair", "still pending");
}

static void test_nvs_replay(void)
{
    sim_t sim;
    m4_boot_decision_t decision;

    begin_group(GROUP_NVS_REPLAY);

    // Two consistent committed records; the higher counter wins.
    sim_init(&sim, 1);
    make_record(&sim, 0, 1, 1024, 5, NULL, false, true);
    make_record(&sim, 1, 1, 1100, 6, &sim.slots[0], false, true);
    decision = boot(&sim, 1);
    check(decision.action == M4_BOOT_OK && decision.floor == 1100,
          "highest counter selects the newest record", decision.why);

    // Replay an older complete snapshot while the eFuse stays at G=1.
    sim_init(&sim, 1);
    make_record(&sim, 0, 0, 0, 3, NULL, false, true);
    make_record(&sim, 1, 0, 512, 4, &sim.slots[0], false, true);
    decision = boot(&sim, 1);
    check(decision.floor >= 1024,
          "replayed NVS snapshot cannot lower the floor below C(G)",
          "floor fell below C(G)");
    check(!decision.model_loadable && decision.release_revoked,
          "replayed older release is revoked", "replayed release accepted");

    // A pending record behind the anchor is rewritten as a base record at C(G).
    sim_init(&sim, 2);
    make_record(&sim, 0, 1, 1024, 5, NULL, false, true);
    make_record(&sim, 1, 1, 1500, 6, &sim.slots[0], true, false);
    decision = boot(&sim, 2);
    check(decision.action == M4_BOOT_COMMIT_PENDING &&
              !decision.model_loadable && decision.floor == 2048,
          "pending record behind the anchor uses C(G)", decision.why);
    decision = resume(&sim, 2);
    check(decision.action == M4_BOOT_OK && decision.model_loadable &&
              decision.generation == 2 && decision.floor == 2048,
          "resume rewrites a base record at C(G)", decision.why);

    // A mixed pair from two different write sequences is detectable.
    sim_init(&sim, 1);
    make_record(&sim, 0, 1, 1024, 5, NULL, false, true);
    make_record(&sim, 1, 1, 1100, 6, NULL, false, true);
    decision = boot(&sim, 1);
    check(decision.action == M4_BOOT_BLOCKED && !decision.model_loadable,
          "mixed NVS pair is rejected", decision.why);
}

static void test_future_generation(void)
{
    sim_t sim;
    m4_boot_decision_t decision;

    begin_group(GROUP_FUTURE);
    sim_init(&sim, 1);
    make_record(&sim, 0, 2, 2048, 2, NULL, false, true);
    decision = boot(&sim, 1);
    check(decision.action == M4_BOOT_REJECT_FUTURE &&
              !decision.model_loadable,
          "record generation ahead of the eFuse is rejected", decision.why);
}

static void test_stale_floor(void)
{
    sim_t sim;
    m4_boot_decision_t decision;

    begin_group(GROUP_STALE);
    sim_init(&sim, 1);
    make_record(&sim, 0, 1, 4096, 2, NULL, false, true);
    decision = boot(&sim, 1);
    check(decision.action == M4_BOOT_ANCHOR_STALE && decision.anchor_stale &&
              !decision.model_loadable,
          "model at or above C(G)+1024 is rejected as stale", decision.why);
}

static bool crash_invariant(const sim_t *sim, unsigned target,
                            const m4_boot_decision_t *decision)
{
    m4_anchor_t anchor;

    m4_anchor_decode(sim->raw, &anchor);
    if (decision->generation > M4_MAX_GENERATION) {
        return false;
    }
    if (decision->floor < m4_generation_floor(decision->generation, NULL)) {
        return false;
    }
    if (!anchor.prefix) {
        return !decision->model_loadable;
    }
    if (anchor.popcount < target) {
        return !decision->model_loadable;
    }
    return decision->model_loadable &&
           decision->floor >= m4_generation_floor(target, NULL);
}

static void test_power_loss_matrix(void)
{
    static const unsigned targets[] = {1, 2};
    size_t t;
    int point;

    begin_group(GROUP_POWER_LOSS);
    for (t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
        unsigned target = targets[t];
        unsigned base_g = target - 1;
        uint32_t base_model = base_g * M4_VERSIONS_PER_GENERATION;
        uint32_t target_model = target * M4_VERSIONS_PER_GENERATION;

        for (point = 0; point < (int)M4_TXN_POINT_COUNT; point++) {
            sim_t sim;
            m4_gen_ops_t ops;
            m4_advance_result_t result;
            m4_boot_decision_t decision;
            char name[128];
            char detail[128];

            sim_init(&sim, base_g);
            make_record(&sim, 0, base_g, base_model, 1, NULL, false, true);
            sim.crash_point = point;
            sim.partial_burn =
                (point == (int)M4_TXN_POINT_PARTIAL_BURN);
            ops = sim_ops(&sim);

            memset(&result, 0, sizeof(result));
            m4_txn_advance(&ops, target, target_model, target, &result);
            snprintf(name, sizeof(name),
                     "target G=%u power loss at %s stops the advance", target,
                     m4_txn_point_name((m4_txn_point_t)point));
            check(result.status == M4_ADV_POWER_LOST, name,
                  m4_adv_status_name(result.status));

            decision = boot(&sim, target);
            snprintf(name, sizeof(name),
                     "target G=%u crash at %s never accepts an older generation",
                     target, m4_txn_point_name((m4_txn_point_t)point));
            check(crash_invariant(&sim, target, &decision), name,
                  decision.why);
            check(sim.max_burn_target <= M4_MAX_GENERATION,
                  "no burn target above 16 during the crash", "over 16");

            // Reboot and complete.
            sim.crash_point = -1;
            sim.partial_burn = false;
            decision = resume(&sim, target);
            snprintf(name, sizeof(name),
                     "target G=%u resumes to a committed generation after %s",
                     target, m4_txn_point_name((m4_txn_point_t)point));
            check(decision.action == M4_BOOT_OK && decision.model_loadable &&
                      decision.generation == target &&
                      decision.floor == target_model,
                  name, decision.why);
            snprintf(detail, sizeof(detail), "raw=0x%04x", sim.raw);
            check(sim.raw == (uint16_t)((1u << target) - 1u),
                  "resumed anchor is the full prefix", detail);
            check(sim.ota_calls >= 1, "resume confirms the OTA image",
                  "OTA not confirmed");
            check((sim.slots[1].flags & M4_FLOOR_FLAG_PENDING) == 0,
                  "resumed record is committed", "still pending");
        }
    }
}

static void test_compatibility(void)
{
    const char *why = NULL;
    m4_advance_plan_t plan;

    begin_group(GROUP_COMPAT);

    check(m4_release_check(1024, 1, 1, &why) == M4_GEN_PASS,
          "generation-1 release is consistent", why);
    check(m4_release_check(1024, 1, 0, &why) == M4_GEN_FAIL,
          "release_key_generation must match min_security_generation", why);
    check(m4_release_check(1024, 0, 0, &why) == M4_GEN_FAIL,
          "min_security_generation must match the model interval", why);
    check(m4_release_check(2048, 2, 2, &why) == M4_GEN_PASS,
          "generation-2 release is consistent", why);
    check(m4_release_check(16384, 16, 16, &why) == M4_GEN_PASS,
          "model 16384 belongs to generation 16", why);

    check(m4_advance_plan(0, 1024, 1, 1, 1, &plan, &why) == M4_GEN_PASS &&
              plan.target_g == 1 && plan.target_floor == 1024 &&
              plan.target_model == 1024 && plan.requires_advance &&
              plan.requires_firmware,
          "retirement plan advances G=0 to G=1 for model 1024", why);
    check(m4_advance_plan(0, 1024, 1, 1, 0, &plan, &why) == M4_GEN_FAIL,
          "a target above the running firmware is rejected", why);
    check(m4_advance_plan(1, 1024, 1, 1, 1, &plan, &why) == M4_GEN_PASS &&
              !plan.requires_advance,
          "same-generation model update needs no advance", why);
    check(m4_advance_plan(2, 1024, 1, 1, 2, &plan, &why) == M4_GEN_FAIL,
          "release below the current generation is revoked", why);
    check(m4_advance_plan(0, 2048, 2, 2, 2, &plan, &why) == M4_GEN_PASS &&
              plan.target_g == 2,
          "a generation-2 model plans a G=2 advance", why);

    check(m4_model_floor_check(1, 2048, &why) == M4_GEN_FAIL,
          "retirement G=1 cannot anchor a generation-2 model", why);
    check(m4_installed_model_check(1, 1024, 1023, &why) == M4_GEN_FAIL,
          "installed model below the effective floor is rejected", why);
    check(m4_installed_model_check(1, 1024, 1024, &why) == M4_GEN_PASS,
          "installed model at the effective floor is accepted", why);
    check(m4_installed_model_check(16, 16384, 16384, &why) == M4_GEN_PASS,
          "terminal floor accepts model 16384", why);
}

static void test_no_unintended_writes(void)
{
    sim_t sim;
    m4_gen_ops_t ops;
    m4_advance_result_t result;
    const char *why = NULL;

    begin_group(GROUP_NO_WRITES);

    // A disabled burn adapter must return before staging any NVS record.
    sim_init(&sim, 1);
    make_record(&sim, 0, 1, 1024, 1, NULL, false, true);
    sim.burn_enabled = false;
    ops = sim_ops(&sim);
    ops.burn_anchor = NULL;
    memset(&result, 0, sizeof(result));
    m4_txn_advance(&ops, 2, 2048, 2, &result);
    check(result.status == M4_ADV_DISABLED && !result.staged &&
              !result.burned && sim.write_calls == 1,
          "disabled advance stages nothing and writes no NVS record",
          "disabled advance wrote state");

    // Lowering the generation is rejected before any burn.
    sim_init(&sim, 2);
    make_record(&sim, 0, 2, 2048, 1, NULL, false, true);
    sim.burn_calls = 0;
    ops = sim_ops(&sim);
    memset(&result, 0, sizeof(result));
    m4_txn_advance(&ops, 1, 1024, 2, &result);
    check(result.status == M4_ADV_REJECTED && sim.burn_calls == 0,
          "lowering the generation never burns", "burn was attempted");

    // A target above 16 is rejected before any burn or NVS write.
    check(m4_update_target(16, 17, (unsigned *)&result.target_g, &why) ==
              M4_GEN_FAIL,
          "update target above 16 is rejected", why);
}

static void test_no_advance_beyond_16(void)
{
    sim_t sim;
    m4_gen_ops_t ops;
    m4_advance_result_t result;

    begin_group(GROUP_NO_OVER16);

    sim_init(&sim, 15);
    make_record(&sim, 0, 15, 15360, 1, NULL, false, true);
    ops = sim_ops(&sim);
    memset(&result, 0, sizeof(result));
    m4_txn_advance(&ops, 17, 16384, 16, &result);
    check(result.status == M4_ADV_REJECTED && sim.burn_calls == 0 &&
              sim.burn_over_16 == 0,
          "target G=17 is rejected before any burn", "burn attempted");

    sim_init(&sim, 16);
    make_record(&sim, 0, 16, 16384, 1, NULL, false, true);
    ops = sim_ops(&sim);
    memset(&result, 0, sizeof(result));
    m4_txn_advance(&ops, 16, 16384, 16, &result);
    check(result.status == M4_ADV_NOOP && sim.burn_calls == 0,
          "terminal G=16 performs no advance", "burned at terminal");
}

static void test_boot_basics(void)
{
    sim_t sim;
    m4_boot_decision_t decision;

    begin_group(GROUP_GENERATIONS);
    sim_init(&sim, 0);
    decision = boot(&sim, 0);
    check(decision.action == M4_BOOT_NVS_LOSS && decision.floor == 0 &&
              decision.model_loadable,
          "G=0 with no NVS uses C(0)", decision.why);

    sim_init(&sim, 1);
    decision = boot(&sim, 1);
    check(decision.action == M4_BOOT_NVS_LOSS && decision.floor == 1024,
          "G=1 with no NVS uses C(1)", decision.why);
}

int main(void)
{
    printf("M4-I2 security-generation host fixture matrix\n");
    printf("%s\n\n", m4_generation_terminal_policy());

    test_unary_encoding();
    test_generations();
    test_non_prefix();
    test_partial_recovery();
    test_nvs_replay();
    test_future_generation();
    test_stale_floor();
    test_power_loss_matrix();
    test_compatibility();
    test_no_unintended_writes();
    test_no_advance_beyond_16();
    test_boot_basics();

    printf("\nAcceptance table:\n");
    {
        int i;
        int failed_groups = 0;

        for (i = 0; i < GROUP_COUNT; i++) {
            bool passed = group_failures[i] == 0 && group_checks[i] > 0;

            printf("  %-42s %s (%d checks)\n", group_names[i],
                   passed ? "PASS" : "FAIL", group_checks[i]);
            if (!passed) {
                failed_groups++;
            }
        }
        printf("\n%d checks, %d failures, %d failed groups\n", checks,
               failures, failed_groups);
        return failures == 0 ? 0 : 1;
    }
}
