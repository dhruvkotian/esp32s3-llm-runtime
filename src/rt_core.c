// SPDX-License-Identifier: GPL-3.0-only
// Layer 1 core facade. See rt_core.h.

#include "rt_core.h"

#include <stdio.h>
#include <string.h>

#include "platform/rt_platform.h"
#include "rt_envelope.h"
#include "rt_manifest.h"

void rt_core_init(rt_core_t *c)
{
    if (!c) {
        return;
    }
    memset(c, 0, sizeof(*c));
}

#ifdef RT_TEST_FAULTS
// Test-only: make the nth model_commit() appear to fail after it has already
// succeeded, so the post-commit rollback path can be exercised. Never
// compiled into a shipped build.
static int test_fail_commit_after = 0;
static int test_commit_count = 0;
static int test_fail_rollback = 0;

void rt_core_test_fail_commit_after(int n)
{
    test_fail_commit_after = n;
    test_commit_count = 0;
}

void rt_core_test_fail_rollback(int on)
{
    test_fail_rollback = on;
}

static bool test_commit_should_fail(void)
{
    if (test_fail_commit_after <= 0) {
        return false;
    }
    test_commit_count++;
    return test_commit_count == test_fail_commit_after;
}
#endif

static void drop_live_model(rt_core_t *c)
{
    if (c->moe_bound) {
        moe_unbind(&c->llm);
        c->moe_bound = false;
    }
    llm_free_state(&c->llm);
    tok_free(&c->tok);
    c->model_loaded = false;
    c->ctx = 0;
}

int rt_core_load(rt_core_t *c, const char *m8_path)
{
    return rt_core_load_ctx(c, m8_path, 0);
}

int rt_core_load_ctx(rt_core_t *c, const char *m8_path, int ctx)
{
    if (!c || !m8_path) {
        return RT_ERR_ARG;
    }

    // Stage the candidate first. A bad path, a corrupt blob or a failed
    // manifest check never touches the running model.
    model_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = model_stage_file(m8_path, &st);
    if (rc != MODEL_OK) {
        return rc;
    }

    // The container is structurally valid. Now ask whether this build runs
    // that shape at all. Doing it here, before any state is freed, keeps the
    // atomicity contract: an unsupported candidate leaves the live model
    // untouched. llm_init_config() repeats the check as defense in depth.
    char why[96];
    int erc = rt_shape_check(st.dim, st.hidden, st.layers, st.heads,
                             st.kv_heads, st.vocab, st.seq, st.ctx,
                             why, sizeof(why));
    if (erc != RT_OK) {
        RT_LOGE("core", "%s: %s", m8_path, why);
        model_stage_free(&st);
        return erc;
    }
    if (ctx > 0 && (ctx < RT_CTX_MIN || ctx > st.seq)) {
        RT_LOGE("core", "%s: ctx %d outside %d..%d", m8_path, ctx, RT_CTX_MIN,
                st.seq);
        model_stage_free(&st);
        return RT_ERR_ARG;
    }
    int eff = ctx > 0 ? ctx
                      : ((st.ctx > 0 && st.ctx < st.seq) ? st.ctx : st.seq);

    bool can_roll_back = c->model_loaded;

    // Remember the full active configuration, not just the weights: a failed
    // switch must not silently downgrade a MoE model to dense, and a rollback
    // must restore the context the old model was loaded with.
    bool had_moe = c->moe_bound;
    int saved_ctx = c->ctx;
    char saved_moe[64];
    snprintf(saved_moe, sizeof(saved_moe), "%s", c->moe_path);
    int saved_top_k = had_moe ? rt_core_top_k(c) : 1;
    int saved_access = had_moe ? rt_core_access(c) : 1;

    // The candidate needs the whole int8 arena, so the old arena has to go.
    // Its blob stays in c->active as the rollback source.
    drop_live_model(c);

    rc = model_commit_ctx(&st, &c->llm, &c->tok, eff);
#ifdef RT_TEST_FAULTS
    if (rc == MODEL_OK && test_commit_should_fail()) {
        drop_live_model(c);
        rc = MODEL_ERR_SANITY;
    }
#endif
    if (rc == MODEL_OK) {
        model_stage_free(&c->active);
        c->active = st;
        memset(&st, 0, sizeof(st));
        c->model_loaded = true;
        c->moe_bound = false;
        c->ctx = eff;
        c->moe_path[0] = '\0';
        return RT_OK;
    }

    model_stage_free(&st);

    if (!can_roll_back) {
        drop_live_model(c);
        return rc;
    }

    // Re-commit the previous model from its retained blob. The candidate's
    // partial allocations were already released by model_commit().
    int rr = model_commit_ctx(&c->active, &c->llm, &c->tok, saved_ctx);
#ifdef RT_TEST_FAULTS
    if (rr == MODEL_OK && test_fail_rollback) {
        drop_live_model(c);
        rr = MODEL_ERR_ROLLBACK;
    }
#endif
    if (rr == MODEL_OK) {
        c->model_loaded = true;
        c->moe_bound = false;
        c->ctx = saved_ctx;
        if (had_moe && saved_moe[0]) {
            int mr = rt_core_bind_moe(c, saved_moe);
            if (mr == RT_OK) {
                moe_set_top_k(&c->llm, saved_top_k);
                moe_set_access(&c->llm, saved_access);
            } else {
                // The model is usable, but the previous configuration is not
                // fully restored. Say so rather than pretending it is.
                RT_LOGE("core", "sidecar restore failed rc=%d; model is dense",
                        mr);
            }
        }
        return rc;
    }

    // Rollback itself failed. Report that, not the original error: the state
    // is now empty and the caller has to reload.
    RT_LOGE("core", "rollback failed after rc=%d (rc=%d)", rc, rr);
    drop_live_model(c);
    return RT_ERR_ROLLBACK;
}

