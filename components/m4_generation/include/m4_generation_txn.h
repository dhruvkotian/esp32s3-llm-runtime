// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 generation transaction and recovery state machine.
//
// This layer is pure logic. It never touches eFuse or flash directly: the
// caller supplies a m4_gen_ops_t table. The host fixture drives it with an
// in-memory store and a deterministic test MAC; the ESP32-S3 adapter in
// m4_generation_s3.c supplies read-only operations and deliberately disables
// the advance.
//
// The state machine implements the staged advance in
// docs/M4-PROVISIONING.md section 5.1.1 and the boot rules in section 5.3:
//
//   1. write and verify a pending NVS record,
//   2. burn SECURE_VERSION to the target,
//   3. read it back,
//   4. rewrite the record with the pending flag cleared,
//   5. confirm the OTA image.
//
// A power loss can interrupt any point. The next boot either completes the
// advance or falls back to C(G) = G * 1024. It never falls back below C(G) and
// never treats a non-prefix field as a lower generation.

#ifndef M4_GENERATION_TXN_H
#define M4_GENERATION_TXN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "m4_generation.h"

#define M4_FLOOR_MAGIC0 'M'
#define M4_FLOOR_MAGIC1 '4'
#define M4_FLOOR_MAGIC2 'F'
#define M4_FLOOR_MAGIC3 'L'
#define M4_FLOOR_RECORD_VERSION 2u
#define M4_FLOOR_SLOTS 2u
#define M4_MODEL_ID_BYTES 16u
#define M4_HASH_BYTES 32u

#define M4_FLOOR_FLAG_ACTIVE 0x0001u
#define M4_FLOOR_FLAG_PENDING 0x0002u

// Canonical byte layout, little-endian, no padding. The HMAC covers the fields
// before hmac (76 bytes). prev_hash is SHA-256 of the full preceding record
// including its hmac (108 bytes).
#define M4_FLOOR_FIELDS_BYTES 76u
#define M4_FLOOR_RECORD_BYTES 108u

typedef struct {
    uint8_t magic[4];
    uint16_t record_version;
    uint16_t flags;
    uint8_t model_id[M4_MODEL_ID_BYTES];
    uint32_t model_version;
    uint32_t security_generation;
    uint32_t release_key_generation;
    uint64_t counter;
    uint8_t prev_hash[M4_HASH_BYTES];
    uint8_t hmac[M4_HASH_BYTES];
} m4_floor_record_t;

// Points at which the fixture simulates a power loss. Each name is the action
// that has just completed, except PARTIAL_BURN, which models an interrupted
// burn that left a hole in the unary prefix.
typedef enum {
    M4_TXN_POINT_PENDING_WRITTEN = 0,
    M4_TXN_POINT_PENDING_VERIFIED,
    M4_TXN_POINT_ADVANCE_REQUESTED,
    M4_TXN_POINT_PARTIAL_BURN,
    M4_TXN_POINT_READBACK_DONE,
    M4_TXN_POINT_NVS_COMMITTED,
    M4_TXN_POINT_OTA_CONFIRMED,
    M4_TXN_POINT_COUNT
} m4_txn_point_t;

const char *m4_txn_point_name(m4_txn_point_t point);

typedef struct {
    void *ctx;

    // Read one NVS slot. Returns false when the slot is absent or unreadable.
    bool (*read_slot)(void *ctx, unsigned slot, m4_floor_record_t *record);
    // Write one NVS slot. Returns false on failure.
    bool (*write_slot)(void *ctx, unsigned slot,
                       const m4_floor_record_t *record);

    // Read the raw 16-bit SECURE_VERSION field.
    bool (*read_anchor)(void *ctx, uint16_t *raw);

    // Advance SECURE_VERSION to `target_g`. Returns false when advancement is
    // disabled or the burn failed. The operation may complete partially.
    // May be NULL. The ESP32-S3 adapter returns false until a later milestone.
    bool (*burn_anchor)(void *ctx, unsigned target_g);

    // SHA-256 over the canonical record bytes. include_hmac selects 108 bytes
    // (full record) or 76 bytes (fields only).
    bool (*hash_record)(void *ctx, const m4_floor_record_t *record,
                        bool include_hmac, uint8_t out[M4_HASH_BYTES]);

    // Compute and store record->hmac over the 76 field bytes.
    bool (*seal_record)(void *ctx, m4_floor_record_t *record);
    // Verify record->hmac in constant time.
    bool (*verify_record)(void *ctx, const m4_floor_record_t *record);

    // Called between steps. Returns true to simulate a power loss before the
    // operation continues. May be NULL.
    bool (*power_lost)(void *ctx, m4_txn_point_t point);

    // Confirm the running OTA image as valid. May be NULL when OTA is not in
    // scope for the caller.
    bool (*ota_confirm)(void *ctx);
} m4_gen_ops_t;

