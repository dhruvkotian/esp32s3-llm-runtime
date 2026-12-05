// SPDX-License-Identifier: GPL-3.0-only
// Layer 1 core facade. See rt_core.h.

#include "rt_core.h"

#include <stdio.h>
#include <string.h>

#include "platform/rt_platform.h"
#include "core/bench_cfg.h"
#include "rt_envelope.h"
#include "rt_manifest.h"

// FNV-1a mix. The fingerprint only has to distinguish configurations, not to
// resist an attacker; integrity is the manifest's SHA-256.
static uint32_t mix32(uint32_t h, uint32_t v)
{
    h ^= v;
    h *= 16777619u;
    return h;
}

// Every input a retained prefix depends on. Two models can share a tokenizer,
// and two builds can share weights but differ in KV precision or head
// geometry; matching text alone is not enough.
static uint32_t prefix_fingerprint(const rt_core_t *c)
{
    const llm_t *m = &c->llm;
    uint32_t h = 2166136261u;
    h = mix32(h, c->weights_crc);
    h = mix32(h, c->active.tok_crc);
    h = mix32(h, (uint32_t)m->dim);
    h = mix32(h, (uint32_t)m->n_layers);
    h = mix32(h, (uint32_t)m->n_heads);
    h = mix32(h, (uint32_t)m->n_kv_heads);
    h = mix32(h, (uint32_t)m->head_size);
    h = mix32(h, (uint32_t)m->vocab_size);
    h = mix32(h, (uint32_t)m->seq_len);
    h = mix32(h, (uint32_t)m->ctx);
    // Cache format and attention configuration are compile-time inputs, but
    // they decide whether the retained bytes mean the same thing.
    h = mix32(h, (uint32_t)KV_INT8);
    h = mix32(h, (uint32_t)HOT_POS);
    h = mix32(h, (uint32_t)DUAL_CORE);
    h = mix32(h, (uint32_t)DMA_PREFETCH);
    return h;
}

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
    c->prefix_len = 0;
    c->weights_crc = 0;
    c->prefix_fp = 0;
    c->moe_path[0] = '\0';
    c->moe_partition[0] = '\0';
    c->moe_partition_mapped = false;
}

int rt_core_load(rt_core_t *c, const char *m8_path)
{
    return rt_core_load_ctx(c, m8_path, 0);
}

