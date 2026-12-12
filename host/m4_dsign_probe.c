// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host fixture matrix for the qualification-only D_SIGN sequence.
//
// The probe links the pure m4_dsign core and drives it through an in-memory
// backend. It proves the durable order, the section 13.6 classification and
// the precondition refusals without a board.
//
// Two things are simulated deliberately and are marked as such:
//   - the RSA-3072 and DS peripheral are replaced by a deterministic keyed
//     function with the same call contract, so the self-test plumbing is
//     exercised but the cryptography is not. The real DS qualification is
//     HQ-3.10 on hardware.
//   - the eFuse burns are fields in the backend. The real bit-level burn and
//     the ESP-IDF write path are HQ-3.9 and HQ-3.10.
//
// Usage:
//   m4_dsign_probe            run the host matrix
//   m4_dsign_probe --vector   emit the self-test message, digest and EMSA block

#include "m4_dsign.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "secure/rt_sec_format.h"

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_ENCODING = 0,
    GROUP_SUCCESS,
    GROUP_PRECONDITION,
    GROUP_POWER_LOSS,
    GROUP_FAILURE,
    GROUP_RESUME,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Encoding and known-answer vectors",
    "Success path and durable order",
    "Precondition refusals",
    "Power loss at each durable point",
    "Injected step failures",
    "Resume without regeneration",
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

static void check(bool condition, const char *name, const char *detail)
{
    checks++;
    group_checks[current_group]++;
    if (condition) {
        printf("PASS  %s\n", name);
    } else {
        failures++;
        group_failures[current_group]++;
        printf("FAIL  %s", name);
        if (detail != NULL) {
            printf(": %s", detail);
        }
        printf("\n");
    }
}

// ------------------------------------------------------------- backend -----

enum {
    FAIL_NONE = 0,
    FAIL_BURN_KEY3_BLANK,
    FAIL_BURN_KEY3_PARTIAL_PURPOSE0,
    FAIL_BURN_KEY3_PARTIAL_PURPOSE7,
    FAIL_BURN_RD_DIS,
    FAIL_DS_WRITE_CORRUPT,
    FAIL_PENDING_WRITE,
    FAIL_KEYS_READY_WRITE,
    FAIL_DS_SIGN,
    FAIL_VERIFY,
    FAIL_COMPLETE_PROTECTION,
    FAIL_STRONGEST_DS_RECORD,
};

typedef struct {
    // eFuse model.
    uint32_t generation;
    bool secure_boot_en;
    uint8_t crypt_cnt;
    uint8_t purpose3;
    bool rd_dis_key3;
    bool wr_dis_key3;
    bool wr_dis_purpose3;
    bool wr_dis_rd_dis;
    bool key3_blank;
    bool production_active;

    // Storage.
    uint8_t m4ds[M4_DSIGN_DS_PARTITION_BYTES];
    bool m4ds_erased;
    uint8_t pending[M4_DSIGN_PENDING_BYTES];
    m4_dsign_pending_t pending_rec;
    bool pending_written;
    bool pending_cleared;
    bool pending_valid;
    bool pending_tampered;
    bool keys_ready_written;
    bool fault_recorded;
    uint8_t public_key_hash[M4_DSIGN_HASH_BYTES];

    // Crypto model.
    uint8_t key_seed;
    bool key_destroyed;
    uint8_t burned_key[M4_DSIGN_HMAC_KEY_BYTES];
    bool burned_key_valid;

    // Call counters. A resume must not increase any of the first three.
    int keygen_calls;
    int key3_burn_calls;
    int ds_write_calls;
    int complete_protection_calls;
    int ds_sign_calls;

    // Scripting.
    bool power_lost_armed;
    m4_dsign_step_t power_lost_at;
    int fail_mode;
    uint8_t order[16];
    int order_len;
} backend_t;

static void log_op(backend_t *b, uint8_t op)
{
    if (b->order_len < (int)sizeof(b->order)) {
        b->order[b->order_len++] = op;
    }
}

static bool order_has(const backend_t *b, uint8_t op)
{
    for (int i = 0; i < b->order_len; i++) {
        if (b->order[i] == op) {
            return true;
        }
    }
    return false;
}

static int order_index(const backend_t *b, uint8_t op)
{
    for (int i = 0; i < b->order_len; i++) {
        if (b->order[i] == op) {
            return i;
        }
    }
    return -1;
}

// Order tokens. They are distinct from the step enum on purpose: the probe
// asserts the sequence of durable effects, not the sequence of calls.
enum {
    OP_SEAL_UNWRAP = 1,
    OP_M4DS_ERASE,
    OP_M4DS_WRITE,
    OP_M4DS_READ,
    OP_PENDING_WRITE,
    OP_KEY3_BURN,
    OP_RD_DIS_BURN,
    OP_KEYS_READY,
    OP_COMPLETE_PROTECTION,
};

static backend_t *as_backend(void *ctx)
{
    return (backend_t *)ctx;
}

static uint32_t op_generation(void *ctx)
{
    return as_backend(ctx)->generation;
}

static bool op_secure_boot(void *ctx)
{
    return as_backend(ctx)->secure_boot_en;
}

static uint8_t op_crypt_cnt(void *ctx)
{
    return as_backend(ctx)->crypt_cnt;
}

static uint8_t op_purpose3(void *ctx)
{
    return as_backend(ctx)->purpose3;
}

static bool op_rd_dis(void *ctx)
{
    return as_backend(ctx)->rd_dis_key3;
}

static bool op_wr_dis(void *ctx)
{
    return as_backend(ctx)->wr_dis_key3;
}

static bool op_wr_dis_purpose(void *ctx)
{
    return as_backend(ctx)->wr_dis_purpose3;
}

static bool op_wr_dis_rd(void *ctx)
{
    return as_backend(ctx)->wr_dis_rd_dis;
}

static bool op_key3_unused(void *ctx)
{
    backend_t *b = as_backend(ctx);
    return b->key3_blank && b->purpose3 == 0 && !b->rd_dis_key3 &&
           !b->wr_dis_key3 && !b->wr_dis_purpose3;
}

static bool op_production_active(void *ctx)
{
    return as_backend(ctx)->production_active;
}

static bool op_seal_unwrap(void *ctx)
{
    log_op(as_backend(ctx), OP_SEAL_UNWRAP);
    return true;
}

static bool op_next_chain(void *ctx, uint32_t *counter, uint8_t *prev)
{
    (void)ctx;
    *counter = 1;
    memset(prev, 0, M4_DSIGN_HASH_BYTES);
    return true;
}

