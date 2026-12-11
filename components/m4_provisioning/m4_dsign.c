// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 qualification-only D_SIGN provisioning sequence.
//
// Pure implementation of docs/M4-PROVISIONING.md section 13.5 over the
// m4_dsign_ops_t table. No eFuse, flash, partition, NVS, mbedTLS or esp_ds
// symbol is referenced here. The device adapter and the host fixture supply
// those through the operations table.

#include "m4_dsign.h"

#include <string.h>

#include "m4_unwrap.h"

// Release-mode flash encryption (SPI_BOOT_CRYPT_CNT=7) needs its own qualified
// profile. The development-mode qualification build must not silently accept
// it, so the default is 0 and only a separately reviewed release build sets 1.
#ifndef M4_DSIGN_ALLOW_RELEASE_CRYPT_CNT
#define M4_DSIGN_ALLOW_RELEASE_CRYPT_CNT 0
#endif

static void set_result(m4_dsign_result_t *result, m4_dsign_status_t status,
                       m4_dsign_step_t step, const char *why)
{
    result->status = status;
    result->failed_step = step;
    result->why = why;
}

const char *m4_dsign_status_name(m4_dsign_status_t status)
{
    switch (status) {
    case M4_DSIGN_PASS:
        return "PASS";
    case M4_DSIGN_FAIL:
        return "FAIL";
    case M4_DSIGN_BLOCKED:
        return "BLOCKED";
    case M4_DSIGN_INTERRUPTED:
        return "INTERRUPTED";
    case M4_DSIGN_QUARANTINE:
        return "QUARANTINE";
    case M4_DSIGN_SCRAP:
        return "SCRAP";
    }
    return "UNKNOWN";
}

const char *m4_dsign_key3_state_name(m4_dsign_key3_state_t state)
{
    switch (state) {
    case M4_DSIGN_KEY3_BLANK:
        return "blank";
    case M4_DSIGN_KEY3_PURPOSE7_PROTECTED:
        return "purpose7-protected";
    case M4_DSIGN_KEY3_PURPOSE7_PARTIAL:
        return "purpose7-partial";
    case M4_DSIGN_KEY3_PARTIAL_KEY:
        return "partial-key";
    }
    return "unknown";
}

const char *m4_dsign_crypt_cnt_state_name(m4_dsign_crypt_cnt_state_t state)
{
    switch (state) {
    case M4_DSIGN_CRYPT_CNT_DISABLED:
        return "disabled";
    case M4_DSIGN_CRYPT_CNT_DEV_ENABLED:
        return "development-enabled";
    case M4_DSIGN_CRYPT_CNT_RELEASE_ENABLED:
        return "release-enabled";
    case M4_DSIGN_CRYPT_CNT_NONCANONICAL:
        return "noncanonical";
    }
    return "unknown";
}

m4_dsign_crypt_cnt_state_t m4_dsign_crypt_cnt_state(uint8_t raw)
{
    switch (raw) {
    case 0u:
    case 3u:
        return M4_DSIGN_CRYPT_CNT_DISABLED;
    case 1u:
        return M4_DSIGN_CRYPT_CNT_DEV_ENABLED;
    case 7u:
        return M4_DSIGN_CRYPT_CNT_RELEASE_ENABLED;
    }
    return M4_DSIGN_CRYPT_CNT_NONCANONICAL;
}

const char *m4_dsign_policy_name(m4_dsign_policy_t policy)
{
    switch (policy) {
    case M4_DSIGN_POLICY_NONE:
        return "none";
    case M4_DSIGN_POLICY_RESUME:
        return "resume";
    case M4_DSIGN_POLICY_ATTEMPT_RESUME:
        return "attempt_resume";
    case M4_DSIGN_POLICY_QUARANTINE:
        return "quarantine";
    case M4_DSIGN_POLICY_SCRAP:
        return "scrap";
    case M4_DSIGN_POLICY_FAIL:
        return "fail";
    }
    return "unknown";
}

