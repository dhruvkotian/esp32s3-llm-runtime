// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 qualification-only D_SIGN provisioning sequence.
//
// This module implements the device side of docs/M4-PROVISIONING.md section
// 13.5, steps 1 to 15, as a pure state machine over an injected operations
// table. It is not a production provisioning path: it exists to run HQ-3.10
// and HQ-3.11 on sacrificial boards and to prove the durable order before any
// production implementation is written.
//
// The pure core has no eFuse, flash, NVS, partition, mbedTLS or esp_ds
// dependency. The device adapter in m4_dsign_device.c maps the operations to
// those APIs. The host fixture maps them to an in-memory backend.
//
// Durable order enforced here:
//   preconditions -> D_UNWRAP seal -> RSA-3072 key -> DS parameters ->
//   encrypt -> write and verify m4ds -> write dsign_pending -> burn KEY3 ->
//   verify purpose and protection bits -> burn WR_DIS.RD_DIS -> DS self-test ->
//   keys_ready.
//
// A failure at any step is terminal for that attempt. The only steps that may
// be retried are the ones that section 13.6 marks recoverable, and the caller
// decides that from the raw KEY3 state, not from this module.

#ifndef M4_DSIGN_H
#define M4_DSIGN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "m4_ds_params.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M4_DSIGN_SELFTEST_LABEL "m4/ds-selftest/v1"
#define M4_DSIGN_SELFTEST_LABEL_BYTES 17u
#define M4_DSIGN_MAC_BYTES 6u
#define M4_DSIGN_ATTEMPT_BYTES 32u
#define M4_DSIGN_HASH_BYTES 32u
#define M4_DSIGN_HMAC_KEY_BYTES 32u
#define M4_DSIGN_IV_BYTES 16u
#define M4_DSIGN_RSA_BYTES 384u
#define M4_DSIGN_RSA_WORDS 96u
#define M4_DSIGN_DS_RECORD_BYTES 1604u
#define M4_DSIGN_DS_STORED_BYTES 1616u
#define M4_DSIGN_DS_PARTITION_BYTES 4096u
#define M4_DSIGN_PENDING_BYTES 172u
#define M4_DSIGN_PENDING_MAGIC0 'M'
#define M4_DSIGN_PENDING_MAGIC1 '4'
#define M4_DSIGN_PENDING_MAGIC2 'D'
#define M4_DSIGN_PENDING_MAGIC3 'P'
#define M4_DSIGN_PENDING_VERSION 1u
#define M4_DSIGN_PURPOSE_DS 7u

typedef enum {
    M4_DSIGN_PASS = 0,
    M4_DSIGN_FAIL = 1,
    M4_DSIGN_BLOCKED = 2,
    M4_DSIGN_INTERRUPTED = 3,
    M4_DSIGN_QUARANTINE = 4,
    M4_DSIGN_SCRAP = 5
} m4_dsign_status_t;

// The raw KEY3 observation that decides which section 13.6 row applies. It is
// read after the attempt stops, never before, so it describes the state the
// next boot will see.
typedef enum {
    M4_DSIGN_KEY3_BLANK = 0,
    M4_DSIGN_KEY3_PURPOSE7_PROTECTED = 1,
    M4_DSIGN_KEY3_PURPOSE7_PARTIAL = 2,
    M4_DSIGN_KEY3_PARTIAL_KEY = 3
} m4_dsign_key3_state_t;

// The canonical SPI_BOOT_CRYPT_CNT states from the ESP32-S3 eFuse table:
//   0 disabled, 1 enabled (development), 3 disabled, 7 enabled (release).
// Anything else is noncanonical and is never an acceptable precondition. The
// count is not a boolean and must not be tested with an odd-bit shortcut
// alone, because raw 3 has two set bits and leaves encryption off.
typedef enum {
    M4_DSIGN_CRYPT_CNT_DISABLED = 0,
    M4_DSIGN_CRYPT_CNT_DEV_ENABLED = 1,
    M4_DSIGN_CRYPT_CNT_RELEASE_ENABLED = 2,
    M4_DSIGN_CRYPT_CNT_NONCANONICAL = 3
} m4_dsign_crypt_cnt_state_t;

// The section 13.6 outcome. NONE means no row applies: either the attempt
// passed, or a precondition stopped it before it was this device's turn.
typedef enum {
    M4_DSIGN_POLICY_NONE = 0,
    M4_DSIGN_POLICY_RESUME = 1,
    M4_DSIGN_POLICY_ATTEMPT_RESUME = 2,
    M4_DSIGN_POLICY_QUARANTINE = 3,
    M4_DSIGN_POLICY_SCRAP = 4,
    M4_DSIGN_POLICY_FAIL = 5
} m4_dsign_policy_t;

