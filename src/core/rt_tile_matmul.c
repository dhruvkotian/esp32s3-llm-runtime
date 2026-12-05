// SPDX-License-Identifier: GPL-3.0-only
// Row-tiled int8 matrix multiplication. See rt_tile_matmul.h.

#include "rt_tile_matmul.h"

#include <stddef.h>

#include "llm.h"

int rt_tile_matmul(const int8_t *act, int stride, const rt_tile_source_t *src,
                   uint32_t row0, uint32_t nrows, float xs, float *out)
{
    if (!act || !src || !src->fetch || !src->release || !out ||
        src->rows_per_tile == 0 || stride <= 0 || nrows == 0 ||
        row0 >= src->rows || nrows > src->rows - row0) {
        return -1;
    }

    uint32_t done = 0;
    while (done < nrows) {
        uint32_t row = row0 + done;
        uint32_t tile = row / src->rows_per_tile;
        uint32_t tile_start = tile * src->rows_per_tile;
        uint32_t tile_rows = src->rows - tile_start;
        if (tile_rows > src->rows_per_tile) {
            tile_rows = src->rows_per_tile;
        }
        rt_tile_rows_t rows = {0};
        int rc = src->fetch((rt_tile_source_t *)src, tile, &rows);
        if (rc != 0) {
            return rc;
        }
        uint32_t from = row - tile_start;
        uint32_t take = tile_rows - from;
        if (take > nrows - done) {
            take = nrows - done;
        }
        if (!rows.q || !rows.scale || rows.rows < from + take) {
            src->release((rt_tile_source_t *)src);
            return -1;
        }
        // The existing int8 kernel, unchanged. A tile and a resident matrix
        // therefore produce bit-identical output.
        llm_mm_s8_generic(act, rows.q + (size_t)from * (size_t)stride,
                          rows.scale + from, xs, out + done, (int)take,
                          stride);
        src->release((rt_tile_source_t *)src);
        done += take;
    }
    return 0;
}