const char *m4_dsign_step_name(m4_dsign_step_t step)
{
    switch (step) {
    case M4_DSIGN_STEP_PRECONDITION:
        return "precondition";
    case M4_DSIGN_STEP_UNWRAP:
        return "d_unwrap_seal";
    case M4_DSIGN_STEP_KEYPAIR:
        return "keypair";
    case M4_DSIGN_STEP_PARAMS:
        return "ds_parameters";
    case M4_DSIGN_STEP_RANDOM:
        return "random";
    case M4_DSIGN_STEP_ENCRYPT:
        return "encrypt_params";
    case M4_DSIGN_STEP_M4DS_WRITE:
        return "m4ds_write";
    case M4_DSIGN_STEP_M4DS_VERIFY:
        return "m4ds_verify";
    case M4_DSIGN_STEP_PENDING:
        return "dsign_pending";
    case M4_DSIGN_STEP_KEY3_BURN:
        return "key3_burn";
    case M4_DSIGN_STEP_KEY3_VERIFY:
        return "key3_verify";
    case M4_DSIGN_STEP_MAP_FREEZE:
        return "read_disable_freeze";
    case M4_DSIGN_STEP_SELFTEST:
        return "ds_self_test";
    case M4_DSIGN_STEP_KEYS_READY:
        return "keys_ready";
    case M4_DSIGN_STEP_COUNT:
        break;
    }
    return "unknown";
}

static void put_u16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)(value & 0xFFu);
    out[1] = (uint8_t)((value >> 8) & 0xFFu);
}

static void put_u32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)(value & 0xFFu);
    out[1] = (uint8_t)((value >> 8) & 0xFFu);
    out[2] = (uint8_t)((value >> 16) & 0xFFu);
    out[3] = (uint8_t)((value >> 24) & 0xFFu);
}

void m4_dsign_pending_encode(const m4_dsign_pending_t *pending,
                             uint8_t out[M4_DSIGN_PENDING_BYTES])
{
    size_t at = 0;
    memcpy(out + at, pending->magic, 4);
    at += 4;
    put_u16(out + at, pending->version);
    at += 2;
    put_u16(out + at, pending->flags);
    at += 2;
    put_u32(out + at, pending->counter);
    at += 4;
    memcpy(out + at, pending->public_key_hash, M4_DSIGN_HASH_BYTES);
    at += M4_DSIGN_HASH_BYTES;
    memcpy(out + at, pending->ds_record_hash, M4_DSIGN_HASH_BYTES);
    at += M4_DSIGN_HASH_BYTES;
    memcpy(out + at, pending->attempt_id, M4_DSIGN_ATTEMPT_BYTES);
    at += M4_DSIGN_ATTEMPT_BYTES;
    memcpy(out + at, pending->prev_hash, M4_DSIGN_HASH_BYTES);
    at += M4_DSIGN_HASH_BYTES;
    memcpy(out + at, pending->hmac, M4_DSIGN_HASH_BYTES);
    at += M4_DSIGN_HASH_BYTES;
    (void)at;
}

void m4_dsign_zeroise(void *buffer, size_t len)
{
    volatile uint8_t *bytes = (volatile uint8_t *)buffer;
    while (len--) {
        *bytes++ = 0;
    }
}

bool m4_dsign_bytes_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool m4_dsign_self_test_digest_fn(m4_dsign_sha256_fn sha256, void *ctx,
                                  const uint8_t mac[M4_DSIGN_MAC_BYTES],
                                  const uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES],
                                  uint8_t out[M4_DSIGN_HASH_BYTES])
{
    uint8_t input[M4_DSIGN_SELFTEST_LABEL_BYTES + M4_DSIGN_MAC_BYTES +
                  M4_DSIGN_ATTEMPT_BYTES];
    size_t at = 0;
    memcpy(input + at, M4_DSIGN_SELFTEST_LABEL, M4_DSIGN_SELFTEST_LABEL_BYTES);
    at += M4_DSIGN_SELFTEST_LABEL_BYTES;
    memcpy(input + at, mac, M4_DSIGN_MAC_BYTES);
    at += M4_DSIGN_MAC_BYTES;
    memcpy(input + at, attempt_id, M4_DSIGN_ATTEMPT_BYTES);
    at += M4_DSIGN_ATTEMPT_BYTES;

    bool ok = sha256 != NULL && sha256(ctx, input, at, out);
    m4_dsign_zeroise(input, sizeof(input));
    return ok;
}