// The step numbers match section 13.5 where possible. Mode points, 0 is the
// precondition block, 8 is the m4ds write, 10 the KEY3 burn, 12 the
// read-disable freeze, 13 the self-test, 15 keys_ready.
typedef enum {
    M4_DSIGN_STEP_PRECONDITION = 0,
    M4_DSIGN_STEP_UNWRAP = 1,
    M4_DSIGN_STEP_KEYPAIR = 2,
    M4_DSIGN_STEP_PARAMS = 3,
    M4_DSIGN_STEP_RANDOM = 4,
    M4_DSIGN_STEP_ENCRYPT = 5,
    M4_DSIGN_STEP_M4DS_WRITE = 6,
    M4_DSIGN_STEP_M4DS_VERIFY = 7,
    M4_DSIGN_STEP_PENDING = 8,
    M4_DSIGN_STEP_KEY3_BURN = 9,
    M4_DSIGN_STEP_KEY3_VERIFY = 10,
    M4_DSIGN_STEP_MAP_FREEZE = 11,
    M4_DSIGN_STEP_SELFTEST = 12,
    M4_DSIGN_STEP_KEYS_READY = 13,
    M4_DSIGN_STEP_COUNT = 14
} m4_dsign_step_t;

// The plaintext DS parameters are m4_ds_params_t. Y, M and Rb are
// little-endian and zero padded to the target's maximum operand width, which
// is 4096 bits (512 bytes) on the ESP32-S3 even for a 3072-bit key. The key
// width is 3072 bits, so length is M4_DSIGN_RSA_WORDS - 1. Use
// m4_ds_params_from_rsa() to build them from a raw key; the device adapter
// copies the result into a word-aligned esp_ds_p_data_t.

// Opaque device key handle. The host backend stores a deterministic key; the
// device backend stores an mbedtls_rsa_context pointer.
typedef struct {
    void *impl;
} m4_dsign_key_t;

typedef struct {
    uint8_t magic[4];
    uint16_t version;
    uint16_t flags;
    uint32_t counter;
    uint8_t public_key_hash[M4_DSIGN_HASH_BYTES];
    uint8_t ds_record_hash[M4_DSIGN_HASH_BYTES];
    uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES];
    uint8_t prev_hash[M4_DSIGN_HASH_BYTES];
    uint8_t hmac[M4_DSIGN_HASH_BYTES];
} m4_dsign_pending_t;

typedef struct {
    m4_dsign_status_t status;
    m4_dsign_step_t failed_step;
    m4_dsign_key3_state_t key3_state;
    m4_dsign_policy_t policy;
    uint32_t generation;
    uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES];
    uint8_t public_key_hash[M4_DSIGN_HASH_BYTES];
    uint8_t ds_record_hash[M4_DSIGN_HASH_BYTES];
    const char *why;
} m4_dsign_result_t;

typedef bool (*m4_dsign_sha256_fn)(void *ctx, const uint8_t *data, size_t len,
                                   uint8_t out[M4_DSIGN_HASH_BYTES]);

