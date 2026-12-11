// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 pure security-generation policy.
//
// This layer knows nothing about eFuse hardware, NVS or flash. It turns the raw
// 16-bit SECURE_VERSION field into a generation, validates the generation
// numbers used by the NVS floor record and the release record, and enforces the
// terminal G = 16 rules. The transaction layer in m4_generation_txn.h consumes
// these functions; the ESP32-S3 adapter in m4_generation_s3.c only reads the
// raw field.
//
// Authority: docs/M4-PROVISIONING.md sections 5.1, 5.1.1, 5.2, 5.3 and 5.5.
//
// The field is a unary thermometer: G = popcount(SECURE_VERSION), so a prefix
// value has exactly the low G bits set. A non-prefix value has a hole and must
// not be read as popcount, because that undercounts and could accept a model
// below the intended floor. The repair plan below derives the lower bound from
// the highest set bit and says which missing bits complete the prefix.

#ifndef M4_GENERATION_H
#define M4_GENERATION_H

#include <stdbool.h>
#include <stdint.h>

#define M4_SECURE_VERSION_BITS 16u
#define M4_MAX_GENERATION 16u
#define M4_VERSIONS_PER_GENERATION 1024u
#define M4_MODEL_CAP 16384u
#define M4_RETIREMENT_GENERATION 1u

// PASS: the value is valid and the rule holds.
// FAIL: the value is valid input but violates a policy rule. Reject it.
// BLOCKED: the value cannot be decided safely. Fail closed.
typedef enum {
    M4_GEN_PASS = 0,
    M4_GEN_FAIL,
    M4_GEN_BLOCKED
} m4_gen_status_t;

const char *m4_gen_status_name(m4_gen_status_t status);

// ---------------------------------------------------------------------------
// Unary SECURE_VERSION decoding.
// ---------------------------------------------------------------------------

typedef struct {
    uint16_t raw;
    bool prefix;       // raw is exactly the low `popcount` bits.
    unsigned popcount; // number of set bits.
    unsigned highest;  // 1-based position of the highest set bit, 0 if raw == 0.
    unsigned g;        // G when prefix; otherwise the repair lower bound g_min.
    unsigned g_min;    // highest set bit + 1, 0 if raw == 0.
} m4_anchor_t;

bool m4_anchor_is_prefix(uint16_t raw);
unsigned m4_anchor_popcount(uint16_t raw);
unsigned m4_anchor_highest_bit(uint16_t raw);

// Decodes any 16-bit value. Never fails: a non-prefix value sets
// anchor.prefix = false and anchor.g = anchor.g_min.
void m4_anchor_decode(uint16_t raw, m4_anchor_t *anchor);

// Returns the generation only for a prefix value. A non-prefix value yields
// M4_GEN_FAIL, because it must go through the repair policy instead.
m4_gen_status_t m4_anchor_generation(uint16_t raw, unsigned *generation);

// ---------------------------------------------------------------------------
// Floor and terminal generation.
// ---------------------------------------------------------------------------

bool m4_generation_valid(unsigned generation);
bool m4_generation_is_terminal(unsigned generation);
bool m4_generation_can_advance(unsigned generation);

// C(G) = G * 1024. Returns 0 for an invalid generation and sets *ok if given.
uint32_t m4_generation_floor(unsigned generation, bool *ok);

// Terminal policy text for reporting.
const char *m4_generation_terminal_policy(void);

// ---------------------------------------------------------------------------
// Partial-burn repair (section 5.1).
// ---------------------------------------------------------------------------

typedef struct {
    bool needs_repair;
    unsigned g_min;        // lower bound from the highest set bit.
    unsigned repair_g;     // prefix to complete to, max(g_min, staged target).
    uint16_t repair_mask;  // low bits that are still 0 and must be written.
    bool can_repair;       // running firmware's secure_version >= repair_g.
} m4_repair_plan_t;

// staged_target is the pending record's security_generation, or 0 when there is
// none. firmware_secure_version is the build value of the running image.
m4_gen_status_t m4_anchor_repair_plan(uint16_t raw, unsigned staged_target,
                                      unsigned firmware_secure_version,
                                      m4_repair_plan_t *plan);

// ---------------------------------------------------------------------------
// NVS floor fields and release/model compatibility.
// ---------------------------------------------------------------------------

typedef struct {
    uint32_t model_version;
    uint32_t security_generation;
    uint32_t release_key_generation;
    bool anchor_advance_pending;
} m4_floor_fields_t;

// Validates the numeric ranges and the invariant
// release_key_generation == floor(model_version / 1024). It does not compare
// against the eFuse G; the boot resolver does that because a pending record is
// allowed to be ahead of the eFuse.
m4_gen_status_t m4_floor_fields_validate(const m4_floor_fields_t *fields,
                                         const char **why);

// Requires min_security_generation == floor(model_version / 1024) ==
// release_key_generation and model_version <= 16384.
m4_gen_status_t m4_release_check(uint32_t model_version,
                                 uint32_t min_security_generation,
                                 uint32_t release_key_generation,
                                 const char **why);

// G_target = max(current_g, min_security_generation). Rejects a target above
// 16 and any attempt to advance from the terminal generation.
m4_gen_status_t m4_update_target(unsigned current_g,
                                 uint32_t min_security_generation,
                                 unsigned *target_g, const char **why);

// Requires C(g) <= model_version <= 16384 and, below the cap,
// model_version < C(g) + 1024.
m4_gen_status_t m4_model_floor_check(unsigned generation, uint32_t model_version,
                                     const char **why);

// The installed model must be at or above the effective floor V and at or
// below 16384.
m4_gen_status_t m4_installed_model_check(unsigned generation, uint32_t floor,
                                         uint32_t installed_model,
                                         const char **why);

// Full plan for an update that may require a generation advance.
typedef struct {
    unsigned current_g;
    unsigned target_g;
    uint32_t target_floor;     // C(target_g)
    uint32_t target_model;     // V_target = max(release model, C(target_g))
    bool requires_advance;     // target_g > current_g
    bool requires_firmware;    // the running image must carry SECURE_VERSION >= target_g
} m4_advance_plan_t;

m4_gen_status_t m4_advance_plan(unsigned current_g, uint32_t release_model,
                                uint32_t min_security_generation,
                                uint32_t release_key_generation,
                                unsigned firmware_secure_version,
                                m4_advance_plan_t *plan, const char **why);

#endif
