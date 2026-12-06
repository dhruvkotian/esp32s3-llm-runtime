// SPDX-License-Identifier: GPL-3.0-only
// Row source for tiled int8 matrix multiplication.
//
// A qmat_t normally points at a resident int8 matrix. For confidential
// execution the matrix is not resident: it is fetched one authenticated tile
// at a time and wiped as soon as the kernel has consumed it. This interface is
// the seam between the kernel and whatever produces those rows. It carries no
// crypto and no package details, so the core stays free of the secure loader.
//
// Ownership: fetch() lends `q` and `scale` to the caller until release() is
// called. A source that decrypts must wipe the tile in release(). The caller
// must not keep either pointer after release().

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const int8_t *q;      // rows.rows rows, each `stride` bytes
    const float *scale;   // rows.rows per-row scales
    uint32_t rows;        // rows in this tile (may be less on the last tile)
} rt_tile_rows_t;

typedef struct rt_tile_source {
    uint32_t rows;          // total rows in the matrix
    uint32_t cols;          // logical columns
    uint32_t stride;        // bytes per row, 16-byte aligned
    uint32_t rows_per_tile; // tile granularity; must divide the row space
    // Fetch tile `tile_index` into `out`. Returns 0 on success, negative on
    // an authentication, bounds or I/O failure. On failure `out` is zeroed
    // and no plaintext is exposed.
    int (*fetch)(struct rt_tile_source *src, uint32_t tile_index,
                 rt_tile_rows_t *out);
    // Release the tile returned by the last fetch(). Must wipe any plaintext.
    void (*release)(struct rt_tile_source *src);
    void *ctx;
    // Benchmark ablation only. When true, rt_tile_matmul fetches and releases
    // each tile but skips the int8 kernel. A normal source leaves this false.
    bool no_compute;
} rt_tile_source_t;

#ifdef __cplusplus
}
#endif
