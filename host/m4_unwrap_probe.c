// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 host fixture matrix for the D_UNWRAP storage record.
//
// The probe links only the pure record module. It supplies a deterministic
// SHA-256 test AEAD and a scripted RNG. The test AEAD is not AES-GCM: it has
// the same seal/open contract, so the format, AAD, padding, tail and tamper
// rules are exercised without a board. The device adapter maps the same calls
// to mbedTLS AES-256-GCM in a later package.
//
// Usage:
//   m4_unwrap_probe

#include "m4_unwrap.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "secure/rt_sec_format.h"

// --------------------------------------------------------------- harness ---

typedef enum {
    GROUP_HEADER = 0,
    GROUP_LAYOUT,
    GROUP_AAD,
    GROUP_SEAL_OPEN,
    GROUP_TAMPER,
    GROUP_NONCE,
    GROUP_DS,
    GROUP_COUNT
} group_t;

static const char *const group_names[GROUP_COUNT] = {
    "Header encoding and validation",
    "Record layout and alignment",
    "AAD construction",
    "Seal and open round trip",
    "Tamper and trailing-data rejection",
    "Nonce freshness and seal ledger",
    "DS parameter storage",
};

static int checks;
static int failures;
static int group_checks[GROUP_COUNT];
static int group_failures[GROUP_COUNT];
static group_t current_group;

static void begin_group(group_t group)
{
    current_group = group;
}

static void ok(const char *name)
{
    checks++;
    group_checks[current_group]++;
    printf("PASS  %s\n", name);
}

static void bad(const char *name, const char *detail)
{
    checks++;
    failures++;
    group_checks[current_group]++;
    group_failures[current_group]++;
    printf("FAIL  %s", name);
    if (detail != NULL) {
        printf(": %s", detail);
    }
    printf("\n");
}

static void check(bool condition, const char *name, const char *detail)
{
    if (condition) {
        ok(name);
    } else {
        bad(name, detail);
    }
}

// ------------------------------------------------------------ test AEAD ----

enum {
    RNG_SEQUENCE = 0,
    RNG_ZERO_FIRST,
    RNG_CONSTANT,
    RNG_ALWAYS_ZERO,
};

typedef struct {
    unsigned rng_mode;
    uint8_t rng_counter;
    bool zero_done;
} test_aead_t;

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static void test_stream(const uint8_t key[32], const uint8_t nonce[12],
                        size_t index, uint8_t out[32])
{
    rt_sec_sha256_t ctx;
    uint8_t counter[4];

    put_be32(counter, (uint32_t)index);
    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, key, 32);
    rt_sec_sha256_update(&ctx, nonce, 12);
    rt_sec_sha256_update(&ctx, "ks", 2);
    rt_sec_sha256_update(&ctx, counter, sizeof(counter));
    rt_sec_sha256_final(&ctx, out);
}

static void test_tag(const uint8_t key[32], const uint8_t nonce[12],
                     const uint8_t *aad, size_t aad_len, const uint8_t *cipher,
                     size_t cipher_len, uint8_t out[M4_UNWRAP_TAG_BYTES])
{
    rt_sec_sha256_t ctx;
    uint8_t full[32];

    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, key, 32);
    rt_sec_sha256_update(&ctx, nonce, 12);
    rt_sec_sha256_update(&ctx, "tag", 3);
    rt_sec_sha256_update(&ctx, aad, aad_len);
    rt_sec_sha256_update(&ctx, cipher, cipher_len);
    rt_sec_sha256_final(&ctx, full);
    memcpy(out, full, M4_UNWRAP_TAG_BYTES);
    memset(full, 0, sizeof(full));
}

static bool test_seal(void *ctx, const uint8_t key[32], const uint8_t nonce[12],
                      const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                      size_t plain_len, uint8_t *cipher,
                      uint8_t tag[M4_UNWRAP_TAG_BYTES])
{
    uint8_t stream[32];
    size_t i;

    (void)ctx;
    for (i = 0; i < plain_len; i++) {
        if (i % 32u == 0) {
            test_stream(key, nonce, i / 32u, stream);
        }
        cipher[i] = (uint8_t)(plain[i] ^ stream[i % 32u]);
    }
    test_tag(key, nonce, aad, aad_len, cipher, plain_len, tag);
    memset(stream, 0, sizeof(stream));
    return true;
}

