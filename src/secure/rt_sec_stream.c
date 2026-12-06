// SPDX-License-Identifier: GPL-3.0-only
// Authenticated tile streaming. See rt_sec_stream.h.

#include "secure/rt_sec_stream.h"

#include <string.h>

#include "platform/rt_platform.h"
#include "secure/rt_sec_profile.h"

static void wipe(void *p, size_t bytes)
{
    // Word stores still force the zero write, but move four bytes per
    // iteration. A byte-at-a-time volatile loop was measured as the slowest
    // part of tile release; every byte is still overwritten and the stores
    // stay volatile and ordered, so erasure is unchanged.
    uint8_t *b = (uint8_t *)p;
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes && ((uintptr_t)b & 3u)) {
        *v++ = 0;
        b++;
        bytes--;
    }
    volatile uint32_t *w = (volatile uint32_t *)b;
    while (bytes >= 4) {
        *w++ = 0;
        bytes -= 4;
    }
    v = (volatile uint8_t *)w;
    while (bytes--) {
        *v++ = 0;
    }
}

void rt_sec_exposure_init(rt_sec_exposure_t *e)
{
    if (e) {
        memset(e, 0, sizeof(*e));
    }
}

void rt_sec_exposure_enter(rt_sec_exposure_t *e, size_t bytes)
{
    if (!e) {
        return;
    }
    e->resident_bytes += bytes;
    if (e->resident_bytes > e->peak_bytes) {
        e->peak_bytes = e->resident_bytes;
    }
}

void rt_sec_exposure_leave(rt_sec_exposure_t *e, size_t bytes, int64_t held_us)
{
    if (!e) {
        return;
    }
    if (held_us > 0) {
        e->integrated_byte_us += (uint64_t)bytes * (uint64_t)held_us;
        e->total_residency_us += (uint64_t)held_us;
        if ((uint64_t)held_us > e->max_residency_us) {
            e->max_residency_us = (uint64_t)held_us;
        }
    }
    if (e->resident_bytes >= bytes) {
        e->resident_bytes -= bytes;
    } else {
        e->resident_bytes = 0;
    }
}

void rt_sec_exposure_decrypt(rt_sec_exposure_t *e, size_t bytes, bool distinct)
{
    if (!e) {
        return;
    }
    e->decrypted_bytes += bytes;
    e->tiles++;
    if (distinct) {
        e->distinct_bytes += bytes;
    }
}

static bool bit_test(const uint8_t *bits, uint32_t index)
{
    return (bits[index >> 3] & (uint8_t)(1u << (index & 7))) != 0;
}

static void bit_set(uint8_t *bits, uint32_t index)
{
    bits[index >> 3] |= (uint8_t)(1u << (index & 7));
}

int rt_sec_tile_reader_open(rt_sec_tile_reader_t *r,
                            const rt_sec_package_t *pkg,
                            const rt_sec_keys_t *keys,
                            const rt_sec_crypto_ops_t *ops,
                            rt_sec_payload_t *payload,
                            uint32_t entry_index, uint8_t *buf, size_t cap,
                            rt_sec_exposure_t *exp)
{
    return rt_sec_tile_reader_open_ex(r, pkg, keys, ops, payload, entry_index,
                                      buf, cap, exp, 0);
}