static bool op_write_pending(void *ctx, const m4_dsign_pending_t *pending)
{
    backend_t *b = as_backend(ctx);
    if (b->fail_mode == FAIL_PENDING_WRITE) {
        return false;
    }
    m4_dsign_pending_encode(pending, b->pending);
    b->pending_rec = *pending;
    b->pending_valid = true;
    b->pending_written = true;
    log_op(b, OP_PENDING_WRITE);
    return true;
}

static bool op_write_fault(void *ctx, const m4_dsign_result_t *result)
{
    backend_t *b = as_backend(ctx);
    (void)result;
    b->fault_recorded = true;
    return true;
}

static bool op_write_keys_ready(void *ctx, const m4_dsign_pending_t *pending)
{
    backend_t *b = as_backend(ctx);
    (void)pending;
    if (b->fail_mode == FAIL_KEYS_READY_WRITE) {
        return false;
    }
    b->keys_ready_written = true;
    b->pending_cleared = true;
    log_op(b, OP_KEYS_READY);
    return true;
}

static bool op_ds_erase(void *ctx)
{
    backend_t *b = as_backend(ctx);
    memset(b->m4ds, 0xFF, sizeof(b->m4ds));
    b->m4ds_erased = true;
    log_op(b, OP_M4DS_ERASE);
    return true;
}

static bool op_ds_write(void *ctx, const uint8_t *record, size_t len)
{
    backend_t *b = as_backend(ctx);
    b->ds_write_calls++;
    if (b->fail_mode == FAIL_DS_WRITE_CORRUPT) {
        memcpy(b->m4ds, record, len);
        b->m4ds[0] ^= 0x5A;
        log_op(b, OP_M4DS_WRITE);
        return true;
    }
    memcpy(b->m4ds, record, len);
    log_op(b, OP_M4DS_WRITE);
    return true;
}

static bool op_ds_read(void *ctx, uint8_t *record, size_t len)
{
    memcpy(record, as_backend(ctx)->m4ds, len);
    log_op(as_backend(ctx), OP_M4DS_READ);
    return true;
}

static bool op_ds_read_tail(void *ctx, uint8_t *tail, size_t len)
{
    (void)ctx;
    memset(tail, 0xFF, len);
    return true;
}

static bool op_random(void *ctx, uint8_t *out, size_t len)
{
    backend_t *b = as_backend(ctx);
    for (size_t i = 0; i < len; i++) {
        out[i] = (uint8_t)(0xA0u + b->key_seed + i * 7u);
    }
    return true;
}

static bool op_generate_key(void *ctx, m4_dsign_key_t *key)
{
    backend_t *b = as_backend(ctx);
    b->keygen_calls++;
    key->impl = b;
    return true;
}

static void op_destroy_key(void *ctx, m4_dsign_key_t *key)
{
    backend_t *b = as_backend(ctx);
    key->impl = NULL;
    b->key_destroyed = true;
}

static bool op_build_params(void *ctx, const m4_dsign_key_t *key,
                            m4_ds_params_t *params)
{
    backend_t *b = as_backend(ctx);
    (void)key;
    // A real 3072-bit key occupies the low 96 words; the ESP32-S3 operand
    // width pads them to 128 words with zero. Keep that shape so the fixture
    // does not accidentally accept a wrongly padded record.
    memset(params, 0, sizeof(*params));
    for (unsigned i = 0; i < M4_DSIGN_RSA_WORDS; i++) {
        params->y[i] = 0x01010101u * (uint32_t)(b->key_seed + i);
        params->m[i] = 0x02020202u * (uint32_t)(b->key_seed + i);
        params->rb[i] = 0x03030303u * (uint32_t)(b->key_seed + i);
    }
    params->m_prime = 0x12345678u + b->key_seed;
    params->length = M4_DSIGN_RSA_WORDS - 1u;
    return true;
}

static bool op_encrypt_params(void *ctx, const m4_ds_params_t *params,
                              const uint8_t hmac_key[M4_DSIGN_HMAC_KEY_BYTES],
                              const uint8_t iv[M4_DSIGN_IV_BYTES],
                              uint8_t record[M4_DSIGN_DS_RECORD_BYTES])
{
    (void)ctx;
    (void)hmac_key;
    (void)iv;
    rt_sec_sha256_t sha;
    uint8_t block[32];
    const uint8_t *raw = (const uint8_t *)params;
    rt_sec_sha256_init(&sha);
    rt_sec_sha256_update(&sha, "m4/ds-record/v1", 16);
    rt_sec_sha256_update(&sha, raw, sizeof(*params));
    rt_sec_sha256_final(&sha, block);
    for (size_t i = 0; i < M4_DSIGN_DS_RECORD_BYTES; i++) {
        record[i] = block[i % sizeof(block)];
        block[i % sizeof(block)] ^= (uint8_t)(i * 131u);
    }
    return true;
}

// Deterministic stand-in for RSA-3072 signing. It is keyed by the backend seed
// and the message block, so sign and verify agree only for the same key and
// the same encoded digest.
static void fake_signature(uint8_t seed, const uint8_t *message, size_t len,
                           uint8_t out[M4_DSIGN_RSA_BYTES])
{
    rt_sec_sha256_t sha;
    uint8_t block[32];
    uint8_t salt = seed;
    for (unsigned round = 0; round < M4_DSIGN_RSA_BYTES / 32; round++) {
        rt_sec_sha256_init(&sha);
        rt_sec_sha256_update(&sha, &salt, 1);
        rt_sec_sha256_update(&sha, &round, sizeof(round));
        rt_sec_sha256_update(&sha, message, len);
        rt_sec_sha256_final(&sha, block);
        memcpy(out + round * 32, block, 32);
        salt = block[0];
    }
}

static bool op_ds_sign(void *ctx, const uint8_t message[M4_DSIGN_RSA_BYTES],
                       const uint8_t record[M4_DSIGN_DS_RECORD_BYTES],
                       uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    backend_t *b = as_backend(ctx);
    (void)record;
    b->ds_sign_calls++;
    if (b->fail_mode == FAIL_DS_SIGN) {
        return false;
    }
    fake_signature(b->key_seed, message, M4_DSIGN_RSA_BYTES, signature);
    return true;
}