static bool test_open(void *ctx, const uint8_t key[32], const uint8_t nonce[12],
                      const uint8_t *aad, size_t aad_len, const uint8_t *cipher,
                      size_t cipher_len, const uint8_t tag[M4_UNWRAP_TAG_BYTES],
                      uint8_t *plain)
{
    uint8_t expect[M4_UNWRAP_TAG_BYTES];
    uint8_t stream[32];
    size_t i;

    (void)ctx;
    test_tag(key, nonce, aad, aad_len, cipher, cipher_len, expect);
    if (!rt_sec_ct_equal(expect, tag, M4_UNWRAP_TAG_BYTES)) {
        memset(expect, 0, sizeof(expect));
        return false;
    }
    for (i = 0; i < cipher_len; i++) {
        if (i % 32u == 0) {
            test_stream(key, nonce, i / 32u, stream);
        }
        plain[i] = (uint8_t)(cipher[i] ^ stream[i % 32u]);
    }
    memset(expect, 0, sizeof(expect));
    memset(stream, 0, sizeof(stream));
    return true;
}

static bool test_random(void *ctx, uint8_t *out, size_t len)
{
    test_aead_t *aead = (test_aead_t *)ctx;
    size_t i;

    if (aead->rng_mode == RNG_ALWAYS_ZERO) {
        memset(out, 0, len);
        return true;
    }
    if (aead->rng_mode == RNG_ZERO_FIRST && !aead->zero_done) {
        aead->zero_done = true;
        memset(out, 0, len);
        return true;
    }
    if (aead->rng_mode == RNG_CONSTANT) {
        for (i = 0; i < len; i++) {
            out[i] = 0x5Au;
        }
        return true;
    }
    aead->rng_counter++;
    for (i = 0; i < len; i++) {
        out[i] = (uint8_t)(aead->rng_counter + i + 1u);
    }
    return true;
}

static m4_unwrap_aead_t test_aead_ops(test_aead_t *aead, unsigned mode)
{
    m4_unwrap_aead_t ops;

    memset(aead, 0, sizeof(*aead));
    aead->rng_mode = mode;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = aead;
    ops.seal = test_seal;
    ops.open = test_open;
    ops.random = test_random;
    return ops;
}

static void fill_key(uint8_t key[32], uint8_t seed)
{
    size_t i;

    for (i = 0; i < 32; i++) {
        key[i] = (uint8_t)(seed + i);
    }
}

static void fill_plain(uint8_t *plain, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        plain[i] = (uint8_t)((i * 13u + 7u) & 0xFFu);
    }
}

static bool all_zero(const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        if (data[i] != 0) {
            return false;
        }
    }
    return true;
}

// Build a full 4096-byte partition image: the stored record then 0xFF.
static void build_partition(const uint8_t *stored, size_t stored_len,
                            uint8_t *partition)
{
    memset(partition, 0xFF, M4_UNWRAP_PARTITION_BYTES);
    memcpy(partition, stored, stored_len);
}

// --------------------------------------------------------------- header ----

static m4_unwrap_header_t sample_header(void)
{
    m4_unwrap_header_t header;
    size_t i;

    memset(&header, 0, sizeof(header));
    header.magic[0] = M4_UNWRAP_MAGIC0;
    header.magic[1] = M4_UNWRAP_MAGIC1;
    header.magic[2] = M4_UNWRAP_MAGIC2;
    header.magic[3] = M4_UNWRAP_MAGIC3;
    header.format_version = M4_UNWRAP_FORMAT_VERSION;
    header.device_key_generation = M4_UNWRAP_DEVICE_KEY_GENERATION;
    header.key_algorithm = M4_UNWRAP_KEY_ALGORITHM_RSA3072_PKCS8;
    header.flags = 0;
    header.reserved = 0;
    header.ciphertext_len = 64;
    for (i = 0; i < M4_UNWRAP_NONCE_BYTES; i++) {
        header.nonce[i] = (uint8_t)(0x10u + i);
    }
    return header;
}

