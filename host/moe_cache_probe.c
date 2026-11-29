// SPDX-License-Identifier: GPL-3.0-only
// Host regression for the v0.4.0 Stage 4B streamed expert source and the
// bounded PSRAM hot set.
//
// The fixture sidecars carry finite, expert-dependent weights (make_test_model
// --moe-pattern N), so a streamed read must reproduce the resident logits bit
// for bit. A cache that served a stale or partial block would not.
//
// Usage: moe_cache_probe <model.m8> <v3a.moe> <v3b.moe> <v2.moe> <corrupt.moe>
//   <v3a.moe> and <v3b.moe> share geometry but differ in weight seed.
//   <v2.moe> is version 2 and must be refused in streamed mode.
//   <corrupt.moe> is <v3a.moe> with one byte of expert 0 changed and the header
//   left intact, so only the per-expert CRC can catch it.
//   <v3eight.moe> is optional and carries 8 experts, the new cap.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"

static int fails = 0;
static int checks = 0;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static int fwd(rt_core_t *c)
{
    return rt_core_forward(c, 0, 0, c->llm.logits);
}

static rt_moe_config_t cfg_make(int source, int policy, uint32_t capacity,
                                uint32_t mask)
{
    rt_moe_config_t cfg;
    cfg.source = source;
    cfg.policy = policy;
    cfg.capacity_bytes = capacity;
    cfg.static_mask = mask;
    return cfg;
}

static int bind_stream(rt_core_t *c, const char *path, int policy,
                       uint32_t capacity, uint32_t mask)
{
    rt_moe_config_t cfg = cfg_make(1, policy, capacity, mask);
    return rt_core_bind_moe_ex(c, path, &cfg);
}

static int bind_resident(rt_core_t *c, const char *path)
{
    rt_moe_config_t cfg = cfg_make(0, 0, 0, 0);
    return rt_core_bind_moe_ex(c, path, &cfg);
}

// One forced-expert pass per expert, in both access modes, compared with the
// resident read of the same file.
static void test_equality(rt_core_t *core, const char *res_path,
                          const char *str_path, int experts, int layers,
                          uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * (size_t)experts * sizeof(float));
    check(ref != NULL, "equality reference buffer");
    if (!ref) {
        return;
    }

    for (int mode = 1; mode <= 2; mode++) {
        check(bind_resident(core, res_path) == RT_OK, "resident bind");
        check(rt_core_set_access(core, mode) == RT_OK, "resident access");
        check(rt_core_set_top_k(core, 1) == RT_OK, "resident top_k 1");
        for (int e = 0; e < experts; e++) {
            moe_force_expert(&core->llm, e);
            rt_core_reset_cache(core);
            check(fwd(core) == 0, "resident forward");
            memcpy(ref + (size_t)e * vocab, core->llm.logits,
                   (size_t)vocab * sizeof(float));
        }

        check(bind_stream(core, str_path, MOE_POLICY_LRU,
                          2 * expert_bytes, 0) == RT_OK,
              "streamed bind");
        check(rt_core_set_access(core, mode) == RT_OK, "streamed access");
        check(rt_core_set_top_k(core, 1) == RT_OK, "streamed top_k 1");
        for (int e = 0; e < experts; e++) {
            moe_force_expert(&core->llm, e);
            rt_core_reset_cache(core);
            check(fwd(core) == 0, "streamed forward");
            check(memcmp(ref + (size_t)e * vocab, core->llm.logits,
                         (size_t)vocab * sizeof(float)) == 0,
                  "streamed logits equal resident");
        }
        (void)layers;
    }
    free(ref);
}

