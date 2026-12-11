// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 qualification-only D_SIGN resume path.
//
// Section 13.6 says a purpose-7 KEY3 block is resumed by attempting the DS
// self-test with the stored parameters and the existing key, never by
// repeating key generation or KEY3 programming. This file is the structural
// guarantee: its operations table has no generate_key, build_params,
// encrypt_params, ds_write or burn_key3 member, so the resume path cannot
// reach those effects even by mistake.
//
// Pure code. No eFuse, flash, partition, NVS, mbedTLS or esp_ds symbol.

#include "m4_dsign.h"

#include <string.h>

#include "m4_unwrap.h"

static m4_dsign_key3_state_t resume_state(const m4_dsign_resume_ops_t *ops)
{
    return m4_dsign_classify_key3(ops->key3_unused(ops->ctx),
                                  ops->key_purpose_3(ops->ctx),
                                  ops->rd_dis_key3(ops->ctx),
                                  ops->wr_dis_key3(ops->ctx),
                                  ops->wr_dis_purpose_3(ops->ctx));
}

static void resume_finish(m4_dsign_result_t *local)
{
    switch (local->key3_state) {
    case M4_DSIGN_KEY3_BLANK:
        // Nothing to resume. There is no identity and no burn to continue.
        local->policy = M4_DSIGN_POLICY_NONE;
        break;
    case M4_DSIGN_KEY3_PARTIAL_KEY:
        if (local->status != M4_DSIGN_PASS) {
            local->status = M4_DSIGN_SCRAP;
            local->policy = M4_DSIGN_POLICY_SCRAP;
        } else {
            local->policy = M4_DSIGN_POLICY_NONE;
        }
        break;
    case M4_DSIGN_KEY3_PURPOSE7_PROTECTED:
    case M4_DSIGN_KEY3_PURPOSE7_PARTIAL:
        if (local->status == M4_DSIGN_PASS) {
            local->policy = M4_DSIGN_POLICY_NONE;
        } else if (local->status == M4_DSIGN_BLOCKED) {
            local->policy = M4_DSIGN_POLICY_NONE;
        } else if (local->status == M4_DSIGN_INTERRUPTED) {
            local->policy = M4_DSIGN_POLICY_ATTEMPT_RESUME;
        } else {
            // A purpose-7 block must not return to the start. A failed
            // self-test or a mismatched stored record is quarantine.
            local->status = M4_DSIGN_QUARANTINE;
            local->policy = M4_DSIGN_POLICY_QUARANTINE;
        }
        break;
    }
}

