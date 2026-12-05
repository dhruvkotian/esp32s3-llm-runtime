// SPDX-License-Identifier: GPL-3.0-only
// M2.1: contiguous internal DMA memory and in-place AES-CTR.
//
// The tile pipeline needs one buffer per resident tile that is (a) a single
// contiguous internal block, (b) DMA-capable, and (c) 16-byte aligned so the
// S3 AES engine can run in place. This module measures that, rather than
// assuming it, and validates the in-place CTR round trip with the same crypto
// backend the loader uses.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "secure/rt_sec_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RT_SEC_DMA_MAX_TILES 4

typedef struct {
    size_t requested;       // plaintext tile size
    size_t total;           // requested + tag
    size_t actual;          // allocator reservation, 0 when it failed
    bool allocated;
    bool aligned16;
    bool internal;
    bool ctr_round_trip;
} rt_sec_dma_tile_t;

typedef struct {
    size_t dma_largest_before;
    size_t dma_largest_after;
    size_t internal_free_before;
    size_t internal_free_after;
    size_t largest_ok;      // largest requested tile that allocated and ran
    size_t tile_count;
    rt_sec_dma_tile_t tiles[RT_SEC_DMA_MAX_TILES];
} rt_sec_dma_report_t;

// Probe each requested tile size. For each one: allocate internal DMA memory,
// check 16-byte alignment, run AES-256-CTR over a pattern twice in place and
// compare with the original. The buffers are freed before returning, so the
// probe leaves the heap as it found it apart from fragmentation.
//
// `ops` must provide aes256_ctr. Returns 0 when the probe ran, negative on a
// bad argument. Individual allocation or round-trip failures are recorded in
// the report and are not fatal: the point is to measure what the board can do.
int rt_sec_dma_probe(const rt_sec_crypto_ops_t *ops, const uint8_t key[32],
                     const size_t *sizes, size_t count,
                     rt_sec_dma_report_t *out);

#ifdef __cplusplus
}
#endif