// The learned router (no forced expert) with top-1 and top-2 must also match.
static void test_learned(rt_core_t *core, const char *res_path,
                         const char *str_path, uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref1 = malloc((size_t)vocab * sizeof(float));
    float *ref2 = malloc((size_t)vocab * sizeof(float));
    check(ref1 && ref2, "learned reference buffers");
    if (!ref1 || !ref2) {
        free(ref1);
        free(ref2);
        return;
    }

    check(bind_resident(core, res_path) == RT_OK, "learned resident bind");
    check(rt_core_set_access(core, 1) == RT_OK, "learned resident access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "learned top_k 1");
    rt_core_reset_cache(core);
    check(fwd(core) == 0, "learned resident forward k1");
    memcpy(ref1, core->llm.logits, (size_t)vocab * sizeof(float));
    check(rt_core_set_top_k(core, 2) == RT_OK, "learned top_k 2");
    rt_core_reset_cache(core);
    check(fwd(core) == 0, "learned resident forward k2");
    memcpy(ref2, core->llm.logits, (size_t)vocab * sizeof(float));

    check(bind_stream(core, str_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "learned streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "learned streamed access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "learned streamed top_k 1");
    rt_core_reset_cache(core);
    check(fwd(core) == 0, "learned streamed forward k1");
    check(memcmp(ref1, core->llm.logits,
                 (size_t)vocab * sizeof(float)) == 0,
          "learned k1 logits equal resident");
    check(rt_core_set_top_k(core, 2) == RT_OK, "learned streamed top_k 2");
    rt_core_reset_cache(core);
    check(fwd(core) == 0, "learned streamed forward k2");
    check(memcmp(ref2, core->llm.logits,
                 (size_t)vocab * sizeof(float)) == 0,
          "learned k2 logits equal resident");

    free(ref1);
    free(ref2);
}

static void test_lru(rt_core_t *core, const char *str_path, int layers,
                     uint32_t expert_bytes)
{
    check(bind_stream(core, str_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "lru bind");
    check(rt_core_moe_source(core) == 1, "source reports streamed");
    check(rt_core_moe_policy(core) == MOE_POLICY_LRU, "policy reports LRU");
    check(rt_core_moe_cache_capacity(core) == 2 * expert_bytes,
          "cache capacity reports two blocks");
    check(rt_core_set_access(core, 1) == RT_OK, "lru access mode A");

    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "lru forward 0");

    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.source == MOE_SOURCE_STREAMED, "stats source streamed");
    check(s.policy == MOE_POLICY_LRU, "stats policy LRU");
    check(s.cache_slots == 2, "stats two slots");
    check(s.cache_misses == 1, "lru cold miss is one block");
    check(s.cache_hits == (uint32_t)(layers - 1),
          "lru later layers hit the block");
    check(s.cache_evictions == 0, "lru cold has no eviction");
    check(s.cache_occupancy == 1, "lru one block resident");
    check(s.expert_fetches == 1, "lru fetch view is storage reads");

    check(fwd(core) == 0, "lru warm forward");
    moe_get_stats(&core->llm, &s);
    check(s.cache_hits == (uint32_t)(2 * layers - 1), "lru warm hits");

    // Fill the second slot, then force a third expert so LRU has to evict.
    moe_force_expert(&core->llm, 1);
    check(fwd(core) == 0, "lru forward 1");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 2, "lru second expert misses");
    check(s.cache_evictions == 0, "lru second expert fills a slot");
    check(s.cache_occupancy == 2, "lru two blocks resident");

    moe_force_expert(&core->llm, 2);
    check(fwd(core) == 0, "lru forward 2");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 3, "lru third expert misses");
    check(s.cache_evictions == 1, "lru evicts one block");
    check(s.cache_occupancy == 2, "lru two blocks still resident");
}

static void test_disabled(rt_core_t *core, const char *str_path, int layers)
{
    check(bind_stream(core, str_path, MOE_POLICY_DISABLED, 0, 0) == RT_OK,
          "disabled bind");
    check(rt_core_set_access(core, 1) == RT_OK, "disabled access mode A");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "disabled forward");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_slots == 1, "disabled keeps one staging block");
    check(s.cache_misses == 1, "disabled reads one verified block");
    check(s.cache_hits == (uint32_t)(layers - 1),
          "disabled reuses the staging block for later layers");
}

