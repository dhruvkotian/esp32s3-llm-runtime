// SPDX-License-Identifier: GPL-3.0-only
// H4.3 full-record AES-256-GCM known-answer probe.
//
// The host fixture normally uses a deterministic stand-in AEAD. This probe
// supplies a real AES-256-GCM implementation through OpenSSL so the full
// seal/open path is exercised: header encoding, AAD construction, ciphertext,
// tag and the zeroed storage padding. It is host-only reference crypto, not
// the device adapter (mbedTLS) and not an eFuse or hardware result.
//
// The shell gate independently reproduces the same seal with Python
// `cryptography` and compares the whole record byte for byte.

#include <openssl/evp.h>

#include <stdio.h>
#include <string.h>

#include "m4_unwrap.h"

static bool all_zero(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (data[i] != 0u) {
            return false;
        }
    }
    return true;
}

static bool gcm_seal(void *ctx, const uint8_t key[32],
                     const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                     const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                     size_t plain_len, uint8_t *cipher,
                     uint8_t tag[M4_UNWRAP_TAG_BYTES])
{
    (void)ctx;
    bool ok = false;
    int len = 0;
    int total = 0;
    EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();

    if (evp == NULL) {
        return false;
    }
    if (EVP_EncryptInit_ex(evp, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_SET_IVLEN,
                            M4_UNWRAP_NONCE_BYTES, NULL) != 1 ||
        EVP_EncryptInit_ex(evp, NULL, NULL, key, nonce) != 1 ||
        EVP_EncryptUpdate(evp, NULL, &len, aad, (int)aad_len) != 1 ||
        EVP_EncryptUpdate(evp, cipher, &len, plain, (int)plain_len) != 1) {
        goto done;
    }
    total = len;
    if (EVP_EncryptFinal_ex(evp, cipher + total, &len) != 1) {
        goto done;
    }
    total += len;
    if ((size_t)total != plain_len ||
        EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_GET_TAG, M4_UNWRAP_TAG_BYTES,
                            tag) != 1) {
        goto done;
    }
    ok = true;

done:
    EVP_CIPHER_CTX_free(evp);
    return ok;
}

static bool gcm_open(void *ctx, const uint8_t key[32],
                     const uint8_t nonce[M4_UNWRAP_NONCE_BYTES],
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *cipher, size_t cipher_len,
                     const uint8_t tag[M4_UNWRAP_TAG_BYTES], uint8_t *plain)
{
    (void)ctx;
    bool ok = false;
    int len = 0;
    int total = 0;
    uint8_t tag_copy[M4_UNWRAP_TAG_BYTES];
    EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();

    memcpy(tag_copy, tag, sizeof(tag_copy));
    if (evp == NULL) {
        return false;
    }
    if (EVP_DecryptInit_ex(evp, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_SET_IVLEN,
                            M4_UNWRAP_NONCE_BYTES, NULL) != 1 ||
        EVP_DecryptInit_ex(evp, NULL, NULL, key, nonce) != 1 ||
        EVP_DecryptUpdate(evp, NULL, &len, aad, (int)aad_len) != 1 ||
        EVP_DecryptUpdate(evp, plain, &len, cipher, (int)cipher_len) != 1) {
        goto done;
    }
    total = len;
    if (EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_SET_TAG, M4_UNWRAP_TAG_BYTES,
                            tag_copy) != 1 ||
        EVP_DecryptFinal_ex(evp, plain + total, &len) != 1) {
        goto done;
    }
    total += len;
    ok = ((size_t)total == cipher_len);

done:
    if (!ok) {
        memset(plain, 0, cipher_len);
    }
    memset(tag_copy, 0, sizeof(tag_copy));
    EVP_CIPHER_CTX_free(evp);
    return ok;
}

static bool det_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    for (size_t i = 0; i < len; i++) {
        out[i] = (uint8_t)i;
    }
    return true;
}

static void print_hex(const char *label, const uint8_t *data, size_t len)
{
    static const char digits[] = "0123456789abcdef";

    printf("%s", label);
    for (size_t i = 0; i < len; i++) {
        printf("%c%c", digits[data[i] >> 4], digits[data[i] & 0x0Fu]);
    }
    printf("\n");
}

