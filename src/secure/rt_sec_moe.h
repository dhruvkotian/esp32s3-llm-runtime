// SPDX-License-Identifier: GPL-3.0-only
// M3: selective authenticated execution of sparse MoE experts.
//
// The M2 streaming model runs the dense backbone from authenticated tiles. This
// module adds the FFN hook for a MOE1 sidecar that is carried inside the same
// package. It authenticates the expert directory from the signed manifest and
// the authenticated MOE1 header, routes with the signed router entry, and
// decrypts only the selected experts. Unselected experts are never read into
// plaintext during inference.
//
// The hook uses the existing llm_t.moe_ffn seam, so the core engine and its
// int8 kernels are unchanged. One expert runs at a time; the router-weighted
// outputs are accumulated in the same arithmetic the dense MoE path uses.
//
// The design and evidence are in docs/ENCRYPTED-MOE.md.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/llm.h"
#include "secure/rt_sec_model.h"
#include "secure/rt_sec_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RT_SEC_MOE_MAX_EXPERTS 8
#define RT_SEC_MOE_MAX_LAYERS 32

// Measured selectivity and exposure. Expert counters are isolated from the
// backbone counters in rt_sec_model_t.exposure, so a caller can report them
// separately.
typedef struct {
    uint32_t route_calls;          // layer calls that ran the secure hook
    uint32_t selected_experts;     // selected experts, summed over calls
    uint32_t unselected_experts;   // (experts - k), summed over calls
    uint32_t distinct_selected;    // unique expert ids selected at least once
    uint32_t distinct_unselected;  // experts - distinct_selected
    uint32_t route_count[RT_SEC_MOE_MAX_EXPERTS];
    uint64_t expert_ciphertext_bytes;   // ciphertext and tag bytes read
    uint64_t expert_decrypted_bytes;    // plaintext bytes produced, repeats
    uint64_t expert_distinct_bytes;     // unique expert plaintext ever exposed
    uint64_t expert_peak_bytes;         // largest simultaneous expert plaintext
    uint64_t expert_integrated_byte_us; // bytes times residency time
    uint64_t router_ciphertext_bytes;
    uint64_t router_decrypted_bytes;
    uint64_t inference_us;         // wall time inside the hook
    uint32_t tokens;               // forward passes noted by the caller
    int top_k;
    uint32_t layers;
    uint32_t experts;
} rt_sec_moe_stats_t;

typedef struct {
    rt_sec_model_t *model;
    bool installed;
    bool active;

    uint16_t dim, hidden, layers, experts;
    uint32_t layer_mask;
    uint16_t version;

    uint32_t router_entry;
    rt_sec_tile_reader_t router;
    bool router_open;

    uint32_t expert_entry[RT_SEC_MOE_MAX_EXPERTS][6];
    bool expert_present[RT_SEC_MOE_MAX_EXPERTS];
    rt_sec_qmat_source_t src[RT_SEC_MOE_MAX_EXPERTS][3];
    bool src_open[RT_SEC_MOE_MAX_EXPERTS][3];

    int top_k;
    int force;                 // -1 learned, 0..experts-1 pinned

    float *scratch;            // one expert output, dim floats
    size_t scratch_bytes;

    rt_sec_exposure_t expert_exposure;
    rt_sec_exposure_t router_exposure;

    bool seen_expert[RT_SEC_MOE_MAX_EXPERTS];
    uint32_t distinct_selected;
    uint32_t route_calls;
    uint32_t selected_experts;
    uint32_t unselected_experts;
    uint32_t route_count[RT_SEC_MOE_MAX_EXPERTS];
    uint64_t inference_us;
    uint32_t tokens;
} rt_sec_moe_t;

// Build the authenticated directory and install the FFN hook on `m`.
//
// Order: authenticate and decrypt the MOE1 header, validate the sidecar
// geometry against the model and the signed entries, open the router tile
// reader and one q8+scale source per expert region, then install the hook.
// Expert weights are not decrypted here. The caller must close the MoE context
// before rt_sec_model_close().
int rt_sec_moe_open(rt_sec_moe_t *mm, rt_sec_model_t *m);

// Ablation form. `bench` is RT_SEC_BENCH_* bits and is passed to the router
// and expert sources. The normal form above passes 0.
int rt_sec_moe_open_ex(rt_sec_moe_t *mm, rt_sec_model_t *m, uint32_t bench);

// Remove the hook, release every source and wipe the scratch buffer.
void rt_sec_moe_close(rt_sec_moe_t *mm);

// Snapshot the counters. Safe at any time between forward passes.
void rt_sec_moe_get_stats(const rt_sec_moe_t *mm, rt_sec_moe_stats_t *out);

// 1..experts. Returns RT_SEC_ERR_ARG outside that range.
int rt_sec_moe_set_top_k(rt_sec_moe_t *mm, int k);

// Pin one expert for every layer (deterministic tests), or -1 to use the
// router. Pinning forces top-1 with gate 1.
int rt_sec_moe_force_expert(rt_sec_moe_t *mm, int expert);

// Authenticate one expert's six entry roots and tile tags without decrypting.
// This is the selective-verification primitive. It reads ciphertext, releases
// no plaintext and leaves the exposure counters unchanged. It uses the model's
// verify buffer, so call it between forward passes, not from inside the hook.
int rt_sec_moe_verify_expert(rt_sec_moe_t *mm, uint32_t expert);

// Note one completed forward pass for the throughput report.
void rt_sec_moe_note_token(rt_sec_moe_t *mm);

#ifdef __cplusplus
}
#endif
