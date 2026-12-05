// SPDX-License-Identifier: GPL-3.0-only
// Package reader and wire-format validation. See rt_sec_format.h.

#include "secure/rt_sec_format.h"

#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------- helpers ------

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static bool range_ok(uint64_t off, uint64_t len, uint64_t total)
{
    return off <= total && len <= total - off;
}

static uint32_t rows_per_tile(const rt_sec_entry_t *entry)
{
    uint32_t per = entry->tile_bytes / entry->row_stride;
    return per ? per : 1;
}

const char *rt_sec_strerror(int rc)
{
    switch (rc) {
    case RT_SEC_OK: return "ok";
    case RT_SEC_ERR_ARG: return "invalid argument";
    case RT_SEC_ERR_IO: return "I/O error";
    case RT_SEC_ERR_FORMAT: return "malformed package";
    case RT_SEC_ERR_BOUNDS: return "field out of bounds";
    case RT_SEC_ERR_NOMEM: return "out of memory";
    case RT_SEC_ERR_SIGNATURE: return "publisher signature is not valid";
    case RT_SEC_ERR_ENVELOPE: return "envelope does not unwrap";
    case RT_SEC_ERR_KEY: return "key is missing or unusable";
    case RT_SEC_ERR_TAG: return "tile authentication failed";
    case RT_SEC_ERR_ROOT: return "entry root mismatch";
    case RT_SEC_ERR_PACKAGE_ROOT: return "package root mismatch";
    case RT_SEC_ERR_SOURCE_HASH: return "reconstructed artifact hash mismatch";
    case RT_SEC_ERR_UNSUPPORTED: return "unsupported package feature";
    case RT_SEC_ERR_RELEASE: return "plaintext release before authentication";
    default: return "unknown error";
    }
}

// -------------------------------------------------------------- parse ------

static int parse_entry(const uint8_t *raw, uint32_t index,
                       rt_sec_entry_t *entry)
{
    memset(entry, 0, sizeof(*entry));
    entry->kind = raw[0];
    entry->quant = raw[1];
    entry->layer = rd16(raw + 2);
    entry->tensor_id = rd16(raw + 4);
    entry->expert_id = rd16(raw + 6);
    entry->artifact_id = rd16(raw + 8);
    entry->rows = rd32(raw + 10);
    entry->cols = rd32(raw + 14);
    entry->row_stride = rd32(raw + 18);
    entry->tile_count = rd32(raw + 22);
    entry->tile_bytes = rd32(raw + 26);
    entry->plaintext_bytes = rd32(raw + 30);
    entry->offset = rd64(raw + 34);
    entry->length = rd64(raw + 42);
    memcpy(entry->root, raw + 50, 32);

    if (entry->kind > RT_SEC_KIND_ROUTER) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->quant > RT_SEC_QUANT_RAW) {
        return RT_SEC_ERR_FORMAT;
    }
    if ((entry->kind == RT_SEC_KIND_RAW || entry->kind == RT_SEC_KIND_SOURCE) &&
        entry->quant != RT_SEC_QUANT_RAW) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->kind == RT_SEC_KIND_ROUTER &&
        entry->quant != RT_SEC_QUANT_FP32) {
        return RT_SEC_ERR_FORMAT;
    }
    if ((entry->kind == RT_SEC_KIND_TENSOR ||
         entry->kind == RT_SEC_KIND_EXPERT) &&
        entry->quant == RT_SEC_QUANT_RAW) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->rows == 0 || entry->cols == 0 ||
        entry->row_stride < entry->cols) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->kind == RT_SEC_KIND_SOURCE &&
        (entry->rows != 1 || entry->cols != 32 || entry->row_stride != 32 ||
         entry->tile_count != 1)) {
        return RT_SEC_ERR_FORMAT;
    }
    // row_stride * rows must fit the 32-bit plaintext field, and the
    // manifest's own geometry must be internally consistent.
    uint64_t plain = (uint64_t)entry->rows * entry->row_stride;
    if (plain != entry->plaintext_bytes) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->tile_bytes == 0 || entry->tile_bytes > RT_SEC_MAX_TILE_BYTES ||
        (entry->tile_bytes % 16) != 0) {
        return RT_SEC_ERR_FORMAT;
    }
    if (entry->row_stride > entry->tile_bytes) {
        return RT_SEC_ERR_FORMAT;
    }
    uint32_t per = rows_per_tile(entry);
    uint64_t tiles = ((uint64_t)entry->rows + per - 1) / per;
    if (tiles != entry->tile_count || tiles == 0 || tiles > 0xFFFFFFFFu) {
        return RT_SEC_ERR_FORMAT;
    }
    (void)index;
    return RT_SEC_OK;
}