int rt_sec_tile_reader_open_ex(rt_sec_tile_reader_t *r,
                               const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               rt_sec_payload_t *payload,
                               uint32_t entry_index, uint8_t *buf, size_t cap,
                               rt_sec_exposure_t *exp, uint32_t bench)
{
    if (!r || !pkg || !keys || !keys->ready || !ops || !payload || !buf ||
        entry_index >= pkg->entry_count) {
        return RT_SEC_ERR_ARG;
    }
    const rt_sec_entry_t *entry = &pkg->entries[entry_index];
    if (cap < (size_t)entry->tile_bytes + RT_SEC_TAG_BYTES ||
        entry->row_stride == 0) {
        return RT_SEC_ERR_BOUNDS;
    }
    memset(r, 0, sizeof(*r));
    r->pkg = pkg;
    r->keys = keys;
    r->ops = ops;
    r->payload = payload;
    r->entry_index = entry_index;
    r->tile_count = entry->tile_count;
    r->rows_per_tile = entry->tile_bytes / entry->row_stride;
    if (r->rows_per_tile == 0) {
        r->rows_per_tile = 1;
    }
    r->row_stride = entry->row_stride;
    r->buf = buf;
    r->cap = cap;
    r->cur_tile = RT_SEC_NO_TILE;
    r->cursor_tile = RT_SEC_NO_TILE;
    r->exp = exp;
    r->bench = bench;
    if (payload->fd >= 0 && payload->path) {
        if (rt_sec_payload_open_file(&r->own_payload, payload->path,
                                     payload->len) == RT_SEC_OK) {
            r->own_payload.on_read = payload->on_read;
            r->own_payload.read_ctx = payload->read_ctx;
            r->payload = &r->own_payload;
            r->owns_payload = true;
        }
    }
    r->seen_bytes = (entry->tile_count + 7u) / 8u;
    r->seen = rt_alloc(r->seen_bytes ? r->seen_bytes : 1,
                       RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (!r->seen) {
        if (r->owns_payload) {
            rt_sec_payload_close(&r->own_payload);
        }
        memset(r, 0, sizeof(*r));
        r->cur_tile = RT_SEC_NO_TILE;
        return RT_SEC_ERR_NOMEM;
    }
    memset(r->seen, 0, r->seen_bytes);

    // Build the keyed state once per entry. Every fetch still authenticates
    // the whole AAD and ciphertext and still uses the tile's own counter. A
    // backend without the fast path keeps using the one-shot calls.
    if (!(bench & RT_SEC_BENCH_NO_AUTH) && ops->hmac_open) {
        if (ops->hmac_open(&r->hmac_ctx, keys->k_mac,
                           sizeof(keys->k_mac)) != 0) {
            r->hmac_ctx = NULL;
        }
    }
    if (!(bench & RT_SEC_BENCH_NO_DECRYPT) && ops->aes_open) {
        if (ops->aes_open(&r->aes_ctx, keys->k_enc) != 0) {
            r->aes_ctx = NULL;
        }
    }
    return RT_SEC_OK;
}

void rt_sec_tile_reader_release(rt_sec_tile_reader_t *r)
{
    if (!r || r->cur_tile == RT_SEC_NO_TILE) {
        return;
    }
    int64_t now = rt_now_us();
    rt_sec_exposure_leave(r->exp, r->cur_len, now - r->cur_start_us);
    RT_SEC_PROF_T0();
    wipe(r->buf, r->cur_len);
    RT_SEC_PROF_ADD(RT_SEC_PROF_WIPE);
    r->cur_len = 0;
    r->cur_tile = RT_SEC_NO_TILE;
}

int rt_sec_tile_reader_fetch(rt_sec_tile_reader_t *r, uint32_t tile_index,
                             rt_sec_tile_view_t *view)
{
    if (!r || !view || !r->buf || !r->seen || tile_index >= r->tile_count) {
        return RT_SEC_ERR_ARG;
    }
    memset(view, 0, sizeof(*view));
    rt_sec_tile_reader_release(r);
    RT_SEC_PROF_T0();

    const rt_sec_entry_t *entry = &r->pkg->entries[r->entry_index];
    uint64_t offset = 0;
    uint32_t plain_len = 0;
    int rc;
    if (tile_index == r->cursor_tile) {
        offset = r->cursor_off;
        rc = rt_sec_tile_meta(entry, tile_index, NULL, NULL, &plain_len);
    } else {
        rc = rt_sec_tile_record(entry, tile_index, &offset, &plain_len);
    }
    if (rc != RT_SEC_OK) {
        return rc;
    }
    if ((size_t)plain_len + RT_SEC_TAG_BYTES > r->cap) {
        return RT_SEC_ERR_BOUNDS;
    }
    rc = rt_sec_payload_read(r->payload, offset, r->buf,
                             (size_t)plain_len + RT_SEC_TAG_BYTES);
    RT_SEC_PROF_ADD(RT_SEC_PROF_READ);
    if (rc != RT_SEC_OK) {
        wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
        return rc;
    }
    if (r->exp) {
        r->exp->ciphertext_bytes += (uint64_t)plain_len + RT_SEC_TAG_BYTES;
    }

    if (!(r->bench & RT_SEC_BENCH_NO_AUTH)) {
        RT_SEC_PROF_RESTART();
        uint8_t aad[RT_SEC_AAD_BYTES];
        int64_t aad_t0 = RT_SEC_PROF_NOW();
        (void)aad_t0;
        rc = rt_sec_tile_aad(r->pkg, entry, tile_index, aad);
        RT_SEC_PROF_SINCE(RT_SEC_PROF_HMAC_AAD, aad_t0);
        if (rc != RT_SEC_OK) {
            wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
            return rc;
        }
        uint8_t mac[32];
        if (r->hmac_ctx && r->ops->hmac_verify) {
            rc = r->ops->hmac_verify(r->hmac_ctx, aad, sizeof(aad), r->buf,
                                     plain_len, mac);
        } else {
            rc = r->ops->hmac_sha256(r->keys->k_mac, sizeof(r->keys->k_mac),
                                     aad, sizeof(aad), r->buf, plain_len, mac);
        }
        if (rc != 0) {
            wipe(mac, sizeof(mac));
            wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
            return RT_SEC_ERR_KEY;
        }
        bool ok = rt_sec_ct_equal(mac, r->buf + plain_len, RT_SEC_TAG_BYTES);
        wipe(mac, sizeof(mac));
        RT_SEC_PROF_ADD(RT_SEC_PROF_HMAC);
        if (!ok) {
            // The fail-closed boundary: the tag is checked before decryption.
            wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
            return RT_SEC_ERR_TAG;
        }
    }

    uint32_t row_start = 0, row_count = 0, meta_len = 0;
    rc = rt_sec_tile_meta(entry, tile_index, &row_start, &row_count, &meta_len);
    if (rc != RT_SEC_OK || meta_len != plain_len) {
        wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
        return RT_SEC_ERR_BOUNDS;
    }

    bool distinct = !bit_test(r->seen, tile_index);
    if (distinct) {
        bit_set(r->seen, tile_index);
    }
    // The tag has passed, so decryption is about to create plaintext. Account
    // the residency window from here to the wipe in release(), not from after
    // decryption, so the exposure integral includes the decrypt itself.
    r->cur_start_us = rt_now_us();
    rt_sec_exposure_enter(r->exp, plain_len);

    uint8_t counter[16];
    rt_sec_tile_counter(tile_index, counter);
    RT_SEC_PROF_RESTART();
    if (!(r->bench & RT_SEC_BENCH_NO_DECRYPT)) {
        if (r->aes_ctx && r->ops->aes_ctr_ctx) {
            rc = r->ops->aes_ctr_ctx(r->aes_ctx, counter, r->buf, plain_len);
        } else {
            rc = r->ops->aes256_ctr(r->keys->k_enc, counter, r->buf,
                                    plain_len);
        }
    } else {
        rc = 0;
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_AES);
    wipe(counter, sizeof(counter));
    if (rc != 0) {
        rt_sec_exposure_leave(r->exp, plain_len,
                              rt_now_us() - r->cur_start_us);
        wipe(r->buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
        return RT_SEC_ERR_KEY;
    }

    // Advance the sequential cursor. The next tile, if any, starts right after
    // this tile's ciphertext and tag.
    if (tile_index + 1 < r->tile_count) {
        r->cursor_tile = tile_index + 1;
        r->cursor_off = offset + plain_len + RT_SEC_TAG_BYTES;
    } else {
        r->cursor_tile = RT_SEC_NO_TILE;
        r->cursor_off = 0;
    }
    r->cur_tile = tile_index;
    r->cur_len = plain_len;
    rt_sec_exposure_decrypt(r->exp, plain_len, distinct);

    view->plain = r->buf;
    view->rows = row_count;
    view->row_start = row_start;
    view->row_stride = entry->row_stride;
    return RT_SEC_OK;
}

void rt_sec_tile_reader_close(rt_sec_tile_reader_t *r)
{
    if (!r) {
        return;
    }
    rt_sec_tile_reader_release(r);
    if (r->hmac_ctx) {
        if (r->ops && r->ops->hmac_close) {
            r->ops->hmac_close(r->hmac_ctx);
        }
        r->hmac_ctx = NULL;
    }
    if (r->aes_ctx) {
        if (r->ops && r->ops->aes_close) {
            r->ops->aes_close(r->aes_ctx);
        }
        r->aes_ctx = NULL;
    }
    if (r->seen) {
        wipe(r->seen, r->seen_bytes);
        rt_free(r->seen);
    }
    if (r->owns_payload) {
        rt_sec_payload_close(&r->own_payload);
    }
    memset(r, 0, sizeof(*r));
    r->cur_tile = RT_SEC_NO_TILE;
}

// ------------------------------------------------------- qmat source -------

static void qmat_join_release(rt_sec_qmat_source_t *s)
{
    if (!s || !s->join_live) {
        return;
    }
    size_t bytes = (size_t)s->join_rows * sizeof(float);
    rt_sec_exposure_leave(s->q8.exp, bytes, rt_now_us() - s->join_start_us);
    RT_SEC_PROF_T0();
    wipe(s->scale_join, bytes);
    RT_SEC_PROF_ADD(RT_SEC_PROF_WIPE);
    s->join_live = false;
    s->join_rows = 0;
}

static int qmat_fetch(rt_tile_source_t *api, uint32_t tile_index,
                      rt_tile_rows_t *out)
{
    rt_sec_qmat_source_t *s = (rt_sec_qmat_source_t *)api->ctx;
    if (!s || !out || !s->live) {
        return RT_SEC_ERR_ARG;
    }
    RT_SEC_PROF_T0();
    memset(out, 0, sizeof(*out));
    qmat_join_release(s);
    rt_sec_tile_reader_release(&s->q8);
    rt_sec_tile_reader_release(&s->scale);

    rt_sec_tile_view_t qv;
    int rc = rt_sec_tile_reader_fetch(&s->q8, tile_index, &qv);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    uint32_t row_start = qv.row_start;
    uint32_t scale_tile = row_start / s->scale_rows_per_tile;
    uint32_t scale_from = row_start % s->scale_rows_per_tile;
    rt_sec_tile_view_t sv;
    rc = rt_sec_tile_reader_fetch(&s->scale, scale_tile, &sv);
    if (rc != RT_SEC_OK) {
        rt_sec_tile_reader_release(&s->q8);
        return rc;
    }
    if (!sv.plain) {
        rt_sec_tile_reader_release(&s->q8);
        rt_sec_tile_reader_release(&s->scale);
        return RT_SEC_ERR_BOUNDS;
    }
    if (scale_from + qv.rows <= sv.rows) {
        // Fast path: the q8 tile's scales live in one scale tile, as in M2.
        out->q = (const int8_t *)qv.plain;
        out->scale = (const float *)sv.plain + scale_from;
        out->rows = qv.rows;
        return 0;
    }

    // Straddle path: the q8 tile crosses a scale-tile boundary. Join the
    // needed scale rows into the shared buffer. The wire format is unchanged.
    if (!s->scale_join || qv.rows > s->scale_join_rows) {
        rt_sec_tile_reader_release(&s->q8);
        rt_sec_tile_reader_release(&s->scale);
        return RT_SEC_ERR_BOUNDS;
    }
    s->straddles++;
    // The first scale tile is already resident. Copy its tail rows before
    // fetching the next tile, so no tile is fetched twice.
    uint32_t filled = sv.rows - scale_from;
    if (filled > qv.rows) {
        filled = qv.rows;
    }
    RT_SEC_PROF_RESTART();
    memcpy(s->scale_join, (const float *)sv.plain + scale_from,
           (size_t)filled * sizeof(float));
    RT_SEC_PROF_ADD(RT_SEC_PROF_SCALE_JOIN);
    uint32_t row = row_start + filled;
    while (filled < qv.rows) {
        uint32_t stile = row / s->scale_rows_per_tile;
        uint32_t sfrom = row % s->scale_rows_per_tile;
        rc = rt_sec_tile_reader_fetch(&s->scale, stile, &sv);
        if (rc != RT_SEC_OK) {
            rt_sec_tile_reader_release(&s->q8);
            return rc;
        }
        if (!sv.plain || sfrom >= sv.rows) {
            rt_sec_tile_reader_release(&s->q8);
            rt_sec_tile_reader_release(&s->scale);
            return RT_SEC_ERR_BOUNDS;
        }
        uint32_t take = sv.rows - sfrom;
        if (take > qv.rows - filled) {
            take = qv.rows - filled;
        }
        RT_SEC_PROF_RESTART();
        memcpy(s->scale_join + filled, (const float *)sv.plain + sfrom,
               (size_t)take * sizeof(float));
        RT_SEC_PROF_ADD(RT_SEC_PROF_SCALE_JOIN);
        filled += take;
        row += take;
    }
    // Account the joined rows while the last scale tile is still resident, so
    // the peak reflects every plaintext copy that exists at the same time.
    s->join_rows = qv.rows;
    s->join_start_us = rt_now_us();
    rt_sec_exposure_enter(s->q8.exp, (size_t)qv.rows * sizeof(float));
    s->join_live = true;
    rt_sec_tile_reader_release(&s->scale);

    out->q = (const int8_t *)qv.plain;
    out->scale = s->scale_join;
    out->rows = qv.rows;
    return 0;
}

static void qmat_release(rt_tile_source_t *api)
{
    rt_sec_qmat_source_t *s = (rt_sec_qmat_source_t *)api->ctx;
    if (!s) {
        return;
    }
    qmat_join_release(s);
    rt_sec_tile_reader_release(&s->q8);
    rt_sec_tile_reader_release(&s->scale);
}

int rt_sec_qmat_source_open(rt_sec_qmat_source_t *s,
                            const rt_sec_package_t *pkg,
                            const rt_sec_keys_t *keys,
                            const rt_sec_crypto_ops_t *ops,
                            rt_sec_payload_t *payload,
                            uint32_t q8_entry, uint32_t scale_entry,
                            uint8_t *q8_buf, size_t q8_cap,
                            uint8_t *scale_buf, size_t scale_cap,
                            float *scale_join, uint32_t scale_join_rows,
                            rt_sec_exposure_t *exp)
{
    return rt_sec_qmat_source_open_ex(s, pkg, keys, ops, payload, q8_entry,
                                      scale_entry, q8_buf, q8_cap, scale_buf,
                                      scale_cap, scale_join, scale_join_rows,
                                      exp, 0);
}

int rt_sec_qmat_source_open_ex(rt_sec_qmat_source_t *s,
                               const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               rt_sec_payload_t *payload,
                               uint32_t q8_entry, uint32_t scale_entry,
                               uint8_t *q8_buf, size_t q8_cap,
                               uint8_t *scale_buf, size_t scale_cap,
                               float *scale_join, uint32_t scale_join_rows,
                               rt_sec_exposure_t *exp, uint32_t bench)
{
    if (!s || !pkg || q8_entry >= pkg->entry_count ||
        scale_entry >= pkg->entry_count) {
        return RT_SEC_ERR_ARG;
    }
    memset(s, 0, sizeof(*s));
    s->bench = bench;
    const rt_sec_entry_t *qe = &pkg->entries[q8_entry];
    const rt_sec_entry_t *se = &pkg->entries[scale_entry];
    int rc = rt_sec_tile_reader_open_ex(&s->q8, pkg, keys, ops, payload,
                                        q8_entry, q8_buf, q8_cap, exp, bench);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    rc = rt_sec_tile_reader_open_ex(&s->scale, pkg, keys, ops, payload,
                                    scale_entry, scale_buf, scale_cap, exp,
                                    bench);
    if (rc != RT_SEC_OK) {
        rt_sec_tile_reader_close(&s->q8);
        return rc;
    }
    s->rows = qe->rows;
    s->cols = qe->cols;
    s->stride = qe->row_stride;
    s->q8_rows_per_tile = s->q8.rows_per_tile;
    s->scale_rows_per_tile = s->scale.rows_per_tile;
    s->scale_join = scale_join;
    s->scale_join_rows = scale_join_rows;
    if (s->scale_rows_per_tile == 0) {
        rt_sec_qmat_source_close(s);
        return RT_SEC_ERR_FORMAT;
    }
    s->live = true;
    s->api.rows = s->rows;
    s->api.cols = s->cols;
    s->api.stride = s->stride;
    s->api.rows_per_tile = s->q8_rows_per_tile;
    s->api.fetch = qmat_fetch;
    s->api.release = qmat_release;
    s->api.ctx = s;
    s->api.no_compute = (bench & RT_SEC_BENCH_NO_MATMUL) != 0;
    (void)se;
    return RT_SEC_OK;
}

void rt_sec_qmat_source_close(rt_sec_qmat_source_t *s)
{
    if (!s) {
        return;
    }
    qmat_join_release(s);
    rt_sec_tile_reader_close(&s->q8);
    rt_sec_tile_reader_close(&s->scale);
    memset(s, 0, sizeof(*s));
}