m4_dsign_status_t m4_dsign_resume(const m4_dsign_resume_ops_t *ops,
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

    uint8_t stored[M4_DSIGN_DS_STORED_BYTES];
    uint8_t tail[M4_DSIGN_DS_PARTITION_BYTES - M4_DSIGN_DS_STORED_BYTES];
    uint8_t stored_hash[M4_DSIGN_HASH_BYTES];
    uint8_t digest[M4_DSIGN_HASH_BYTES];
    uint8_t emsa[M4_DSIGN_RSA_BYTES];
    uint8_t signature[M4_DSIGN_RSA_BYTES];
    m4_dsign_pending_t pending;
    bool fault = false;

    memset(stored, 0, sizeof(stored));
    memset(tail, 0, sizeof(tail));
    memset(stored_hash, 0, sizeof(stored_hash));
    memset(digest, 0, sizeof(digest));
    memset(emsa, 0, sizeof(emsa));
    memset(signature, 0, sizeof(signature));
    memset(&pending, 0, sizeof(pending));

    local.key3_state = resume_state(ops);

    // Only a purpose-7 block may resume. A blank block has nothing to resume
    // and a wrong-purpose block is scrap; neither may run the sequence again.
    if (local.key3_state == M4_DSIGN_KEY3_BLANK) {
        local.status = M4_DSIGN_BLOCKED;
        local.why = "KEY3 is blank, there is no attempt to resume";
        goto out;
    }
    if (local.key3_state == M4_DSIGN_KEY3_PARTIAL_KEY) {
        local.status = M4_DSIGN_SCRAP;
        local.why = "KEY3 is non-empty with a purpose other than 7";
        fault = true;
        goto out;
    }

    // A partly protected purpose-7 block is completed by setting only the
    // missing one-way bits. The key and the purpose are never rewritten.
    if (local.key3_state == M4_DSIGN_KEY3_PURPOSE7_PARTIAL) {
        if (!ops->complete_key3_protection(ops->ctx)) {
            local.status = M4_DSIGN_FAIL;
            local.failed_step = M4_DSIGN_STEP_KEY3_VERIFY;
            local.why = "could not complete the KEY3 protection bits";
            fault = true;
            goto out;
        }
        local.key3_state = resume_state(ops);
        if (local.key3_state != M4_DSIGN_KEY3_PURPOSE7_PROTECTED) {
            local.status = M4_DSIGN_QUARANTINE;
            local.failed_step = M4_DSIGN_STEP_KEY3_VERIFY;
            local.why = "KEY3 protection bits are still incomplete";
            fault = true;
            goto out;
        }
    }

    // A completed identity is never signed again. The station re-exports the
    // same public key instead. This guard is read-only and does not replace
    // the durable record.
    if (ops->keys_ready_recorded != NULL &&
        ops->keys_ready_recorded(ops->ctx)) {
        local.status = M4_DSIGN_PASS;
        local.why = "keys_ready is already durable; re-export, do not resign";
        goto out;
    }

    // A recorded terminal fault is final. Without this read, a caller that
    // invokes resume after a failed self-test would sign again. The fault
    // record is written by the terminal path and is never cleared here.
    if (ops->terminal_fault_recorded != NULL &&
        ops->terminal_fault_recorded(ops->ctx)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_PRECONDITION;
        local.why = "a terminal D_SIGN fault is already recorded";
        goto out;
    }

    // The pending record is the commitment made before the burn. It must be
    // authentic before its stored hashes are trusted.
    if (!ops->read_dsign_pending(ops->ctx, &pending)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_PENDING;
        local.why = "the pending record is unreadable";
        fault = true;
        goto out;
    }
    if (!ops->verify_dsign_pending(ops->ctx, &pending)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_PENDING;
        local.why = "the pending record is not authentic";
        fault = true;
        goto out;
    }

    // The stored m4ds record must be the exact record named by the pending
    // commitment. This rejects a replaced or partially rewritten record.
    if (!ops->ds_read(ops->ctx, stored, sizeof(stored)) ||
        !ops->ds_read_tail(ops->ctx, tail, sizeof(tail))) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_M4DS_VERIFY;
        local.why = "the m4ds record is unreadable";
        fault = true;
        goto out;
    }
    const char *why = NULL;
    if (!m4_ds_validate(stored, sizeof(stored), M4_DSIGN_DS_RECORD_BYTES,
                        M4_DSIGN_DS_PARTITION_BYTES, tail, sizeof(tail),
                        &why)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_M4DS_VERIFY;
        local.why = why != NULL ? why : "the m4ds layout is invalid";
        fault = true;
        goto out;
    }
    if (!ops->sha256(ops->ctx, stored, sizeof(stored), stored_hash)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_M4DS_VERIFY;
        local.why = "the m4ds record hash failed";
        fault = true;
        goto out;
    }
    if (!m4_dsign_bytes_equal(stored_hash, pending.ds_record_hash,
                              M4_DSIGN_HASH_BYTES)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_M4DS_VERIFY;
        local.why = "the stored record does not match the pending commitment";
        fault = true;
        goto out;
    }

    // Step 13: the self-test uses the existing key through the DS peripheral
    // and the stored record. There is no keypair and no burn here.
    if (!m4_dsign_self_test_digest_fn(ops->sha256, ops->ctx, device_mac,
                                      pending.attempt_id, digest)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_SELFTEST;
        local.why = "self-test digest failed";
        fault = true;
        goto out;
    }
    m4_dsign_emsa_pkcs1_sha256(digest, emsa);
    if (!ops->ds_sign(ops->ctx, emsa, stored, signature)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_SELFTEST;
        local.why = "DS sign failed";
        fault = true;
        goto out;
    }
    if (!ops->verify_public(ops->ctx, pending.public_key_hash, digest,
                            signature)) {
        local.status = M4_DSIGN_QUARANTINE;
        local.failed_step = M4_DSIGN_STEP_SELFTEST;
        local.why = "DS self-test signature did not verify";
        fault = true;
        goto out;
    }
    if (ops->power_lost != NULL &&
        ops->power_lost(ops->ctx, M4_DSIGN_STEP_SELFTEST)) {
        local.status = M4_DSIGN_INTERRUPTED;
        local.failed_step = M4_DSIGN_STEP_SELFTEST;
        local.why = "power lost after the DS self-test";
        goto out;
    }

    // Step 12 on resume: freeze the read-disable map only if it is still open.
    if (!ops->wr_dis_rd_dis(ops->ctx)) {
        if (!ops->burn_wr_dis_rd_dis(ops->ctx) ||
            !ops->wr_dis_rd_dis(ops->ctx)) {
            local.status = M4_DSIGN_FAIL;
            local.failed_step = M4_DSIGN_STEP_MAP_FREEZE;
            local.why = "WR_DIS.RD_DIS could not be frozen";
            fault = true;
            goto out;
        }
        if (ops->power_lost != NULL &&
            ops->power_lost(ops->ctx, M4_DSIGN_STEP_MAP_FREEZE)) {
            local.status = M4_DSIGN_INTERRUPTED;
            local.failed_step = M4_DSIGN_STEP_MAP_FREEZE;
            local.why = "power lost after the read-disable freeze";
            goto out;
        }
    }

    // Step 15: only now is the identity declared ready.
    if (!ops->write_keys_ready(ops->ctx, &pending)) {
        local.status = M4_DSIGN_FAIL;
        local.failed_step = M4_DSIGN_STEP_KEYS_READY;
        local.why = "keys_ready write failed";
        fault = true;
        goto out;
    }
    local.why = "resumed";

out:
    local.key3_state = resume_state(ops);
    resume_finish(&local);

    if (fault && ops->write_dsign_fault != NULL) {
        (void)ops->write_dsign_fault(ops->ctx, &local);
    }

    m4_dsign_zeroise(stored, sizeof(stored));
    m4_dsign_zeroise(tail, sizeof(tail));
    m4_dsign_zeroise(stored_hash, sizeof(stored_hash));
    m4_dsign_zeroise(digest, sizeof(digest));
    m4_dsign_zeroise(emsa, sizeof(emsa));
    m4_dsign_zeroise(signature, sizeof(signature));
    m4_dsign_zeroise(&pending, sizeof(pending));

    *result = local;
    return local.status;
}