int rt_core_load_id(rt_core_t *c, const char *dir, const char *id)
{
    return rt_core_load_id_ctx(c, dir, id, 0);
}

int rt_core_load_id_ctx(rt_core_t *c, const char *dir, const char *id, int ctx)
{
    if (!c || !dir || !id) {
        return RT_ERR_ARG;
    }
    rt_model_info_t info;
    int rc = rt_model_find(dir, id, &info);
    if (rc != RT_OK) {
        return rc;
    }
    if (!info.manifest_present) {
        return RT_ERR_MANIFEST;
    }
    rc = rt_core_load_ctx(c, info.model_path, ctx);
    if (rc != RT_OK) {
        return rc;
    }
    if (info.manifest.has_moe) {
        rc = rt_core_bind_moe(c, info.moe_path);
        if (rc != RT_OK) {
            // The dense model is loaded and usable; only the sidecar failed.
            return rc;
        }
    }
    return RT_OK;
}

int rt_core_bind_moe(rt_core_t *c, const char *moe_path){
    if (!c || !moe_path) {
        return RT_ERR_ARG;
    }
    if (!c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    if (c->moe_bound) {
        moe_unbind(&c->llm);
        c->moe_bound = false;
    }

    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = moe_stage_file(moe_path, &st);
    if (rc != MOE_OK) {
        return rc;
    }
    // moe_bind() takes ownership and zeroes *st on success or failure.
    rc = moe_bind(&c->llm, &st);
    if (rc != MOE_OK) {
        return rc;
    }
    c->moe_bound = true;
    snprintf(c->moe_path, sizeof(c->moe_path), "%s", moe_path);
    return RT_OK;
}

int rt_core_set_top_k(rt_core_t *c, int k)
{
    if (!c || k < 1) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    if (k > moe_expert_count(&c->llm)) {
        return RT_ERR_ARG;
    }
    return moe_set_top_k(&c->llm, k) == MOE_OK ? RT_OK : RT_ERR_ARG;
}

int rt_core_set_layer_enabled(rt_core_t *c, int layer, bool on)
{
    if (!c || layer < 0) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    return moe_set_layer_enabled(&c->llm, layer, on) == MOE_OK ? RT_OK
                                                              : RT_ERR_ARG;
}

int rt_core_layer_enabled(const rt_core_t *c, int layer)
{
    if (!c || !c->moe_bound) {
        return 0;
    }
    return moe_get_layer_enabled(&c->llm, layer) ? 1 : 0;
}

int rt_core_expert_count(const rt_core_t *c)
{
    return (c && c->moe_bound) ? moe_expert_count(&c->llm) : 0;
}

int rt_core_set_access(rt_core_t *c, int mode)
{
    if (!c || (mode != 1 && mode != 2)) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    moe_set_access(&c->llm, mode);
    return RT_OK;
}

int rt_core_top_k(const rt_core_t *c)
{
    return c ? moe_get_top_k(&c->llm) : 1;
}

int rt_core_access(const rt_core_t *c)
{
    return c ? moe_get_access(&c->llm) : 1;
}

int rt_core_set_worker_core(rt_core_t *c, int core)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    if (llm_set_worker_core(&c->llm, core) != 0) {
        return RT_ERR_ARG;
    }
    return RT_OK;
}

int rt_core_worker_core(const rt_core_t *c)
{
    return c ? llm_worker_core(&c->llm) : LLM_WORKER_AUTO;
}

const char *rt_core_dot_s8_backend(void)
{
    return llm_dot_s8_backend();
}

void rt_core_reset_cache(rt_core_t *c)
{
    if (!c) {
        return;
    }
    // Invalidate the sequence before anything else. The KV manager keeps the
    // buffers but marks zero positions valid, so no read can reach an earlier
    // conversation's keys or values.
    kv_cache_reset(&c->llm.kv);
    if (c->moe_bound) {
        moe_cache_reset(&c->llm);
    }
}

int rt_core_encode(rt_core_t *c, const char *text, int bos, int *ids, int cap)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    return tok_encode(&c->tok, text, bos, ids, cap);
}

int rt_core_decode(rt_core_t *c, int prev, int token, char *buf, int cap)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    return tok_decode(&c->tok, prev, token, buf, cap);
}

int rt_core_forward(rt_core_t *c, int token, int pos, float *logits)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    if (!logits) {
        logits = c->llm.logits;
    }
    if (!logits) {
        return RT_ERR_NOT_READY;
    }
    return llm_forward_int8(&c->llm, token, pos, logits);
}

int rt_core_argmax(const float *logits, int n)
{
    if (!logits || n <= 0) {
        return -1;
    }
    int best = 0;
    float bv = logits[0];
    for (int i = 1; i < n; i++) {
        // Strict greater-than keeps the first maximum, matching the device.
        if (logits[i] > bv) {
            bv = logits[i];
            best = i;
        }
    }
    return best;
}

void rt_core_free(rt_core_t *c)
{
    if (!c) {
        return;
    }
    if (c->model_loaded) {
        drop_live_model(c);
    }
    model_stage_free(&c->active);
    memset(c, 0, sizeof(*c));
}
