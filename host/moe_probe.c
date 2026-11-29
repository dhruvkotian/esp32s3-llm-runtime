// SPDX-License-Identifier: GPL-3.0-only
// Host regression for the v0.3.0 MoE generalisation and the v0.4.0 expert cap.
//
// Covers the deterministic top-k selection directly (moe_test_select, compiled
// only under RT_TEST_FAULTS), then the runtime integration: per-layer masks,
// top-k 1..experts, cache counters, both access modes and refusal of an
// out-of-range k. The model and sidecar are synthetic and all-zero, so the
// router is a pure tie: every expert scores 0 and the expected order is the
// expert id ascending.
//
// Usage: moe_probe <model.m8> <moe.bin> <experts> <layers> [mask_hex]
//   <moe.bin> is a version 2 sidecar; its layer mask is read from the file and
//   compared with mask_hex (default: every layer).

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"

extern void moe_test_select(const float *logits, int experts, int k, int *sel,
                            float *gate);
extern float llm_test_silu(float x);
extern float llm_test_exp(float x);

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

static int closef(float a, float b, float eps)
{
    return fabsf(a - b) <= eps;
}

static void test_select(void)
{
    int sel[MOE_MAX_EXPERTS];
    float gate[MOE_MAX_EXPERTS];

    // k=1 keeps the maximum, first maximum on ties.
    float a[4] = { 0.5f, 1.5f, -1.0f, 0.2f };
    moe_test_select(a, 4, 1, sel, gate);
    check(sel[0] == 1, "select k1 max");
    check(closef(gate[0], 1.0f, 1e-7f), "select k1 gate is 1");

    // k=2: descending score, then the next best.
    moe_test_select(a, 4, 2, sel, gate);
    check(sel[0] == 1 && sel[1] == 0, "select k2 order");
    check(closef(gate[0] + gate[1], 1.0f, 1e-6f), "select k2 gates sum 1");
    check(gate[0] > gate[1], "select k2 gate order");

    // k=experts: full ranking.
    moe_test_select(a, 4, 4, sel, gate);
    check(sel[0] == 1 && sel[1] == 0 && sel[2] == 3 && sel[3] == 2,
          "select k4 order");
    float sum = 0.0f;
    for (int i = 0; i < 4; i++) {
        sum += gate[i];
    }
    check(closef(sum, 1.0f, 1e-6f), "select k4 gates sum 1");

    // Equal scores: ascending expert id, regardless of scan order.
    float tie[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    moe_test_select(tie, 4, 4, sel, gate);
    check(sel[0] == 0 && sel[1] == 1 && sel[2] == 2 && sel[3] == 3,
          "select tie ascending ids");
    for (int i = 0; i < 4; i++) {
        check(closef(gate[i], 0.25f, 1e-6f), "select tie uniform gate");
    }

    // A partial tie: the lower id wins the tie for first place.
    float part[4] = { 1.0f, 1.0f, 0.5f, -1.0f };
    moe_test_select(part, 4, 2, sel, gate);
    check(sel[0] == 0 && sel[1] == 1, "select partial tie lower id first");

    // Different expert counts.
    float one[1] = { -3.0f };
    moe_test_select(one, 1, 1, sel, gate);
    check(sel[0] == 0 && closef(gate[0], 1.0f, 1e-7f), "select one expert");

    float three[3] = { 2.0f, -1.0f, 0.5f };
    moe_test_select(three, 3, 3, sel, gate);
    check(sel[0] == 0 && sel[1] == 2 && sel[2] == 1, "select three experts");

    // The 8-expert cap: a full ranking, then a uniform tie.
    float eight[8] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f };
    moe_test_select(eight, 8, 8, sel, gate);
    int rank8 = 1;
    for (int i = 0; i < 8; i++) {
        if (sel[i] != 7 - i) {
            rank8 = 0;
        }
    }
    check(rank8, "select k8 descending order");

    float tie8[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    moe_test_select(tie8, 8, 8, sel, gate);
    int tie8_ok = 1;
    for (int i = 0; i < 8; i++) {
        if (sel[i] != i || !closef(gate[i], 0.125f, 1e-6f)) {
            tie8_ok = 0;
        }
    }
    check(tie8_ok, "select 8-way tie ascending ids with uniform gates");
}

static void test_activation(void)
{
    // The interpolation clamps t to LUT_N and reads i + 1. These calls sit on
    // both clamps, so an undersized table is a global-buffer-overflow under
    // ASan rather than a silent read.
    check(llm_test_silu(16.0f) == 16.0f, "silu at the upper clamp");
    check(llm_test_silu(1e30f) == 1e30f, "silu far above the table");
    check(llm_test_silu(-1e30f) > -1e-3f && llm_test_silu(-1e30f) <= 0.0f,
          "silu far below the table is finite and near zero");
    check(llm_test_silu(15.999f) > 15.0f, "silu just below the clamp");
    check(closef(llm_test_exp(0.0f), 1.0f, 1e-6f), "exp at zero");
    check(llm_test_exp(-16.0f) > 0.0f, "exp at the table end");
    check(llm_test_exp(-1e30f) >= 0.0f && llm_test_exp(-1e30f) < 1e-6f,
          "exp far below the table is finite and near zero");
}

static void reset_arm(rt_core_t *c, int k)
{
    rt_core_reset_cache(c);
    check(rt_core_set_top_k(c, k) == RT_OK, "set_top_k accepted");
    moe_reset_stats(&c->llm);
    moe_trace_reset(&c->llm);
}

static int run_forward(rt_core_t *c)
{
    return rt_core_forward(c, 0, 0, c->llm.logits);
}

static void test_runtime(const char *model, const char *moe, int experts,
                         int layers, uint32_t mask)
{
    rt_core_t core;
    rt_core_init(&core);
    check(rt_core_load(&core, model) == RT_OK, "load synthetic model");

    // The dense path is the reference for a mask of 0: with every layer
    // disabled the sidecar must not change a single logit.
    const int vocab = core.llm.vocab_size;
    float *dense = malloc((size_t)vocab * sizeof(float));
    check(dense != NULL, "dense logits buffer");
    if (dense) {
        check(run_forward(&core) == 0, "dense forward");
        memcpy(dense, core.llm.logits, (size_t)vocab * sizeof(float));
    }

    check(rt_core_bind_moe(&core, moe) == RT_OK, "bind sidecar");
    check(rt_core_expert_count(&core) == experts, "expert count");
    check(rt_core_top_k(&core) == 1, "default top_k is 1");

    // Out-of-range k is refused without changing the current k.
    check(rt_core_set_top_k(&core, 0) == RT_ERR_ARG, "top_k 0 refused");
    check(rt_core_set_top_k(&core, experts + 1) == RT_ERR_ARG,
          "top_k above experts refused");
    check(rt_core_top_k(&core) == 1, "refused top_k leaves k unchanged");

    // The sidecar's mask is the initial mask.
    int enabled = 0;
    for (int l = 0; l < layers; l++) {
        bool want = ((mask >> l) & 1u) != 0;
        check(rt_core_layer_enabled(&core, l) == (want ? 1 : 0),
              "sidecar mask is the initial mask");
        if (want) {
            enabled++;
        }
    }

    if (mask == 0) {
        check(run_forward(&core) == 0, "mask 0 forward");
        check(dense && memcmp(dense, core.llm.logits,
                              (size_t)vocab * sizeof(float)) == 0,
              "mask 0 is dense-equivalent");
        moe_stats_t z;
        moe_get_stats(&core.llm, &z);
        check(z.route_calls == 0 && z.expert_requests == 0,
              "mask 0 routes nothing");
        free(dense);
        rt_core_free(&core);
        return;
    }


    // k=1: one request per enabled layer, pure tie selects expert 0.
    reset_arm(&core, 1);
    check(run_forward(&core) == 0, "forward k1");
    moe_stats_t s;
    moe_get_stats(&core.llm, &s);
    check((int)s.route_calls == enabled, "k1 route_calls");
    check((int)s.expert_requests == enabled, "k1 expert_requests");
    check(s.k_hist[1] == (uint32_t)enabled, "k1 k_hist");
    check(s.hits == 0 && s.misses == (uint32_t)enabled, "k1 cold misses");
    check(s.evictions == 0, "k1 cold has no eviction");
    check(s.peak_occupancy == (uint32_t)enabled, "k1 peak occupancy");
    check(s.last_pair[0][0] == 0 && s.last_pair[0][1] == -1,
          "k1 tie selects expert 0");
    check(closef(s.last_gates[0][0], 1.0f, 1e-7f), "k1 gate is 1");

    // A second pass without a cache reset hits the resident expert.
    check(run_forward(&core) == 0, "forward k1 warm");
    moe_get_stats(&core.llm, &s);
    check(s.hits == (uint32_t)enabled, "k1 warm hits");

    // k=2..experts: k requests per enabled layer, ascending ids on a tie.
    for (int k = 2; k <= experts; k++) {
        reset_arm(&core, k);
        check(run_forward(&core) == 0, "forward top-k");
        moe_get_stats(&core.llm, &s);
        char what[96];
        snprintf(what, sizeof(what), "k%d route_calls", k);
        check((int)s.route_calls == enabled, what);
        snprintf(what, sizeof(what), "k%d expert_requests", k);
        check((int)s.expert_requests == k * enabled, what);
        snprintf(what, sizeof(what), "k%d k_hist", k);
        check(s.k_hist[k] == (uint32_t)enabled, what);
        snprintf(what, sizeof(what), "k%d pairs", k);
        check((int)s.pairs == enabled, what);
        snprintf(what, sizeof(what), "k%d cold misses", k);
        check(s.hits == 0 && s.misses == (uint32_t)(k * enabled), what);
        snprintf(what, sizeof(what), "k%d evictions", k);
        check((int)s.evictions == enabled * (k - 1), what);
        snprintf(what, sizeof(what), "k%d tie order", k);
        moe_trace_rec_t rec;
        int trace_ok = moe_trace_count(&core.llm) >= 1 &&
                       moe_trace_get(&core.llm, 0, &rec) == 0;
        check(trace_ok, what);
        if (trace_ok) {
            int order_ok = (rec.k == k);
            for (int j = 0; j < k; j++) {
                if (rec.ek[j] != j) {
                    order_ok = 0;
                }
            }
            check(order_ok, what);
            snprintf(what, sizeof(what), "k%d uniform gates", k);
            int gate_ok = 1;
            for (int j = 0; j < k; j++) {
                float want = 1.0f / (float)k;
                if (!closef(rec.gk[j], want, 1e-6f)) {
                    gate_ok = 0;
                }
            }
            check(gate_ok, what);
        }
        snprintf(what, sizeof(what), "k%d hit_rate", k);
        check(closef(s.hit_rate, 0.0f, 1e-7f), what);
        snprintf(what, sizeof(what), "k%d fetches", k);
        check(s.expert_fetches == s.misses, what);
        snprintf(what, sizeof(what), "k%d fetch bytes", k);
        check(s.expert_fetch_bytes > 0, what);
    }

    // The backbone weights must survive expert staging. Disable every layer
    // after the k arms and compare with the reference captured before bind.
    // This is the case the device found: mode A used to copy experts over the
    // backbone arena, so a later dense layer read expert weights.
    for (int l = 0; l < layers; l++) {
        rt_core_set_layer_enabled(&core, l, false);
    }
    rt_core_reset_cache(&core);
    check(run_forward(&core) == 0, "dense after experts forward");
    check(dense && memcmp(dense, core.llm.logits,
                          (size_t)vocab * sizeof(float)) == 0,
          "dense after experts matches the backbone");
    moe_get_stats(&core.llm, &s);
    check(s.enabled_layers == 0, "all layers report dense");
    for (int l = 0; l < layers; l++) {
        if ((mask >> l) & 1u) {
            rt_core_set_layer_enabled(&core, l, true);
        }
    }

    // Per-layer disable: one fewer route call, and the disabled layer keeps
    // its dense path. Pick an enabled layer so this works for a partial mask.
    int probe_layer = -1;
    for (int l = 0; l < layers; l++) {
        if (rt_core_layer_enabled(&core, l)) {
            probe_layer = l;
            break;
        }
    }
    if (probe_layer >= 0) {
        reset_arm(&core, 1);
        check(rt_core_set_layer_enabled(&core, probe_layer, false) == RT_OK,
              "disable an enabled layer");
        check(!rt_core_layer_enabled(&core, probe_layer),
              "layer reports disabled");
        check(run_forward(&core) == 0, "forward with a dense layer");
        moe_get_stats(&core.llm, &s);
        check((int)s.route_calls == enabled - 1, "dense layer is not routed");
        check((int)s.enabled_layers == enabled - 1,
              "enabled_layers follows mask");
        check(rt_core_set_layer_enabled(&core, probe_layer, true) == RT_OK,
              "re-enable the layer");
        check(rt_core_layer_enabled(&core, probe_layer),
              "layer reports enabled");
    }

    // Access mode B: pointer retargets instead of copies.
    check(rt_core_set_access(&core, 2) == RT_OK, "set access mode B");
    reset_arm(&core, 2);
    check(run_forward(&core) == 0, "forward mode B");
    moe_get_stats(&core.llm, &s);
    check((int)s.route_calls == enabled, "mode B route_calls");
    check(s.direct_calls > 0, "mode B retargets");
    check(s.copies == 0, "mode B does not copy");
    check(s.expert_fetches == s.direct_calls, "mode B fetch counter");
    check(s.peak_occupancy == 1, "mode B single resident slot");
    for (int l = 0; l < layers; l++) {
        rt_core_set_layer_enabled(&core, l, false);
    }
    rt_core_reset_cache(&core);
    check(run_forward(&core) == 0, "dense after mode B forward");
    check(dense && memcmp(dense, core.llm.logits,
                          (size_t)vocab * sizeof(float)) == 0,
          "dense after mode B matches the backbone");
    for (int l = 0; l < layers; l++) {
        if ((mask >> l) & 1u) {
            rt_core_set_layer_enabled(&core, l, true);
        }
    }
    check(rt_core_set_access(&core, 1) == RT_OK, "restore access mode A");

    free(dense);
    rt_core_free(&core);
}

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6) {
        fprintf(stderr, "usage: %s <model.m8> <moe.bin> <experts> <layers> "
                        "[layer_mask_hex]\n", argv[0]);
        return 2;
    }
    const int experts = atoi(argv[3]);
    const int layers = atoi(argv[4]);
    uint32_t mask = (layers >= 32) ? 0xFFFFFFFFu : ((1u << layers) - 1u);
    if (argc == 6) {
        mask = (uint32_t)strtoul(argv[5], NULL, 0);
    }

    test_select();
    test_activation();
    test_runtime(argv[1], argv[2], experts, layers, mask);

    printf("moe checks=%d fails=%d\n", checks, fails);
    return fails ? 1 : 0;
}
