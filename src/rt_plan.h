// SPDX-License-Identifier: GPL-3.0-only
// Memory planner for v0.4.0 Stage 2.
//
// The planner answers one question before the runtime allocates anything: can
// this model, with this configuration, be loaded on this board? It does that
// by rebuilding the runtime's allocation list from the model geometry and
// comparing it with a measured snapshot of the heaps. It is pure computation:
// it never allocates, never touches the model file and never changes the live
// model.
//
// Three separate answers are produced:
//   1. what each phase needs, item by item;
//   2. whether the internal and PSRAM tiers can supply it, including the
//      largest contiguous block each tier would have to hand out;
//   3. whether a switch from the active model can hold both working sets and
//      the rollback blob.
//
// The item list is the audit trail. A plan that says "supported" can be read
// line by line and checked against docs/ALLOCATIONS.md.

#ifndef RT_PLAN_H
#define RT_PLAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "platform/rt_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RT_PLAN_SUPPORTED = 0,
    RT_PLAN_INSUFFICIENT_INTERNAL,
    RT_PLAN_INSUFFICIENT_PSRAM,
    RT_PLAN_FRAGMENTATION_RISK,
    RT_PLAN_INSUFFICIENT_SWITCH_MEMORY,
} rt_plan_status_t;

// Phase bits. A resident allocation is live in LOAD, STEADY, DECODE and
// SWITCH; a transient one only in its own phase. Index order is the bit
// position, so phase totals are arrays of five.
typedef enum {
    RT_PHASE_INSPECT = 1u << 0,
    RT_PHASE_LOAD    = 1u << 1,
    RT_PHASE_STEADY  = 1u << 2,
    RT_PHASE_DECODE  = 1u << 3,
    RT_PHASE_SWITCH  = 1u << 4,
} rt_plan_phase_t;

#define RT_PLAN_PHASES 5

// Array indices for the phase totals. The phase bits above are masks; these
// are the positions in phase_internal[] and phase_psram[].
enum {
    RT_PHASE_I_INSPECT = 0,
    RT_PHASE_I_LOAD,
    RT_PHASE_I_STEADY,
    RT_PHASE_I_DECODE,
    RT_PHASE_I_SWITCH,
};

typedef enum {
    RT_TIER_INTERNAL = 0,
    RT_TIER_PSRAM    = 1,
} rt_plan_tier_t;

typedef struct {
    const char    *name;
    uint32_t       phase_mask;
    rt_plan_tier_t tier;
    uint32_t       requested;   // bytes the code asks for
    uint32_t       actual;      // bytes after alignment and metadata
    uint16_t       align;       // alignment used for `actual`
    bool           transient;   // not resident in steady state
} rt_plan_item_t;

// What the live model currently holds, excluding its blob. The caller fills
// this from the runtime's own accounting, not from the planner.
typedef struct {
    bool     loaded;
    uint32_t working_internal;
    uint32_t working_psram;
    uint32_t blob_bytes;
} rt_plan_active_t;

typedef struct {
    int      ctx;             // 0: use the model ctx clamped to seq
    bool     kv_int8;         // KV_INT8 build flag
    bool     dual_core;       // DUAL_CORE build flag
    bool     dma_prefetch;    // DMA_PREFETCH build flag
    int      hot_pos;         // HOT_POS; 0 disables the hot window
    uint32_t worker_stack;    // attention worker task stack, 0 disables
    bool     full_hash;       // inspect with an explicit full-file hash
    uint32_t alloc_align;     // allocator granularity, 4 on the target
    uint32_t alloc_header;    // per-allocation metadata, 0 on the target
    rt_mem_snapshot_t  mem;   // measured heaps, before the load
    rt_plan_active_t   active;
    // The current switch path frees the old working set before committing the
    // candidate and keeps the old blob as the rollback source. Set this to
    // require a non-destructive switch instead: the old and candidate working
    // sets must then both fit in the tier at the same time.
    bool     require_both_resident;
    uint32_t stack_floor;     // measured minimum loop-task headroom
    // Optional headroom the caller wants left after the load. Zero by
    // default: the planner does not invent a percentage. A board profile can
    // set it from repeated stress runs.
    uint32_t reserve_internal;
    uint32_t reserve_psram;
    // MoE source and hot set, matching moe_config_t. Ignored unless the model
    // declares a sidecar. RESIDENT (0) plans the whole sidecar in PSRAM and no
    // hot set. STREAMED (1) plans the header and router mapping plus a bounded
    // hot set of whole expert blocks, using the same clamp as cache_alloc().
    int      moe_source;       // 0 resident, 1 streamed
    int      moe_policy;       // 0 disabled, 1 LRU, 2 order-aware, 3 static
    uint32_t moe_cache_bytes;  // streamed capacity, 0 = two blocks
} rt_plan_config_t;

