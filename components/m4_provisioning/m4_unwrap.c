// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 D_UNWRAP storage record. See m4_unwrap.h and
// docs/M4-PROVISIONING.md sections 3.4 and 3.4.1.

#include "m4_unwrap.h"

#include <string.h>

// ------------------------------------------------------------- encoding -----

static void put_u16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xffu);
    p[1] = (uint8_t)(v & 0xffu);
}

static void put_u32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static uint16_t get_u16_be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t get_u32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void m4_unwrap_header_encode(const m4_unwrap_header_t *header,
                             uint8_t out[M4_UNWRAP_HEADER_BYTES])
{
    memset(out, 0, M4_UNWRAP_HEADER_BYTES);
    if (header == NULL) {
        return;
    }
    memcpy(out, header->magic, 4);
    put_u16_be(out + 4, header->format_version);
    put_u16_be(out + 6, header->device_key_generation);
    out[8] = header->key_algorithm;
    out[9] = header->flags;
    memcpy(out + 10, header->nonce, M4_UNWRAP_NONCE_BYTES);
    put_u16_be(out + 22, header->reserved);
    put_u32_be(out + 24, header->ciphertext_len);
}

bool m4_unwrap_header_decode(const uint8_t in[M4_UNWRAP_HEADER_BYTES],
                             m4_unwrap_header_t *header)
{
    if (in == NULL || header == NULL) {
        return false;
    }
    memset(header, 0, sizeof(*header));
    memcpy(header->magic, in, 4);
    header->format_version = get_u16_be(in + 4);
    header->device_key_generation = get_u16_be(in + 6);
    header->key_algorithm = in[8];
    header->flags = in[9];
    memcpy(header->nonce, in + 10, M4_UNWRAP_NONCE_BYTES);
    header->reserved = get_u16_be(in + 22);
    header->ciphertext_len = get_u32_be(in + 24);
    return true;
}

bool m4_unwrap_header_validate(const m4_unwrap_header_t *header,
                               uint32_t expected_generation,
                               const char **why)
{
    const char *dummy = NULL;
    size_t i;
    bool nonzero = false;

    if (why == NULL) {
        why = &dummy;
    }
    *why = NULL;

    if (header == NULL) {
        *why = "header is missing";
        return false;
    }
    if (memcmp(header->magic, "M4UB", 4) != 0) {
        *why = "magic is not M4UB";
        return false;
    }
    if (header->format_version != M4_UNWRAP_FORMAT_VERSION) {
        *why = "format_version is not 1";
        return false;
    }
    if (header->device_key_generation != expected_generation) {
        *why = "device_key_generation does not match the active generation";
        return false;
    }
    if (header->device_key_generation != M4_UNWRAP_DEVICE_KEY_GENERATION) {
        *why = "device_key_generation is not supported";
        return false;
    }
    if (header->key_algorithm != M4_UNWRAP_KEY_ALGORITHM_RSA3072_PKCS8) {
        *why = "key_algorithm is not RSA-3072 PKCS#8";
        return false;
    }
    if (header->flags != 0) {
        *why = "flags must be zero";
        return false;
    }
    if (header->reserved != 0) {
        *why = "reserved must be zero";
        return false;
    }
    if (header->ciphertext_len < M4_UNWRAP_MIN_CIPHERTEXT ||
        header->ciphertext_len > M4_UNWRAP_MAX_CIPHERTEXT) {
        *why = "ciphertext_len is outside 1..2048";
        return false;
    }
    for (i = 0; i < M4_UNWRAP_NONCE_BYTES; i++) {
        if (header->nonce[i] != 0) {
            nonzero = true;
        }
    }
    if (!nonzero) {
        *why = "nonce is all zero";
        return false;
    }
    return true;
}

static size_t align_up(size_t value, size_t unit)
{
    return (value + unit - 1u) / unit * unit;
}

bool m4_unwrap_layout(const m4_unwrap_header_t *header, size_t *l_blob,
                      size_t *l_stored)
{
    size_t blob;
    size_t stored;

    if (header == NULL) {
        return false;
    }
    if (header->ciphertext_len < M4_UNWRAP_MIN_CIPHERTEXT ||
        header->ciphertext_len > M4_UNWRAP_MAX_CIPHERTEXT) {
        return false;
    }
    blob = M4_UNWRAP_HEADER_BYTES + (size_t)header->ciphertext_len +
           M4_UNWRAP_TAG_BYTES;
    stored = align_up(blob, 16u);
    if (blob < M4_UNWRAP_HEADER_BYTES + M4_UNWRAP_MIN_CIPHERTEXT +
                   M4_UNWRAP_TAG_BYTES ||
        stored > M4_UNWRAP_PARTITION_BYTES) {
        return false;
    }
    if (l_blob != NULL) {
        *l_blob = blob;
    }
    if (l_stored != NULL) {
        *l_stored = stored;
    }
    return true;
}

