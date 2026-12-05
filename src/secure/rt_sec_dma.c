// SPDX-License-Identifier: GPL-3.0-only
// M2.1 DMA and in-place AES-CTR probe. See rt_sec_dma.h.

#include "secure/rt_sec_dma.h"

#include <string.h>

#include "platform/rt_platform.h"
#include "secure/rt_sec_format.h"

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes--) {
        *v++ = 0;
    }
}

static bool round_trip(const rt_sec_crypto_ops_t *ops, const uint8_t key[32],
                       uint8_t *buf, size_t len)
{
    if (!ops->aes256_ctr || len == 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(i * 37u + 11u);
    }
    uint8_t counter[16];
    memset(counter, 0, sizeof(counter));
    // A non-zero counter prefix proves the block counter is honoured.
    counter[15] = 1;
    if (ops->aes256_ctr(key, counter, buf, len) != 0) {
        return false;
    }
    if (ops->aes256_ctr(key, counter, buf, len) != 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != (uint8_t)(i * 37u + 11u)) {
            return false;
        }
    }
    return true;
}

int rt_sec_dma_probe(const rt_sec_crypto_ops_t *ops, const uint8_t key[32],
                     const size_t *sizes, size_t count,
                     rt_sec_dma_report_t *out)
{
    if (!ops || !key || !sizes || !out) {
        return -1;
    }
    if (count > RT_SEC_DMA_MAX_TILES) {
        count = RT_SEC_DMA_MAX_TILES;
    }
    memset(out, 0, sizeof(*out));

    rt_mem_snapshot_t before;
    if (rt_mem_snapshot(&before) != 0) {
        return -1;
    }
    out->dma_largest_before = before.dma_largest;
    out->internal_free_before = before.internal.free;

    for (size_t i = 0; i < count; i++) {
        rt_sec_dma_tile_t *t = &out->tiles[i];
        t->requested = sizes[i];
        t->total = sizes[i] + RT_SEC_TAG_BYTES;
        uint8_t *buf = rt_alloc_aligned(
            16, t->total, RT_MEM_INTERNAL | RT_MEM_8BIT | RT_MEM_DMA);
        if (!buf) {
            continue;
        }
        t->allocated = true;
        t->actual = rt_alloc_size(buf);
        t->aligned16 = ((uintptr_t)buf & 15u) == 0;
        t->internal = rt_ptr_internal(buf);
        // Use the payload area only; the tag slot is part of the allocation
        // but not part of the plaintext.
        t->ctr_round_trip = round_trip(ops, key, buf, sizes[i]);
        if (t->aligned16 && t->internal && t->ctr_round_trip &&
            sizes[i] > out->largest_ok) {
            out->largest_ok = sizes[i];
        }
        wipe(buf, t->total);
        rt_free(buf);
    }
    out->tile_count = count;

    rt_mem_snapshot_t after;
    if (rt_mem_snapshot(&after) == 0) {
        out->dma_largest_after = after.dma_largest;
        out->internal_free_after = after.internal.free;
    }
    return 0;
}