static void group_header(void)
{
    m4_unwrap_header_t header = sample_header();
    m4_unwrap_header_t decoded;
    uint8_t raw[M4_UNWRAP_HEADER_BYTES];
    const char *why = NULL;

    begin_group(GROUP_HEADER);

    m4_unwrap_header_encode(&header, raw);
    check(memcmp(raw, "M4UB", 4) == 0, "magic is M4UB", NULL);
    check(raw[4] == 0 && raw[5] == 1, "format_version is big-endian 1", NULL);
    check(raw[6] == 0 && raw[7] == 1, "generation is big-endian 1", NULL);
    check(raw[8] == 1, "key_algorithm is 1", NULL);
    check(raw[9] == 0, "flags is 0", NULL);
    check(raw[10] == 0x10, "nonce starts at offset 10", NULL);
    check(raw[24] == 0 && raw[27] == 64, "ciphertext_len is big-endian", NULL);

    check(m4_unwrap_header_decode(raw, &decoded), "header decodes", NULL);
    check(memcmp(&header, &decoded, sizeof(header)) == 0,
          "header round trips", NULL);
    check(m4_unwrap_header_validate(&decoded, 1, &why), "baseline validates",
          why);

    check(!m4_unwrap_header_validate(&decoded, 2, &why),
          "wrong expected generation fails", NULL);

    {
        m4_unwrap_header_t h = decoded;
        h.format_version = 2;
        check(!m4_unwrap_header_validate(&h, 1, &why),
              "unknown format version fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.device_key_generation = 2;
        check(!m4_unwrap_header_validate(&h, 2, &why),
              "unsupported generation fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.key_algorithm = 2;
        check(!m4_unwrap_header_validate(&h, 1, &why),
              "unknown algorithm fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.flags = 1;
        check(!m4_unwrap_header_validate(&h, 1, &why), "nonzero flags fails",
              NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.reserved = 1;
        check(!m4_unwrap_header_validate(&h, 1, &why),
              "nonzero reserved fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.ciphertext_len = 0;
        check(!m4_unwrap_header_validate(&h, 1, &why),
              "zero ciphertext_len fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.ciphertext_len = 2049;
        check(!m4_unwrap_header_validate(&h, 1, &why),
              "ciphertext_len above 2048 fails", NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        memset(h.nonce, 0, sizeof(h.nonce));
        check(!m4_unwrap_header_validate(&h, 1, &why), "all-zero nonce fails",
              NULL);
    }
    {
        m4_unwrap_header_t h = decoded;
        h.magic[0] = 'X';
        check(!m4_unwrap_header_validate(&h, 1, &why), "bad magic fails", NULL);
    }
    check(!m4_unwrap_header_validate(NULL, 1, &why),
          "missing header fails", NULL);
}

// --------------------------------------------------------------- layout ----

static void group_layout(void)
{
    m4_unwrap_header_t header = sample_header();
    size_t l_blob;
    size_t l_stored;

    begin_group(GROUP_LAYOUT);

    header.ciphertext_len = 1;
    check(m4_unwrap_layout(&header, &l_blob, &l_stored), "ct=1 layout", NULL);
    check(l_blob == 28 + 1 + 16, "ct=1 L_blob is 45", NULL);
    check(l_stored == 48, "ct=1 L_stored is 48", NULL);

    header.ciphertext_len = 2048;
    check(m4_unwrap_layout(&header, &l_blob, &l_stored), "ct=2048 layout",
          NULL);
    check(l_blob == 2092, "ct=2048 L_blob is 2092", NULL);
    check(l_stored == M4_UNWRAP_MAX_STORED_BYTES,
          "ct=2048 L_stored is 2096", NULL);
    check(l_stored <= M4_UNWRAP_PARTITION_BYTES,
          "the max record fits the 4096-byte partition", NULL);

    header.ciphertext_len = 2049;
    check(!m4_unwrap_layout(&header, &l_blob, &l_stored),
          "ct=2049 layout fails", NULL);

    header.ciphertext_len = 0;
    check(!m4_unwrap_layout(&header, &l_blob, &l_stored), "ct=0 layout fails",
          NULL);
    check(!m4_unwrap_layout(NULL, &l_blob, &l_stored), "NULL layout fails",
          NULL);
}

// ------------------------------------------------------------------ AAD ----

static void group_aad(void)
{
    m4_unwrap_header_t header = sample_header();
    m4_unwrap_header_t other = header;
    uint8_t aad[M4_UNWRAP_AAD_BYTES];
    uint8_t aad2[M4_UNWRAP_AAD_BYTES];
    size_t i;

    begin_group(GROUP_AAD);

    check(M4_UNWRAP_DOMAIN_BYTES == 19, "domain is 19 bytes", NULL);
    check(M4_UNWRAP_AAD_BYTES == 47, "AAD is 47 bytes", NULL);

    m4_unwrap_build_aad(&header, aad);
    check(memcmp(aad, M4_UNWRAP_DOMAIN, M4_UNWRAP_DOMAIN_BYTES) == 0,
          "AAD starts with the domain string", NULL);
    {
        uint8_t header_bytes[M4_UNWRAP_HEADER_BYTES];
        m4_unwrap_header_encode(&header, header_bytes);
        check(memcmp(aad + M4_UNWRAP_DOMAIN_BYTES, header_bytes,
                     M4_UNWRAP_HEADER_BYTES) == 0,
              "AAD carries the encoded header", NULL);
    }

    other.nonce[0] ^= 0x01u;
    m4_unwrap_build_aad(&other, aad2);
    for (i = 0; i < M4_UNWRAP_AAD_BYTES; i++) {
        if (aad[i] != aad2[i]) {
            break;
        }
    }
    check(i < M4_UNWRAP_AAD_BYTES, "a header change changes the AAD", NULL);

    other = header;
    other.ciphertext_len = 65;
    m4_unwrap_build_aad(&other, aad2);
    check(memcmp(aad, aad2, M4_UNWRAP_AAD_BYTES) != 0,
          "a length change changes the AAD", NULL);
}

// ------------------------------------------------------------ seal/open ----

typedef struct {
    uint8_t record[M4_UNWRAP_MAX_STORED_BYTES];
    size_t stored_len;
    uint8_t partition[M4_UNWRAP_PARTITION_BYTES];
    m4_unwrap_header_t header;
    uint8_t plain[256];
    size_t plain_len;
    uint8_t key[32];
} fixture_t;

static bool seal_fixture(test_aead_t *aead_ctx, m4_unwrap_aead_t *aead,
                         m4_unwrap_seal_state_t *state, fixture_t *fx,
                         size_t plain_len)
{
    fx->plain_len = plain_len;
    fill_key(fx->key, 0x30u);
    fill_plain(fx->plain, plain_len);
    m4_unwrap_seal_state_init(state);
    if (!m4_unwrap_seal(aead, fx->key, state, fx->plain, plain_len, fx->record,
                        sizeof(fx->record), &fx->stored_len, &fx->header)) {
        return false;
    }
    build_partition(fx->record, fx->stored_len, fx->partition);
    (void)aead_ctx;
    return true;
}

static bool open_fixture(m4_unwrap_aead_t *aead, fixture_t *fx,
                         uint8_t *out, size_t out_cap, size_t *out_len)
{
    return m4_unwrap_open(aead, fx->key, fx->partition, fx->stored_len,
                          M4_UNWRAP_PARTITION_BYTES,
                          fx->partition + fx->stored_len,
                          M4_UNWRAP_PARTITION_BYTES - fx->stored_len, out,
                          out_cap, out_len, &fx->header);
}

static void group_seal_open(void)
{
    test_aead_t aead_ctx;
    m4_unwrap_aead_t aead = test_aead_ops(&aead_ctx, RNG_SEQUENCE);
    m4_unwrap_seal_state_t state;
    fixture_t fx;
    uint8_t out[256];
    size_t out_len = 0;
    size_t i;

    begin_group(GROUP_SEAL_OPEN);

    memset(&fx, 0, sizeof(fx));
    check(seal_fixture(&aead_ctx, &aead, &state, &fx, 128),
          "seal a 128-byte plaintext", NULL);
    check(fx.header.ciphertext_len == 128, "header records the length", NULL);
    check(memcmp(fx.header.magic, "M4UB", 4) == 0, "sealed magic is M4UB",
          NULL);
    check(fx.header.format_version == 1, "sealed format is 1", NULL);
    check(fx.header.device_key_generation == 1, "sealed generation is 1", NULL);
    check(fx.stored_len == 176, "128-byte record stores 176 bytes", NULL);
    check(state.seals == 1, "the seal ledger counts one seal", NULL);
    check(state.have_last_nonce, "the seal ledger keeps the nonce", NULL);

    for (i = 172; i < 176; i++) {
        if (fx.record[i] != 0) {
            break;
        }
    }
    check(i == 176, "storage padding is zero", NULL);
    for (i = fx.stored_len; i < M4_UNWRAP_PARTITION_BYTES; i++) {
        if (fx.partition[i] != 0xFF) {
            break;
        }
    }
    check(i == M4_UNWRAP_PARTITION_BYTES, "partition tail is erased", NULL);

    memset(out, 0, sizeof(out));
    check(open_fixture(&aead, &fx, out, sizeof(out), &out_len),
          "open the sealed record", NULL);
    check(out_len == 128, "open returns the plaintext length", NULL);
    check(memcmp(out, fx.plain, 128) == 0, "open returns the plaintext", NULL);

    // A sealed record is deterministic for this test AEAD and nonce, so a
    // second seal changes only the nonce.
    {
        fixture_t again;
        m4_unwrap_seal_state_t state2;

        memset(&again, 0, sizeof(again));
        check(seal_fixture(&aead_ctx, &aead, &state2, &again, 128),
              "seal a second record", NULL);
        check(memcmp(again.header.nonce, fx.header.nonce,
                     M4_UNWRAP_NONCE_BYTES) != 0,
              "a second seal uses a fresh nonce", NULL);
    }
}

// --------------------------------------------------------------- tamper ----

static void group_tamper(void)
{
    test_aead_t aead_ctx;
    m4_unwrap_aead_t aead = test_aead_ops(&aead_ctx, RNG_SEQUENCE);
    m4_unwrap_seal_state_t state;
    fixture_t fx;
    uint8_t out[256];
    size_t out_len = 0;
    size_t l_blob = 172;

    begin_group(GROUP_TAMPER);

    memset(&fx, 0, sizeof(fx));
    check(seal_fixture(&aead_ctx, &aead, &state, &fx, 128),
          "seal a tamper fixture", NULL);

    // Wrong key.
    {
        fixture_t bad = fx;
        bad.key[0] ^= 0x80u;
        memset(out, 0xA5, sizeof(out));
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a wrong K_wrap fails", NULL);
        check(all_zero(out, sizeof(out)),
              "a wrong K_wrap zeroes the whole output capacity", NULL);
    }

    // A header failure before decryption must also zero the whole capacity.
    {
        fixture_t bad = fx;
        bad.partition[0] ^= 0x01u;
        memset(out, 0xA5, sizeof(out));
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a header failure fails before decryption", NULL);
        check(all_zero(out, sizeof(out)),
              "a header failure zeroes the whole output capacity", NULL);
    }

    // A tag failure must leave no plaintext anywhere in the capacity.
    {
        fixture_t bad = fx;
        bad.partition[M4_UNWRAP_HEADER_BYTES + 128 + 5] ^= 0x01u;
        memset(out, 0xA5, sizeof(out));
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a tag failure fails", NULL);
        check(all_zero(out, sizeof(out)),
              "a tag failure zeroes the whole output capacity", NULL);
    }

    // Header tamper.
    {
        fixture_t bad = fx;
        bad.partition[0] ^= 0x01u;
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a magic change fails", NULL);
    }
    {
        fixture_t bad = fx;
        bad.partition[10] ^= 0x01u; // nonce, still a valid header
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a nonce change fails the tag", NULL);
    }
    {
        fixture_t bad = fx;
        bad.partition[24] = 0;
        bad.partition[25] = 0;
        bad.partition[26] = 0x01u;
        bad.partition[27] = 0x00u; // 256 instead of 128
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a length change fails", NULL);
    }
    {
        fixture_t bad = fx;
        bad.partition[9] = 0x01u; // flags
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a flags change fails", NULL);
    }

    // Ciphertext and tag tamper.
    {
        fixture_t bad = fx;
        bad.partition[M4_UNWRAP_HEADER_BYTES + 3] ^= 0x01u;
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a ciphertext change fails the tag", NULL);
    }
    {
        fixture_t bad = fx;
        bad.partition[M4_UNWRAP_HEADER_BYTES + 128 + 5] ^= 0x01u;
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a tag change fails", NULL);
    }

    // Padding and trailing data.
    {
        fixture_t bad = fx;
        bad.partition[l_blob] = 0x01u;
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "nonzero padding fails", NULL);
    }
    {
        fixture_t bad = fx;
        bad.partition[bad.stored_len] = 0x00u;
        check(!open_fixture(&aead, &bad, out, sizeof(out), &out_len),
              "a non-erased tail fails", NULL);
    }
    {
        fixture_t bad = fx;
        uint8_t tail[1] = {0x00};
        check(!m4_unwrap_open(&aead, bad.key, bad.partition,
                              bad.stored_len - 1, M4_UNWRAP_PARTITION_BYTES,
                              tail, 1, out, sizeof(out), &out_len, &bad.header),
              "a short stored record fails", NULL);
    }
    {
        fixture_t bad = fx;
        check(!m4_unwrap_open(&aead, bad.key, bad.partition, bad.stored_len,
                              M4_UNWRAP_PARTITION_BYTES,
                              bad.partition + bad.stored_len,
                              M4_UNWRAP_PARTITION_BYTES - bad.stored_len + 1,
                              out, sizeof(out), &out_len, &bad.header),
              "a tail length mismatch fails", NULL);
    }
    {
        fixture_t bad = fx;
        uint8_t small[64];
        memset(small, 0xA5, sizeof(small));
        check(!m4_unwrap_open(&aead, bad.key, bad.partition, bad.stored_len,
                              M4_UNWRAP_PARTITION_BYTES,
                              bad.partition + bad.stored_len,
                              M4_UNWRAP_PARTITION_BYTES - bad.stored_len,
                              small, sizeof(small), &out_len, &bad.header),
              "an undersized output buffer fails", NULL);
        check(all_zero(small, sizeof(small)),
              "an undersized buffer is zeroed without overrun", NULL);
    }

    // A seal whose output buffer is too small must not write a record.
    {
        fixture_t bad;
        m4_unwrap_seal_state_t state2;
        size_t stored = 0;

        memset(&bad, 0, sizeof(bad));
        fill_plain(bad.plain, 128);
        fill_key(bad.key, 0x30u);
        m4_unwrap_seal_state_init(&state2);
        check(!m4_unwrap_seal(&aead, bad.key, &state2, bad.plain, 128,
                              bad.record, 175, &stored, &bad.header),
              "an undersized seal buffer fails", NULL);
        check(stored == 0, "a failed seal reports no stored length", NULL);
        check(state2.seals == 0, "a failed seal does not count", NULL);
    }
}

// ---------------------------------------------------------------- nonce ----

static void group_nonce(void)
{
    test_aead_t aead_ctx;
    m4_unwrap_aead_t aead;
    m4_unwrap_seal_state_t state;
    fixture_t fx;

    begin_group(GROUP_NONCE);

    // A zero draw is rejected and redrawn.
    aead = test_aead_ops(&aead_ctx, RNG_ZERO_FIRST);
    memset(&fx, 0, sizeof(fx));
    check(seal_fixture(&aead_ctx, &aead, &state, &fx, 64),
          "a zero first draw is redrawn", NULL);
    check(fx.header.nonce[0] != 0 || fx.header.nonce[1] != 0,
          "the redrawn nonce is not zero", NULL);

    // A constant RNG cannot produce two fresh nonces.
    aead = test_aead_ops(&aead_ctx, RNG_CONSTANT);
    memset(&fx, 0, sizeof(fx));
    check(seal_fixture(&aead_ctx, &aead, &state, &fx, 64),
          "the first constant nonce seals", NULL);
    {
        size_t stored = 0;
        m4_unwrap_header_t header;
        check(!m4_unwrap_seal(&aead, fx.key, &state, fx.plain, 64, fx.record,
                              sizeof(fx.record), &stored, &header),
              "a repeated nonce is refused", NULL);
    }

    // An RNG that only returns zero is refused.
    aead = test_aead_ops(&aead_ctx, RNG_ALWAYS_ZERO);
    memset(&fx, 0, sizeof(fx));
    m4_unwrap_seal_state_init(&state);
    {
        size_t stored = 0;
        m4_unwrap_header_t header;
        fill_plain(fx.plain, 64);
        fill_key(fx.key, 0x30u);
        check(!m4_unwrap_seal(&aead, fx.key, &state, fx.plain, 64, fx.record,
                              sizeof(fx.record), &stored, &header),
              "an all-zero RNG is refused", NULL);
    }

    // The seal ledger stops at 2^20.
    aead = test_aead_ops(&aead_ctx, RNG_SEQUENCE);
    memset(&fx, 0, sizeof(fx));
    fill_key(fx.key, 0x30u);
    fill_plain(fx.plain, 64);
    m4_unwrap_seal_state_init(&state);
    state.seals = M4_UNWRAP_MAX_SEALS;
    {
        size_t stored = 0;
        m4_unwrap_header_t header;
        check(!m4_unwrap_seal(&aead, fx.key, &state, fx.plain, 64, fx.record,
                              sizeof(fx.record), &stored, &header),
              "the seal ledger refuses 2^20 seals", NULL);
    }

    // A zero-length and an oversized plaintext are refused.
    aead = test_aead_ops(&aead_ctx, RNG_SEQUENCE);
    m4_unwrap_seal_state_init(&state);
    {
        size_t stored = 0;
        m4_unwrap_header_t header;
        check(!m4_unwrap_seal(&aead, fx.key, &state, fx.plain, 0, fx.record,
                              sizeof(fx.record), &stored, &header),
              "zero-length plaintext is refused", NULL);
        check(!m4_unwrap_seal(&aead, fx.key, &state, fx.plain,
                              M4_UNWRAP_MAX_CIPHERTEXT + 1, fx.record,
                              sizeof(fx.record), &stored, &header),
              "oversized plaintext is refused", NULL);
    }
}

// ------------------------------------------------------------------- DS ----

static void group_ds(void)
{
    uint8_t record[M4_DS_PARTITION_BYTES];
    uint8_t tail[M4_DS_PARTITION_BYTES];
    size_t stored = 0;
    size_t i;
    const char *why = NULL;

    begin_group(GROUP_DS);

    check(m4_ds_layout(M4_DS_S3_RECORD_BYTES, &stored), "DS 1604 layout",
          NULL);
    check(stored == 1616, "DS 1604 stores 1616 bytes", NULL);
    check(m4_ds_layout(1, &stored) && stored == 16, "DS 1 stores 16 bytes",
          NULL);
    check(m4_ds_layout(4096, &stored) && stored == 4096,
          "DS 4096 stores 4096 bytes", NULL);
    check(!m4_ds_layout(4097, &stored), "DS above the partition fails", NULL);
    check(!m4_ds_layout(0, &stored), "DS zero fails", NULL);

    memset(record, 0, M4_DS_S3_RECORD_BYTES);
    for (i = 0; i < 16; i++) {
        record[M4_DS_S3_RECORD_BYTES + i] = 0;
    }
    memset(tail, 0xFF, sizeof(tail));
    check(m4_ds_validate(record, 1616, M4_DS_S3_RECORD_BYTES,
                         M4_DS_PARTITION_BYTES, tail,
                         M4_DS_PARTITION_BYTES - 1616, &why),
          "a clean DS record validates", why);

    record[M4_DS_S3_RECORD_BYTES] = 0x01u;
    check(!m4_ds_validate(record, 1616, M4_DS_S3_RECORD_BYTES,
                          M4_DS_PARTITION_BYTES, tail,
                          M4_DS_PARTITION_BYTES - 1616, &why),
          "nonzero DS padding fails", NULL);
    record[M4_DS_S3_RECORD_BYTES] = 0;

    tail[0] = 0x00u;
    check(!m4_ds_validate(record, 1616, M4_DS_S3_RECORD_BYTES,
                          M4_DS_PARTITION_BYTES, tail,
                          M4_DS_PARTITION_BYTES - 1616, &why),
          "a non-erased DS tail fails", NULL);
    tail[0] = 0xFFu;

    check(!m4_ds_validate(record, M4_DS_S3_RECORD_BYTES,
                          M4_DS_S3_RECORD_BYTES, M4_DS_PARTITION_BYTES, tail,
                          M4_DS_PARTITION_BYTES - M4_DS_S3_RECORD_BYTES, &why),
          "an unaligned DS stored length fails", NULL);
    check(!m4_ds_validate(record, 1616, M4_DS_S3_RECORD_BYTES,
                          M4_DS_PARTITION_BYTES, tail,
                          M4_DS_PARTITION_BYTES - 1616 + 1, &why),
          "a DS tail length mismatch fails", NULL);
    check(!m4_ds_validate(NULL, 1616, M4_DS_S3_RECORD_BYTES,
                          M4_DS_PARTITION_BYTES, tail,
                          M4_DS_PARTITION_BYTES - 1616, &why),
          "a NULL DS record fails", NULL);
}

// --------------------------------------------------------------- vector ----

// The fixed header used by the AES-256-GCM known-answer check in
// check_m4_unwrap.sh. The nonce is 00..0b and the ciphertext length is 64.
static m4_unwrap_header_t vector_header(void)
{
    m4_unwrap_header_t header = sample_header();
    size_t i;

    header.ciphertext_len = 64;
    for (i = 0; i < M4_UNWRAP_NONCE_BYTES; i++) {
        header.nonce[i] = (uint8_t)i;
    }
    return header;
}

static void print_hex(const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
}

static int emit_vector(void)
{
    m4_unwrap_header_t header = vector_header();
    uint8_t raw[M4_UNWRAP_HEADER_BYTES];
    uint8_t aad[M4_UNWRAP_AAD_BYTES];

    m4_unwrap_header_encode(&header, raw);
    m4_unwrap_build_aad(&header, aad);
    printf("header ");
    print_hex(raw, sizeof(raw));
    printf("\naad ");
    print_hex(aad, sizeof(aad));
    printf("\n");
    return 0;
}

// ------------------------------------------------------------------ main ---

int main(int argc, char **argv)
{
    unsigned i;
    int failed_groups = 0;

    if (argc == 2 && strcmp(argv[1], "--vector") == 0) {
        return emit_vector();
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--vector]\n", argv[0]);
        return 2;
    }

    group_header();
    group_layout();
    group_aad();
    group_seal_open();
    group_tamper();
    group_nonce();
    group_ds();

    printf("\n");
    for (i = 0; i < GROUP_COUNT; i++) {
        const char *verdict = group_failures[i] == 0 ? "PASS" : "FAIL";
        printf("%s  %-42s %3d checks\n", verdict, group_names[i],
               group_checks[i]);
        if (group_failures[i] != 0) {
            failed_groups++;
        }
    }
    printf("\n%d checks, %d failures, %d groups, %d group failures\n", checks,
           failures, (int)GROUP_COUNT, failed_groups);
    return failures == 0 ? 0 : 1;
}