void m4_unwrap_build_aad(const m4_unwrap_header_t *header,
                         uint8_t out[M4_UNWRAP_AAD_BYTES])
{
    memset(out, 0, M4_UNWRAP_AAD_BYTES);
    memcpy(out, M4_UNWRAP_DOMAIN, M4_UNWRAP_DOMAIN_BYTES);
    m4_unwrap_header_encode(header, out + M4_UNWRAP_DOMAIN_BYTES);
}

void m4_unwrap_seal_state_init(m4_unwrap_seal_state_t *state)
{
    if (state == NULL) {
        return;
    }
    memset(state, 0, sizeof(*state));
}

static bool nonce_is_zero(const uint8_t nonce[M4_UNWRAP_NONCE_BYTES])
{
    size_t i;

    for (i = 0; i < M4_UNWRAP_NONCE_BYTES; i++) {
        if (nonce[i] != 0) {
            return false;
        }
    }
    return true;
}

bool m4_unwrap_seal(const m4_unwrap_aead_t *aead, const uint8_t kwrap[32],
                    m4_unwrap_seal_state_t *state, const uint8_t *plain,
                    size_t plain_len, uint8_t *out, size_t out_cap,
                    size_t *out_stored_len, m4_unwrap_header_t *header)
{
    m4_unwrap_header_t local;
    uint8_t aad[M4_UNWRAP_AAD_BYTES];
    size_t l_blob;
    size_t l_stored;
    unsigned attempt;

    if (header == NULL) {
        header = &local;
    }
    memset(header, 0, sizeof(*header));
    if (out_stored_len != NULL) {
        *out_stored_len = 0;
    }
    if (aead == NULL || aead->seal == NULL || aead->random == NULL ||
        state == NULL || plain == NULL || out == NULL ||
        out_stored_len == NULL) {
        return false;
    }
    if (plain_len < M4_UNWRAP_MIN_CIPHERTEXT ||
        plain_len > M4_UNWRAP_MAX_CIPHERTEXT) {
        return false;
    }
    if (state->seals >= M4_UNWRAP_MAX_SEALS) {
        return false;
    }

    memset(header, 0, sizeof(*header));
    header->magic[0] = M4_UNWRAP_MAGIC0;
    header->magic[1] = M4_UNWRAP_MAGIC1;
    header->magic[2] = M4_UNWRAP_MAGIC2;
    header->magic[3] = M4_UNWRAP_MAGIC3;
    header->format_version = M4_UNWRAP_FORMAT_VERSION;
    header->device_key_generation = M4_UNWRAP_DEVICE_KEY_GENERATION;
    header->key_algorithm = M4_UNWRAP_KEY_ALGORITHM_RSA3072_PKCS8;
    header->flags = 0;
    header->reserved = 0;
    header->ciphertext_len = (uint32_t)plain_len;

    // Draw a fresh nonce. Reject all-zero and a repeat of the previous seal.
    for (attempt = 0; attempt < 8u; attempt++) {
        if (!aead->random(aead->ctx, header->nonce, M4_UNWRAP_NONCE_BYTES)) {
            return false;
        }
        if (nonce_is_zero(header->nonce)) {
            continue;
        }
        if (state->have_last_nonce &&
            memcmp(header->nonce, state->last_nonce,
                   M4_UNWRAP_NONCE_BYTES) == 0) {
            continue;
        }
        break;
    }
    if (attempt == 8u) {
        return false;
    }

    if (!m4_unwrap_layout(header, &l_blob, &l_stored)) {
        return false;
    }
    if (out_cap < l_stored) {
        return false;
    }

    memset(out, 0, l_stored);
    m4_unwrap_header_encode(header, out);
    m4_unwrap_build_aad(header, aad);
    if (!aead->seal(aead->ctx, kwrap, header->nonce, aad, sizeof(aad), plain,
                    plain_len, out + M4_UNWRAP_HEADER_BYTES,
                    out + M4_UNWRAP_HEADER_BYTES + plain_len)) {
        memset(out, 0, l_stored);
        memset(aad, 0, sizeof(aad));
        return false;
    }
    // out[l_blob, l_stored) stays zero: the storage padding is not
    // authenticated.
    state->seals++;
    memcpy(state->last_nonce, header->nonce, M4_UNWRAP_NONCE_BYTES);
    state->have_last_nonce = true;
    *out_stored_len = l_stored;
    memset(aad, 0, sizeof(aad));
    return true;
}

