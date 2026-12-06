// SPDX-License-Identifier: GPL-3.0-only
// M2.3/M2.4: authenticated tile streaming and exposure accounting.
//
// The M1c loader reconstructs a whole artifact. M2 keeps only one authenticated
// tile of plaintext resident at a time. A tile is read, its HMAC is checked,
// and only then is it decrypted in place. The kernel consumes it, and release()
// wipes it before the next tile is fetched.
//
// The exposure counters are the primary M2 result, so they are measured here
// rather than estimated later:
//   - peak_bytes: largest simultaneous plaintext footprint;
//   - integrated_byte_us: sum over tiles of bytes * residency time;
//   - decrypted_bytes: every plaintext byte produced, including repeats;
//   - distinct_bytes: unique model bytes ever exposed.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/rt_tile_source.h"
#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"
#include "secure/rt_sec_payload.h"
#include "secure/rt_sec_verify.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t decrypted_bytes;
    uint64_t distinct_bytes;
    uint64_t resident_bytes;
    uint64_t peak_bytes;
    uint64_t integrated_byte_us;
    uint64_t total_residency_us;
    uint64_t max_residency_us;
    uint64_t tiles;
    // Ciphertext and tag bytes read through a tile reader. The open-time
    // package root check uses the payload directly, so this counter isolates
    // execution reads from the completeness check.
    uint64_t ciphertext_bytes;
} rt_sec_exposure_t;

void rt_sec_exposure_init(rt_sec_exposure_t *e);
void rt_sec_exposure_enter(rt_sec_exposure_t *e, size_t bytes);
void rt_sec_exposure_leave(rt_sec_exposure_t *e, size_t bytes, int64_t held_us);
void rt_sec_exposure_decrypt(rt_sec_exposure_t *e, size_t bytes, bool distinct);

typedef struct {
    uint8_t *plain;      // decrypted tile, valid until release()
    uint32_t rows;       // rows in this tile
    uint32_t row_start;  // first row within the entry
    uint32_t row_stride; // bytes per row
} rt_sec_tile_view_t;

// Ablation flags for the performance attribution harness. They change only
// which stages run; the package bytes, tile boundaries, buffers and accounting
// are unchanged. A normal build passes 0 and takes every stage.
enum {
    // Skip HMAC verification and the tag compare. The tile is still read.
    RT_SEC_BENCH_NO_AUTH = 1u << 0,
    // Skip AES-CTR. The tile buffer then holds ciphertext.
    RT_SEC_BENCH_NO_DECRYPT = 1u << 1,
    // Skip the int8 matrix kernel. The tile is still fetched and released.
    RT_SEC_BENCH_NO_MATMUL = 1u << 2,
};

typedef struct {
    const rt_sec_package_t *pkg;
    const rt_sec_keys_t *keys;
    const rt_sec_crypto_ops_t *ops;
    rt_sec_payload_t *payload;
    uint32_t entry_index;
    uint32_t tile_count;
    uint32_t rows_per_tile;
    uint32_t row_stride;
    uint8_t *buf;
    size_t cap;
    uint32_t cur_tile;       // UINT32_MAX when no tile is resident
    size_t cur_len;
    int64_t cur_start_us;
    // Sequential access is the common case, so the next tile's payload offset
    // is carried forward instead of re-walking the record chain from tile 0.
    uint32_t cursor_tile;
    uint64_t cursor_off;
    uint8_t *seen;           // bitset of decrypted tile indices
    size_t seen_bytes;
    uint32_t bench;          // RT_SEC_BENCH_* flags, 0 in a normal run
    rt_sec_exposure_t *exp;  // optional shared counters
    // Per-reader descriptor for a file-backed payload. It keeps this stream's
    // position independent of the q8/scale interleave, so sequential tiles do
    // not force backward FAT seeks. Memory images leave this unused.
    rt_sec_payload_t own_payload;
    bool owns_payload;
    // Keyed contexts, present only when the backend provides them and the
    // corresponding stage is enabled. They are per entry, so the key schedule
    // and HMAC keyed state are built once and used for every tile in the
    // entry. Each tile still gets a full HMAC and its own counter block.
    void *hmac_ctx;
    void *aes_ctx;
} rt_sec_tile_reader_t;