int rt_sec_package_parse(const uint8_t *manifest, size_t manifest_len,
                         uint64_t payload_len, rt_sec_package_t *pkg)
{
    if (!manifest || !pkg || manifest_len < RT_SEC_HEADER_BYTES ||
        manifest_len > RT_SEC_MAX_MANIFEST_BYTES) {
        return RT_SEC_ERR_ARG;
    }
    memset(pkg, 0, sizeof(*pkg));

    if (memcmp(manifest, "MPK1", 4) != 0) {
        return RT_SEC_ERR_FORMAT;
    }
    pkg->format_version = rd16(manifest + 4);
    pkg->header_bytes = rd16(manifest + 6);
    pkg->flags = rd32(manifest + 8);
    pkg->entry_count = rd32(manifest + 12);
    pkg->model_version = rd32(manifest + 16);
    pkg->tile_size = rd32(manifest + 20);
    memcpy(pkg->package_nonce, manifest + 24, RT_SEC_NONCE_BYTES);
    memcpy(pkg->model_id, manifest + 40, RT_SEC_MODEL_ID_BYTES);
    pkg->created_unix = rd64(manifest + 72);
    pkg->payload_bytes = rd64(manifest + 80);
    memcpy(pkg->package_root, manifest + 88, 32);
    pkg->envelope_offset = rd32(manifest + 120);
    pkg->envelope_len = rd32(manifest + 124);
    pkg->signature_offset = rd32(manifest + 128);
    pkg->signature_len = rd32(manifest + 132);

    if (pkg->format_version != RT_SEC_FORMAT_VERSION ||
        pkg->header_bytes != RT_SEC_HEADER_BYTES) {
        return RT_SEC_ERR_UNSUPPORTED;
    }
    if (pkg->entry_count == 0 || pkg->entry_count > RT_SEC_MAX_ENTRIES) {
        return RT_SEC_ERR_FORMAT;
    }
    if (pkg->tile_size == 0 || pkg->tile_size > RT_SEC_MAX_TILE_BYTES ||
        (pkg->tile_size % 16) != 0) {
        return RT_SEC_ERR_FORMAT;
    }
    if (pkg->payload_bytes != payload_len) {
        return RT_SEC_ERR_BOUNDS;
    }
    if (pkg->envelope_len < RT_SEC_MIN_ENVELOPE_BYTES ||
        pkg->envelope_len > RT_SEC_MAX_ENVELOPE_BYTES ||
        pkg->signature_len < RT_SEC_MIN_ENVELOPE_BYTES ||
        pkg->signature_len > RT_SEC_MAX_ENVELOPE_BYTES) {
        return RT_SEC_ERR_FORMAT;
    }

    uint64_t table_end = (uint64_t)RT_SEC_HEADER_BYTES +
                         (uint64_t)pkg->entry_count * RT_SEC_ENTRY_BYTES;
    if (table_end > manifest_len ||
        pkg->envelope_offset != table_end ||
        (uint64_t)pkg->envelope_offset + pkg->envelope_len !=
            pkg->signature_offset ||
        (uint64_t)pkg->signature_offset + pkg->signature_len != manifest_len) {
        return RT_SEC_ERR_BOUNDS;
    }

    rt_sec_entry_t *entries = calloc(pkg->entry_count, sizeof(*entries));
    if (!entries) {
        return RT_SEC_ERR_NOMEM;
    }
    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        int rc = parse_entry(manifest + RT_SEC_HEADER_BYTES +
                                 (size_t)i * RT_SEC_ENTRY_BYTES,
                             i, &entries[i]);
        if (rc != RT_SEC_OK) {
            free(entries);
            return rc;
        }
        if (entries[i].tile_bytes != pkg->tile_size) {
            free(entries);
            return RT_SEC_ERR_FORMAT;
        }
    }

    uint64_t cursor = 0;
    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        rt_sec_entry_t *entry = &entries[i];
        if (entry->offset != cursor) {
            free(entries);
            return RT_SEC_ERR_BOUNDS;
        }
        uint64_t record_bytes = 0;
        for (uint32_t t = 0; t < entry->tile_count; t++) {
            uint32_t row_start, row_count, plaintext_len;
            if (rt_sec_tile_meta(entry, t, &row_start, &row_count,
                                 &plaintext_len) != RT_SEC_OK) {
                free(entries);
                return RT_SEC_ERR_BOUNDS;
            }
            (void)row_start;
            (void)row_count;
            record_bytes += (uint64_t)plaintext_len + RT_SEC_TAG_BYTES;
        }
        if (record_bytes != entry->length) {
            free(entries);
            return RT_SEC_ERR_BOUNDS;
        }
        if (!range_ok(cursor, entry->length, pkg->payload_bytes)) {
            free(entries);
            return RT_SEC_ERR_BOUNDS;
        }
        cursor += entry->length;
    }
    if (cursor != pkg->payload_bytes) {
        free(entries);
        return RT_SEC_ERR_BOUNDS;
    }

    pkg->manifest = manifest;
    pkg->manifest_len = manifest_len;
    pkg->entries = entries;
    return RT_SEC_OK;
}