bool m4_dsign_self_test_digest(const m4_dsign_ops_t *ops,
                               const uint8_t mac[M4_DSIGN_MAC_BYTES],
                               const uint8_t attempt_id[M4_DSIGN_ATTEMPT_BYTES],
                               uint8_t out[M4_DSIGN_HASH_BYTES])
{
    if (ops == NULL) {
        return false;
    }
    return m4_dsign_self_test_digest_fn(ops->sha256, ops->ctx, mac, attempt_id,
                                        out);
}

bool m4_dsign_emsa_pkcs1_sha256(const uint8_t digest[M4_DSIGN_HASH_BYTES],
                                uint8_t out[M4_DSIGN_RSA_BYTES])
{
    // DigestInfo prefix for SHA-256, 19 bytes.
    static const uint8_t prefix[19] = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20,
    };
    uint8_t em[M4_DSIGN_RSA_BYTES];

    em[0] = 0x00;
    em[1] = 0x01;
    const size_t ps_len = M4_DSIGN_RSA_BYTES - 3u - sizeof(prefix) -
                          M4_DSIGN_HASH_BYTES;
    memset(em + 2, 0xFF, ps_len);
    em[2 + ps_len] = 0x00;
    memcpy(em + 3 + ps_len, prefix, sizeof(prefix));
    memcpy(em + 3 + ps_len + sizeof(prefix), digest, M4_DSIGN_HASH_BYTES);

    // esp_ds_sign() expects the little-endian block, so reverse the EM.
    for (size_t i = 0; i < M4_DSIGN_RSA_BYTES; i++) {
        out[i] = em[M4_DSIGN_RSA_BYTES - 1u - i];
    }
    m4_dsign_zeroise(em, sizeof(em));
    return true;
}

static void write_fault(const m4_dsign_ops_t *ops,
                        const m4_dsign_result_t *result)
{
    if (ops->write_dsign_fault != NULL) {
        (void)ops->write_dsign_fault(ops->ctx, result);
    }
}

m4_dsign_key3_state_t m4_dsign_classify_key3(bool unused, uint8_t purpose,
                                             bool rd_dis, bool wr_dis,
                                             bool wr_dis_purpose)
{
    if (unused) {
        return M4_DSIGN_KEY3_BLANK;
    }
    if (purpose == M4_DSIGN_PURPOSE_DS) {
        return (rd_dis && wr_dis && wr_dis_purpose)
                   ? M4_DSIGN_KEY3_PURPOSE7_PROTECTED
                   : M4_DSIGN_KEY3_PURPOSE7_PARTIAL;
    }
    return M4_DSIGN_KEY3_PARTIAL_KEY;
}

m4_dsign_key3_state_t m4_dsign_read_key3_state(const m4_dsign_ops_t *ops)
{
    return m4_dsign_classify_key3(ops->key3_unused(ops->ctx),
                                  ops->key_purpose_3(ops->ctx),
                                  ops->rd_dis_key3(ops->ctx),
                                  ops->wr_dis_key3(ops->ctx),
                                  ops->wr_dis_purpose_3(ops->ctx));
}