#define RT_SEC_NO_TILE 0xFFFFFFFFu

// Open a reader for one entry. `buf` must hold entry->tile_bytes +
// RT_SEC_TAG_BYTES bytes. `exp` may be NULL. Allocates the distinct-tile
// bitset; close() releases it.
int rt_sec_tile_reader_open(rt_sec_tile_reader_t *r,
                            const rt_sec_package_t *pkg,
                            const rt_sec_keys_t *keys,
                            const rt_sec_crypto_ops_t *ops,
                            rt_sec_payload_t *payload,
                            uint32_t entry_index, uint8_t *buf, size_t cap,
                            rt_sec_exposure_t *exp);

// Ablation form. `bench` is RT_SEC_BENCH_* bits. The normal form above passes
// 0 and is the only form a production build uses.
int rt_sec_tile_reader_open_ex(rt_sec_tile_reader_t *r,
                               const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               rt_sec_payload_t *payload,
                               uint32_t entry_index, uint8_t *buf, size_t cap,
                               rt_sec_exposure_t *exp, uint32_t bench);

// Read, authenticate and decrypt one tile. The previous tile, if any, is
// wiped first. On failure nothing is decrypted and no plaintext is returned.
int rt_sec_tile_reader_fetch(rt_sec_tile_reader_t *r, uint32_t tile_index,
                             rt_sec_tile_view_t *view);

// Wipe the resident tile and account its residency time.
void rt_sec_tile_reader_release(rt_sec_tile_reader_t *r);

// Release, free the bitset and zero the reader.
void rt_sec_tile_reader_close(rt_sec_tile_reader_t *r);

// A qmat-shaped source over one int8 entry and its fp32 scale entry. Both
// streams are authenticated per tile. Buffers are caller-owned so a model can
// share one q8 and one scale buffer across all its matrices; sources are used
// sequentially, so the sharing is safe.
typedef struct {
    rt_sec_tile_reader_t q8;
    rt_sec_tile_reader_t scale;
    uint32_t rows;
    uint32_t cols;
    uint32_t stride;
    uint32_t q8_rows_per_tile;
    uint32_t scale_rows_per_tile;
    // Shared join buffer for the q8/scale tile-boundary fix. The q8 tile holds
    // tile_size / row_stride rows and a scale tile holds tile_size / 4 rows, so
    // a q8 tile can cross a scale-tile boundary. `scale_join` is caller-owned
    // and shared by every source in a model; sources are used sequentially.
    float *scale_join;
    uint32_t scale_join_rows;
    uint32_t join_rows;
    int64_t join_start_us;
    bool join_live;
    uint32_t bench;       // RT_SEC_BENCH_* flags, 0 in a normal run
    uint64_t straddles;   // q8 tiles that crossed a scale-tile boundary
    bool live;
    rt_tile_source_t api;
} rt_sec_qmat_source_t;

int rt_sec_qmat_source_open(rt_sec_qmat_source_t *s,
                            const rt_sec_package_t *pkg,
                            const rt_sec_keys_t *keys,
                            const rt_sec_crypto_ops_t *ops,
                            rt_sec_payload_t *payload,
                            uint32_t q8_entry, uint32_t scale_entry,
                            uint8_t *q8_buf, size_t q8_cap,
                            uint8_t *scale_buf, size_t scale_cap,
                            float *scale_join, uint32_t scale_join_rows,
                            rt_sec_exposure_t *exp);

int rt_sec_qmat_source_open_ex(rt_sec_qmat_source_t *s,
                               const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               rt_sec_payload_t *payload,
                               uint32_t q8_entry, uint32_t scale_entry,
                               uint8_t *q8_buf, size_t q8_cap,
                               uint8_t *scale_buf, size_t scale_cap,
                               float *scale_join, uint32_t scale_join_rows,
                               rt_sec_exposure_t *exp, uint32_t bench);

void rt_sec_qmat_source_close(rt_sec_qmat_source_t *s);

#ifdef __cplusplus
}
#endif