typedef struct {
    void *ctx;

    // Read-only fuse and state facts.
    uint32_t (*generation)(void *ctx);
    bool (*secure_boot_enabled)(void *ctx);
    uint8_t (*spi_boot_crypt_cnt)(void *ctx);
    uint8_t (*key_purpose_3)(void *ctx);
    bool (*rd_dis_key3)(void *ctx);
    bool (*wr_dis_key3)(void *ctx);
    bool (*wr_dis_purpose_3)(void *ctx);
    bool (*wr_dis_rd_dis)(void *ctx);
    bool (*key3_unused)(void *ctx);
    bool (*state_is_production_active)(void *ctx);

    // Durable steps.
    bool (*seal_unwrap)(void *ctx);
    bool (*write_dsign_pending)(void *ctx, const m4_dsign_pending_t *pending);
    bool (*write_dsign_fault)(void *ctx, const m4_dsign_result_t *result);
    bool (*write_keys_ready)(void *ctx, const m4_dsign_pending_t *pending);

    // Supply the next state chain values for the new record. For a blank
    // device the adapter returns counter 1 and an all-zero prev_hash.
    bool (*next_state_chain)(void *ctx, uint32_t *counter,
                             uint8_t prev_hash[M4_DSIGN_HASH_BYTES]);

    // m4ds partition. ds_write and ds_read operate on the stored length,
    // including the zero padding. ds_read_tail reads the physically erased
    // tail with a raw read.
    bool (*ds_erase)(void *ctx);
    bool (*ds_write)(void *ctx, const uint8_t *record, size_t len);
    bool (*ds_read)(void *ctx, uint8_t *record, size_t len);
    bool (*ds_read_tail)(void *ctx, uint8_t *tail, size_t len);

    // Crypto.
    bool (*random)(void *ctx, uint8_t *out, size_t len);
    bool (*generate_key)(void *ctx, m4_dsign_key_t *key);
    void (*destroy_key)(void *ctx, m4_dsign_key_t *key);
    bool (*build_params)(void *ctx, const m4_dsign_key_t *key,
                         m4_ds_params_t *params);
    bool (*encrypt_params)(void *ctx, const m4_ds_params_t *params,
                           const uint8_t hmac_key[M4_DSIGN_HMAC_KEY_BYTES],
                           const uint8_t iv[M4_DSIGN_IV_BYTES],
                           uint8_t record[M4_DSIGN_DS_RECORD_BYTES]);
    bool (*ds_sign)(void *ctx, const uint8_t message[M4_DSIGN_RSA_BYTES],
                    const uint8_t record[M4_DSIGN_DS_RECORD_BYTES],
                    uint8_t signature[M4_DSIGN_RSA_BYTES]);
    bool (*verify)(void *ctx, const m4_dsign_key_t *key,
                   const uint8_t digest[M4_DSIGN_HASH_BYTES],
                   const uint8_t signature[M4_DSIGN_RSA_BYTES]);
    bool (*public_key_hash)(void *ctx, const m4_dsign_key_t *key,
                            uint8_t out[M4_DSIGN_HASH_BYTES]);
    bool (*sha256)(void *ctx, const uint8_t *data, size_t len,
                   uint8_t out[M4_DSIGN_HASH_BYTES]);

    // Irreversible burns. burn_key3 writes the 32-byte key as purpose 7 with
    // the three protection bits. burn_wr_dis_rd_dis sets WR_DIS.RD_DIS.
    bool (*burn_key3)(void *ctx, const uint8_t key[M4_DSIGN_HMAC_KEY_BYTES]);
    bool (*burn_wr_dis_rd_dis)(void *ctx);

    // Test hook. Returns true when the attempt must stop after the named step,
    // as if power was lost. Never set by the device adapter.
    bool (*power_lost)(void *ctx, m4_dsign_step_t step);
} m4_dsign_ops_t;

// Resume-only operations. This table deliberately has no key generation, no
// parameter build, no encryption, no m4ds write and no KEY3 burn. A purpose-7
// block can therefore only be resumed by re-checking the stored record with
// the existing key, never by repeating the provisioning sequence.
typedef struct {
    void *ctx;

    // Read-only KEY3 facts.
    bool (*key3_unused)(void *ctx);
    uint8_t (*key_purpose_3)(void *ctx);
    bool (*rd_dis_key3)(void *ctx);
    bool (*wr_dis_key3)(void *ctx);
    bool (*wr_dis_purpose_3)(void *ctx);
    bool (*wr_dis_rd_dis)(void *ctx);

    // Set only the missing one-way protection bits on an existing purpose-7
    // block. Must never write the key or the purpose again.
    bool (*complete_key3_protection)(void *ctx);

    // Stored records.
    bool (*ds_read)(void *ctx, uint8_t *record, size_t len);
    bool (*ds_read_tail)(void *ctx, uint8_t *tail, size_t len);
    bool (*read_dsign_pending)(void *ctx, m4_dsign_pending_t *pending);
    bool (*verify_dsign_pending)(void *ctx,
                                 const m4_dsign_pending_t *pending);

    // Durable terminal state. A recorded dsign_fault means the attempt has
    // already failed and must not be signed again. A durable keys_ready means
    // the identity is already complete and must be re-exported, not re-signed.
    // Both are read-only here; the resume path never clears or replaces them.
    bool (*terminal_fault_recorded)(void *ctx);
    bool (*keys_ready_recorded)(void *ctx);

    // Crypto through the existing key.
    bool (*ds_sign)(void *ctx, const uint8_t message[M4_DSIGN_RSA_BYTES],
                    const uint8_t record[M4_DSIGN_DS_RECORD_BYTES],
                    uint8_t signature[M4_DSIGN_RSA_BYTES]);
    bool (*verify_public)(void *ctx,
                          const uint8_t public_key_hash[M4_DSIGN_HASH_BYTES],
                          const uint8_t digest[M4_DSIGN_HASH_BYTES],
                          const uint8_t signature[M4_DSIGN_RSA_BYTES]);
    m4_dsign_sha256_fn sha256;

    // Durable steps. The read-disable freeze is conditional: it is skipped
    // when WR_DIS.RD_DIS already reads 1.
    bool (*burn_wr_dis_rd_dis)(void *ctx);
    bool (*write_keys_ready)(void *ctx, const m4_dsign_pending_t *pending);
    bool (*write_dsign_fault)(void *ctx, const m4_dsign_result_t *result);

    // Test hook, same contract as m4_dsign_ops_t.power_lost.
    bool (*power_lost)(void *ctx, m4_dsign_step_t step);
} m4_dsign_resume_ops_t;

