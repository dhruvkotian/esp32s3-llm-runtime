// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 pure security-generation policy. See m4_generation.h.

#include "m4_generation.h"

#include <stddef.h>

const char *m4_gen_status_name(m4_gen_status_t status)
{
    switch (status) {
    case M4_GEN_PASS:
        return "PASS";
    case M4_GEN_FAIL:
        return "FAIL";
    case M4_GEN_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

bool m4_anchor_is_prefix(uint16_t raw)
{
    unsigned g = m4_anchor_popcount(raw);
    uint32_t prefix = (1u << g) - 1u;

    return raw == (uint16_t)prefix;
}

unsigned m4_anchor_popcount(uint16_t raw)
{
    unsigned count = 0;
    unsigned i;

    for (i = 0; i < M4_SECURE_VERSION_BITS; i++) {
        count += (raw >> i) & 1u;
    }
    return count;
}

unsigned m4_anchor_highest_bit(uint16_t raw)
{
    int i;

    for (i = (int)M4_SECURE_VERSION_BITS - 1; i >= 0; i--) {
        if ((raw >> i) & 1u) {
            return (unsigned)i + 1u;
        }
    }
    return 0;
}

void m4_anchor_decode(uint16_t raw, m4_anchor_t *anchor)
{
    if (anchor == NULL) {
        return;
    }
    anchor->raw = raw;
    anchor->prefix = m4_anchor_is_prefix(raw);
    anchor->popcount = m4_anchor_popcount(raw);
    anchor->highest = m4_anchor_highest_bit(raw);
    anchor->g_min = anchor->highest;
    anchor->g = anchor->prefix ? anchor->popcount : anchor->g_min;
}

m4_gen_status_t m4_anchor_generation(uint16_t raw, unsigned *generation)
{
    if (generation == NULL) {
        return M4_GEN_BLOCKED;
    }
    if (!m4_anchor_is_prefix(raw)) {
        return M4_GEN_FAIL;
    }
    *generation = m4_anchor_popcount(raw);
    return M4_GEN_PASS;
}

bool m4_generation_valid(unsigned generation)
{
    return generation <= M4_MAX_GENERATION;
}

bool m4_generation_is_terminal(unsigned generation)
{
    return generation == M4_MAX_GENERATION;
}

bool m4_generation_can_advance(unsigned generation)
{
    return generation < M4_MAX_GENERATION;
}

uint32_t m4_generation_floor(unsigned generation, bool *ok)
{
    if (!m4_generation_valid(generation)) {
        if (ok != NULL) {
            *ok = false;
        }
        return 0;
    }
    if (ok != NULL) {
        *ok = true;
    }
    return generation * M4_VERSIONS_PER_GENERATION;
}

const char *m4_generation_terminal_policy(void)
{
    return "G=16 is terminal: floor 16384, only model 16384, no further advance";
}

m4_gen_status_t m4_anchor_repair_plan(uint16_t raw, unsigned staged_target,
                                      unsigned firmware_secure_version,
                                      m4_repair_plan_t *plan)
{
    m4_anchor_t anchor;
    unsigned repair_g;
    uint32_t low_mask;

    if (plan == NULL) {
        return M4_GEN_BLOCKED;
    }
    m4_anchor_decode(raw, &anchor);

    plan->needs_repair = !anchor.prefix;
    plan->g_min = anchor.g_min;
    plan->repair_g = anchor.prefix ? anchor.popcount : anchor.g_min;
    plan->repair_mask = 0;
    plan->can_repair = true;

    if (anchor.prefix) {
        return M4_GEN_PASS;
    }
    if (staged_target > M4_MAX_GENERATION) {
        plan->can_repair = false;
        return M4_GEN_BLOCKED;
    }

    repair_g = anchor.g_min;
    if (staged_target > repair_g) {
        repair_g = staged_target;
    }
    if (repair_g > M4_MAX_GENERATION) {
        plan->can_repair = false;
        return M4_GEN_BLOCKED;
    }

    low_mask = (1u << repair_g) - 1u;
    plan->repair_g = repair_g;
    plan->repair_mask = (uint16_t)(low_mask & (uint32_t)(~raw) & 0xffffu);
    plan->can_repair = firmware_secure_version >= repair_g;
    return plan->can_repair ? M4_GEN_PASS : M4_GEN_BLOCKED;
}

m4_gen_status_t m4_floor_fields_validate(const m4_floor_fields_t *fields,
                                         const char **why)
{
    if (why != NULL) {
        *why = "";
    }
    if (fields == NULL) {
        if (why != NULL) {
            *why = "missing floor record";
        }
        return M4_GEN_BLOCKED;
    }
    if (fields->model_version > M4_MODEL_CAP) {
        if (why != NULL) {
            *why = "model_version above the 16384 cap";
        }
        return M4_GEN_FAIL;
    }
    if (fields->security_generation > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "security_generation above 16";
        }
        return M4_GEN_FAIL;
    }
    if (fields->release_key_generation > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "release_key_generation above 16";
        }
        return M4_GEN_FAIL;
    }
    if (fields->release_key_generation !=
        fields->model_version / M4_VERSIONS_PER_GENERATION) {
        if (why != NULL) {
            *why = "release_key_generation does not match the model interval";
        }
        return M4_GEN_FAIL;
    }
    return M4_GEN_PASS;
}