static bool open_fails(const m4_unwrap_aead_t *aead, const uint8_t key[32],
                       const uint8_t *stored, size_t stored_len,
                       uint8_t *plain, size_t plain_cap)
{
    size_t out_len = 0;
    m4_unwrap_header_t header;

    memset(plain, 0xA5, plain_cap);
    if (m4_unwrap_open(aead, key, stored, stored_len,
                       M4_UNWRAP_PARTITION_BYTES,
                       stored + stored_len,
                       M4_UNWRAP_PARTITION_BYTES - stored_len, plain,
                       plain_cap, &out_len, &header)) {
        return false;
    }
    return all_zero(plain, plain_cap);
}

int main(void)
{
    static const m4_unwrap_aead_t aead = {
        .ctx = NULL,
        .seal = gcm_seal,
        .open = gcm_open,
        .random = det_random,
    };
    uint8_t key[32];
    uint8_t plain[64];
    uint8_t stored[M4_UNWRAP_PARTITION_BYTES];
    uint8_t out[64];
    uint8_t aad[M4_UNWRAP_AAD_BYTES];
    uint8_t bad[M4_UNWRAP_PARTITION_BYTES];
    m4_unwrap_seal_state_t state;
    m4_unwrap_header_t header;
    size_t stored_len = 0;
    size_t out_len = 0;

    for (size_t i = 0; i < sizeof(key); i++) {
        key[i] = (uint8_t)i;
    }
    for (size_t i = 0; i < sizeof(plain); i++) {
        plain[i] = (uint8_t)((i * 13u + 7u) & 0xFFu);
    }

    memset(stored, 0xFF, sizeof(stored));
    m4_unwrap_seal_state_init(&state);
    if (!m4_unwrap_seal(&aead, key, &state, plain, sizeof(plain), stored,
                        sizeof(stored), &stored_len, &header)) {
        fprintf(stderr, "FAIL  seal\n");
        return 1;
    }
    if (stored_len != 112u) {
        fprintf(stderr, "FAIL  stored length %zu\n", stored_len);
        return 1;
    }
    m4_unwrap_build_aad(&header, aad);
    print_hex("header ", stored, M4_UNWRAP_HEADER_BYTES);
    print_hex("aad ", aad, sizeof(aad));
    print_hex("record ", stored, stored_len);
    print_hex("plain ", plain, sizeof(plain));

    memset(out, 0, sizeof(out));
    if (!m4_unwrap_open(&aead, key, stored, stored_len,
                        M4_UNWRAP_PARTITION_BYTES, stored + stored_len,
                        M4_UNWRAP_PARTITION_BYTES - stored_len, out,
                        sizeof(out), &out_len, &header) ||
        out_len != sizeof(plain) || memcmp(out, plain, sizeof(plain)) != 0) {
        fprintf(stderr, "FAIL  open round trip\n");
        return 1;
    }

    memcpy(bad, stored, stored_len);
    bad[0] ^= 0x01u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  header tamper accepted\n");
        return 1;
    }
    memcpy(bad, stored, stored_len);
    bad[M4_UNWRAP_HEADER_BYTES + 5u] ^= 0x01u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  ciphertext tamper accepted\n");
        return 1;
    }
    memcpy(bad, stored, stored_len);
    bad[M4_UNWRAP_HEADER_BYTES + sizeof(plain)] ^= 0x01u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  tag tamper accepted\n");
        return 1;
    }
    memcpy(bad, stored, stored_len);
    bad[stored_len - 1u] = 0x00u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  nonzero padding accepted\n");
        return 1;
    }
    memcpy(bad, stored, sizeof(stored));
    bad[stored_len] = 0x00u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  non-erased tail accepted\n");
        return 1;
    }
    memcpy(bad, stored, stored_len);
    key[0] ^= 0x80u;
    if (!open_fails(&aead, key, bad, stored_len, out, sizeof(out))) {
        fprintf(stderr, "FAIL  wrong key accepted\n");
        return 1;
    }
    key[0] ^= 0x80u;

    printf("PASS  full record seal/open with OpenSSL AES-256-GCM\n");
    return 0;
}