static bool op_verify(void *ctx, const m4_dsign_key_t *key,
                      const uint8_t digest[M4_DSIGN_HASH_BYTES],
                      const uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    backend_t *b = as_backend(ctx);
    (void)key;
    if (b->fail_mode == FAIL_VERIFY) {
        return false;
    }
    uint8_t message[M4_DSIGN_RSA_BYTES];
    uint8_t expected[M4_DSIGN_RSA_BYTES];
    m4_dsign_emsa_pkcs1_sha256(digest, message);
    fake_signature(b->key_seed, message, sizeof(message), expected);
    return m4_dsign_bytes_equal(signature, expected, M4_DSIGN_RSA_BYTES);
}

static bool op_public_key_hash(void *ctx, const m4_dsign_key_t *key,
                               uint8_t out[M4_DSIGN_HASH_BYTES])
{
    backend_t *b = as_backend(ctx);
    (void)key;
    rt_sec_sha256_t sha;
    uint8_t tag = b->key_seed;
    rt_sec_sha256_init(&sha);
    rt_sec_sha256_update(&sha, "m4/dsign-public/v1", 18);
    rt_sec_sha256_update(&sha, &tag, 1);
    rt_sec_sha256_final(&sha, out);
    memcpy(b->public_key_hash, out, M4_DSIGN_HASH_BYTES);
    return true;
}

static bool op_complete_protection(void *ctx)
{
    backend_t *b = as_backend(ctx);
    b->complete_protection_calls++;
    if (b->fail_mode == FAIL_COMPLETE_PROTECTION) {
        return false;
    }
    // Only the missing one-way bit. The key and the purpose are untouched.
    b->rd_dis_key3 = true;
    log_op(b, OP_COMPLETE_PROTECTION);
    return true;
}

static bool op_read_pending(void *ctx, m4_dsign_pending_t *pending)
{
    backend_t *b = as_backend(ctx);
    if (!b->pending_valid) {
        return false;
    }
    *pending = b->pending_rec;
    return true;
}

static bool op_verify_pending(void *ctx, const m4_dsign_pending_t *pending)
{
    backend_t *b = as_backend(ctx);
    (void)pending;
    return b->pending_valid && !b->pending_tampered;
}

static bool op_terminal_fault_recorded(void *ctx)
{
    return as_backend(ctx)->fault_recorded;
}

static bool op_keys_ready_recorded(void *ctx)
{
    return as_backend(ctx)->keys_ready_written;
}

static bool op_verify_public(void *ctx,
                             const uint8_t public_key_hash[M4_DSIGN_HASH_BYTES],
                             const uint8_t digest[M4_DSIGN_HASH_BYTES],
                             const uint8_t signature[M4_DSIGN_RSA_BYTES])
{
    backend_t *b = as_backend(ctx);
    if (b->fail_mode == FAIL_VERIFY) {
        return false;
    }
    if (!m4_dsign_bytes_equal(public_key_hash, b->public_key_hash,
                              M4_DSIGN_HASH_BYTES)) {
        return false;
    }
    uint8_t message[M4_DSIGN_RSA_BYTES];
    uint8_t expected[M4_DSIGN_RSA_BYTES];
    m4_dsign_emsa_pkcs1_sha256(digest, message);
    fake_signature(b->key_seed, message, sizeof(message), expected);
    return m4_dsign_bytes_equal(signature, expected, M4_DSIGN_RSA_BYTES);
}

static bool op_sha256(void *ctx, const uint8_t *data, size_t len,
                      uint8_t out[M4_DSIGN_HASH_BYTES])
{
    (void)ctx;
    rt_sec_sha256(data, len, out);
    return true;
}

static bool op_burn_key3(void *ctx, const uint8_t key[M4_DSIGN_HMAC_KEY_BYTES])
{
    backend_t *b = as_backend(ctx);
    b->key3_burn_calls++;
    switch (b->fail_mode) {
    case FAIL_BURN_KEY3_BLANK:
        return false;
    case FAIL_BURN_KEY3_PARTIAL_PURPOSE0:
        b->key3_blank = false;
        b->purpose3 = 0;
        return false;
    case FAIL_BURN_KEY3_PARTIAL_PURPOSE7:
        b->key3_blank = false;
        b->purpose3 = M4_DSIGN_PURPOSE_DS;
        b->wr_dis_key3 = true;
        b->wr_dis_purpose3 = true;
        b->rd_dis_key3 = false;
        return false;
    default:
        break;
    }
    memcpy(b->burned_key, key, sizeof(b->burned_key));
    b->burned_key_valid = true;
    b->key3_blank = false;
    b->purpose3 = M4_DSIGN_PURPOSE_DS;
    b->rd_dis_key3 = true;
    b->wr_dis_key3 = true;
    b->wr_dis_purpose3 = true;
    log_op(b, OP_KEY3_BURN);
    return true;
}

static bool op_burn_rd_dis(void *ctx)
{
    backend_t *b = as_backend(ctx);
    if (b->fail_mode == FAIL_BURN_RD_DIS) {
        return false;
    }
    b->wr_dis_rd_dis = true;
    log_op(b, OP_RD_DIS_BURN);
    return true;
}

static bool op_power_lost(void *ctx, m4_dsign_step_t step)
{
    backend_t *b = as_backend(ctx);
    if (b->power_lost_armed && b->power_lost_at == step) {
        b->power_lost_armed = false;
        return true;
    }
    return false;
}

static void backend_init(backend_t *b)
{
    memset(b, 0, sizeof(*b));
    b->secure_boot_en = true;
    b->crypt_cnt = 1;
    b->key3_blank = true;
    b->key_seed = 0x42;
    b->fail_mode = FAIL_NONE;
    memset(b->m4ds, 0xFF, sizeof(b->m4ds));
}

static m4_dsign_ops_t make_ops(backend_t *b)
{
    m4_dsign_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = b;
    ops.generation = op_generation;
    ops.secure_boot_enabled = op_secure_boot;
    ops.spi_boot_crypt_cnt = op_crypt_cnt;
    ops.key_purpose_3 = op_purpose3;
    ops.rd_dis_key3 = op_rd_dis;
    ops.wr_dis_key3 = op_wr_dis;
    ops.wr_dis_purpose_3 = op_wr_dis_purpose;
    ops.wr_dis_rd_dis = op_wr_dis_rd;
    ops.key3_unused = op_key3_unused;
    ops.state_is_production_active = op_production_active;
    ops.seal_unwrap = op_seal_unwrap;
    ops.next_state_chain = op_next_chain;
    ops.write_dsign_pending = op_write_pending;
    ops.write_dsign_fault = op_write_fault;
    ops.write_keys_ready = op_write_keys_ready;
    ops.ds_erase = op_ds_erase;
    ops.ds_write = op_ds_write;
    ops.ds_read = op_ds_read;
    ops.ds_read_tail = op_ds_read_tail;
    ops.random = op_random;
    ops.generate_key = op_generate_key;
    ops.destroy_key = op_destroy_key;
    ops.build_params = op_build_params;
    ops.encrypt_params = op_encrypt_params;
    ops.ds_sign = op_ds_sign;
    ops.verify = op_verify;
    ops.public_key_hash = op_public_key_hash;
    ops.sha256 = op_sha256;
    ops.burn_key3 = op_burn_key3;
    ops.burn_wr_dis_rd_dis = op_burn_rd_dis;
    ops.power_lost = op_power_lost;
    return ops;
}

