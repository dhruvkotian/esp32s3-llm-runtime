// SPDX-License-Identifier: GPL-3.0-only
// Memory planner implementation. See rt_plan.h for the contract.
//
// Every size here is derived from the same expression the runtime uses. The
// comments name the source function so a change to an allocation is easy to
// find. Nothing in this file allocates, opens a file or touches a model.

#include "rt_plan.h"

#include <string.h>

#include "core/moe.h"

// Resident allocations are live from the moment the model is committed until
// it is dropped. Inspect and decode transients are separate.
#define RESIDENT \
    (RT_PHASE_LOAD | RT_PHASE_STEADY | RT_PHASE_DECODE | RT_PHASE_SWITCH)

// The manifest sidecar is capped at 8192 bytes by rt_manifest.c, and the read
// allocates one extra byte for the terminator.
#define PLAN_MANIFEST_MAX 8192u

static uint32_t sat32(uint64_t x)
{
    return x > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)x;
}

static uint64_t round_up(uint64_t x, uint32_t a)
{
    if (a <= 1) {
        return x;
    }
    return ((x + a - 1) / a) * a;
}

// 16-byte row stride, the S() in docs/ALLOCATIONS.md.
static uint64_t s16(uint64_t x)
{
    return (x + 15u) & ~(uint64_t)15u;
}

// Whole expert blocks the streamed hot set can hold. This mirrors
// cache_alloc() in src/core/moe.c: DISABLED always keeps one staging block, a
// zero capacity means two, and the result is clamped to the expert count and
// MOE_MAX_CACHE_SLOTS. Returns 0 when the geometry cannot describe a slot.
static uint32_t moe_stream_slots(const rt_plan_model_t *m,
                                 const rt_plan_config_t *c)
{
    uint32_t slot = m->moe_expert_bytes;
    if (slot == 0 || m->moe_experts == 0) {
        return 0;
    }
    uint64_t capacity = c->moe_cache_bytes;
    if (c->moe_policy == 0) {
        capacity = slot;
    } else if (capacity == 0) {
        capacity = (uint64_t)slot * 2u;
    }
    if (capacity < slot) {
        return 0;
    }
    uint64_t slots = capacity / slot;
    if (slots > MOE_MAX_CACHE_SLOTS) {
        slots = MOE_MAX_CACHE_SLOTS;
    }
    if (slots > m->moe_experts) {
        slots = m->moe_experts;
    }
    return (uint32_t)slots;
}

typedef struct {
    const rt_plan_model_t  *m;
    const rt_plan_config_t *c;
    rt_plan_t              *out;
    rt_plan_item_t         *items;
    size_t                  cap;
    int                     D, H, L, Nh, Nkv, V, C, hs, kv;
    uint32_t                largest_int;
    uint32_t                largest_ps;
    int                     largest_int_idx;
    int                     largest_ps_idx;
    const char             *largest_int_name;
    const char             *largest_ps_name;
    const rt_mem_snapshot_t *mem;
} pc_t;