void rt_sec_package_free(rt_sec_package_t *pkg)
{
    if (!pkg) {
        return;
    }
    free(pkg->entries);
    memset(pkg, 0, sizeof(*pkg));
}

const uint8_t *rt_sec_signed_body(const rt_sec_package_t *pkg, size_t *len)
{
    if (!pkg || !pkg->manifest) {
        if (len) {
            *len = 0;
        }
        return NULL;
    }
    if (len) {
        *len = pkg->signature_offset;
    }
    return pkg->manifest;
}

const uint8_t *rt_sec_envelope(const rt_sec_package_t *pkg)
{
    return pkg && pkg->manifest ? pkg->manifest + pkg->envelope_offset : NULL;
}

const uint8_t *rt_sec_signature(const rt_sec_package_t *pkg)
{
    return pkg && pkg->manifest ? pkg->manifest + pkg->signature_offset : NULL;
}

int rt_sec_tile_meta(const rt_sec_entry_t *entry, uint32_t tile_index,
                     uint32_t *row_start, uint32_t *row_count,
                     uint32_t *plaintext_len)
{
    if (!entry || tile_index >= entry->tile_count) {
        return RT_SEC_ERR_BOUNDS;
    }
    uint32_t per = rows_per_tile(entry);
    uint64_t start = (uint64_t)tile_index * per;
    if (start >= entry->rows) {
        return RT_SEC_ERR_BOUNDS;
    }
    uint64_t count = entry->rows - start;
    if (count > per) {
        count = per;
    }
    uint64_t plain = count * entry->row_stride;
    if (plain > 0xFFFFFFFFu) {
        return RT_SEC_ERR_BOUNDS;
    }
    if (row_start) {
        *row_start = (uint32_t)start;
    }
    if (row_count) {
        *row_count = (uint32_t)count;
    }
    if (plaintext_len) {
        *plaintext_len = (uint32_t)plain;
    }
    return RT_SEC_OK;
}

