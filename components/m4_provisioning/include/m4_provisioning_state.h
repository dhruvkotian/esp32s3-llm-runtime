// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 provisioned-identity state record.
//
// This module owns the five-state provisioning record from
// docs/M4-PROVISIONING.md section 6.2.3. It is pure: it has no NVS, flash or
// eFuse dependency. The caller supplies a m4_state_ops_t table. The host
// fixture uses an in-memory two-slot store and a deterministic K_state; the
// device adapter will use NVS and the HMAC peripheral in a later package.
//
// The eFuse security generation is still owned by m4_generation. This record
// never overrides G or C. It only records where the identity is in the
// provisioning lifecycle, and the boot resolver always takes G from the eFuse
// argument, never from the record.

#ifndef M4_PROVISIONING_STATE_H
#define M4_PROVISIONING_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "m4_generation.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M4_STATE_MAGIC0 'M'
#define M4_STATE_MAGIC1 '4'
#define M4_STATE_MAGIC2 'S'
#define M4_STATE_MAGIC3 'T'

#define M4_STATE_RECORD_VERSION 1u
#define M4_STATE_SLOTS 2u
#define M4_STATE_IDENTITY_BYTES 32u
#define M4_STATE_HASH_BYTES 32u

// Canonical byte layout, little-endian, no padding:
//   magic 4, record_version 2, state 2, flags 2, reserved 2,
//   security_generation 4, model_version 4, release_key_generation 4,
//   counter 8, identity_digest 32, prev_hash 32, hmac 32.
// The HMAC covers the first 96 field bytes. prev_hash is SHA-256 of the full
// preceding 128-byte record, including its HMAC.
#define M4_STATE_FIELDS_BYTES 96u
#define M4_STATE_RECORD_BYTES 128u

#define M4_STATE_FLAG_ACTIVE 0x0001u
#define M4_STATE_FLAG_PENDING 0x0002u

typedef enum {
    M4_STATE_BLANK = 0,
    M4_STATE_KEYS_READY = 1,
    M4_STATE_PROVISIONED = 2,
    M4_STATE_PRODUCTION_PENDING = 3,
    M4_STATE_PRODUCTION_ACTIVE = 4,
    M4_STATE_COUNT = 5
} m4_state_t;

typedef enum {
    M4_STATE_STATUS_PASS = 0,
    M4_STATE_STATUS_FAIL = 1,
    M4_STATE_STATUS_BLOCKED = 2
} m4_state_status_t;

typedef enum {
    M4_STATE_ACTION_OK = 0,
    M4_STATE_ACTION_ADOPT_IDENTITY = 1,
    M4_STATE_ACTION_RETRY_TRANSITION = 2,
    M4_STATE_ACTION_PRODUCTION_ACTIVE = 3,
    M4_STATE_ACTION_BLOCKED = 4
} m4_state_action_t;

// Points at which the fixture simulates a power loss. Each point is reached
// after the named operation has completed.
typedef enum {
    M4_STATE_POINT_PENDING_WRITTEN = 0,
    M4_STATE_POINT_PENDING_VERIFIED = 1,
    M4_STATE_POINT_COMMITTED = 2,
    M4_STATE_POINT_COUNT = 3
} m4_state_point_t;

typedef struct {
    uint8_t magic[4];
    uint16_t record_version;
    uint16_t state;
    uint16_t flags;
    uint16_t reserved;
    uint32_t security_generation;
    uint32_t model_version;
    uint32_t release_key_generation;
    uint64_t counter;
    uint8_t identity_digest[M4_STATE_IDENTITY_BYTES];
    uint8_t prev_hash[M4_STATE_HASH_BYTES];
    uint8_t hmac[M4_STATE_HASH_BYTES];
} m4_state_record_t;

typedef struct {
    void *ctx;
    // Read one of the two slots. Returns false when the slot is absent.
    bool (*read_slot)(void *ctx, unsigned slot, m4_state_record_t *record);
    // Write one slot. The caller has already sealed the record.
    bool (*write_slot)(void *ctx, unsigned slot,
                       const m4_state_record_t *record);
    // Compute the K_state HMAC over the first 96 field bytes.
    bool (*seal_record)(void *ctx, m4_state_record_t *record);
    // Verify the K_state HMAC in constant time.
    bool (*verify_record)(void *ctx, const m4_state_record_t *record);
    // SHA-256 of the full 128-byte record when include_hmac is true, or of the
    // 96 field bytes when it is false.
    bool (*hash_record)(void *ctx, const m4_state_record_t *record,
                        bool include_hmac,
                        uint8_t out[M4_STATE_HASH_BYTES]);
    // True when a committed m4keys/m4ds identity exists on the device.
    bool (*identity_present)(void *ctx);
    // SHA-256 of the device identity public key. Required only for
    // blank -> keys_ready.
    bool (*identity_digest)(void *ctx,
                            uint8_t out[M4_STATE_IDENTITY_BYTES]);
    // Test hook. Returns true when a power loss is injected at this point.
    bool (*power_lost)(void *ctx, m4_state_point_t point);
} m4_state_ops_t;

typedef struct {
    m4_state_t state;
    bool identity_present;
    bool keys_allowed;
    bool model_loadable;
    bool production_retired;
    bool needs_ota_select;
    bool needs_state_repair;
    uint32_t generation;
    uint32_t floor;
    uint64_t counter;
    const char *why;
} m4_state_decision_t;

typedef struct {
    m4_state_t from_state;
    m4_state_t to_state;
    bool staged;
    bool committed;
    bool repaired;
    bool noop;
    uint32_t generation;
    uint8_t identity_digest[M4_STATE_IDENTITY_BYTES];
    const char *why;
} m4_state_result_t;

// Canonical little-endian encode and decode. The HMAC is included.
void m4_state_record_encode(const m4_state_record_t *record,
                            uint8_t out[M4_STATE_RECORD_BYTES]);
void m4_state_record_decode(const uint8_t in[M4_STATE_RECORD_BYTES],
                            m4_state_record_t *record);

const char *m4_state_name(m4_state_t state);
const char *m4_state_action_name(m4_state_action_t action);
const char *m4_state_status_name(m4_state_status_t status);
const char *m4_state_point_name(m4_state_point_t point);

// Read-only boot resolver. It never writes a slot. The eFuse generation is the
// authority: the record cannot raise or lower it, and at G >= 1 every key
// operation is refused regardless of the recorded state.
m4_state_status_t m4_state_boot(const m4_state_ops_t *ops, uint32_t generation,
                                m4_state_decision_t *decision);

// Advance exactly one state. A no-op is reported as PASS with result->noop set.
// The function refuses to skip, to lower the state, to mint an identity when
// one is already committed, or to reach production_active without G >= 1 and a
// committed generation record.
m4_state_status_t m4_state_advance(const m4_state_ops_t *ops,
                                   m4_state_t target,
                                   uint32_t model_version,
                                   uint32_t release_key_generation,
                                   uint32_t generation,
                                   bool generation_committed,
                                   m4_state_result_t *result);

// Complete an adoption or repair left by a power loss, then return the boot
// decision. Idempotent. It adopts a durable identity into keys_ready after a
// power loss before the state write, and repairs production_active after G >= 1
// when the state record is still behind. It never regenerates an identity.
m4_state_status_t m4_state_resume(const m4_state_ops_t *ops,
                                  uint32_t generation,
                                  bool generation_committed,
                                  m4_state_decision_t *decision);

#ifdef __cplusplus
}
#endif

#endif
