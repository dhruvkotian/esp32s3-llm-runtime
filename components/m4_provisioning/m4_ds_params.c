// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 DS parameter conversion. Pure C, no hardware dependency.

#include "m4_ds_params.h"

#include <string.h>

#define MAX_BYTES M4_DS_PARAMS_MAX_BYTES
#define MAX_WORDS M4_DS_PARAMS_MAX_WORDS

static void wipe(void *buffer, size_t length)
{
    volatile uint8_t *p = (volatile uint8_t *)buffer;
    while (length-- > 0u) {
        *p++ = 0;
    }
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Little-endian, zero padded to the full operand width.
static void be_to_le(uint8_t *dst, const uint8_t *src_be, size_t src_len)
{
    memset(dst, 0, MAX_BYTES);
    for (size_t i = 0; i < src_len; i++) {
        dst[i] = src_be[src_len - 1u - i];
    }
}

static bool le_ge(const uint8_t *a, const uint8_t *b)
{
    for (size_t i = MAX_BYTES; i-- > 0u;) {
        if (a[i] != b[i]) {
            return a[i] > b[i];
        }
    }
    return true;
}

static bool le_lt(const uint8_t *a, const uint8_t *b)
{
    return !le_ge(a, b);
}

// a -= b, both little-endian. Returns the final borrow.
static unsigned le_sub(uint8_t *a, const uint8_t *b)
{
    unsigned borrow = 0;
    for (size_t i = 0; i < MAX_BYTES; i++) {
        unsigned value = (unsigned)a[i] - (unsigned)b[i] - borrow;
        a[i] = (uint8_t)value;
        borrow = (value >> 8) & 1u;
    }
    return borrow;
}

static m4_ds_params_status_t check_bits(unsigned key_bits, unsigned max_bits)
{
    if (key_bits != 1024u && key_bits != 2048u &&
        key_bits != 3072u && key_bits != 4096u) {
        return M4_DS_PARAMS_ERR_KEY_BITS;
    }
    if (max_bits < key_bits || max_bits % 32u != 0u ||
        max_bits > M4_DS_PARAMS_MAX_BITS) {
        return M4_DS_PARAMS_ERR_WIDTH;
    }
    return M4_DS_PARAMS_OK;
}

static bool le_words_zero(const uint32_t *words, unsigned high_from)
{
    for (unsigned i = high_from; i < MAX_WORDS; i++) {
        if (words[i] != 0u) {
            return false;
        }
    }
    return true;
}

static bool le_words_lt(const uint32_t *a, const uint32_t *b)
{
    for (unsigned i = MAX_WORDS; i-- > 0u;) {
        if (a[i] != b[i]) {
            return a[i] < b[i];
        }
    }
    return false;
}

m4_ds_params_status_t m4_ds_params_from_rsa(const uint8_t *n_be, size_t n_len,
                                            const uint8_t *d_be, size_t d_len,
                                            unsigned key_bits, unsigned max_bits,
                                            m4_ds_params_t *out)
{
    if (out == NULL) {
        return M4_DS_PARAMS_ERR_NULL;
    }
    // The output is zeroed on every failure, including an early parameter
    // rejection, so a caller cannot mistake a stale struct for a result.
    memset(out, 0, sizeof(*out));

    m4_ds_params_status_t status = check_bits(key_bits, max_bits);
    if (status != M4_DS_PARAMS_OK) {
        return status;
    }
    if (n_be == NULL || d_be == NULL) {
        return M4_DS_PARAMS_ERR_NULL;
    }

    const size_t key_bytes = key_bits / 8u;
    const unsigned key_words = key_bits / 32u;

    if (n_len != key_bytes) {
        return M4_DS_PARAMS_ERR_MODULUS_LEN;
    }
    // The modulus must have exactly key_bits bits and be odd. The top bit is
    // what makes key_bits true; the low bit is what makes M_prime exist.
    if ((n_be[0] & 0x80u) == 0u || (n_be[n_len - 1u] & 1u) == 0u) {
        return M4_DS_PARAMS_ERR_MODULUS;
    }
    if (d_len == 0u || d_len > n_len) {
        return M4_DS_PARAMS_ERR_EXPONENT;
    }

    uint8_t n_le[MAX_BYTES];
    uint8_t d_le[MAX_BYTES];
    uint8_t y_le[MAX_BYTES];
    uint8_t rb_le[MAX_BYTES];
    uint8_t acc[MAX_BYTES];

    be_to_le(n_le, n_be, n_len);
    be_to_le(d_le, d_be, d_len);

    // 0 < d < n.
    bool d_zero = true;
    for (size_t i = 0; i < MAX_BYTES; i++) {
        if (d_le[i] != 0u) {
            d_zero = false;
            break;
        }
    }
    if (d_zero || !le_lt(d_le, n_le)) {
        status = M4_DS_PARAMS_ERR_EXPONENT;
        goto cleanup;
    }

    // Y = d.
    memcpy(y_le, d_le, MAX_BYTES);

    // Rb = 2^(2 * key_bits) mod n by repeated modular doubling. The value stays
    // below n, so every step is either a plain subtract or one subtract after
    // an overflow bit that cancels the implicit carry.
    memset(acc, 0, sizeof(acc));
    acc[0] = 1u;
    for (unsigned round = 0; round < 2u * key_bits; round++) {
        unsigned carry = 0;
        for (size_t i = 0; i < MAX_BYTES; i++) {
            unsigned value = ((unsigned)acc[i] << 1) | carry;
            acc[i] = (uint8_t)value;
            carry = (value >> 8) & 1u;
        }
        if (carry != 0u || le_ge(acc, n_le)) {
            (void)le_sub(acc, n_le);
        }
    }
    memcpy(rb_le, acc, MAX_BYTES);

    // M_prime = -n^-1 mod 2^32. Newton iteration on the low word, which is odd,
    // doubles the number of correct low bits each round.
    uint32_t n0 = le32(n_le);
    uint32_t inverse = 1u;
    for (int round = 0; round < 5; round++) {
        inverse *= 2u - n0 * inverse;
    }
    const uint32_t m_prime = (uint32_t)(0u - inverse);

    for (unsigned i = 0; i < MAX_WORDS; i++) {
        const size_t at = (size_t)i * 4u;
        out->y[i] = le32(y_le + at);
        out->m[i] = le32(n_le + at);
        out->rb[i] = le32(rb_le + at);
    }
    out->m_prime = m_prime;
    out->length = key_words - 1u;

    status = m4_ds_params_valid(out, key_bits, max_bits)
                 ? M4_DS_PARAMS_OK
                 : M4_DS_PARAMS_ERR_MODULUS;

cleanup:
    wipe(n_le, sizeof(n_le));
    wipe(d_le, sizeof(d_le));
    wipe(y_le, sizeof(y_le));
    wipe(rb_le, sizeof(rb_le));
    wipe(acc, sizeof(acc));
    if (status != M4_DS_PARAMS_OK) {
        wipe(out, sizeof(*out));
    }
    return status;
}

bool m4_ds_params_valid(const m4_ds_params_t *params, unsigned key_bits,
                        unsigned max_bits)
{
    if (params == NULL || check_bits(key_bits, max_bits) != M4_DS_PARAMS_OK) {
        return false;
    }
    const unsigned key_words = key_bits / 32u;
    if (params->length != key_words - 1u) {
        return false;
    }
    // Operands must not occupy words beyond the declared key width. Padding
    // above the key is permitted only as zero.
    if (!le_words_zero(params->y, key_words) ||
        !le_words_zero(params->m, key_words) ||
        !le_words_zero(params->rb, key_words)) {
        return false;
    }
    // M has key_bits bits and is odd; Y and Rb are in [1, M).
    if ((params->m[key_words - 1u] & 0x80000000u) == 0u ||
        (params->m[0] & 1u) == 0u) {
        return false;
    }
    bool y_zero = true;
    bool rb_zero = true;
    for (unsigned i = 0; i < key_words; i++) {
        if (params->y[i] != 0u) {
            y_zero = false;
        }
        if (params->rb[i] != 0u) {
            rb_zero = false;
        }
    }
    if (y_zero || rb_zero) {
        return false;
    }
    if (!le_words_lt(params->y, params->m) ||
        !le_words_lt(params->rb, params->m)) {
        return false;
    }
    return true;
}

const char *m4_ds_params_status_name(m4_ds_params_status_t status)
{
    switch (status) {
    case M4_DS_PARAMS_OK:
        return "ok";
    case M4_DS_PARAMS_ERR_NULL:
        return "null argument";
    case M4_DS_PARAMS_ERR_KEY_BITS:
        return "unsupported key size";
    case M4_DS_PARAMS_ERR_WIDTH:
        return "operand width too small or too large";
    case M4_DS_PARAMS_ERR_MODULUS_LEN:
        return "modulus length does not match key size";
    case M4_DS_PARAMS_ERR_MODULUS:
        return "modulus is even, misplaced, or inconsistent";
    case M4_DS_PARAMS_ERR_EXPONENT:
        return "private exponent is zero, too long, or not less than modulus";
    }
    return "unknown";
}