bool m4_unwrap_open(const m4_unwrap_aead_t *aead, const uint8_t kwrap[32],
                    const uint8_t *stored, size_t stored_len,
                    size_t partition_size, const uint8_t *raw_tail,
                    size_t raw_tail_len, uint8_t *plain, size_t plain_cap,
                    size_t *plain_len, m4_unwrap_header_t *header)
{
    m4_unwrap_header_t local;
    uint8_t aad[M4_UNWRAP_AAD_BYTES];
    size_t l_blob;
    size_t l_stored;
    size_t i;
    const char *why = NULL;

    if (header == NULL) {
        header = &local;
    }
    memset(header, 0, sizeof(*header));
    if (plain_len != NULL) {
        *plain_len = 0;
    }
    if (aead == NULL || aead->open == NULL || stored == NULL ||
        plain == NULL || plain_len == NULL) {
        if (plain != NULL && plain_cap > 0) {
            memset(plain, 0, plain_cap);
        }
        return false;
    }
    if (stored_len < M4_UNWRAP_HEADER_BYTES) {
        memset(plain, 0, plain_cap);
        return false;
    }
    if (!m4_unwrap_header_decode(stored, header) ||
        !m4_unwrap_header_validate(header, M4_UNWRAP_DEVICE_KEY_GENERATION,
                                   &why)) {
        memset(plain, 0, plain_cap);
        return false;
    }
    if (!m4_unwrap_layout(header, &l_blob, &l_stored)) {
        memset(plain, 0, plain_cap);
        return false;
    }
    if (stored_len != l_stored) {
        memset(plain, 0, plain_cap);
        return false;
    }
    if (partition_size < l_stored || raw_tail_len != partition_size - l_stored ||
        (raw_tail_len > 0 && raw_tail == NULL)) {
        memset(plain, 0, plain_cap);
        return false;
    }
    if (plain_cap < header->ciphertext_len) {
        memset(plain, 0, plain_cap);
        return false;
    }
    for (i = l_blob; i < l_stored; i++) {
        if (stored[i] != 0) {
            memset(plain, 0, plain_cap);
            return false;
        }
    }
    for (i = 0; i < raw_tail_len; i++) {
        if (raw_tail[i] != 0xFFu) {
            memset(plain, 0, plain_cap);
            return false;
        }
    }

    m4_unwrap_build_aad(header, aad);
    if (!aead->open(aead->ctx, kwrap, header->nonce, aad, sizeof(aad),
                    stored + M4_UNWRAP_HEADER_BYTES,
                    header->ciphertext_len,
                    stored + M4_UNWRAP_HEADER_BYTES +
                        header->ciphertext_len,
                    plain)) {
        memset(plain, 0, plain_cap);
        memset(aad, 0, sizeof(aad));
        return false;
    }
    *plain_len = header->ciphertext_len;
    memset(aad, 0, sizeof(aad));
    return true;
}

// ---------------------------------------------------------------- DS -------

bool m4_ds_layout(size_t record_bytes, size_t *stored_bytes)
{
    size_t stored;

    if (record_bytes == 0 || record_bytes > M4_DS_PARTITION_BYTES) {
        return false;
    }
    stored = align_up(record_bytes, 16u);
    if (stored > M4_DS_PARTITION_BYTES) {
        return false;
    }
    if (stored_bytes != NULL) {
        *stored_bytes = stored;
    }
    return true;
}

bool m4_ds_validate(const uint8_t *stored, size_t stored_len,
                    size_t record_bytes, size_t partition_size,
                    const uint8_t *raw_tail, size_t raw_tail_len,
                    const char **why)
{
    size_t expect;
    size_t i;

    if (why != NULL) {
        *why = NULL;
    }
    if (stored == NULL || !m4_ds_layout(record_bytes, &expect)) {
        if (why != NULL) {
            *why = "record size is invalid";
        }
        return false;
    }
    if (stored_len != expect) {
        if (why != NULL) {
            *why = "stored length is not the aligned record size";
        }
        return false;
    }
    if (partition_size < stored_len || raw_tail_len != partition_size - stored_len ||
        (raw_tail_len > 0 && raw_tail == NULL)) {
        if (why != NULL) {
            *why = "tail length does not match the partition";
        }
        return false;
    }
    for (i = record_bytes; i < stored_len; i++) {
        if (stored[i] != 0) {
            if (why != NULL) {
                *why = "DS padding is not zero";
            }
            return false;
        }
    }
    for (i = 0; i < raw_tail_len; i++) {
        if (raw_tail[i] != 0xFFu) {
            if (why != NULL) {
                *why = "DS partition tail is not erased";
            }
            return false;
        }
    }
    return true;
}