m4_gen_status_t m4_release_check(uint32_t model_version,
                                 uint32_t min_security_generation,
                                 uint32_t release_key_generation,
                                 const char **why)
{
    if (why != NULL) {
        *why = "";
    }
    if (model_version > M4_MODEL_CAP) {
        if (why != NULL) {
            *why = "release model_version above the 16384 cap";
        }
        return M4_GEN_FAIL;
    }
    if (min_security_generation > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "release min_security_generation above 16";
        }
        return M4_GEN_FAIL;
    }
    if (min_security_generation !=
        model_version / M4_VERSIONS_PER_GENERATION) {
        if (why != NULL) {
            *why = "min_security_generation is not the model's interval";
        }
        return M4_GEN_FAIL;
    }
    if (release_key_generation != min_security_generation) {
        if (why != NULL) {
            *why = "release_key_generation differs from min_security_generation";
        }
        return M4_GEN_FAIL;
    }
    return M4_GEN_PASS;
}

m4_gen_status_t m4_update_target(unsigned current_g,
                                 uint32_t min_security_generation,
                                 unsigned *target_g, const char **why)
{
    unsigned target;

    if (why != NULL) {
        *why = "";
    }
    if (target_g == NULL) {
        return M4_GEN_BLOCKED;
    }
    if (!m4_generation_valid(current_g)) {
        if (why != NULL) {
            *why = "current generation above 16";
        }
        return M4_GEN_BLOCKED;
    }
    if (min_security_generation > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "a release cannot require a generation above 16";
        }
        return M4_GEN_FAIL;
    }
    target = current_g;
    if (min_security_generation > target) {
        target = min_security_generation;
    }
    if (target > M4_MAX_GENERATION) {
        if (why != NULL) {
            *why = "target generation above 16";
        }
        return M4_GEN_FAIL;
    }
    *target_g = target;
    return M4_GEN_PASS;
}

m4_gen_status_t m4_model_floor_check(unsigned generation, uint32_t model_version,
                                     const char **why)
{
    uint32_t floor;

    if (why != NULL) {
        *why = "";
    }
    if (!m4_generation_valid(generation)) {
        if (why != NULL) {
            *why = "generation above 16";
        }
        return M4_GEN_BLOCKED;
    }
    if (model_version > M4_MODEL_CAP) {
        if (why != NULL) {
            *why = "model_version above the 16384 cap";
        }
        return M4_GEN_FAIL;
    }
    floor = m4_generation_floor(generation, NULL);
    if (model_version < floor) {
        if (why != NULL) {
            *why = "model_version below the generation floor";
        }
        return M4_GEN_FAIL;
    }
    if (model_version >= floor + M4_VERSIONS_PER_GENERATION) {
        if (why != NULL) {
            *why = "model_version is above this generation's interval";
        }
        return M4_GEN_FAIL;
    }
    return M4_GEN_PASS;
}

m4_gen_status_t m4_installed_model_check(unsigned generation, uint32_t floor,
                                         uint32_t installed_model,
                                         const char **why)
{
    uint32_t anchor;

    if (why != NULL) {
        *why = "";
    }
    if (!m4_generation_valid(generation)) {
        if (why != NULL) {
            *why = "generation above 16";
        }
        return M4_GEN_BLOCKED;
    }
    anchor = m4_generation_floor(generation, NULL);
    if (floor < anchor || floor > M4_MODEL_CAP) {
        if (why != NULL) {
            *why = "effective floor is outside the generation interval";
        }
        return M4_GEN_FAIL;
    }
    if (installed_model > M4_MODEL_CAP) {
        if (why != NULL) {
            *why = "installed model above the 16384 cap";
        }
        return M4_GEN_FAIL;
    }
    if (installed_model < floor) {
        if (why != NULL) {
            *why = "installed model below the effective floor";
        }
        return M4_GEN_FAIL;
    }
    return M4_GEN_PASS;
}

m4_gen_status_t m4_advance_plan(unsigned current_g, uint32_t release_model,
                                uint32_t min_security_generation,
                                uint32_t release_key_generation,
                                unsigned firmware_secure_version,
                                m4_advance_plan_t *plan, const char **why)
{
    const char *reason = "";
    m4_gen_status_t status;
    unsigned target;
    uint32_t target_floor;
    uint32_t target_model;

    if (why != NULL) {
        *why = "";
    }
    if (plan == NULL) {
        return M4_GEN_BLOCKED;
    }

    status = m4_release_check(release_model, min_security_generation,
                              release_key_generation, &reason);
    if (status != M4_GEN_PASS) {
        if (why != NULL) {
            *why = reason;
        }
        return status;
    }
    if (!m4_generation_valid(current_g)) {
        if (why != NULL) {
            *why = "current generation above 16";
        }
        return M4_GEN_BLOCKED;
    }

    status = m4_update_target(current_g, min_security_generation, &target,
                              &reason);
    if (status != M4_GEN_PASS) {
        if (why != NULL) {
            *why = reason;
        }
        return status;
    }

    if (release_key_generation < current_g) {
        if (why != NULL) {
            *why = "release generation is revoked by the current generation";
        }
        return M4_GEN_FAIL;
    }
    if (release_key_generation != target) {
        if (why != NULL) {
            *why = "release generation is not the target generation";
        }
        return M4_GEN_FAIL;
    }

    target_floor = m4_generation_floor(target, NULL);
    target_model = release_model;
    if (target_model < target_floor) {
        target_model = target_floor;
    }

    status = m4_model_floor_check(target, target_model, &reason);
    if (status != M4_GEN_PASS) {
        if (why != NULL) {
            *why = reason;
        }
        return status;
    }

    if (firmware_secure_version < target) {
        if (why != NULL) {
            *why = "running firmware secure_version is below the target";
        }
        return M4_GEN_FAIL;
    }

    plan->current_g = current_g;
    plan->target_g = target;
    plan->target_floor = target_floor;
    plan->target_model = target_model;
    plan->requires_advance = target > current_g;
    plan->requires_firmware = target > current_g;
    return M4_GEN_PASS;
}
