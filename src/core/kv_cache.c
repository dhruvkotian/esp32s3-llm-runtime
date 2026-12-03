// SPDX-License-Identifier: GPL-3.0-only
#include "kv_cache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bench_cfg.h"
#include "platform/rt_platform.h"

#define TAG "kv"

// Same placement rule as llm.c's al(): internal memory falls back to PSRAM,
// external memory does not fall back to internal. Keeping the rule here means
// the KV manager and the planner describe the same allocations.
static void *kva(size_t n, bool internal, bool align16)
{
    uint32_t caps = (internal ? RT_MEM_INTERNAL : RT_MEM_SPIRAM) | RT_MEM_8BIT;
    void *p = align16 ? rt_alloc_aligned(16, n, caps) : rt_alloc(n, caps);
    if (!p && internal) {
        uint32_t alt = RT_MEM_SPIRAM | RT_MEM_8BIT;
        p = align16 ? rt_alloc_aligned(16, n, alt) : rt_alloc(n, alt);
    }
    return p;
}

void kv_cache_free(kv_cache_t *kv)
{
    if (!kv) {
        return;
    }
    free(kv->k);
    free(kv->v);
    free(kv->kq);
    free(kv->vq);
    free(kv->ks);
    free(kv->vs);
    free(kv->khot);
    free(kv->vhot);
    free(kv->rope_cos);
    free(kv->rope_sin);
    free(kv->att);
    free(kv->att2);
    free(kv->a8);
    free(kv->a8_2);
    free(kv->ktmp);
    free(kv->vtmp);
    free(kv->kdeq);
    free(kv->vdeq);
    free(kv->qpad);
    free(kv->qscale);
    memset(kv, 0, sizeof(*kv));
}

// Build the rotary table. positions past capacity are never used because
// generation stops there. Deliberately in PSRAM: internal SRAM is needed for
// the int8 weights, and a large table here was enough to push the matrices
// into PSRAM and lose throughput.
static void build_rope(kv_cache_t *kv, int dim)
{
    kv->rope_stride = dim / 2;
    size_t n = (size_t)kv->capacity * kv->rope_stride;
    kv->rope_cos = kva(n * sizeof(float), false, false);
    kv->rope_sin = kva(n * sizeof(float), false, false);
    if (!kv->rope_cos || !kv->rope_sin) {
        RT_LOGW(TAG, "no room for the rotary table, will compute it inline");
        free(kv->rope_cos);
        free(kv->rope_sin);
        kv->rope_cos = kv->rope_sin = NULL;
        kv->rope_stride = 0;
        return;
    }
    int64_t t0 = rt_now_us();
    for (int pos = 0; pos < kv->capacity; pos++) {
        for (int j = 0; j < kv->rope_stride; j++) {
            int i = j * 2;
            int head_dim = i % kv->head_size;
            float freq =
                1.0f / powf(10000.0f, (float)head_dim / (float)kv->head_size);
            float val = (float)pos * freq;
            kv->rope_cos[(size_t)pos * kv->rope_stride + j] = cosf(val);
            kv->rope_sin[(size_t)pos * kv->rope_stride + j] = sinf(val);
        }
    }
    RT_LOGI(TAG, "rotary table %d x %d built in %d us", kv->capacity,
            kv->rope_stride, (int)(rt_now_us() - t0));
}