// Resolve the section 13.6 row from the observed KEY3 state. The status is
// normalised so that a non-empty block with the wrong purpose is always SCRAP,
// and a failed attempt on a purpose-7 block is QUARANTINE, never a retryable
// FAIL.
static void finish(const m4_dsign_ops_t *ops, m4_dsign_result_t *result)
{
    m4_dsign_key3_state_t state = m4_dsign_read_key3_state(ops);
    result->key3_state = state;

    switch (state) {
    case M4_DSIGN_KEY3_BLANK:
        if (result->status == M4_DSIGN_PASS ||
            result->status == M4_DSIGN_BLOCKED) {
            result->policy = M4_DSIGN_POLICY_NONE;
        } else {
            result->policy = M4_DSIGN_POLICY_RESUME;
        }
        break;
    case M4_DSIGN_KEY3_PURPOSE7_PROTECTED:
        if (result->status == M4_DSIGN_PASS) {
            result->policy = M4_DSIGN_POLICY_NONE;
        } else if (result->status == M4_DSIGN_BLOCKED) {
            result->policy = M4_DSIGN_POLICY_NONE;
        } else if (result->status == M4_DSIGN_INTERRUPTED) {
            result->policy = M4_DSIGN_POLICY_ATTEMPT_RESUME;
        } else {
            result->status = M4_DSIGN_QUARANTINE;
            result->policy = M4_DSIGN_POLICY_QUARANTINE;
        }
        break;
    case M4_DSIGN_KEY3_PURPOSE7_PARTIAL:
        // Section 13.6 lets a partly protected purpose-7 block be resumed by
        // completing the missing one-way bits and attempting the self-test.
        // Only a failed self-test or a failed completion is quarantine.
        if (result->status == M4_DSIGN_PASS) {
            result->policy = M4_DSIGN_POLICY_NONE;
        } else if (result->status == M4_DSIGN_BLOCKED) {
            result->policy = M4_DSIGN_POLICY_NONE;
        } else if (result->status == M4_DSIGN_INTERRUPTED ||
                   result->status == M4_DSIGN_FAIL) {
            result->policy = M4_DSIGN_POLICY_ATTEMPT_RESUME;
        } else {
            result->status = M4_DSIGN_QUARANTINE;
            result->policy = M4_DSIGN_POLICY_QUARANTINE;
        }
        break;
    case M4_DSIGN_KEY3_PARTIAL_KEY:
        if (result->status != M4_DSIGN_PASS) {
            result->status = M4_DSIGN_SCRAP;
            result->policy = M4_DSIGN_POLICY_SCRAP;
        } else {
            result->policy = M4_DSIGN_POLICY_NONE;
        }
        break;
    }
}

m4_dsign_status_t m4_dsign_run(const m4_dsign_ops_t *ops,
                               const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
                               m4_dsign_result_t *result)
{
    if (ops == NULL || result == NULL || device_mac == NULL) {
        return M4_DSIGN_FAIL;
    }

    m4_dsign_result_t local;
    memset(&local, 0, sizeof(local));
    local.status = M4_DSIGN_PASS;
    local.failed_step = M4_DSIGN_STEP_PRECONDITION;

    uint8_t hmac_key[M4_DSIGN_HMAC_KEY_BYTES];
    uint8_t iv[M4_DSIGN_IV_BYTES];
    uint8_t record[M4_DSIGN_DS_RECORD_BYTES];
    uint8_t stored[M4_DSIGN_DS_STORED_BYTES];
    uint8_t readback[M4_DSIGN_DS_STORED_BYTES];
    uint8_t tail[M4_DSIGN_DS_PARTITION_BYTES - M4_DSIGN_DS_STORED_BYTES];
    uint8_t digest[M4_DSIGN_HASH_BYTES];
    uint8_t emsa[M4_DSIGN_RSA_BYTES];
    uint8_t signature[M4_DSIGN_RSA_BYTES];
    m4_ds_params_t params;
    m4_dsign_pending_t pending;
    m4_dsign_key_t key;
    bool have_key = false;

    memset(hmac_key, 0, sizeof(hmac_key));
    memset(iv, 0, sizeof(iv));
    memset(record, 0, sizeof(record));
    memset(stored, 0, sizeof(stored));
    memset(readback, 0, sizeof(readback));
    memset(tail, 0, sizeof(tail));
    memset(digest, 0, sizeof(digest));
    memset(emsa, 0, sizeof(emsa));
    memset(signature, 0, sizeof(signature));
    memset(&params, 0, sizeof(params));
    memset(&pending, 0, sizeof(pending));
    memset(&key, 0, sizeof(key));

#define STOP(st, step, reason)                                                \
    do {                                                                      \
        set_result(&local, (st), (step), (reason));                           \
        goto out;                                                             \
    } while (0)

    // Step 1: the device must be in the expected precondition state.
    local.generation = ops->generation(ops->ctx);
    if (local.generation >= 1u) {
        STOP(M4_DSIGN_BLOCKED, M4_DSIGN_STEP_PRECONDITION,
             "G_hw is not 0");
    }
    if (!ops->secure_boot_enabled(ops->ctx)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "SECURE_BOOT_EN is 0");
    }
    uint8_t crypt_cnt = ops->spi_boot_crypt_cnt(ops->ctx);
    m4_dsign_crypt_cnt_state_t crypt_state = m4_dsign_crypt_cnt_state(crypt_cnt);
    if (crypt_state == M4_DSIGN_CRYPT_CNT_DISABLED) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "SPI_BOOT_CRYPT_CNT disables flash encryption");
    }
    if (crypt_state == M4_DSIGN_CRYPT_CNT_NONCANONICAL) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "SPI_BOOT_CRYPT_CNT is not a canonical state");
    }