static m4_dsign_resume_ops_t make_resume_ops(backend_t *b)
{
    m4_dsign_resume_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = b;
    ops.key3_unused = op_key3_unused;
    ops.key_purpose_3 = op_purpose3;
    ops.rd_dis_key3 = op_rd_dis;
    ops.wr_dis_key3 = op_wr_dis;
    ops.wr_dis_purpose_3 = op_wr_dis_purpose;
    ops.wr_dis_rd_dis = op_wr_dis_rd;
    ops.complete_key3_protection = op_complete_protection;
    ops.ds_read = op_ds_read;
    ops.ds_read_tail = op_ds_read_tail;
    ops.read_dsign_pending = op_read_pending;
    ops.verify_dsign_pending = op_verify_pending;
    ops.terminal_fault_recorded = op_terminal_fault_recorded;
    ops.keys_ready_recorded = op_keys_ready_recorded;
    ops.ds_sign = op_ds_sign;
    ops.verify_public = op_verify_public;
    ops.sha256 = op_sha256;
    ops.burn_wr_dis_rd_dis = op_burn_rd_dis;
    ops.write_keys_ready = op_write_keys_ready;
    ops.write_dsign_fault = op_write_fault;
    ops.power_lost = op_power_lost;
    return ops;
}

static const uint8_t DEVICE_MAC[M4_DSIGN_MAC_BYTES] = {
    0x3c, 0xdc, 0x75, 0x6f, 0x09, 0xac,
};

// ------------------------------------------------------------- encoding ----

static void group_encoding(void)
{
    begin_group(GROUP_ENCODING);

    // SHA-256 over the reversed 384-byte EMSA block for digest 00..1f. The
    // value was produced independently from the PKCS#1 v1.5 construction.
    uint8_t digest[32];
    for (int i = 0; i < 32; i++) {
        digest[i] = (uint8_t)i;
    }
    uint8_t emsa[384];
    check(m4_dsign_emsa_pkcs1_sha256(digest, emsa), "EMSA encode returns true",
          NULL);
    check(emsa[0] == 0x1f && emsa[1] == 0x1e && emsa[2] == 0x1d &&
              emsa[3] == 0x1c,
          "EMSA little-endian block starts with the reversed digest", NULL);
    check(emsa[382] == 0x01 && emsa[383] == 0x00,
          "EMSA block ends with 01 00", NULL);

    static const char expected_sha[] =
        "a1b6e8232bd5e57190265ce4b923cd214daf3f08b29a4ee28289f3f05ef6ba12";
    uint8_t got[32];
    rt_sec_sha256(emsa, sizeof(emsa), got);
    char hex[65];
    for (int i = 0; i < 32; i++) {
        static const char digits[] = "0123456789abcdef";
        hex[i * 2] = digits[got[i] >> 4];
        hex[i * 2 + 1] = digits[got[i] & 0xF];
    }
    hex[64] = '\0';
    check(strcmp(hex, expected_sha) == 0,
          "EMSA block matches the known-answer SHA-256", hex);

    // Self-test digest composition: label || MAC || attempt_id.
    backend_t b;
    backend_init(&b);
    m4_dsign_ops_t ops = make_ops(&b);
    uint8_t attempt[32];
    memset(attempt, 0x11, sizeof(attempt));
    uint8_t want[32];
    rt_sec_sha256_t sha;
    rt_sec_sha256_init(&sha);
    rt_sec_sha256_update(&sha, "m4/ds-selftest/v1", 17);
    rt_sec_sha256_update(&sha, DEVICE_MAC, sizeof(DEVICE_MAC));
    rt_sec_sha256_update(&sha, attempt, sizeof(attempt));
    rt_sec_sha256_final(&sha, want);
    uint8_t got_digest[32];
    check(m4_dsign_self_test_digest(&ops, DEVICE_MAC, attempt, got_digest),
          "self-test digest is available", NULL);
    check(m4_dsign_bytes_equal(want, got_digest, 32),
          "self-test digest is SHA-256(label || MAC || attempt)", NULL);

    // Pending record layout.
    m4_dsign_pending_t pending;
    memset(&pending, 0, sizeof(pending));
    pending.magic[0] = 'M';
    pending.magic[1] = '4';
    pending.magic[2] = 'D';
    pending.magic[3] = 'P';
    pending.version = 1;
    pending.counter = 0x01020304u;
    uint8_t encoded[M4_DSIGN_PENDING_BYTES];
    m4_dsign_pending_encode(&pending, encoded);
    check(encoded[0] == 'M' && encoded[1] == '4' && encoded[2] == 'D' &&
              encoded[3] == 'P',
          "pending record starts with M4DP", NULL);
    check(encoded[4] == 0x01 && encoded[5] == 0x00,
          "pending version is 1 little-endian", NULL);
    check(encoded[8] == 0x04 && encoded[9] == 0x03 && encoded[10] == 0x02 &&
              encoded[11] == 0x01,
          "pending counter is little-endian", NULL);
    check(sizeof(encoded) == 172, "pending record is 172 bytes", NULL);
}

// -------------------------------------------------------------- success ----