typedef struct {
    int      dim;
    int      hidden;
    int      layers;
    int      heads;
    int      kv_heads;
    int      vocab;
    int      seq;
    int      ctx;
    uint32_t container_bytes;
    uint32_t tok_bytes;
    uint32_t weights_bytes;   // quantised bytes plus scales
    uint32_t norm_bytes;
    int      max_token_length;
    bool     moe;
    uint32_t moe_bytes;
    uint32_t moe_experts;
    int      moe_layers;      // 0: every layer
    // Sidecar geometry from the MOE1 header. Required to plan the streamed
    // mapping and hot set; zero falls back to a resident whole-file plan.
    uint32_t moe_header_bytes;
    uint32_t moe_router_bytes;
    uint32_t moe_expert_bytes;
} rt_plan_model_t;

typedef struct {
    rt_plan_status_t status;
    int              failed_item;    // index into items, -1 when supported
    const char      *failed_name;    // name of failed_item, NULL when supported

    // Resident totals per phase, in bytes. `phase_*[i]` corresponds to
    // phase bit i in rt_plan_phase_t.
    uint32_t phase_internal[RT_PLAN_PHASES];
    uint32_t phase_psram[RT_PLAN_PHASES];

    // Steady-state resident set, excluding the model blob.
    uint32_t working_internal;
    uint32_t working_psram;

    // Peak while switching: candidate plus the retained previous model.
    uint32_t switch_internal;
    uint32_t switch_psram;

    // Largest single allocation each tier has to place.
    uint32_t largest_internal;
    uint32_t largest_psram;

    // Stack accounting, kept separate from the heap.
    uint32_t stack_headroom;   // measured free stack in the calling task
    uint32_t stack_floor;      // required minimum
    bool     stack_ok;

    // Stage 4C breakdown, from the same items as the phase totals. The KV
    // figures cover the two fp32 caches, the int8 copies and their scales
    // (PSRAM), plus the dequant and scratch buffers (internal). The MoE figures
    // separate the sidecar mapping from the streamed hot set. In RESIDENT mode
    // `moe_sidecar_psram` is the whole file and `moe_cache_psram` is 0.
    uint32_t kv_internal;
    uint32_t kv_psram;
    uint32_t moe_sidecar_psram;
    uint32_t moe_cache_psram;      // streamed arena, includes the staging block
    uint32_t moe_staging_psram;    // subset of moe_cache_psram, DISABLED only
    uint32_t moe_cache_slots;      // whole blocks in the streamed arena

    // Number of items the plan produced. `truncated` counts items that did
    // not fit in the caller's array; totals still include them.
    uint32_t items;
    uint32_t truncated;
} rt_plan_t;

// Compute a plan. `items` may be NULL when `cap` is 0; the totals are still
// filled. Returns 0 on success, -1 on invalid arguments. The plan's `status`
// is the verdict; a non-zero return means the inputs themselves were bad.
int rt_plan_compute(const rt_plan_model_t *model, const rt_plan_config_t *cfg,
                    rt_plan_t *out, rt_plan_item_t *items, size_t cap);

const char *rt_plan_status_name(rt_plan_status_t status);
const char *rt_plan_phase_name(int phase_bit);

#ifdef __cplusplus
}
#endif

#endif