static uint32_t add(pc_t *p, const char *name, uint32_t phases,
                   rt_plan_tier_t tier, uint64_t requested, uint32_t align,
                   bool transient, bool working)
{
    // Without PSRAM every external-tier item is planned in internal memory,
    // which is also where the allocator serves it (see caps_for_alloc in
    // rt_platform_espidf.c). The verdict then compares the whole set against
    // the internal heap instead of reporting a phantom PSRAM shortfall.
    if (tier == RT_TIER_PSRAM && p->mem && !p->mem->has_psram) {
        tier = RT_TIER_INTERNAL;
    }
    uint32_t a = align ? align : p->c->alloc_align;
    if (a == 0) {
        a = 1;
    }
    uint32_t actual = sat32(round_up(requested, a) + p->c->alloc_header);
    int idx = (int)p->out->items;

    if (p->items && (size_t)idx < p->cap) {
        rt_plan_item_t *it = &p->items[idx];
        it->name = name;
        it->phase_mask = phases;
        it->tier = tier;
        it->requested = sat32(requested);
        it->actual = actual;
        it->align = a > 0xFFFFu ? 0xFFFFu : (uint16_t)a;
        it->transient = transient;
    } else if (p->items) {
        p->out->truncated++;
    }
    p->out->items++;

    for (int i = 0; i < RT_PLAN_PHASES; i++) {
        if (!(phases & (1u << i))) {
            continue;
        }
        uint32_t *slot = (tier == RT_TIER_INTERNAL)
                             ? &p->out->phase_internal[i]
                             : &p->out->phase_psram[i];
        if (i == 0) {
            // Inspect transients are sequential: the header, the manifest and
            // the optional full-file hash are not live at the same time. The
            // phase cost is the largest of them, not their sum.
            if (actual > *slot) {
                *slot = actual;
            }
        } else {
            *slot = sat32((uint64_t)*slot + actual);
        }
    }

    if (working && !transient) {
        if (tier == RT_TIER_INTERNAL) {
            p->out->working_internal =
                sat32((uint64_t)p->out->working_internal + actual);
        } else {
            p->out->working_psram =
                sat32((uint64_t)p->out->working_psram + actual);
        }
    }

    if (actual > 0) {
        if (tier == RT_TIER_INTERNAL && actual > p->largest_int) {
            p->largest_int = actual;
            p->largest_int_idx = idx;
            p->largest_int_name = name;
        } else if (tier == RT_TIER_PSRAM && actual > p->largest_ps) {
            p->largest_ps = actual;
            p->largest_ps_idx = idx;
            p->largest_ps_name = name;
        }
    }
    return actual;
}