static void group_success(void)
{
    begin_group(GROUP_SUCCESS);

    backend_t b;
    backend_init(&b);
    m4_dsign_ops_t ops = make_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));

    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_PASS, "blank eligible device passes",
          m4_dsign_status_name(status));
    check(result.policy == M4_DSIGN_POLICY_NONE, "pass has no section 13.6 row",
          m4_dsign_policy_name(result.policy));
    check(result.key3_state == M4_DSIGN_KEY3_PURPOSE7_PROTECTED,
          "KEY3 ends purpose 7 and fully protected",
          m4_dsign_key3_state_name(result.key3_state));
    check(b.purpose3 == M4_DSIGN_PURPOSE_DS && b.rd_dis_key3 &&
              b.wr_dis_key3 && b.wr_dis_purpose3,
          "purpose and all three protection bits are set", NULL);
    check(b.wr_dis_rd_dis, "WR_DIS.RD_DIS is burned", NULL);
    check(b.keys_ready_written && b.pending_cleared,
          "keys_ready is written and dsign_pending is cleared", NULL);
    check(b.burned_key_valid, "the DS HMAC key reached the burn", NULL);
    check(b.key_destroyed, "the RSA private key is destroyed", NULL);

    // Durable order: erase, write and read back m4ds, then dsign_pending, then
    // the KEY3 burn, then the read-disable freeze, then keys_ready.
    int i_erase = order_index(&b, OP_M4DS_ERASE);
    int i_m4ds = order_index(&b, OP_M4DS_WRITE);
    int i_read = order_index(&b, OP_M4DS_READ);
    int i_pending = order_index(&b, OP_PENDING_WRITE);
    int i_burn = order_index(&b, OP_KEY3_BURN);
    int i_rd = order_index(&b, OP_RD_DIS_BURN);
    int i_ready = order_index(&b, OP_KEYS_READY);
    check(i_erase >= 0 && i_m4ds > i_erase && i_read > i_m4ds &&
              i_pending > i_read && i_burn > i_pending && i_rd > i_burn &&
              i_ready > i_rd,
          "durable order is m4ds erase, write, read, pending, KEY3, RD_DIS, "
          "keys_ready", NULL);
    check(!order_has(&b, OP_KEYS_READY) || b.order[b.order_len - 1] ==
              OP_KEYS_READY,
          "keys_ready is the last durable effect", NULL);

    // The pending record must name the hash of the bytes that were read back
    // from the partition, not a hash of the in-RAM ciphertext alone.
    uint8_t stored_hash[M4_DSIGN_HASH_BYTES];
    rt_sec_sha256(b.m4ds, M4_DSIGN_DS_STORED_BYTES, stored_hash);
    check(b.pending_rec.ds_record_hash[0] != 0 ||
              b.pending_rec.ds_record_hash[1] != 0,
          "the pending record carries a record hash", NULL);
    check(m4_dsign_bytes_equal(b.pending_rec.ds_record_hash, stored_hash,
                              M4_DSIGN_HASH_BYTES),
          "the pending record hash matches the stored m4ds bytes", NULL);
}

// -------------------------------------------------------- preconditions ----

static void precondition_case(const char *name, m4_dsign_status_t want_status,
                              m4_dsign_policy_t want_policy,
                              void (*mutate)(backend_t *))
{
    backend_t b;
    backend_init(&b);
    mutate(&b);
    m4_dsign_ops_t ops = make_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));
    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, &result);
    char detail[96];
    snprintf(detail, sizeof(detail), "status %s policy %s",
             m4_dsign_status_name(status),
             m4_dsign_policy_name(result.policy));
    check(status == want_status && result.policy == want_policy, name, detail);
}

static void set_gen1(backend_t *b) { b->generation = 1; }
static void set_no_sb(backend_t *b) { b->secure_boot_en = false; }
static void set_crypt0(backend_t *b) { b->crypt_cnt = 0; }
static void set_crypt2(backend_t *b) { b->crypt_cnt = 2; }
static void set_crypt3(backend_t *b) { b->crypt_cnt = 3; }
static void set_crypt4(backend_t *b) { b->crypt_cnt = 4; }
static void set_crypt5(backend_t *b) { b->crypt_cnt = 5; }
static void set_crypt6(backend_t *b) { b->crypt_cnt = 6; }
static void set_crypt7(backend_t *b) { b->crypt_cnt = 7; }
static void set_prod(backend_t *b) { b->production_active = true; }
static void set_rd_dis(backend_t *b) { b->wr_dis_rd_dis = true; }

static void set_provisioned(backend_t *b)
{
    b->key3_blank = false;
    b->purpose3 = M4_DSIGN_PURPOSE_DS;
    b->rd_dis_key3 = true;
    b->wr_dis_key3 = true;
    b->wr_dis_purpose3 = true;
}

static void set_purpose7_partial(backend_t *b)
{
    b->key3_blank = false;
    b->purpose3 = M4_DSIGN_PURPOSE_DS;
    b->rd_dis_key3 = true;
    b->wr_dis_key3 = false;
    b->wr_dis_purpose3 = true;
}

static void set_partial_key(backend_t *b)
{
    b->key3_blank = false;
    b->purpose3 = 0;
}

// A generation read failure returns UINT32_MAX from the adapter. Prove the
// sentinel is blocked as "already provisioned", not read as generation 0, and
// that no durable step or policy decision happens after it.
static void generation_sentinel_case(void)
{
    backend_t b;
    backend_init(&b);
    b.generation = UINT32_MAX;
    m4_dsign_ops_t ops = make_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));
    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, &result);
    char detail[96];
    snprintf(detail, sizeof(detail), "status %s step %s policy %s",
             m4_dsign_status_name(status),
             m4_dsign_step_name(result.failed_step),
             m4_dsign_policy_name(result.policy));
    check(status == M4_DSIGN_BLOCKED &&
              result.failed_step == M4_DSIGN_STEP_PRECONDITION &&
              result.policy == M4_DSIGN_POLICY_NONE,
          "a generation read failure is blocked at the precondition", detail);
    check(b.order_len == 0 && b.keygen_calls == 0 && b.ds_write_calls == 0 &&
              !b.pending_written && !b.keys_ready_written &&
              !b.fault_recorded,
          "the generation sentinel reaches no durable step", NULL);
}

static void crypt_cnt_classifier_case(void)
{
    bool ok = true;
    for (unsigned raw = 0; raw <= 255u; raw++) {
        m4_dsign_crypt_cnt_state_t want;
        switch (raw) {
        case 0u:
        case 3u:
            want = M4_DSIGN_CRYPT_CNT_DISABLED;
            break;
        case 1u:
            want = M4_DSIGN_CRYPT_CNT_DEV_ENABLED;
            break;
        case 7u:
            want = M4_DSIGN_CRYPT_CNT_RELEASE_ENABLED;
            break;
        default:
            want = M4_DSIGN_CRYPT_CNT_NONCANONICAL;
            break;
        }
        if (m4_dsign_crypt_cnt_state((uint8_t)raw) != want) {
            ok = false;
        }
    }
    check(ok, "the crypt-count classifier matches the canonical S3 table", NULL);
}