#if !M4_DSIGN_ALLOW_RELEASE_CRYPT_CNT
    if (crypt_state == M4_DSIGN_CRYPT_CNT_RELEASE_ENABLED) {
        STOP(M4_DSIGN_BLOCKED, M4_DSIGN_STEP_PRECONDITION,
             "SPI_BOOT_CRYPT_CNT is release mode, which this profile does not accept");
    }
#endif
    if (ops->state_is_production_active(ops->ctx)) {
        STOP(M4_DSIGN_BLOCKED, M4_DSIGN_STEP_PRECONDITION,
             "the device is production_active");
    }

    // Step 2: KEY3 must be unused and the read-disable map must be open.
    // A non-empty block is classified from its raw fields so the result names
    // the section 13.6 row: purpose 7 and fully protected is an already
    // provisioned device (BLOCKED, no row); purpose 7 with a missing bit is
    // quarantine; any other non-empty block is scrap.
    if (!ops->key3_unused(ops->ctx)) {
        m4_dsign_key3_state_t prior = m4_dsign_read_key3_state(ops);
        if (prior == M4_DSIGN_KEY3_PURPOSE7_PROTECTED) {
            STOP(M4_DSIGN_BLOCKED, M4_DSIGN_STEP_PRECONDITION,
                 "KEY3 is already provisioned");
        }
        if (prior == M4_DSIGN_KEY3_PURPOSE7_PARTIAL) {
            STOP(M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_PRECONDITION,
                 "KEY3 is purpose 7 but a protection bit is 0");
        }
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "KEY3 is non-empty with a purpose other than 7");
    }
    if (ops->key_purpose_3(ops->ctx) != 0u) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "KEY_PURPOSE_3 is not USER");
    }
    if (ops->rd_dis_key3(ops->ctx) || ops->wr_dis_key3(ops->ctx) ||
        ops->wr_dis_purpose_3(ops->ctx)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "a KEY3 protection bit is already set");
    }
    if (ops->wr_dis_rd_dis(ops->ctx)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PRECONDITION,
             "WR_DIS.RD_DIS is already set");
    }

    // Step 3: seal D_UNWRAP. It is independent of D_SIGN.
    if (!ops->seal_unwrap(ops->ctx)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_UNWRAP,
             "D_UNWRAP seal failed");
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_UNWRAP)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_UNWRAP,
             "power lost after the D_UNWRAP seal");
    }

    // Step 4: generate the RSA-3072 keypair. Only the public key may leave.
    if (!ops->generate_key(ops->ctx, &key)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEYPAIR,
             "RSA-3072 keygen is unavailable");
    }
    have_key = true;

    // Step 5: derive the Montgomery parameters.
    if (!ops->build_params(ops->ctx, &key, &params)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PARAMS,
             "DS parameter conversion failed");
    }
    if (params.length != (M4_DSIGN_RSA_WORDS - 1u)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PARAMS,
             "DS parameter length is not 3072 bits");
    }

    // Step 6: fresh DS HMAC key, IV and attempt id from the TRNG.
    if (!ops->random(ops->ctx, hmac_key, sizeof(hmac_key)) ||
        !ops->random(ops->ctx, iv, sizeof(iv)) ||
        !ops->random(ops->ctx, local.attempt_id, sizeof(local.attempt_id))) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_RANDOM,
             "TRNG is unavailable");
    }

    // Step 7: encrypt the DS parameters under the fresh HMAC key.
    if (!ops->encrypt_params(ops->ctx, &params, hmac_key, iv, record)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_ENCRYPT,
             "DS parameter encryption failed");
    }

    // Step 8: erase, write and verify m4ds. The durable write precedes the
    // KEY3 burn on purpose.
    if (!ops->ds_erase(ops->ctx)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_WRITE, "m4ds erase failed");
    }
    memcpy(stored, record, sizeof(record));
    if (!ops->ds_write(ops->ctx, stored, sizeof(stored))) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_WRITE, "m4ds write failed");
    }
    if (!ops->ds_read(ops->ctx, readback, sizeof(readback))) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_VERIFY, "m4ds read failed");
    }
    if (!m4_dsign_bytes_equal(readback, stored, sizeof(stored))) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_VERIFY,
             "m4ds readback differs");
    }
    if (!ops->ds_read_tail(ops->ctx, tail, sizeof(tail))) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_VERIFY,
             "m4ds tail read failed");
    }
    const char *why = NULL;
    if (!m4_ds_validate(readback, sizeof(readback), M4_DSIGN_DS_RECORD_BYTES,
                        M4_DSIGN_DS_PARTITION_BYTES, tail, sizeof(tail),
                        &why)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_VERIFY,
             why != NULL ? why : "m4ds layout is invalid");
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_M4DS_WRITE)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_M4DS_WRITE,
             "power lost after the m4ds write");
    }

    // Step 9: write dsign_pending before the irreversible burn.
    if (!ops->sha256(ops->ctx, readback, sizeof(readback),
                     local.ds_record_hash) ||
        !ops->public_key_hash(ops->ctx, &key, local.public_key_hash)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PENDING,
             "record hash computation failed");
    }
    pending.magic[0] = M4_DSIGN_PENDING_MAGIC0;
    pending.magic[1] = M4_DSIGN_PENDING_MAGIC1;
    pending.magic[2] = M4_DSIGN_PENDING_MAGIC2;
    pending.magic[3] = M4_DSIGN_PENDING_MAGIC3;
    pending.version = M4_DSIGN_PENDING_VERSION;
    pending.flags = 0;
    memcpy(pending.public_key_hash, local.public_key_hash,
           M4_DSIGN_HASH_BYTES);
    memcpy(pending.ds_record_hash, local.ds_record_hash, M4_DSIGN_HASH_BYTES);
    memcpy(pending.attempt_id, local.attempt_id, M4_DSIGN_ATTEMPT_BYTES);
    if (!ops->next_state_chain(ops->ctx, &pending.counter,
                               pending.prev_hash)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PENDING,
             "state chain is unavailable");
    }
    if (!ops->write_dsign_pending(ops->ctx, &pending)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_PENDING,
             "dsign_pending write failed");
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_PENDING)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_PENDING,
             "power lost after dsign_pending");
    }

    // Step 10: burn KEY3. From here a failure is terminal.
    if (!ops->burn_key3(ops->ctx, hmac_key)) {
        set_result(&local, M4_DSIGN_FAIL, M4_DSIGN_STEP_KEY3_BURN,
                   "KEY3 burn failed");
        goto out;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_KEY3_BURN)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_KEY3_BURN,
             "power lost during the KEY3 burn");
    }

    // Step 11: verify the purpose and all three protection bits.
    if (ops->key_purpose_3(ops->ctx) != M4_DSIGN_PURPOSE_DS ||
        !ops->rd_dis_key3(ops->ctx) || !ops->wr_dis_key3(ops->ctx) ||
        !ops->wr_dis_purpose_3(ops->ctx)) {
        set_result(&local, M4_DSIGN_FAIL, M4_DSIGN_STEP_KEY3_VERIFY,
                   "KEY3 purpose or protection bits are wrong");
        goto out;
    }

    // Step 12: freeze the read-disable map.
    if (!ops->burn_wr_dis_rd_dis(ops->ctx)) {
        set_result(&local, M4_DSIGN_FAIL, M4_DSIGN_STEP_MAP_FREEZE,
                   "WR_DIS.RD_DIS burn failed");
        goto out;
    }
    if (!ops->wr_dis_rd_dis(ops->ctx)) {
        set_result(&local, M4_DSIGN_FAIL, M4_DSIGN_STEP_MAP_FREEZE,
                   "WR_DIS.RD_DIS does not read 1");
        goto out;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_MAP_FREEZE)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_MAP_FREEZE,
             "power lost after the read-disable freeze");
    }

    // Step 13: sign the self-test digest through the DS peripheral.
    if (!m4_dsign_self_test_digest(ops, device_mac, local.attempt_id,
                                   digest)) {
        set_result(&local, M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                   "self-test digest failed");
        goto out;
    }
    m4_dsign_emsa_pkcs1_sha256(digest, emsa);
    if (!ops->ds_sign(ops->ctx, emsa, record, signature)) {
        set_result(&local, M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                   "DS sign failed");
        goto out;
    }
    if (!ops->verify(ops->ctx, &key, digest, signature)) {
        set_result(&local, M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                   "DS self-test signature did not verify");
        goto out;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_SELFTEST)) {
        STOP(M4_DSIGN_INTERRUPTED, M4_DSIGN_STEP_SELFTEST,
             "power lost after the DS self-test");
    }

    // Step 15: keys_ready only after every earlier check passed.
    if (!ops->write_keys_ready(ops->ctx, &pending)) {
        STOP(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEYS_READY,
             "keys_ready write failed");
    }
    set_result(&local, M4_DSIGN_PASS, M4_DSIGN_STEP_KEYS_READY, "pass");