const char *m4_dsign_status_name(m4_dsign_status_t status);
const char *m4_dsign_step_name(m4_dsign_step_t step);
const char *m4_dsign_key3_state_name(m4_dsign_key3_state_t state);
const char *m4_dsign_policy_name(m4_dsign_policy_t policy);

// Classify a raw SPI_BOOT_CRYPT_CNT value against the canonical S3 table. This
// is the single source of truth for the precondition in both the pure core and
// the qualification gate. It never treats 3 or any other even-popcount value
// as enabled.
m4_dsign_crypt_cnt_state_t m4_dsign_crypt_cnt_state(uint8_t raw);
const char *m4_dsign_crypt_cnt_state_name(m4_dsign_crypt_cnt_state_t state);

// Read the raw KEY3 fields through the operations table. Used after an attempt
// stops so the result describes what the next boot will observe.
m4_dsign_key3_state_t m4_dsign_read_key3_state(const m4_dsign_ops_t *ops);

// Classify the raw KEY3 facts. This is the single rule used by both the normal
// attempt and the resume path.
m4_dsign_key3_state_t m4_dsign_classify_key3(bool unused, uint8_t purpose,
                                             bool rd_dis, bool wr_dis,
                                             bool wr_dis_purpose);

// Serialise the pending record, little-endian, no padding.
void m4_dsign_pending_encode(const m4_dsign_pending_t *pending,
                             uint8_t out[M4_DSIGN_PENDING_BYTES]);

// SHA-256(ASCII("m4/ds-selftest/v1") || device_mac[6] || attempt_id[32]).
bool m4_dsign_self_test_digest(const m4_dsign_ops_t *ops,
                               const uint8_t mac[M4_DSIGN_MAC_BYTES],
                               const uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES],
                               uint8_t out[M4_DSIGN_HASH_BYTES]);

// Same digest with an explicit SHA-256 callback, for the resume path.
bool m4_dsign_self_test_digest_fn(m4_dsign_sha256_fn sha256, void *ctx,
                                  const uint8_t mac[M4_DSIGN_MAC_BYTES],
                                  const uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES],
                                  uint8_t out[M4_DSIGN_HASH_BYTES]);

// EMSA-PKCS1-v1_5 encode a SHA-256 digest into the 384-byte little-endian
// block esp_ds_sign() expects. The block is the big-endian EM reversed.
bool m4_dsign_emsa_pkcs1_sha256(const uint8_t digest[M4_DSIGN_HASH_BYTES],
                                uint8_t out[M4_DSIGN_RSA_BYTES]);

// Explicit wipe of a named buffer. Used on every exit path. This proves only
// the named buffer; it does not prove compiler temporaries, registers or
// stack copies were erased.
void m4_dsign_zeroise(void *buffer, size_t len);

// True when the raw readback in buf is the expected value; used to compare the
// m4ds readback without early exit.
bool m4_dsign_bytes_equal(const uint8_t *a, const uint8_t *b, size_t len);

// Run the sequence. On PASS the identity is durable in keys_ready. On FAIL,
// BLOCKED, QUARANTINE or SCRAP the result names the step and the reason. Every
// named secret buffer is wiped on every path.
m4_dsign_status_t m4_dsign_run(const m4_dsign_ops_t *ops,
                               const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
                               m4_dsign_result_t *result);

// Resume an attempt that stopped after the KEY3 burn. Only a purpose-7 block
// is accepted. The stored m4ds record must match the authenticated pending
// record, and the DS self-test must pass with the existing key before
// keys_ready is written. The resume table has no generation, encryption, m4ds
// write or KEY3 burn operation, so a resume cannot repeat them.
m4_dsign_status_t m4_dsign_resume(const m4_dsign_resume_ops_t *ops,
                                  const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
                                  m4_dsign_result_t *result);

#ifdef __cplusplus
}
#endif

#endif
