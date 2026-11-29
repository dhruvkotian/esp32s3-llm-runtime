// Layer 1 core facade. See rt_core.h.

#include "rt_core.h"

#include <string.h>

#include "rt_manifest.h"

void rt_core_init(rt_core_t *c)
{
    if (!c) {
        return;
    }
    memset(c, 0, sizeof(*c));
}

int rt_core_load(rt_core_t *c, const char *m8_path)
{
    if (!c || !m8_path) {
        return RT_ERR_ARG;
    }

    // Stage and validate the new model before touching the current one, so a
    // bad path or a corrupt blob leaves a working model in place. The stage
    // owns its blob; model_commit copies the weights into the int8 arena.
    model_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = model_stage_file(m8_path, &st);
    if (rc != MODEL_OK) {
        return rc;
    }

    // A reload replaces the model; the sidecar belongs to the old model.
    rt_core_free(c);

    rc = model_commit(&st, &c->llm, &c->tok);
    model_stage_free(&st);
    if (rc != MODEL_OK) {
        // model_commit leaves both objects empty on failure.
        memset(&c->llm, 0, sizeof(c->llm));
        memset(&c->tok, 0, sizeof(c->tok));
        return rc;
    }
    c->model_loaded = true;
    c->moe_bound = false;
    return RT_OK;
}

int rt_core_load_id(rt_core_t *c, const char *dir, const char *id)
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
    rc = rt_core_load(c, info.model_path);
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
    return RT_OK;
}

int rt_core_set_top_k(rt_core_t *c, int k)
{
    if (!c || (k != 1 && k != 2)) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    moe_set_top_k(&c->llm, k);
    return RT_OK;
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
    if (c && c->moe_bound) {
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
        moe_unbind(&c->llm);
        llm_free_state(&c->llm);
        tok_free(&c->tok);
    }
    memset(c, 0, sizeof(*c));
}