int kv_cache_alloc(kv_cache_t *kv, int dim, int layers, int kv_dim, int heads,
                   int kv_heads, int head_size, int capacity, int hot)
{
    if (!kv) {
        return -1;
    }
    memset(kv, 0, sizeof(*kv));
    if (dim <= 0 || layers <= 0 || kv_dim <= 0 || heads <= 0 ||
        kv_heads <= 0 || head_size <= 0 || capacity <= 0) {
        return -1;
    }
    kv->capacity = capacity;
    kv->length = 0;
    kv->layers = layers;
    kv->kv_dim = kv_dim;
    kv->heads = heads;
    kv->kv_heads = kv_heads;
    kv->head_size = head_size;
    // The int8 K record is addressed in 16-byte chunks. Head sizes 8, 16 and
    // 32 are supported: 8 is either the packed two-heads-per-record form or a
    // narrow single-head form, 16 is one full vector, and 32 is two vectors.
    // Other head sizes keep int8 weights but use the fp32 K/V cache.
#if KV_INT8
    // With 8-wide heads and more than one KV head, two heads share a 16-byte
    // record, so kv_heads must be even. A single KV head is the narrow form.
    bool head8 = head_size == 8 &&
                 (kv_heads == 1 || (kv_heads & 1) == 0);
    kv->int8_cache = head8 || head_size == 16 || head_size == 32;
#else
    kv->int8_cache = false;
#endif
    kv->q_stride = kv->int8_cache ? ((head_size + 15) & ~15) : 0;
    kv->hot = hot < 0 ? 0 : (hot > capacity ? capacity : hot);

    const size_t pos = (size_t)layers * capacity;

    kv->k = kva(pos * kv_dim * sizeof(float), false, false);
    kv->v = kva(pos * kv_dim * sizeof(float), false, false);
#if KV_INT8
    {
        size_t qpad_bytes = (size_t)heads *
            (kv->int8_cache ? (size_t)kv->q_stride : (size_t)16);
        kv->kq = kva(pos * kv_dim, false, true);
        kv->vq = kva(pos * kv_dim, false, true);
        kv->ks = kva(pos * kv_heads * sizeof(float), false, false);
        kv->vs = kva(pos * kv_heads * sizeof(float), false, false);
        kv->ktmp = kva((size_t)kv_dim * sizeof(float), true, false);
        kv->vtmp = kva((size_t)kv_dim * sizeof(float), true, false);
        kv->kdeq = kva((size_t)head_size * sizeof(float), true, false);
        kv->vdeq = kva((size_t)head_size * sizeof(float), true, false);
        kv->qpad = kva(qpad_bytes, true, true);
        kv->qscale = kva((size_t)heads * sizeof(float), true, false);
        kv->a8 = kva((size_t)capacity, true, true);
    }
#endif
    kv->att = kva((size_t)capacity * sizeof(float), true, false);
#if DUAL_CORE
    kv->att2 = kva((size_t)capacity * sizeof(float), true, false);
    kv->a8_2 = kva((size_t)capacity, true, true);
#endif
    if (kv->hot > 0) {
        size_t n = (size_t)layers * kv_heads * kv->hot * head_size;
        kv->khot = kva(n * sizeof(float), true, false);
        kv->vhot = kva(n * sizeof(float), true, false);
    }
    build_rope(kv, dim);

    bool ok = kv->k && kv->v && kv->att;
#if KV_INT8
    ok = ok && kv->kq && kv->vq && kv->ks && kv->vs && kv->ktmp &&
         kv->vtmp && kv->kdeq && kv->vdeq && kv->qpad && kv->qscale &&
         kv->a8;
#endif
#if DUAL_CORE
    ok = ok && kv->att2 && kv->a8_2;
#endif
    if (kv->hot > 0) {
        ok = ok && kv->khot && kv->vhot;
    }
    if (!ok) {
        kv_cache_free(kv);
        return -1;
    }
    return 0;
}

void kv_cache_reset(kv_cache_t *kv)
{
    if (kv) {
        kv->length = 0;
    }
}

void kv_cache_truncate(kv_cache_t *kv, int len)
{
    if (!kv) {
        return;
    }
    if (len < 0) {
        len = 0;
    }
    if (len > kv->capacity) {
        len = kv->capacity;
    }
    kv->length = len;
}

int kv_cache_commit(kv_cache_t *kv, int pos)
{
    if (!kv || pos < 0 || pos >= kv->capacity || pos != kv->length) {
        return -1;
    }
    kv->length = pos + 1;
    return 0;
}

bool kv_cache_fast8(const kv_cache_t *kv)
{
    return kv && kv->int8_cache && kv->head_size == 8;
}

size_t kv_cache_fp32_bytes(const kv_cache_t *kv)
{
    if (!kv) {
        return 0;
    }
    return 2 * (size_t)kv->layers * kv->capacity * kv->kv_dim * sizeof(float);
}

size_t kv_cache_int8_bytes(const kv_cache_t *kv)
{
    if (!kv) {
        return 0;
    }
    size_t n = 2 * (size_t)kv->layers * kv->capacity * kv->kv_dim;
    n += 2 * (size_t)kv->layers * kv->capacity * kv->kv_heads * sizeof(float);
    return n;
}

size_t kv_cache_hot_bytes(const kv_cache_t *kv)
{
    if (!kv || kv->hot <= 0) {
        return 0;
    }
    return 2 * (size_t)kv->layers * kv->kv_heads * kv->hot * kv->head_size *
           sizeof(float);
}

size_t kv_cache_rope_bytes(const kv_cache_t *kv)
{
    if (!kv || kv->rope_stride <= 0) {
        return 0;
    }
    return 2 * (size_t)kv->capacity * kv->rope_stride * sizeof(float);
}

size_t kv_cache_scratch_bytes(const kv_cache_t *kv)
{
    if (!kv) {
        return 0;
    }
    size_t n = (size_t)kv->capacity * sizeof(float);  // att
#if DUAL_CORE
    n += (size_t)kv->capacity * sizeof(float) + (size_t)kv->capacity;  // att2, a8_2
#endif
#if KV_INT8
    n += 2 * (size_t)kv->kv_dim * sizeof(float);      // ktmp, vtmp
    n += 2 * (size_t)kv->head_size * sizeof(float);   // kdeq, vdeq
    n += (size_t)kv->capacity;                        // a8
    n += (size_t)kv->heads *
         (kv->int8_cache ? (size_t)kv->q_stride : (size_t)16);  // qpad
    n += (size_t)kv->heads * sizeof(float);           // qscale
#endif
    return n;
}

void kv_cache_drop_fp32(kv_cache_t *kv)
{
#if KV_INT8
    if (!kv) {
        return;
    }
    free(kv->k);
    free(kv->v);
    kv->k = kv->v = NULL;
#else
    (void)kv;
#endif
}
