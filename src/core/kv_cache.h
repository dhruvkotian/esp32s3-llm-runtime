// SPDX-License-Identifier: GPL-3.0-only
// The context-sized half of the run state: KV caches, their int8 copies and
// scales, the hot window, the rotary table and the attention scratch.
//
// This module owns allocation and lifecycle. The transformer still reads and
// writes the buffers directly through llm_t.kv; the arithmetic is unchanged.
// Keeping ownership here means there is one place that knows how many bytes a
// context costs, when a sequence starts and ends, and which buffers must not
// outlive a model switch.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    // Geometry. `capacity` is the number of positions the caches can hold;
    // `length` is how many of them are valid for the current sequence.
    int capacity;
    int length;
    int layers;
    int kv_dim;
    int heads;
    int kv_heads;
    int head_size;
    int hot;          // fp32 hot-window positions, 0 when disabled
    int rope_stride;  // dim / 2, 0 when the table could not be allocated
    int q_stride;     // bytes per packed int8 query head, 0 when unused
    bool int8_cache;  // this geometry uses the int8 K/V path

    // fp32 K/V. Always allocated, even when the int8 path is active: the
    // short-context and wide-head paths read them, and the planner counts
    // them until a separate optimisation removes the allocation.
    float *k, *v;
    // int8 copies and per-head per-position scales.
    int8_t *kq, *vq;
    float *ks, *vs;
    // Most recent `hot` positions, fp32, in internal SRAM.
    float *khot, *vhot;
    // Rotary table, [position][dim/2].
    float *rope_cos, *rope_sin;
    // Attention scores, one per position; the worker core uses att2.
    float *att, *att2;
    // Folded softmax weights for the int8 V dot; the worker uses a8_2.
    int8_t *a8, *a8_2;
    // Per-position staging: K/V before they are written to a cache, the
    // dequantised head, and the packed int8 query.
    float *ktmp, *vtmp;
    float *kdeq, *vdeq;
    int8_t *qpad;
    float *qscale;
} kv_cache_t;

// Allocate every context-sized buffer for `capacity` positions. `hot` is
// clamped to the capacity. On failure every partial allocation is freed and
// the struct is zeroed. Returns 0 on success, -1 on allocation failure.
int kv_cache_alloc(kv_cache_t *kv, int dim, int layers, int kv_dim, int heads,
                   int kv_heads, int head_size, int capacity, int hot);

// Free every buffer and zero the struct. Safe on a zeroed struct.
void kv_cache_free(kv_cache_t *kv);

// Start a new sequence. The buffers are not zeroed: every read is bounded by
// `length`, and the first write to a position overwrites both the fp32 and the
// int8 copy. This is the cheap reset the generation path uses.
void kv_cache_reset(kv_cache_t *kv);

// Make `len` positions valid. `len` is clamped to 0..capacity. Used by prefix
// reuse to keep a verified prefix and discard the rest.
void kv_cache_truncate(kv_cache_t *kv, int len);

// Publish one position after it has been written. `pos` must equal `length`;
// a caller that rewinds must call kv_cache_truncate() first. Returns 0, or -1
// when `pos` is out of order.
int kv_cache_commit(kv_cache_t *kv, int pos);

// True when this model uses the int8 K/V cache with 8-wide heads, the packed
// path that shares one 16-byte record between two KV heads.
bool kv_cache_fast8(const kv_cache_t *kv);

// Bytes held by each group, for the planner and the benchmark. `int8_bytes`
// counts kq+vq+ks+vs; `fp32_bytes` counts k+v; `hot_bytes` counts khot+vhot;
// `rope_bytes` counts the table; `scratch_bytes` counts att/att2/a8/a8_2 and
// the per-position staging.
size_t kv_cache_fp32_bytes(const kv_cache_t *kv);
size_t kv_cache_int8_bytes(const kv_cache_t *kv);
size_t kv_cache_hot_bytes(const kv_cache_t *kv);
size_t kv_cache_rope_bytes(const kv_cache_t *kv);
size_t kv_cache_scratch_bytes(const kv_cache_t *kv);

// Free the fp32 K/V caches and mark them absent. Only safe when no further
// fp32 forward will run; the int8 path never reads them. Used by the research
// harness, not by the runtime.
void kv_cache_drop_fp32(kv_cache_t *kv);