int rt_plan_compute(const rt_plan_model_t *model, const rt_plan_config_t *cfg,
                    rt_plan_t *out, rt_plan_item_t *items, size_t cap)
{
    if (!model || !cfg || !out) {
        return -1;
    }
    if (model->dim <= 0 || model->hidden <= 0 || model->layers <= 0 ||
        model->heads <= 0 || model->kv_heads <= 0 || model->seq <= 0) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    out->failed_item = -1;

    pc_t p;
    memset(&p, 0, sizeof(p));
    p.m = model;
    p.c = cfg;
    p.out = out;
    p.items = items;
    p.cap = cap;
    p.largest_int_idx = -1;
    p.largest_ps_idx = -1;

    const int D = model->dim;
    const int H = model->hidden;
    const int L = model->layers;
    const int Nh = model->heads;
    const int Nkv = model->kv_heads;
    const int V = model->vocab;
    const int hs = D / Nh;
    const int kv = D * Nkv / Nh;
    int C = model->ctx;
    if (cfg->ctx > 0) {
        C = cfg->ctx;
    }
    if (C <= 0 || C >= model->seq) {
        C = model->seq;
    }
    if (C <= 0 || hs <= 0 || kv <= 0) {
        return -1;
    }
    p.D = D;
    p.H = H;
    p.L = L;
    p.Nh = Nh;
    p.Nkv = Nkv;
    p.V = V;
    p.C = C;
    p.hs = hs;
    p.kv = kv;

    // On the destructive switch path the runtime frees the old working set
    // before it commits the candidate, so the candidate is placed in a heap
    // that has the old working set back. `mem` is the snapshot that placement
    // sees. For a first load and for a non-destructive switch it is the
    // caller's snapshot unchanged.
    rt_mem_snapshot_t post_drop;
    const rt_mem_snapshot_t *mem = &cfg->mem;
    if (cfg->active.loaded && !cfg->require_both_resident) {
        post_drop = cfg->mem;
        post_drop.internal.free += cfg->active.working_internal;
        post_drop.psram.free += cfg->active.working_psram;
        mem = &post_drop;
    }
    p.mem = mem;

    // Stack accounting is not heap accounting. `mem.stack_free` is the
    // calling task's remaining stack; the worker's 4 KiB is a heap allocation
    // counted below. They are reported separately and never added together.
    out->stack_headroom = cfg->mem.stack_free;
    out->stack_floor = cfg->stack_floor;
    out->stack_ok = cfg->mem.stack_free >= cfg->stack_floor;

    // ---- inspect -----------------------------------------------------------
    add(&p, "inspect: header", RT_PHASE_INSPECT, RT_TIER_PSRAM, 4096, 0, true,
        false);
    add(&p, "inspect: manifest text", RT_PHASE_INSPECT, RT_TIER_PSRAM,
        (uint64_t)PLAN_MANIFEST_MAX + 1, 0, true, false);
    if (cfg->full_hash) {
        add(&p, "inspect: full-file hash", RT_PHASE_INSPECT, RT_TIER_PSRAM,
            model->container_bytes, 0, true, false);
    }

    // ---- model state (llm_alloc_state) -------------------------------------
    add(&p, "state x", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 0, false,
        true);
    add(&p, "state xb", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 0, false,
        true);
    add(&p, "state xb2", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 0, false,
        true);
    add(&p, "state qbuf", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 0,
        false, true);
    add(&p, "state hb", RESIDENT, RT_TIER_INTERNAL, (uint64_t)H * 4, 0, false,
        true);
    add(&p, "state hb2", RESIDENT, RT_TIER_INTERNAL, (uint64_t)H * 4, 0, false,
        true);
    add(&p, "state att", RESIDENT, RT_TIER_INTERNAL, (uint64_t)C * 4, 0, false,
        true);
    add(&p, "state logits", RESIDENT, RT_TIER_INTERNAL, (uint64_t)V * 4, 0,
        false, true);

    out->kv_psram = sat32((uint64_t)out->kv_psram +
                          add(&p, "kv fp32 keys", RESIDENT, RT_TIER_PSRAM,
                              (uint64_t)L * C * kv * 4, 0, false, true));
    out->kv_psram = sat32((uint64_t)out->kv_psram +
                          add(&p, "kv fp32 values", RESIDENT, RT_TIER_PSRAM,
                              (uint64_t)L * C * kv * 4, 0, false, true));

    if (cfg->kv_int8) {
        out->kv_psram = sat32((uint64_t)out->kv_psram +
                              add(&p, "kv int8 keys", RESIDENT, RT_TIER_PSRAM,
                                  (uint64_t)L * C * kv, 16, false, true));
        out->kv_psram = sat32((uint64_t)out->kv_psram +
                              add(&p, "kv int8 values", RESIDENT, RT_TIER_PSRAM,
                                  (uint64_t)L * C * kv, 16, false, true));
        out->kv_psram = sat32((uint64_t)out->kv_psram +
                              add(&p, "kv key scales", RESIDENT, RT_TIER_PSRAM,
                                  (uint64_t)L * C * Nkv * 4, 0, false, true));
        out->kv_psram = sat32((uint64_t)out->kv_psram +
                              add(&p, "kv value scales", RESIDENT, RT_TIER_PSRAM,
                                  (uint64_t)L * C * Nkv * 4, 0, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv tmp k", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)kv * 4, 0, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv tmp v", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)kv * 4, 0, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv deq k", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)hs * 4, 0, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv deq v", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)hs * 4, 0, false, true));
        // A 32-wide head needs two 16-byte query vectors; 8- and 16-wide
        // heads need one. Unsupported head sizes still reserve one vector.
        int qstride = hs == 32 ? 32 : 16;
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv qpad", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)Nh * qstride, 16, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv qscale", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)Nh * 4, 0, false, true));
        out->kv_internal = sat32((uint64_t)out->kv_internal +
                                 add(&p, "kv a8", RESIDENT, RT_TIER_INTERNAL,
                                     (uint64_t)C, 16, false, true));
    }

    // The breakdown follows the tier that add() actually used. With no PSRAM
    // the resident KV bytes are internal, so they must not be reported twice
    // or counted against an absent heap.
    if (!mem->has_psram) {
        out->kv_internal = sat32((uint64_t)out->kv_internal + out->kv_psram);
        out->kv_psram = 0;
    }

    if (cfg->dual_core) {
        add(&p, "attn att2", RESIDENT, RT_TIER_INTERNAL, (uint64_t)C * 4, 0,
            false, true);
        add(&p, "attn a8_2", RESIDENT, RT_TIER_INTERNAL, (uint64_t)C, 16, false,
            true);
    }

    int hot = cfg->hot_pos;
    if (hot < 0) {
        hot = 0;
    }
    if (hot > C) {
        hot = C;
    }
    if (hot > 0) {
        add(&p, "hot k window", RESIDENT, RT_TIER_INTERNAL,
            (uint64_t)L * Nkv * hot * hs * 4, 0, false, true);
        add(&p, "hot v window", RESIDENT, RT_TIER_INTERNAL,
            (uint64_t)L * Nkv * hot * hs * 4, 0, false, true);
    }

    uint64_t stride_max = s16(H);
    if (stride_max < s16(D)) {
        stride_max = s16(D);
    }
    add(&p, "quant qx", RESIDENT, RT_TIER_INTERNAL, stride_max, 16, false,
        true);

    add(&p, "rope cos", RESIDENT, RT_TIER_PSRAM,
        (uint64_t)C * (D / 2) * 4, 0, false, true);
    add(&p, "rope sin", RESIDENT, RT_TIER_PSRAM,
        (uint64_t)C * (D / 2) * 4, 0, false, true);

    if (cfg->dma_prefetch) {
        add(&p, "dma vbuf0", RESIDENT, RT_TIER_INTERNAL,
            (uint64_t)hs * 64, 16, false, true);
        add(&p, "dma vbuf1", RESIDENT, RT_TIER_INTERNAL,
            (uint64_t)hs * 64, 16, false, true);
    }

    if (cfg->worker_stack > 0) {
        add(&p, "attn worker stack", RESIDENT, RT_TIER_INTERNAL,
            cfg->worker_stack, 0, false, true);
    }

    // State allocations come first, so the int8 slab is placed against what
    // is left. The heap may not carve them all out of the largest block, but
    // assuming it does is the conservative direction: it can only make the
    // planner more likely to choose the measured fallback split.
    uint64_t state_int = out->working_internal;
    uint64_t state_ps = out->working_psram;

    // ---- int8 weights (llm_int8_alloc) -------------------------------------
    uint64_t rows[8] = {(uint64_t)V, (uint64_t)L * D, (uint64_t)L * kv,
                        (uint64_t)L * kv, (uint64_t)L * D, (uint64_t)L * H,
                        (uint64_t)L * D, (uint64_t)L * H};
    uint64_t cols[8] = {(uint64_t)D, (uint64_t)D, (uint64_t)D, (uint64_t)D,
                        (uint64_t)D, (uint64_t)D, (uint64_t)H, (uint64_t)D};
    uint64_t qb[8], sb[8];
    uint64_t slab = 0;
    for (int i = 0; i < 8; i++) {
        qb[i] = rows[i] * s16(cols[i]);
        sb[i] = rows[i] * 4;
        slab += qb[i] + sb[i];
    }

    uint64_t free_i =
        mem->internal.free > state_int ? mem->internal.free - state_int : 0;
    uint64_t largest_i = mem->internal.largest > state_int
                             ? mem->internal.largest - state_int
                             : 0;
    bool slab_fits = slab <= free_i && slab <= largest_i;

    if (slab_fits) {
        add(&p, "int8 weights slab", RESIDENT, RT_TIER_INTERNAL, slab, 16,
            false, true);
    } else {
        // The measured fallback: tok_emb stays in PSRAM so the 4 KiB worker
        // stack can still be created; the other seven matrices go biggest
        // first, each internal when a block is available.
        add(&p, "int8 weights tok_emb", RESIDENT, RT_TIER_PSRAM,
            qb[0] + sb[0], 16, false, true);
        int order[7] = {1, 2, 3, 4, 5, 6, 7};
        for (int i = 0; i < 7; i++) {
            for (int j = i + 1; j < 7; j++) {
                if (qb[order[j]] > qb[order[i]]) {
                    int t = order[i];
                    order[i] = order[j];
                    order[j] = t;
                }
            }
        }
        static const char *fb_names[8] = {
            "int8 weights tok_emb", "int8 weights wq", "int8 weights wk",
            "int8 weights wv",      "int8 weights wo", "int8 weights w1",
            "int8 weights w2",      "int8 weights w3"};
        for (int k = 0; k < 7; k++) {
            int i = order[k];
            uint64_t need = qb[i] + sb[i];
            if (need <= free_i && need <= largest_i) {
                add(&p, fb_names[i], RESIDENT, RT_TIER_INTERNAL, need, 16,
                    false, true);
                free_i -= need;
                largest_i = largest_i > need ? largest_i - need : 0;
            } else {
                add(&p, fb_names[i], RESIDENT, RT_TIER_PSRAM, need, 16, false,
                    true);
            }
        }
    }

    // ---- norms, tokenizer, blob (model_commit) -----------------------------
    add(&p, "rms norms", RESIDENT, RT_TIER_PSRAM,
        ((uint64_t)2 * L * D + D) * 4, 0, false, true);
    // sizeof(char *) is 4 on the target. The planner plans for the board.
    add(&p, "tokenizer vocab", RESIDENT, RT_TIER_INTERNAL, (uint64_t)V * 4, 0,
        false, true);
    add(&p, "tokenizer scores", RESIDENT, RT_TIER_INTERNAL, (uint64_t)V * 4, 0,
        false, true);
    add(&p, "tokenizer pool", RESIDENT, RT_TIER_INTERNAL,
        (uint64_t)model->tok_bytes + V + 1, 0, false, true);
    // The sorted lookup index lives in PSRAM so a large vocabulary does not
    // take internal SRAM away from the weights and attention scratch.
    add(&p, "tokenizer sorted", RESIDENT, RT_TIER_PSRAM, (uint64_t)V * 4, 0,
        false, true);

    // The blob is retained as the rollback source, but it is not part of the
    // working set: a switch keeps the old blob and stages a second one.
    add(&p, "model blob", RESIDENT, RT_TIER_PSRAM, model->container_bytes, 0,
        false, false);

    // ---- MoE sidecar (moe_bind) -------------------------------------------
    if (model->moe) {
        uint32_t slots = 0;
        bool streamed = cfg->moe_source == 1;
        if (streamed) {
            slots = moe_stream_slots(model, cfg);
        }
        if (streamed && slots > 0) {
            // The streamed stage owns the header and the router table, not the
            // whole sidecar. Expert blocks are fetched into the hot set below.
            out->moe_sidecar_psram =
                add(&p, "moe sidecar map", RESIDENT, RT_TIER_PSRAM,
                    (uint64_t)model->moe_header_bytes + model->moe_router_bytes,
                    16, false, true);
            out->moe_cache_psram =
                add(&p, "moe hot set", RESIDENT, RT_TIER_PSRAM,
                    (uint64_t)slots * model->moe_expert_bytes, 16, false, true);
            out->moe_cache_slots = slots;
            // DISABLED keeps one whole block as the verified staging buffer.
            // It is part of the arena, not an extra allocation.
            if (cfg->moe_policy == 0) {
                out->moe_staging_psram = model->moe_expert_bytes;
            }
        } else {
            // RESIDENT, or a streamed request whose header geometry is not
            // known. Plan the whole file: that is the conservative choice and
            // the only form the planner can size without the header.
            out->moe_sidecar_psram =
                add(&p, "moe sidecar blob", RESIDENT, RT_TIER_PSRAM,
                    model->moe_bytes, 16, false, true);
        }
        add(&p, "moe context", RESIDENT, RT_TIER_INTERNAL, moe_ctx_size(), 0,
            false, true);
        add(&p, "moe buf0", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 16,
            false, true);
        add(&p, "moe buf1", RESIDENT, RT_TIER_INTERNAL, (uint64_t)D * 4, 16,
            false, true);
        add(&p, "moe trace", RESIDENT, RT_TIER_PSRAM,
            (uint64_t)MOE_TRACE_MAX * sizeof(moe_trace_rec_t), 0, false, true);
        uint64_t sD = s16(D);
        uint64_t sH = s16(H);
        uint64_t dense = 2 * ((uint64_t)L * H * sD) +
                         (uint64_t)L * D * sH + 2 * ((uint64_t)L * H * 4) +
                         (uint64_t)L * D * 4;
        add(&p, "moe dense backup", RESIDENT, RT_TIER_PSRAM, dense, 16, false,
            true);
    }

    // ---- decode transients (tok_encode and LlmRuntime::generate) -----------
    if (model->max_token_length > 0) {
        uint64_t scratch = (uint64_t)model->max_token_length * 2 + 4;
        add(&p, "decode tokenizer buf", RT_PHASE_DECODE, RT_TIER_INTERNAL,
            scratch, 0, true, false);
        add(&p, "decode tokenizer cand", RT_PHASE_DECODE, RT_TIER_INTERNAL,
            scratch, 0, true, false);
    }
    add(&p, "decode prompt ids", RT_PHASE_DECODE, RT_TIER_INTERNAL,
        (uint64_t)C * 4, 0, true, false);

    // ---- switch: the previous model stays resident -------------------------
    // The previous working set is a total, not one allocation, so it must not
    // become the tier's "largest single request". Those blocks already exist;
    // the switch does not ask the allocator for them again. Save the largest
    // values around these items so the fragmentation check keeps looking at
    // the candidate's own allocations.
    if (cfg->active.loaded) {
        uint32_t saved_int = p.largest_int;
        int saved_int_idx = p.largest_int_idx;
        const char *saved_int_name = p.largest_int_name;
        uint32_t saved_ps = p.largest_ps;
        int saved_ps_idx = p.largest_ps_idx;
        const char *saved_ps_name = p.largest_ps_name;
        add(&p, "switch previous internal", RT_PHASE_SWITCH, RT_TIER_INTERNAL,
            cfg->active.working_internal, 0, true, false);
        add(&p, "switch previous psram", RT_PHASE_SWITCH, RT_TIER_PSRAM,
            cfg->active.working_psram, 0, true, false);
        add(&p, "switch previous blob", RT_PHASE_SWITCH, RT_TIER_PSRAM,
            cfg->active.blob_bytes, 0, true, false);
        p.largest_int = saved_int;
        p.largest_int_idx = saved_int_idx;
        p.largest_int_name = saved_int_name;
        p.largest_ps = saved_ps;
        p.largest_ps_idx = saved_ps_idx;
        p.largest_ps_name = saved_ps_name;
    }

    // ---- optional caller reserve ------------------------------------------
    if (cfg->reserve_internal > 0) {
        add(&p, "reserve internal", RESIDENT, RT_TIER_INTERNAL,
            cfg->reserve_internal, 0, false, true);
    }
    if (cfg->reserve_psram > 0) {
        add(&p, "reserve psram", RESIDENT, RT_TIER_PSRAM, cfg->reserve_psram,
            0, false, true);
    }

    out->largest_internal = p.largest_int;
    out->largest_psram = p.largest_ps;

    uint32_t need_i = out->phase_internal[RT_PHASE_I_DECODE];
    uint32_t need_p = out->phase_psram[RT_PHASE_I_DECODE];

    out->switch_internal = 0;
    out->switch_psram = 0;
    if (cfg->active.loaded) {
        out->switch_internal = out->phase_internal[RT_PHASE_I_SWITCH];
        out->switch_psram = out->phase_psram[RT_PHASE_I_SWITCH];
    }

    // ---- verdict -----------------------------------------------------------
    if (need_p > 0 && !mem->has_psram) {
        out->status = RT_PLAN_INSUFFICIENT_PSRAM;
        out->failed_item = p.largest_ps_idx;
    } else if (need_i > mem->internal.free) {
        out->status = RT_PLAN_INSUFFICIENT_INTERNAL;
        out->failed_item = p.largest_int_idx;
    } else if (need_p > mem->psram.free) {
        out->status = RT_PLAN_INSUFFICIENT_PSRAM;
        out->failed_item = p.largest_ps_idx;
    } else if (p.largest_int > mem->internal.largest) {
        out->status = RT_PLAN_FRAGMENTATION_RISK;
        out->failed_item = p.largest_int_idx;
    } else if (p.largest_ps > mem->psram.largest) {
        out->status = RT_PLAN_FRAGMENTATION_RISK;
        out->failed_item = p.largest_ps_idx;
    } else if (cfg->active.loaded) {
        // The switch peak is reported conservatively as both working sets and
        // both blobs, so the caller can see the worst case. The verdict
        // depends on the switch the caller asked for:
        //   - default: the runtime frees the old working set before it
        //     commits the candidate, so the internal peak is the larger of
        //     the two working sets; the old blob and the staged candidate
        //     blob stay live throughout.
        //   - require_both_resident: a non-destructive switch, where the old
        //     working set must remain usable while the candidate is committed.
        uint64_t cap_i = cfg->mem.internal.total
                             ? cfg->mem.internal.total
                             : (uint64_t)cfg->mem.internal.free +
                                   cfg->active.working_internal;
        uint64_t cap_p = cfg->mem.psram.total
                             ? cfg->mem.psram.total
                             : (uint64_t)cfg->mem.psram.free +
                                   cfg->active.working_psram +
                                   cfg->active.blob_bytes;
        bool over;
        if (cfg->require_both_resident) {
            over = out->switch_internal > cap_i ||
                   out->switch_psram > cap_p;
        } else {
            uint64_t peak_i = cfg->active.working_internal >
                                      out->working_internal
                                  ? cfg->active.working_internal
                                  : out->working_internal;
            // Without PSRAM the old and the staged blob are internal too.
            if (!mem->has_psram) {
                peak_i += cfg->active.blob_bytes + model->container_bytes;
            }
            uint64_t peak_p = (cfg->active.working_psram >
                                       out->working_psram
                                   ? cfg->active.working_psram
                                   : out->working_psram) +
                              (mem->has_psram
                                   ? cfg->active.blob_bytes +
                                         model->container_bytes
                                   : 0);
            over = peak_i > cap_i || peak_p > cap_p;
        }
        if (over) {
            out->status = RT_PLAN_INSUFFICIENT_SWITCH_MEMORY;
            out->failed_item = out->switch_internal > cap_i
                                   ? p.largest_int_idx
                                   : p.largest_ps_idx;
        } else {
            out->status = RT_PLAN_SUPPORTED;
        }
    } else {
        out->status = RT_PLAN_SUPPORTED;
    }

    if (out->failed_item >= 0) {
        out->failed_name = out->failed_item == p.largest_int_idx
                               ? p.largest_int_name
                               : p.largest_ps_name;
    }

    // `state_ps` is captured so the model stays symmetric if a later phase
    // needs the PSRAM state total; it is not part of the verdict today.
    (void)state_ps;

    return 0;
}

const char *rt_plan_status_name(rt_plan_status_t status)
{
    switch (status) {
    case RT_PLAN_SUPPORTED:
        return "SUPPORTED";
    case RT_PLAN_INSUFFICIENT_INTERNAL:
        return "INSUFFICIENT_INTERNAL";
    case RT_PLAN_INSUFFICIENT_PSRAM:
        return "INSUFFICIENT_PSRAM";
    case RT_PLAN_FRAGMENTATION_RISK:
        return "FRAGMENTATION_RISK";
    case RT_PLAN_INSUFFICIENT_SWITCH_MEMORY:
        return "INSUFFICIENT_SWITCH_MEMORY";
    }
    return "UNKNOWN";
}

const char *rt_plan_phase_name(int phase_bit)
{
    switch (phase_bit) {
    case RT_PHASE_INSPECT:
        return "inspect";
    case RT_PHASE_LOAD:
        return "load";
    case RT_PHASE_STEADY:
        return "steady";
    case RT_PHASE_DECODE:
        return "decode";
    case RT_PHASE_SWITCH:
        return "switch";
    }
    return "?";
}