// Consume a staged candidate and install it, rolling back on failure. The
// stage is always consumed: model_commit_ctx() frees its blob on failure and
// the active slot takes ownership on success. `label` is for logs only.
static int load_stage(rt_core_t *c, model_stage_t *st, int ctx,
                      const char *label)
{
    // The container is structurally valid. Now ask whether this build runs
    // that shape at all. Doing it here, before any state is freed, keeps the
    // atomicity contract: an unsupported candidate leaves the live model
    // untouched. llm_init_config() repeats the check as defense in depth.
    char why[96];
    int erc = rt_shape_check(st->dim, st->hidden, st->layers, st->heads,
                             st->kv_heads, st->vocab, st->seq, st->ctx,
                             why, sizeof(why));
    if (erc != RT_OK) {
        RT_LOGE("core", "%s: %s", label, why);
        model_stage_free(st);
        return erc;
    }
    if (ctx > 0 && (ctx < RT_CTX_MIN || ctx > st->seq)) {
        RT_LOGE("core", "%s: ctx %d outside %d..%d", label, ctx, RT_CTX_MIN,
                st->seq);
        model_stage_free(st);
        return RT_ERR_ARG;
    }
    int eff = ctx > 0 ? ctx
                      : ((st->ctx > 0 && st->ctx < st->seq) ? st->ctx : st->seq);

    // Identity of the weights, over the payload before the tokenizer. The
    // tokenizer has its own CRC in the header. This is a cheap identity, not
    // an integrity check: the staging path has already verified the SHA-256
    // when the manifest declares one.
    uint32_t wcrc = rt_crc32(0, st->payload, st->tok_off);

    bool can_roll_back = c->model_loaded;

    // Remember the full active configuration, not just the weights: a failed
    // switch must not silently downgrade a MoE model to dense, and a rollback
    // must restore the context the old model was loaded with.
    bool had_moe = c->moe_bound;
    int saved_ctx = c->ctx;
    char saved_moe[64];
    snprintf(saved_moe, sizeof(saved_moe), "%s", c->moe_path);
    char saved_partition[16];
    snprintf(saved_partition, sizeof(saved_partition), "%s", c->moe_partition);
    bool saved_mapped = c->moe_partition_mapped;
    int saved_top_k = had_moe ? rt_core_top_k(c) : 1;
    int saved_access = had_moe ? rt_core_access(c) : 1;
    rt_moe_config_t saved_cfg = c->moe_cfg;

    // The candidate needs the whole int8 arena, so the old arena has to go.
    // Its blob stays in c->active as the rollback source.
    drop_live_model(c);

    int rc = model_commit_ctx(st, &c->llm, &c->tok, eff);
#ifdef RT_TEST_FAULTS
    if (rc == MODEL_OK && test_commit_should_fail()) {
        drop_live_model(c);
        rc = MODEL_ERR_SANITY;
    }
#endif
    if (rc == MODEL_OK) {
        model_stage_free(&c->active);
        c->active = *st;
        memset(st, 0, sizeof(*st));
        c->model_loaded = true;
        c->moe_bound = false;
        c->ctx = eff;
        c->weights_crc = wcrc;
        c->prefix_len = 0;
        c->prefix_fp = prefix_fingerprint(c);
        c->moe_path[0] = '\0';
        c->moe_partition[0] = '\0';
        c->moe_partition_mapped = false;
        return RT_OK;
    }

    model_stage_free(st);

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
        c->weights_crc = rt_crc32(0, c->active.payload, c->active.tok_off);
        c->prefix_len = 0;
        c->prefix_fp = prefix_fingerprint(c);
        if (had_moe && (saved_partition[0] || saved_moe[0])) {
            int mr = saved_partition[0]
                         ? rt_core_bind_moe_partition_ex(c, saved_partition,
                                                         &saved_cfg,
                                                         saved_mapped)
                         : rt_core_bind_moe_ex(c, saved_moe, &saved_cfg);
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
    return load_stage(c, &st, ctx, m8_path);
}

int rt_core_load_blob(rt_core_t *c, uint8_t *blob, size_t bytes,
                      const char *identity, int ctx)
{
    if (!c || !blob || bytes == 0 || !identity) {
        return RT_ERR_ARG;
    }
    model_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = model_stage_adopt(blob, bytes, identity, &st);
    if (rc != MODEL_OK) {
        // model_stage_adopt() frees the blob on failure.
        return rc;
    }
    return load_stage(c, &st, ctx, identity);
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

int rt_core_bind_moe(rt_core_t *c, const char *moe_path)
{
    return rt_core_bind_moe_ex(c, moe_path, NULL);
}

int rt_core_unbind_moe(rt_core_t *c)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    if (c->moe_bound) {
        moe_unbind(&c->llm);
        c->moe_bound = false;
    }
    c->prefix_len = 0;
    c->moe_partition[0] = '\0';
    c->moe_partition_mapped = false;
    return RT_OK;
}

// Everything needed to put the previous sidecar back after a failed rebind.
// The path and partition are owned by rt_core_t, not by the MoE context, so
// they survive the unbind that makes room for the candidate.
typedef struct {
    bool bound;
    char path[64];
    char partition[16];
    bool mapped;
    rt_moe_config_t cfg;
    int top_k;
    int access;
} moe_restore_t;

static void moe_state_save(rt_core_t *c, moe_restore_t *s)
{
    memset(s, 0, sizeof(*s));
    if (!c->moe_bound) {
        return;
    }
    s->bound = true;
    snprintf(s->path, sizeof(s->path), "%s", c->moe_path);
    snprintf(s->partition, sizeof(s->partition), "%s", c->moe_partition);
    s->mapped = c->moe_partition_mapped;
    s->cfg = c->moe_cfg;
    s->top_k = rt_core_top_k(c);
    s->access = rt_core_access(c);
}

// Drop the live sidecar before staging a new one, so the new mapping and arena
// are planned against the memory the old sidecar is about to release.
static void unbind_before_bind(rt_core_t *c)
{
    if (c->moe_bound) {
        moe_unbind(&c->llm);
        c->moe_bound = false;
        // The model is dense again. A prefix computed with the sidecar must
        // not be reused, even if the new sidecar fails to stage.
        c->prefix_len = 0;
    }
    c->moe_partition[0] = '\0';
    c->moe_partition_mapped = false;
}

// Shared tail of a successful stage. `moe_bind_ex()` consumes *st on success
// and on failure, so this never frees it.
static int finish_bind(rt_core_t *c, moe_stage_t *st,
                       const rt_moe_config_t *cfg, const char *path,
                       const char *partition, bool mapped)
{
    moe_config_t mc;
    mc.source = cfg->source;
    mc.policy = cfg->policy;
    mc.capacity_bytes = cfg->capacity_bytes;
    mc.static_mask = cfg->static_mask;
    int rc = moe_bind_ex(&c->llm, st, &mc);
    if (rc != MOE_OK) {
        return rc;
    }
    c->moe_bound = true;
    c->moe_cfg = *cfg;
    // The FFN path changed, so keys and values computed before the bind are
    // not reusable.
    c->prefix_len = 0;
    if (partition) {
        snprintf(c->moe_partition, sizeof(c->moe_partition), "%s", partition);
        c->moe_partition_mapped = mapped;
        c->moe_path[0] = '\0';
    } else {
        snprintf(c->moe_path, sizeof(c->moe_path), "%s", path);
        c->moe_partition[0] = '\0';
        c->moe_partition_mapped = false;
    }
    return RT_OK;
}

// Re-stage and bind the sidecar described by a saved state. A one-shot
// allocation fault that broke the candidate has already fired, so restoring
// the old shape uses the same allocations that succeeded before.
static int moe_state_restore(rt_core_t *c, const moe_restore_t *s)
{
    if (!s->bound) {
        return RT_OK;
    }
    if (c->moe_bound) {
        moe_unbind(&c->llm);
        c->moe_bound = false;
    }
    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc;
    if (s->partition[0]) {
        rc = s->mapped ? moe_stage_partition_map(s->partition, &st)
                       : moe_stage_partition_ex(s->partition, &st, true);
    } else {
        rc = moe_stage_file_ex(s->path, &st, s->cfg.source == 1);
    }
    if (rc != MOE_OK) {
        return rc;
    }
    rc = finish_bind(c, &st, &s->cfg,
                     s->partition[0] ? NULL : s->path,
                     s->partition[0] ? s->partition : NULL, s->mapped);
    if (rc != RT_OK) {
        return rc;
    }
    if (moe_set_top_k(&c->llm, s->top_k) != MOE_OK) {
        return RT_ERR_ARG;
    }
    moe_set_access(&c->llm, s->access);
    return RT_OK;
}

int rt_core_bind_moe_ex(rt_core_t *c, const char *moe_path,
                        const rt_moe_config_t *cfg_in)
{
    if (!c || !moe_path) {
        return RT_ERR_ARG;
    }
    if (!c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    rt_moe_config_t cfg = cfg_in ? *cfg_in : (rt_moe_config_t)RT_MOE_CONFIG_DEFAULT;
    if (cfg.source != 0 && cfg.source != 1) {
        return RT_ERR_ARG;
    }
    if (cfg.policy < 0 || cfg.policy > 3) {
        return RT_ERR_ARG;
    }
    moe_restore_t old;
    moe_state_save(c, &old);

    // Stage the candidate while the old sidecar is still live. A malformed or
    // unreadable file therefore leaves the previous configuration untouched.
    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = moe_stage_file_ex(moe_path, &st, cfg.source == 1);
    if (rc != MOE_OK) {
        return rc;
    }
    unbind_before_bind(c);
    rc = finish_bind(c, &st, &cfg, moe_path, NULL, false);
    if (rc != RT_OK) {
        int rr = moe_state_restore(c, &old);
        if (rr != RT_OK) {
            RT_LOGE("core", "previous MoE state not restored rc=%d", rr);
        }
        return rc;
    }
    return RT_OK;
}

int rt_core_bind_moe_partition_ex(rt_core_t *c, const char *label,
                                  const rt_moe_config_t *cfg_in, bool mapped)
{
    if (!c || !label) {
        return RT_ERR_ARG;
    }
    if (!c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    rt_moe_config_t cfg = cfg_in ? *cfg_in : (rt_moe_config_t)RT_MOE_CONFIG_DEFAULT;
    // A partition image is always fetched in blocks. A resident source would
    // copy the whole partition into PSRAM and defeat the comparison.
    if (cfg.source != 1) {
        return RT_ERR_ARG;
    }
    if (cfg.policy < 0 || cfg.policy > 3) {
        return RT_ERR_ARG;
    }
    moe_restore_t old;
    moe_state_save(c, &old);

    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    int rc = mapped ? moe_stage_partition_map(label, &st)
                    : moe_stage_partition_ex(label, &st, true);
    if (rc != MOE_OK) {
        return rc;
    }
    unbind_before_bind(c);
    rc = finish_bind(c, &st, &cfg, NULL, label, mapped);
    if (rc != RT_OK) {
        int rr = moe_state_restore(c, &old);
        if (rr != RT_OK) {
            RT_LOGE("core", "previous MoE state not restored rc=%d", rr);
        }
        return rc;
    }
    return RT_OK;
}

int rt_core_set_moe_cache(rt_core_t *c, int policy, uint32_t capacity_bytes,
                          uint32_t static_mask)
{
    if (!c) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    if (policy < 0 || policy > 3) {
        return RT_ERR_ARG;
    }
    int rc = moe_set_cache_policy(&c->llm, policy, capacity_bytes, static_mask);
    if (rc == MOE_ERR_UNSUPPORTED) {
        return RT_ERR_UNSUPPORTED;
    }
    if (rc == MOE_ERR_CACHE) {
        return RT_ERR_ARG;
    }
    if (rc == MOE_ERR_NOMEM) {
        return RT_ERR_PLAN_PSRAM;
    }
    if (rc != MOE_OK) {
        return RT_ERR_ARG;
    }
    c->moe_cfg.policy = policy;
    c->moe_cfg.capacity_bytes = capacity_bytes;
    c->moe_cfg.static_mask = static_mask;
    c->prefix_len = 0;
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
    if (moe_set_top_k(&c->llm, k) != MOE_OK) {
        return RT_ERR_ARG;
    }
    c->prefix_len = 0;  // the router changed the computation
    return RT_OK;
}

int rt_core_set_layer_enabled(rt_core_t *c, int layer, bool on)
{
    if (!c || layer < 0) {
        return RT_ERR_ARG;
    }
    if (!c->moe_bound) {
        return RT_ERR_NOT_READY;
    }
    if (moe_set_layer_enabled(&c->llm, layer, on) != MOE_OK) {
        return RT_ERR_ARG;
    }
    c->prefix_len = 0;  // the FFN path changed
    return RT_OK;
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
    c->prefix_len = 0;  // the expert access path changed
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

int rt_core_moe_source(const rt_core_t *c)
{
    return (c && c->moe_bound) ? moe_get_source(&c->llm) : 0;
}

int rt_core_moe_policy(const rt_core_t *c)
{
    return (c && c->moe_bound) ? moe_get_policy(&c->llm) : 0;
}

uint32_t rt_core_moe_cache_capacity(const rt_core_t *c)
{
    return (c && c->moe_bound) ? moe_cache_capacity(&c->llm) : 0;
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
    // The retained prefix described the old sequence; it is gone with it.
    c->prefix_len = 0;
    if (c->moe_bound) {
        moe_cache_reset(&c->llm);
    }
}

int rt_core_begin_prompt(rt_core_t *c, const int *ids, int count)
{
    if (!c || !ids || count <= 0 || !c->model_loaded) {
        return RT_ERR_ARG;
    }
    if (count > c->llm.ctx) {
        return RT_ERR_CTX;
    }

    int reuse = 0;
    if (c->prefix_len > 0 && c->prefix_len <= c->llm.kv.length &&
        c->prefix_fp == prefix_fingerprint(c)) {
        int limit = c->prefix_len < count ? c->prefix_len : count;
        while (reuse < limit && ids[reuse] == (int)c->prefix_ids[reuse]) {
            reuse++;
        }
        // Always forward the final prompt token: its logits are what predicts
        // the first generated token, and the cache does not store logits.
        if (reuse > count - 1) {
            reuse = count - 1;
        }
    }

    if (reuse > 0) {
        kv_cache_truncate(&c->llm.kv, reuse);
    } else {
        rt_core_reset_cache(c);
    }
    // Until end_prompt() records the new prompt, nothing is reusable.
    c->prefix_len = 0;
    return reuse;
}

void rt_core_end_prompt(rt_core_t *c, const int *ids, int count)
{
    if (!c || !ids || count <= 0 || !c->model_loaded) {
        return;
    }
    // A short cache means the prefill did not finish; do not record a prefix
    // that the cache does not hold.
    if (c->llm.kv.length < count) {
        c->prefix_len = 0;
        return;
    }
    int keep = count < RT_PREFIX_MAX ? count : RT_PREFIX_MAX;
    for (int i = 0; i < keep; i++) {
        c->prefix_ids[i] = (uint16_t)ids[i];
    }
    c->prefix_len = keep;
    c->prefix_fp = prefix_fingerprint(c);
}

int rt_core_encode(rt_core_t *c, const char *text, int bos, int *ids, int cap)
{
    return rt_core_encode_ex(c, text, bos, ids, cap, NULL);
}

int rt_core_encode_ex(rt_core_t *c, const char *text, int bos, int *ids,
                      int cap, const volatile bool *cancel)
{
    if (!c || !c->model_loaded) {
        return RT_ERR_NO_MODEL;
    }
    return tok_encode_ex(&c->tok, text, bos, ids, cap, cancel);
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
    // A forward at position 0 starts a new sequence. It bypasses begin_prompt,
    // so the retained prefix no longer describes the cache.
    if (pos == 0) {
        c->prefix_len = 0;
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