static void group_precondition(void)
{
    begin_group(GROUP_PRECONDITION);

    crypt_cnt_classifier_case();
    generation_sentinel_case();

    precondition_case("G_hw 1 is blocked, not resumable",
                      M4_DSIGN_BLOCKED, M4_DSIGN_POLICY_NONE, set_gen1);
    precondition_case("SECURE_BOOT_EN 0 fails and is resumable",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_no_sb);
    precondition_case("crypt count 0 is disabled and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt0);
    precondition_case("crypt count 3 is disabled and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt3);
    precondition_case("crypt count 2 is noncanonical and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt2);
    precondition_case("crypt count 4 is noncanonical and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt4);
    precondition_case("crypt count 5 is noncanonical and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt5);
    precondition_case("crypt count 6 is noncanonical and refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_crypt6);
    precondition_case("crypt count 7 requires the release profile",
                      M4_DSIGN_BLOCKED, M4_DSIGN_POLICY_NONE, set_crypt7);
    precondition_case("production_active is blocked",
                      M4_DSIGN_BLOCKED, M4_DSIGN_POLICY_NONE, set_prod);
    precondition_case("WR_DIS.RD_DIS already set is refused",
                      M4_DSIGN_FAIL, M4_DSIGN_POLICY_RESUME, set_rd_dis);
    precondition_case("already provisioned KEY3 is blocked",
                      M4_DSIGN_BLOCKED, M4_DSIGN_POLICY_NONE, set_provisioned);
    precondition_case("purpose 7 with a missing bit is quarantine",
                      M4_DSIGN_QUARANTINE, M4_DSIGN_POLICY_QUARANTINE,
                      set_purpose7_partial);
    precondition_case("non-empty KEY3 with purpose 0 is scrap",
                      M4_DSIGN_SCRAP, M4_DSIGN_POLICY_SCRAP, set_partial_key);
}

// ----------------------------------------------------------- power loss ----

static void power_loss_case(const char *name, m4_dsign_step_t step,
                            m4_dsign_status_t want_status,
                            m4_dsign_policy_t want_policy,
                            m4_dsign_key3_state_t want_key3)
{
    backend_t b;
    backend_init(&b);
    b.power_lost_armed = true;
    b.power_lost_at = step;
    m4_dsign_ops_t ops = make_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));
    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, &result);
    char detail[128];
    snprintf(detail, sizeof(detail), "status %s policy %s key3 %s",
             m4_dsign_status_name(status),
             m4_dsign_policy_name(result.policy),
             m4_dsign_key3_state_name(result.key3_state));
    check(status == want_status && result.policy == want_policy &&
              result.key3_state == want_key3,
          name, detail);
    check(!b.keys_ready_written, "an interrupted attempt never reaches "
                                 "keys_ready", NULL);
}

static void group_power_loss(void)
{
    begin_group(GROUP_POWER_LOSS);

    power_loss_case("reset after the D_UNWRAP seal resumes",
                    M4_DSIGN_STEP_UNWRAP, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_RESUME, M4_DSIGN_KEY3_BLANK);
    power_loss_case("reset after the m4ds write resumes",
                    M4_DSIGN_STEP_M4DS_WRITE, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_RESUME, M4_DSIGN_KEY3_BLANK);
    power_loss_case("reset after dsign_pending resumes",
                    M4_DSIGN_STEP_PENDING, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_RESUME, M4_DSIGN_KEY3_BLANK);
    power_loss_case("reset during the KEY3 burn needs an attempt resume",
                    M4_DSIGN_STEP_KEY3_BURN, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_ATTEMPT_RESUME,
                    M4_DSIGN_KEY3_PURPOSE7_PROTECTED);
    power_loss_case("reset after the read-disable freeze needs an attempt "
                    "resume",
                    M4_DSIGN_STEP_MAP_FREEZE, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_ATTEMPT_RESUME,
                    M4_DSIGN_KEY3_PURPOSE7_PROTECTED);
    power_loss_case("reset after the DS self-test needs an attempt resume",
                    M4_DSIGN_STEP_SELFTEST, M4_DSIGN_INTERRUPTED,
                    M4_DSIGN_POLICY_ATTEMPT_RESUME,
                    M4_DSIGN_KEY3_PURPOSE7_PROTECTED);
}

// -------------------------------------------------------------- failure ----

static void failure_case(const char *name, int mode,
                         m4_dsign_status_t want_status,
                         m4_dsign_policy_t want_policy,
                         m4_dsign_step_t want_step)
{
    backend_t b;
    backend_init(&b);
    b.fail_mode = mode;
    m4_dsign_ops_t ops = make_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));
    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, &result);
    char detail[160];
    snprintf(detail, sizeof(detail), "status %s policy %s step %s",
             m4_dsign_status_name(status),
             m4_dsign_policy_name(result.policy),
             m4_dsign_step_name(result.failed_step));
    check(status == want_status && result.policy == want_policy &&
              result.failed_step == want_step,
          name, detail);
}

static void group_failure(void)
{
    begin_group(GROUP_FAILURE);

    failure_case("a burn that leaves KEY3 blank is resumable",
                 FAIL_BURN_KEY3_BLANK, M4_DSIGN_FAIL,
                 M4_DSIGN_POLICY_RESUME, M4_DSIGN_STEP_KEY3_BURN);
    failure_case("a burn that leaves a partial key with purpose 0 is scrap",
                 FAIL_BURN_KEY3_PARTIAL_PURPOSE0, M4_DSIGN_SCRAP,
                 M4_DSIGN_POLICY_SCRAP, M4_DSIGN_STEP_KEY3_BURN);
    failure_case("a burn that leaves purpose 7 without RD_DIS needs an attempt resume",
                 FAIL_BURN_KEY3_PARTIAL_PURPOSE7, M4_DSIGN_FAIL,
                 M4_DSIGN_POLICY_ATTEMPT_RESUME, M4_DSIGN_STEP_KEY3_BURN);
    failure_case("a failed read-disable burn is quarantine",
                 FAIL_BURN_RD_DIS, M4_DSIGN_QUARANTINE,
                 M4_DSIGN_POLICY_QUARANTINE, M4_DSIGN_STEP_MAP_FREEZE);
    failure_case("an m4ds readback mismatch fails before the burn",
                 FAIL_DS_WRITE_CORRUPT, M4_DSIGN_FAIL,
                 M4_DSIGN_POLICY_RESUME, M4_DSIGN_STEP_M4DS_VERIFY);
    failure_case("a dsign_pending write failure fails before the burn",
                 FAIL_PENDING_WRITE, M4_DSIGN_FAIL,
                 M4_DSIGN_POLICY_RESUME, M4_DSIGN_STEP_PENDING);
    failure_case("a keys_ready write failure after the burn is quarantine",
                 FAIL_KEYS_READY_WRITE, M4_DSIGN_QUARANTINE,
                 M4_DSIGN_POLICY_QUARANTINE, M4_DSIGN_STEP_KEYS_READY);
    failure_case("a DS sign failure is quarantine",
                 FAIL_DS_SIGN, M4_DSIGN_QUARANTINE,
                 M4_DSIGN_POLICY_QUARANTINE, M4_DSIGN_STEP_SELFTEST);
    failure_case("a self-test verify failure is quarantine",
                 FAIL_VERIFY, M4_DSIGN_QUARANTINE,
                 M4_DSIGN_POLICY_QUARANTINE, M4_DSIGN_STEP_SELFTEST);
}