static void test_static(rt_core_t *core, const char *str_path, int layers,
                        uint32_t expert_bytes)
{
    // Two slots, expert 1 pinned. Loading 2 then 3 must evict the unpinned
    // blocks, so a later request for 1 still hits.
    check(bind_stream(core, str_path, MOE_POLICY_STATIC, 2 * expert_bytes,
                      1u << 1) == RT_OK,
          "static bind");
    check(rt_core_set_access(core, 1) == RT_OK, "static access mode A");
    for (int e = 0; e < 4; e++) {
        moe_force_expert(&core->llm, e);
        check(fwd(core) == 0, "static warm sequence");
    }
    moe_force_expert(&core->llm, 1);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "static forward pinned");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 0, "pinned expert was not evicted");
    check(s.cache_hits == (uint32_t)layers, "pinned expert hits every layer");

    // The same sequence under LRU evicts expert 1 and misses again.
    check(bind_stream(core, str_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "lru control bind");
    check(rt_core_set_access(core, 1) == RT_OK, "lru control access");
    for (int e = 0; e < 4; e++) {
        moe_force_expert(&core->llm, e);
        check(fwd(core) == 0, "lru control sequence");
    }
    moe_force_expert(&core->llm, 1);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "lru control forward 1");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses >= 1, "lru control missed the evicted expert");
}

static void test_eight(rt_core_t *core, const char *path, int experts,
                       int layers, uint32_t expert_bytes)
{
    // The arena is clamped to MOE_MAX_CACHE_SLOTS, which is now also the
    // expert cap, so a request for more blocks keeps all eight.
    check(bind_stream(core, path, MOE_POLICY_LRU, 64 * expert_bytes, 0) ==
              RT_OK,
          "eight bind");
    check(rt_core_moe_cache_capacity(core) == 8 * expert_bytes,
          "eight capacity clamps to eight blocks");
    check(rt_core_set_access(core, 1) == RT_OK, "eight access");
    moe_force_expert(&core->llm, experts - 1);
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "eight forward last expert");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_slots == 8, "eight slots");
    check(s.cache_misses == 1, "eight cold miss is one block");
    check(s.cache_hits == (uint32_t)(layers - 1),
          "eight later layers hit the block");
}

static void test_reset(rt_core_t *core, const char *str_path, int layers,
                       uint32_t expert_bytes)
{
    check(bind_stream(core, str_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "reset bind");
    check(rt_core_set_access(core, 1) == RT_OK, "reset access");
    moe_force_expert(&core->llm, 0);
    check(fwd(core) == 0, "reset warm forward");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_occupancy == 1, "reset warm occupancy");
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd(core) == 0, "reset cold forward");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 1, "reset invalidates the hot set");
    check(s.cache_hits == (uint32_t)(layers - 1),
          "reset cold refills once for the later layers");
}