out:
    // Resolve the section 13.6 row from the observed KEY3 state before the
    // result is reported or a fault record is written.
    finish(ops, &local);
    if (local.status == M4_DSIGN_FAIL ||
        local.status == M4_DSIGN_QUARANTINE ||
        local.status == M4_DSIGN_SCRAP) {
        write_fault(ops, &local);
    }

    m4_dsign_zeroise(hmac_key, sizeof(hmac_key));
    m4_dsign_zeroise(iv, sizeof(iv));
    m4_dsign_zeroise(&params, sizeof(params));
    m4_dsign_zeroise(record, sizeof(record));
    m4_dsign_zeroise(stored, sizeof(stored));
    m4_dsign_zeroise(readback, sizeof(readback));
    m4_dsign_zeroise(tail, sizeof(tail));
    m4_dsign_zeroise(digest, sizeof(digest));
    m4_dsign_zeroise(emsa, sizeof(emsa));
    m4_dsign_zeroise(signature, sizeof(signature));
    m4_dsign_zeroise(&pending, sizeof(pending));
    if (have_key && ops->destroy_key != NULL) {
        ops->destroy_key(ops->ctx, &key);
    }
    m4_dsign_zeroise(&key, sizeof(key));

    *result = local;
    return local.status;

#undef STOP
}