// --------------------------------------------------------------- resume ----

// Drive a fresh provisioning run to a power loss immediately after the KEY3
// burn. The backend then holds exactly what a real device would after the cut:
// a purpose-7 protected block, a stored m4ds record and an authenticated
// pending commitment.
static bool arm_after_key3_burn(backend_t *b, m4_dsign_result_t *result)
{
    backend_init(b);
    m4_dsign_ops_t ops = make_ops(b);
    b->power_lost_armed = true;
    b->power_lost_at = M4_DSIGN_STEP_KEY3_BURN;
    memset(result, 0, sizeof(*result));
    m4_dsign_status_t status = m4_dsign_run(&ops, DEVICE_MAC, result);
    return status == M4_DSIGN_INTERRUPTED &&
           result->key3_state == M4_DSIGN_KEY3_PURPOSE7_PROTECTED;
}

static bool order_has_since(const backend_t *b, int from, uint8_t op)
{
    for (int i = from; i < b->order_len; i++) {
        if (b->order[i] == op) {
            return true;
        }
    }
    return false;
}

static void group_resume(void)
{
    begin_group(GROUP_RESUME);

    backend_t b;
    m4_dsign_result_t first;
    check(arm_after_key3_burn(&b, &first),
          "setup reaches a purpose-7 block after the burn", NULL);

    // A resume must not repeat any generating or burning effect.
    int keygen0 = b.keygen_calls;
    int burns0 = b.key3_burn_calls;
    int writes0 = b.ds_write_calls;
    int order0 = b.order_len;

    m4_dsign_resume_ops_t rops = make_resume_ops(&b);
    m4_dsign_result_t result;
    memset(&result, 0, sizeof(result));
    m4_dsign_status_t status = m4_dsign_resume(&rops, DEVICE_MAC, &result);

    check(status == M4_DSIGN_PASS, "a purpose-7 block resumes and passes",
          m4_dsign_status_name(status));
    check(result.policy == M4_DSIGN_POLICY_NONE,
          "a successful resume has no section 13.6 row",
          m4_dsign_policy_name(result.policy));
    check(b.keygen_calls == keygen0,
          "resume does not generate a keypair", NULL);
    check(b.key3_burn_calls == burns0,
          "resume does not burn KEY3 again", NULL);
    check(b.ds_write_calls == writes0,
          "resume does not rewrite m4ds", NULL);
    check(!order_has_since(&b, order0, OP_KEY3_BURN) &&
              !order_has_since(&b, order0, OP_M4DS_WRITE),
          "the resume log contains no KEY3 burn and no m4ds write", NULL);
    check(b.wr_dis_rd_dis && b.keys_ready_written,
          "resume freezes the read-disable map and writes keys_ready", NULL);

    // keys_ready is durable. A second resume must re-export, not sign again.
    int signs_after_success = b.ds_sign_calls;
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&rops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_PASS &&
              b.ds_sign_calls == signs_after_success,
          "a completed identity is re-exported, not re-signed",
          m4_dsign_status_name(status));

    // A partly protected purpose-7 block completes only the missing bit.
    backend_t part;
    m4_dsign_result_t part_first;
    arm_after_key3_burn(&part, &part_first);
    part.rd_dis_key3 = false;  // simulate a burn that missed RD_DIS
    int part_burns = part.key3_burn_calls;
    int part_writes = part.ds_write_calls;
    int part_order = part.order_len;
    m4_dsign_resume_ops_t part_ops = make_resume_ops(&part);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&part_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_PASS && result.key3_state ==
              M4_DSIGN_KEY3_PURPOSE7_PROTECTED,
          "a partly protected purpose-7 block resumes to protected",
          m4_dsign_status_name(status));
    check(part.complete_protection_calls == 1 &&
              order_has_since(&part, part_order, OP_COMPLETE_PROTECTION),
          "resume completes only the missing protection bit", NULL);
    check(part.key3_burn_calls == part_burns &&
              part.ds_write_calls == part_writes,
          "protection completion does not reburn the key or rewrite m4ds",
          NULL);

    // A protection completion that fails must quarantine, never retry.
    backend_t prot_fail;
    m4_dsign_result_t prot_first;
    arm_after_key3_burn(&prot_fail, &prot_first);
    prot_fail.rd_dis_key3 = false;
    prot_fail.fail_mode = FAIL_COMPLETE_PROTECTION;
    m4_dsign_resume_ops_t prot_ops = make_resume_ops(&prot_fail);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&prot_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_QUARANTINE &&
              result.policy == M4_DSIGN_POLICY_QUARANTINE,
          "a failed protection completion is quarantine",
          m4_dsign_status_name(status));

    // A stored record that does not match the pending commitment is
    // quarantine. It must not be repaired by rewriting m4ds.
    backend_t tampered;
    m4_dsign_result_t tampered_first;
    arm_after_key3_burn(&tampered, &tampered_first);
    tampered.m4ds[100] ^= 0xFF;
    int tampered_writes = tampered.ds_write_calls;
    m4_dsign_resume_ops_t tampered_ops = make_resume_ops(&tampered);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&tampered_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_QUARANTINE &&
              result.failed_step == M4_DSIGN_STEP_M4DS_VERIFY,
          "a replaced m4ds record is quarantine",
          m4_dsign_status_name(status));
    check(tampered.ds_write_calls == tampered_writes,
          "a mismatched record is not silently rewritten", NULL);

    // A pending record that fails authentication is quarantine.
    backend_t bad_pending;
    m4_dsign_result_t bad_first;
    arm_after_key3_burn(&bad_pending, &bad_first);
    bad_pending.pending_tampered = true;
    m4_dsign_resume_ops_t bad_ops = make_resume_ops(&bad_pending);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&bad_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_QUARANTINE &&
              result.failed_step == M4_DSIGN_STEP_PENDING,
          "an unauthentic pending record is quarantine",
          m4_dsign_status_name(status));

    // A failed DS self-test after a resume is quarantine, per 13.6.
    backend_t bad_test;
    m4_dsign_result_t bad_test_first;
    arm_after_key3_burn(&bad_test, &bad_test_first);
    bad_test.fail_mode = FAIL_VERIFY;
    m4_dsign_resume_ops_t bad_test_ops = make_resume_ops(&bad_test);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&bad_test_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_QUARANTINE &&
              result.policy == M4_DSIGN_POLICY_QUARANTINE &&
              result.failed_step == M4_DSIGN_STEP_SELFTEST,
          "a failed post-resume self-test is quarantine",
          m4_dsign_status_name(status));

    // The terminal fault is durable. A second resume must not sign again; if
    // the guard were missing it would call ds_sign again and only then fail.
    int bad_signs = bad_test.ds_sign_calls;
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&bad_test_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_QUARANTINE &&
              result.failed_step == M4_DSIGN_STEP_PRECONDITION &&
              bad_test.ds_sign_calls == bad_signs,
          "a recorded terminal fault blocks a second signature",
          m4_dsign_status_name(status));

    // A block that is already frozen does not burn RD_DIS again.
    backend_t frozen;
    m4_dsign_result_t frozen_first;
    arm_after_key3_burn(&frozen, &frozen_first);
    frozen.wr_dis_rd_dis = true;
    int frozen_order = frozen.order_len;
    m4_dsign_resume_ops_t frozen_ops = make_resume_ops(&frozen);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&frozen_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_PASS &&
              !order_has_since(&frozen, frozen_order, OP_RD_DIS_BURN),
          "an already frozen read-disable map is not burned again",
          m4_dsign_status_name(status));

    // A blank block has nothing to resume and must not start provisioning.
    backend_t blank;
    backend_init(&blank);
    m4_dsign_resume_ops_t blank_ops = make_resume_ops(&blank);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&blank_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_BLOCKED &&
              result.policy == M4_DSIGN_POLICY_NONE &&
              blank.keygen_calls == 0 && blank.key3_burn_calls == 0,
          "a blank block cannot resume and starts nothing",
          m4_dsign_status_name(status));

    // A non-empty block with the wrong purpose is scrap.
    backend_t wrong;
    backend_init(&wrong);
    wrong.key3_blank = false;
    wrong.purpose3 = 0;
    m4_dsign_resume_ops_t wrong_ops = make_resume_ops(&wrong);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&wrong_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_SCRAP &&
              result.policy == M4_DSIGN_POLICY_SCRAP,
          "a non-purpose-7 block is scrap, never resumed",
          m4_dsign_status_name(status));

    // A power loss during the resumed self-test leaves one attempt to retry.
    backend_t retry;
    m4_dsign_result_t retry_first;
    arm_after_key3_burn(&retry, &retry_first);
    retry.power_lost_armed = true;
    retry.power_lost_at = M4_DSIGN_STEP_SELFTEST;
    m4_dsign_resume_ops_t retry_ops = make_resume_ops(&retry);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&retry_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_INTERRUPTED &&
              result.policy == M4_DSIGN_POLICY_ATTEMPT_RESUME,
          "a power loss during resume is one attempt resume",
          m4_dsign_status_name(status));
    check(!retry.fault_recorded,
          "a reset during signing is an interruption, not a fault", NULL);
    memset(&result, 0, sizeof(result));
    status = m4_dsign_resume(&retry_ops, DEVICE_MAC, &result);
    check(status == M4_DSIGN_PASS && retry.keys_ready_written,
          "the resumed attempt can complete on the next boot",
          m4_dsign_status_name(status));
}