static void test_rebind(rt_core_t *core, const char *res_a, const char *str_a,
                        const char *res_b, const char *str_b, uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *a = malloc((size_t)vocab * sizeof(float));
    float *b = malloc((size_t)vocab * sizeof(float));
    check(a && b, "rebind buffers");
    if (!a || !b) {
        free(a);
        free(b);
        return;
    }

    check(bind_stream(core, str_a, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "rebind streamed A");
    check(rt_core_set_access(core, 1) == RT_OK, "rebind A access");
    moe_force_expert(&core->llm, 0);
    check(fwd(core) == 0, "rebind A forward");
    memcpy(a, core->llm.logits, (size_t)vocab * sizeof(float));

    check(bind_resident(core, res_b) == RT_OK, "rebind resident B");
    check(rt_core_set_access(core, 1) == RT_OK, "rebind B access");
    moe_force_expert(&core->llm, 0);
    check(fwd(core) == 0, "rebind B reference forward");
    memcpy(b, core->llm.logits, (size_t)vocab * sizeof(float));
    check(memcmp(a, b, (size_t)vocab * sizeof(float)) != 0,
          "different sidecars produce different logits");

    check(bind_stream(core, str_b, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "rebind streamed B");
    check(rt_core_set_access(core, 1) == RT_OK, "rebind streamed B access");
    moe_force_expert(&core->llm, 0);
    check(fwd(core) == 0, "rebind streamed B forward");
    check(memcmp(b, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "rebind does not reuse the previous sidecar's block");

    (void)res_a;
    free(a);
    free(b);
}

static void test_errors(rt_core_t *core, const char *str_path,
                        const char *corrupt, const char *v2,
                        uint32_t expert_bytes)
{
    // A capacity below one block is refused.
    rt_moe_config_t cfg = cfg_make(1, MOE_POLICY_LRU, expert_bytes / 2, 0);
    check(rt_core_bind_moe_ex(core, str_path, &cfg) == MOE_ERR_CACHE,
          "capacity below one block refused");

    // Version 2 cannot be streamed; the resident form still works.
    cfg = cfg_make(1, 0, 0, 0);
    check(rt_core_bind_moe_ex(core, v2, &cfg) == MOE_ERR_UNSUPPORTED,
          "version 2 streamed refused");
    cfg = cfg_make(0, 0, 0, 0);
    check(rt_core_bind_moe_ex(core, v2, &cfg) == RT_OK,
          "version 2 resident still works");

    // A resident source with a hot-set policy is refused, not ignored.
    cfg = cfg_make(0, MOE_POLICY_LRU, 0, 0);
    check(rt_core_bind_moe_ex(core, str_path, &cfg) == MOE_ERR_UNSUPPORTED,
          "resident with a policy refused");

    // Invalid enum values are rejected before staging.
    cfg = cfg_make(2, 0, 0, 0);
    check(rt_core_bind_moe_ex(core, str_path, &cfg) == RT_ERR_ARG,
          "invalid source refused");
    cfg = cfg_make(1, 9, 0, 0);
    check(rt_core_bind_moe_ex(core, str_path, &cfg) == RT_ERR_ARG,
          "invalid policy refused");

    // A corrupt expert block is caught by the per-expert CRC. The forward
    // fails before the kernels see it, and a later good block still works.
    check(bind_stream(core, corrupt, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "corrupt sidecar header is valid");
    check(rt_core_set_access(core, 1) == RT_OK, "corrupt access");
    moe_force_expert(&core->llm, 0);
    check(fwd(core) != 0, "corrupt block fails the forward");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_io_errors >= 1, "corrupt block counted");
    moe_force_expert(&core->llm, 1);
    check(fwd(core) == 0, "good block after a corrupt one still works");
}

int main(int argc, char **argv)
{
    if (argc != 6 && argc != 7) {
        fprintf(stderr, "usage: %s <model.m8> <v3a.moe> <v3b.moe> <v2.moe> "
                        "<corrupt.moe> [v3eight.moe]\n", argv[0]);
        return 2;
    }
    const char *model = argv[1];
    const char *res_a = argv[2];
    const char *str_a = argv[2];
    const char *res_b = argv[3];
    const char *str_b = argv[3];
    const char *v2 = argv[4];
    const char *corrupt = argv[5];
    const char *eight = (argc == 7) ? argv[6] : NULL;

    // The expert geometry comes from a staged copy; staging also validates the
    // fixture before any test runs.
    moe_stage_t st;
    int rc = moe_stage_file(res_a, &st);
    check(rc == MOE_OK, "stage the reference sidecar");
    if (rc != MOE_OK) {
        printf("moe_cache checks=%d fails=%d\n", checks, fails);
        return 1;
    }
    const int experts = st.experts;
    const int layers = st.layers;
    const uint32_t expert_bytes = st.expert_bytes;
    moe_stage_free(&st);

    int eight_experts = 0, eight_layers = 0;
    uint32_t eight_bytes = 0;
    if (eight) {
        moe_stage_t st8;
        int rc8 = moe_stage_file(eight, &st8);
        check(rc8 == MOE_OK, "stage the 8-expert sidecar");
        if (rc8 == MOE_OK) {
            eight_experts = st8.experts;
            eight_layers = st8.layers;
            eight_bytes = st8.expert_bytes;
            moe_stage_free(&st8);
        }
    }

    rt_core_t core;
    rt_core_init(&core);
    check(rt_core_load(&core, model) == RT_OK, "load synthetic model");
    if (fails == 0) {
        test_equality(&core, res_a, str_a, experts, layers, expert_bytes);
        test_learned(&core, res_a, str_a, expert_bytes);
        test_lru(&core, str_a, layers, expert_bytes);
        test_disabled(&core, str_a, layers);
        test_static(&core, str_a, layers, expert_bytes);
        test_reset(&core, str_a, layers, expert_bytes);
        test_rebind(&core, res_a, str_a, res_b, str_b, expert_bytes);
        test_errors(&core, str_a, corrupt, v2, expert_bytes);
        if (eight && eight_experts == 8) {
            test_equality(&core, eight, eight, eight_experts, eight_layers,
                          eight_bytes);
            test_eight(&core, eight, eight_experts, eight_layers, eight_bytes);
        }
    }
    rt_core_free(&core);

    printf("moe_cache checks=%d fails=%d\n", checks, fails);
    return fails ? 1 : 0;
}
