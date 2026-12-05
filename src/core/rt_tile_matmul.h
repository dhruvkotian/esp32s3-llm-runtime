// SPDX-License-Identifier: GPL-3.0-only
// Row-tiled int8 matrix multiplication.
//
// This is the M2.2 kernel path. It computes the same arithmetic as mm_q_pre()
// but takes the weight rows from an rt_tile_source_t instead of a resident
// qmat_t. The existing llm_mm_s8_generic() loop does the MACs, so a tile and a
// resident matrix produce identical output for the same bytes.

#pragma once

#include <stdint.h>

#include "rt_tile_source.h"

#ifdef __cplusplus
extern "C" {
#endif

// out[r] = sum_c act[c] * q[row0 + r][c] * xs * scale[row0 + r]
// for r in [0, nrows). `act` is quantized with scale `xs` and has `stride`
// int8 lanes. `row0 + nrows` must be within src->rows.
//
// Returns 0 on success. A negative return means a tile could not be
// authenticated or fetched; the kernel never consumes that tile.
int rt_tile_matmul(const int8_t *act, int stride, const rt_tile_source_t *src,
                   uint32_t row0, uint32_t nrows, float xs, float *out);

#ifdef __cplusplus
}
#endif