// ---------------------------------------------------------------------------
// Canonical encoding. Pure helpers shared by any adapter.
// ---------------------------------------------------------------------------

void m4_floor_record_encode(const m4_floor_record_t *record, bool include_hmac,
                            uint8_t out[M4_FLOOR_RECORD_BYTES]);
void m4_floor_record_decode(const uint8_t in[M4_FLOOR_RECORD_BYTES],
                            m4_floor_record_t *record);

// ---------------------------------------------------------------------------
// Boot decision (section 5.3).
// ---------------------------------------------------------------------------

typedef enum {
    M4_BOOT_OK = 0,          // committed record; model may load
    M4_BOOT_NVS_LOSS,        // no valid slot; floor falls back to C(G)
    M4_BOOT_NEEDS_REPAIR,    // non-prefix anchor; repair plan required first
    M4_BOOT_NEEDS_ADVANCE,   // pending record ahead of the anchor
    M4_BOOT_COMMIT_PENDING,  // anchor reached the target; clear the pending flag
    M4_BOOT_RESELECT_OTA,    // another slot must boot to complete the advance
    M4_BOOT_REJECT_FUTURE,   // record generation is ahead of the eFuse
    M4_BOOT_ANCHOR_STALE,    // record model is at or above C(G) + 1024
    M4_BOOT_RELEASE_REVOKED, // the recorded release generation is below G
    M4_BOOT_BLOCKED          // unreadable, ambiguous or cannot be repaired
} m4_boot_action_t;

const char *m4_boot_action_name(m4_boot_action_t action);

typedef struct {
    m4_boot_action_t action;
    unsigned generation;        // effective G after any planned repair
    uint32_t floor;             // effective exact V, at or above C(G)
    uint32_t anchor_floor;      // C(effective generation)
    bool model_loadable;        // caller may load the installed model
    bool anchor_advance_pending;
    bool anchor_stale;
    bool nvs_loss;
    bool release_revoked;
    bool needs_repair;
    unsigned repair_generation;
    uint16_t repair_mask;
    const char *why;
} m4_boot_decision_t;

// Resolves the boot state without writing anything. When a pending record is
// ahead of the anchor and the running firmware cannot complete the advance, the
// decision is M4_BOOT_RESELECT_OTA (or M4_BOOT_BLOCKED when no other slot can
// help). A non-prefix anchor yields M4_BOOT_NEEDS_REPAIR unless the running
// firmware cannot repair it, in which case the decision is M4_BOOT_BLOCKED.
m4_gen_status_t m4_txn_boot(const m4_gen_ops_t *ops,
                            unsigned firmware_secure_version,
                            m4_boot_decision_t *decision);

// ---------------------------------------------------------------------------
// Staged advance (section 5.1.1).
// ---------------------------------------------------------------------------

typedef enum {
    M4_ADV_COMPLETE = 0,
    M4_ADV_NOOP,        // target already reached
    M4_ADV_POWER_LOST,  // stopped at a fixture-injected power-loss point
    M4_ADV_PARTIAL,     // burn produced a partial prefix; repair is required
    M4_ADV_DISABLED,    // advancement is disabled on this platform
    M4_ADV_REJECTED     // policy or I/O failure; nothing irreversible happened
} m4_adv_status_t;

const char *m4_adv_status_name(m4_adv_status_t status);

typedef struct {
    m4_adv_status_t status;
    unsigned start_g;
    unsigned target_g;
    bool staged;
    bool burned;
    bool committed;
    bool ota_confirmed;
    bool partial_burn;
    const char *why;
} m4_advance_result_t;

// Stages, burns and commits one advance. If `ops->burn_anchor` is NULL the call
// returns M4_ADV_DISABLED before writing any NVS slot.
m4_adv_status_t m4_txn_advance(const m4_gen_ops_t *ops, unsigned target_g,
                               uint32_t target_model,
                               unsigned firmware_secure_version,
                               m4_advance_result_t *result);

// Completes an advance interrupted by a power loss and returns the resulting
// boot decision. It repairs a partial prefix when the running firmware supports
// the repair generation, completes a pending burn and clears the pending flag.
// A disabled burn adapter turns a needed completion into M4_BOOT_BLOCKED.
m4_gen_status_t m4_txn_resume(const m4_gen_ops_t *ops,
                              unsigned firmware_secure_version,
                              m4_boot_decision_t *decision);

#endif