// ----------------------------------------------------------------- main ----

static void print_hex_line(const char *label, const uint8_t *data, size_t len)
{
    static const char digits[] = "0123456789abcdef";

    printf("%s", label);
    for (size_t i = 0; i < len; i++) {
        printf("%c%c", digits[data[i] >> 4], digits[data[i] & 0x0Fu]);
    }
    printf("\n");
}

// Emit the exact self-test input and the little-endian EMSA block that
// esp_ds_sign() would sign. The host gate verifies the block as a real
// RSA-3072 PKCS#1 v1.5 signature so the encoding is checked against a
// standard implementation, not only against itself.
static int emit_vector(void)
{
    uint8_t attempt[M4_DSIGN_ATTEMPT_BYTES];
    uint8_t message[M4_DSIGN_SELFTEST_LABEL_BYTES + M4_DSIGN_MAC_BYTES +
                    M4_DSIGN_ATTEMPT_BYTES];
    uint8_t digest[M4_DSIGN_HASH_BYTES];
    uint8_t emsa[M4_DSIGN_RSA_BYTES];
    size_t at = 0;

    memset(attempt, 0x11, sizeof(attempt));
    memcpy(message + at, M4_DSIGN_SELFTEST_LABEL,
           M4_DSIGN_SELFTEST_LABEL_BYTES);
    at += M4_DSIGN_SELFTEST_LABEL_BYTES;
    memcpy(message + at, DEVICE_MAC, M4_DSIGN_MAC_BYTES);
    at += M4_DSIGN_MAC_BYTES;
    memcpy(message + at, attempt, sizeof(attempt));
    at += sizeof(attempt);

    rt_sec_sha256(message, at, digest);
    if (!m4_dsign_emsa_pkcs1_sha256(digest, emsa)) {
        return 1;
    }
    print_hex_line("message ", message, at);
    print_hex_line("digest ", digest, sizeof(digest));
    print_hex_line("emsa ", emsa, sizeof(emsa));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--vector") == 0) {
        return emit_vector();
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--vector]\n", argv[0]);
        return 2;
    }

    group_encoding();
    group_success();
    group_precondition();
    group_power_loss();
    group_failure();
    group_resume();

    printf("\n");
    int failed_groups = 0;
    for (int i = 0; i < GROUP_COUNT; i++) {
        const char *verdict = group_failures[i] == 0 ? "PASS" : "FAIL";
        printf("%s  %-42s %3d checks\n", verdict, group_names[i],
               group_checks[i]);
        if (group_failures[i] != 0) {
            failed_groups++;
        }
    }
    printf("\n%d checks, %d failures, %d groups, %d group failures\n", checks,
           failures, GROUP_COUNT, failed_groups);
    return failures == 0 ? 0 : 1;
}