int rt_sec_tile_aad(const rt_sec_package_t *pkg, const rt_sec_entry_t *entry,
                    uint32_t tile_index, uint8_t out[RT_SEC_AAD_BYTES])
{
    if (!pkg || !entry || !out) {
        return RT_SEC_ERR_ARG;
    }
    uint32_t row_start, row_count, plaintext_len;
    int rc = rt_sec_tile_meta(entry, tile_index, &row_start, &row_count,
                              &plaintext_len);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    wr16(out + 0, pkg->format_version);
    memcpy(out + 2, pkg->model_id, RT_SEC_MODEL_ID_BYTES);
    wr32(out + 34, pkg->model_version);
    wr32(out + 38, pkg->tile_size);
    memcpy(out + 42, pkg->package_nonce, RT_SEC_NONCE_BYTES);
    out[58] = entry->kind;
    out[59] = entry->quant;
    wr16(out + 60, entry->layer);
    wr16(out + 62, entry->tensor_id);
    wr16(out + 64, entry->expert_id);
    wr16(out + 66, entry->artifact_id);
    wr64(out + 68, tile_index);
    wr64(out + 76, plaintext_len);
    wr32(out + 84, row_start);
    wr32(out + 88, row_count);
    wr32(out + 92, entry->rows);
    wr32(out + 96, entry->cols);
    wr32(out + 100, entry->row_stride);
    return RT_SEC_OK;
}

int rt_sec_tile_record(const rt_sec_entry_t *entry, uint32_t tile_index,
                       uint64_t *payload_offset, uint32_t *plaintext_len)
{
    if (!entry) {
        return RT_SEC_ERR_ARG;
    }
    uint64_t cursor = entry->offset;
    for (uint32_t t = 0; t < tile_index; t++) {
        uint32_t len = 0;
        int rc = rt_sec_tile_meta(entry, t, NULL, NULL, &len);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        cursor += (uint64_t)len + RT_SEC_TAG_BYTES;
    }
    uint32_t len = 0;
    int rc = rt_sec_tile_meta(entry, tile_index, NULL, NULL, &len);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    if (payload_offset) {
        *payload_offset = cursor;
    }
    if (plaintext_len) {
        *plaintext_len = len;
    }
    return RT_SEC_OK;
}

void rt_sec_tile_counter(uint32_t tile_index, uint8_t out[16])
{
    uint64_t v = tile_index;
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)(v >> (56 - 8 * i));
    }
    memset(out + 8, 0, 8);
}

// -------------------------------------------------------------- sha256 -----

static uint32_t ror32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_block(rt_sec_sha256_t *s, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + SHA_K[i] + w[i];
        uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

void rt_sec_sha256_init(rt_sec_sha256_t *s)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                   0xa54ff53a, 0x510e527f, 0x9b05688c,
                                   0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->used = 0;
}

void rt_sec_sha256_update(rt_sec_sha256_t *s, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)bytes;
    while (bytes) {
        size_t take = 64 - s->used;
        if (take > bytes) {
            take = bytes;
        }
        memcpy(s->buf + s->used, p, take);
        s->used += take;
        p += take;
        bytes -= take;
        if (s->used == 64) {
            sha256_block(s, s->buf);
            s->used = 0;
        }
    }
}

void rt_sec_sha256_final(rt_sec_sha256_t *s, uint8_t out[32])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    rt_sec_sha256_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->used != 56) {
        rt_sec_sha256_update(s, &zero, 1);
    }
    uint8_t len[8];
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    rt_sec_sha256_update(s, len, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}

void rt_sec_sha256(const void *data, size_t bytes, uint8_t out[32])
{
    rt_sec_sha256_t s;
    rt_sec_sha256_init(&s);
    rt_sec_sha256_update(&s, data, bytes);
    rt_sec_sha256_final(&s, out);
}

bool rt_sec_ct_equal(const uint8_t *a, const uint8_t *b, size_t bytes)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < bytes; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}
