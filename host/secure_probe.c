// SPDX-License-Identifier: GPL-3.0-only
// Host harness for the confidential loader.
//
// It drives the real parser, AAD builder, root logic and reconstruction code
// with a deterministic test-only crypto backend. The device backend is
// exercised by examples/secure_loader on hardware; this gate proves that the
// loader accepts a well-formed package, reconstructs the exact source
// artifact, and fails closed on every structural and cryptographic tamper the
// host can construct without a private key.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"
#include "secure/rt_sec_load.h"
#include "secure/rt_sec_payload.h"
#include "secure/rt_sec_verify.h"

static int g_failures;
static int g_checks;
static int g_substitutions;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("FAIL  ");                                                  \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

// ------------------------------------------------------------- toy crypto ---

static void sha_parts(uint8_t out[32], const void *a, size_t alen,
                      const void *b, size_t blen, const void *c, size_t clen,
                      const void *d, size_t dlen)
{
    rt_sec_sha256_t ctx;
    rt_sec_sha256_init(&ctx);
    if (alen) rt_sec_sha256_update(&ctx, a, alen);
    if (blen) rt_sec_sha256_update(&ctx, b, blen);
    if (clen) rt_sec_sha256_update(&ctx, c, clen);
    if (dlen) rt_sec_sha256_update(&ctx, d, dlen);
    rt_sec_sha256_final(&ctx, out);
}

static int toy_verify(const char *pub_pem, const uint8_t *msg, size_t msg_len,
                      const uint8_t *sig, size_t sig_len,
                      size_t expected_bytes)
{
    if (!pub_pem || strncmp(pub_pem, "TESTPUB", 7) != 0 || !msg || !sig ||
        sig_len != 384 || expected_bytes != 384) {
        return -1;
    }
    uint8_t digest[32];
    sha_parts(digest, "SIG", 3, msg, msg_len, NULL, 0, NULL, 0);
    int rc = memcmp(digest, sig, 32) == 0 ? 0 : -1;
    memset(digest, 0, sizeof(digest));
    return rc;
}

static int toy_unwrap(const char *priv_pem, const uint8_t *env,
                      size_t env_len, uint8_t out[32])
{
    if (!priv_pem || strncmp(priv_pem, "TESTPRIV", 8) != 0 || !env ||
        env_len != 384) {
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        out[i] = (uint8_t)(env[i] ^ 0x5A);
    }
    return 0;
}

static int toy_hkdf(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt,
                    size_t salt_len, const uint8_t *info, size_t info_len,
                    uint8_t out[32])
{
    sha_parts(out, salt, salt_len, ikm, ikm_len, info, info_len, "hkdf", 4);
    return 0;
}

static int toy_hmac(const uint8_t *key, size_t key_len, const uint8_t *a,
                    size_t a_len, const uint8_t *b, size_t b_len,
                    uint8_t out[32])
{
    sha_parts(out, key, key_len, a, a_len, b, b_len, NULL, 0);
    return 0;
}

static int toy_ctr(const uint8_t key[32], const uint8_t counter[16],
                   uint8_t *buf, size_t len)
{
    uint8_t block[32];
    for (size_t base = 0; base < len; base += 32) {
        uint32_t index = (uint32_t)(base / 32);
        uint8_t be[4] = {(uint8_t)(index >> 24), (uint8_t)(index >> 16),
                         (uint8_t)(index >> 8), (uint8_t)index};
        sha_parts(block, key, 32, counter, 16, be, 4, NULL, 0);
        size_t n = len - base;
        if (n > 32) {
            n = 32;
        }
        for (size_t i = 0; i < n; i++) {
            buf[base + i] ^= block[i];
        }
    }
    memset(block, 0, sizeof(block));
    return 0;
}

static const rt_sec_crypto_ops_t TOY_OPS = {
    .verify_pkcs1_sha256 = toy_verify,
    .unwrap_oaep_sha256 = toy_unwrap,
    .hkdf_sha256 = toy_hkdf,
    .hmac_sha256 = toy_hmac,
    .aes256_ctr = toy_ctr,
};

// --------------------------------------------------------------- helpers ----

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)n ? (size_t)n : 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i]) {
            return false;
        }
    }
    return true;
}

typedef struct {
    int rc;
    size_t out_len;
    uint8_t sha[32];
} run_result_t;

// Parse, verify, unwrap, reconstruct artifact 0. The destination is zeroed
// before every run so a failure can be checked for "no plaintext released".
static run_result_t run(const uint8_t *manifest, size_t manifest_len,
                        const uint8_t *payload, size_t payload_len,
                        uint8_t *dst, size_t dst_cap)
{
    run_result_t result = {0};
    memset(dst, 0, dst_cap);
    rt_sec_package_t pkg;
    result.rc = rt_sec_package_parse(manifest, manifest_len, payload_len, &pkg);
    if (result.rc != RT_SEC_OK) {
        return result;
    }
    result.rc = rt_sec_verify_publisher(&pkg, "TESTPUB\n", &TOY_OPS);
    if (result.rc != RT_SEC_OK) {
        rt_sec_package_free(&pkg);
        return result;
    }
    rt_sec_keys_t keys;
    result.rc = rt_sec_keys_open(&keys, &pkg, "TESTPRIV\n", &TOY_OPS);
    if (result.rc != RT_SEC_OK) {
        rt_sec_package_free(&pkg);
        return result;
    }
    rt_sec_payload_t src;
    rt_sec_payload_open_mem(&src, payload, payload_len);
    uint8_t *tile = malloc((size_t)pkg.tile_size + RT_SEC_TAG_BYTES);
    if (!tile) {
        result.rc = RT_SEC_ERR_NOMEM;
    } else {
        result.rc = rt_sec_reconstruct(&pkg, &keys, &TOY_OPS, &src,
                                       RT_SEC_ARTIFACT_M8, dst, dst_cap,
                                       &result.out_len, result.sha, tile,
                                       (size_t)pkg.tile_size + RT_SEC_TAG_BYTES);
        free(tile);
    }
    rt_sec_keys_wipe(&keys);
    rt_sec_package_free(&pkg);
    return result;
}

static void expect_fail(const char *name, const uint8_t *manifest,
                        size_t manifest_len, const uint8_t *payload,
                        size_t payload_len, uint8_t *dst, size_t dst_cap,
                        int want)
{
    run_result_t r = run(manifest, manifest_len, payload, payload_len, dst,
                         dst_cap);
    CHECK(r.rc != RT_SEC_OK, "%s: expected rejection, got %s", name,
          rt_sec_strerror(r.rc));
    if (r.rc != RT_SEC_OK && want != 0) {
        CHECK(r.rc == want, "%s: expected %s, got %s", name,
              rt_sec_strerror(want), rt_sec_strerror(r.rc));
    }
    CHECK(r.out_len == 0, "%s: released %zu plaintext bytes", name,
          r.out_len);
    CHECK(all_zero(dst, dst_cap), "%s: destination is not wiped", name);
}

static void tamper(uint8_t *buf, size_t len, size_t off, uint8_t xor_mask)
{
    if (off < len) {
        buf[off] ^= xor_mask;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s PKG_DIR ORIGINAL_M8\n", argv[0]);
        return 2;
    }
    char manifest_path[512];
    char payload_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin",
             argv[1]);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", argv[1]);

    size_t manifest_len = 0, payload_len = 0, original_len = 0;
    uint8_t *manifest = read_file(manifest_path, &manifest_len);
    uint8_t *payload = read_file(payload_path, &payload_len);
    uint8_t *original = read_file(argv[2], &original_len);
    if (!manifest || !payload || !original) {
        fprintf(stderr, "cannot read fixture files\n");
        return 2;
    }

    size_t dst_cap = original_len + 8192;
    uint8_t *dst = malloc(dst_cap);
    uint8_t *work_m = malloc(manifest_len);
    uint8_t *work_p = malloc(payload_len);
    if (!dst || !work_m || !work_p) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }

    // Happy path.
    run_result_t r = run(manifest, manifest_len, payload, payload_len, dst,
                         dst_cap);
    CHECK(r.rc == RT_SEC_OK, "reconstruct: %s", rt_sec_strerror(r.rc));
    CHECK(r.out_len == original_len, "reconstruct: length %zu != %zu",
          r.out_len, original_len);
    CHECK(r.out_len == original_len && memcmp(dst, original, original_len) == 0,
          "reconstruct: bytes differ from the source artifact");
    uint8_t want_sha[32];
    rt_sec_sha256(original, original_len, want_sha);
    CHECK(memcmp(r.sha, want_sha, 32) == 0, "reconstruct: hash mismatch");

    rt_sec_package_t pkg;
    int prc = rt_sec_package_parse(manifest, manifest_len, payload_len, &pkg);
    CHECK(prc == RT_SEC_OK, "parse: %s", rt_sec_strerror(prc));
    if (prc == RT_SEC_OK) {
        CHECK(pkg.format_version == 2, "parse: format_version");
        CHECK(pkg.entry_count > 1, "parse: entry_count");
        CHECK(pkg.payload_bytes == payload_len, "parse: payload_bytes");
        rt_sec_package_free(&pkg);
    }

    // Structural rejection.
    memcpy(work_m, manifest, manifest_len);
    work_m[0] ^= 0xFF;
    expect_fail("bad magic", work_m, manifest_len, payload, payload_len, dst,
                dst_cap, RT_SEC_ERR_FORMAT);

    memcpy(work_m, manifest, manifest_len);
    work_m[4] = 3;
    work_m[5] = 0;
    expect_fail("bad version", work_m, manifest_len, payload, payload_len, dst,
                dst_cap, RT_SEC_ERR_UNSUPPORTED);

    memcpy(work_m, manifest, manifest_len);
    work_m[6] = 0;
    work_m[7] = 0;
    expect_fail("bad header_bytes", work_m, manifest_len, payload, payload_len,
                dst, dst_cap, RT_SEC_ERR_UNSUPPORTED);

    memcpy(work_m, manifest, manifest_len);
    memset(work_m + 12, 0, 4);
    expect_fail("zero entries", work_m, manifest_len, payload, payload_len, dst,
                dst_cap, RT_SEC_ERR_FORMAT);

    memcpy(work_m, manifest, manifest_len);
    memset(work_m + 20, 0, 4);
    expect_fail("zero tile_size", work_m, manifest_len, payload, payload_len,
                dst, dst_cap, RT_SEC_ERR_FORMAT);

    memcpy(work_m, manifest, manifest_len);
    work_m[120] ^= 1;
    expect_fail("envelope offset", work_m, manifest_len, payload, payload_len,
                dst, dst_cap, RT_SEC_ERR_BOUNDS);

    expect_fail("payload length", manifest, manifest_len, payload,
                payload_len - 1, dst, dst_cap, RT_SEC_ERR_BOUNDS);
    expect_fail("manifest truncation", manifest, manifest_len - 1, payload,
                payload_len, dst, dst_cap, RT_SEC_ERR_BOUNDS);

    // Signed-body tamper: the signature must reject before the envelope is
    // unwrapped or any payload byte is trusted.
    memcpy(work_m, manifest, manifest_len);
    tamper(work_m, manifest_len, 40, 0x01);  // model_id
    expect_fail("model_id tamper", work_m, manifest_len, payload, payload_len,
                dst, dst_cap, RT_SEC_ERR_SIGNATURE);

    memcpy(work_m, manifest, manifest_len);
    tamper(work_m, manifest_len, RT_SEC_HEADER_BYTES + 0, 0x01);  // kind
    expect_fail("entry kind tamper", work_m, manifest_len, payload,
                payload_len, dst, dst_cap, RT_SEC_ERR_SIGNATURE);

    memcpy(work_m, manifest, manifest_len);
    tamper(work_m, manifest_len, RT_SEC_HEADER_BYTES + 50, 0x01);  // root
    expect_fail("entry root tamper", work_m, manifest_len, payload,
                payload_len, dst, dst_cap, RT_SEC_ERR_SIGNATURE);

    memcpy(work_m, manifest, manifest_len);
    tamper(work_m, manifest_len, 88, 0x01);  // package root
    expect_fail("package root tamper", work_m, manifest_len, payload,
                payload_len, dst, dst_cap, RT_SEC_ERR_SIGNATURE);

    memcpy(work_m, manifest, manifest_len);
    tamper(work_m, manifest_len, RT_SEC_HEADER_BYTES + 34, 0x01);  // offset
    expect_fail("entry offset tamper", work_m, manifest_len, payload,
                payload_len, dst, dst_cap, 0);

    // Ciphertext and tag tamper: the signature still covers the manifest, so
    // only the per-tile MAC can catch these. The destination must stay zero.
    memcpy(work_p, payload, payload_len);
    work_p[0] ^= 0x01;
    expect_fail("first ciphertext byte", manifest, manifest_len, work_p,
                payload_len, dst, dst_cap, RT_SEC_ERR_TAG);

    memcpy(work_p, payload, payload_len);
    work_p[payload_len - 1] ^= 0x01;
    expect_fail("last tag byte", manifest, manifest_len, work_p, payload_len,
                dst, dst_cap, RT_SEC_ERR_TAG);

    // Flip a byte late in the payload so earlier tiles were already appended
    // before the failure. The loader must wipe them again.
    memcpy(work_p, payload, payload_len);
    if (payload_len > 64) {
        work_p[payload_len - 64] ^= 0x01;
    }
    expect_fail("late ciphertext byte", manifest, manifest_len, work_p,
                payload_len, dst, dst_cap, RT_SEC_ERR_TAG);

    // Re-label one entry by swapping two equal-length records. The AAD binds
    // layer/tensor/expert/artifact, so the tags must fail.
    prc = rt_sec_package_parse(manifest, manifest_len, payload_len, &pkg);
    if (prc == RT_SEC_OK) {
        int a = -1, b = -1;
        for (uint32_t i = 0; i < pkg.entry_count && b < 0; i++) {
            for (uint32_t j = i + 1; j < pkg.entry_count; j++) {
                if (pkg.entries[i].length == pkg.entries[j].length &&
                    pkg.entries[i].length > 0 &&
                    pkg.entries[i].kind != RT_SEC_KIND_SOURCE &&
                    pkg.entries[j].kind != RT_SEC_KIND_SOURCE) {
                    a = (int)i;
                    b = (int)j;
                    break;
                }
            }
        }
        if (a >= 0 && b >= 0) {
            memcpy(work_p, payload, payload_len);
            uint64_t oa = pkg.entries[a].offset;
            uint64_t ob = pkg.entries[b].offset;
            size_t n = (size_t)pkg.entries[a].length;
            memcpy(work_p + oa, payload + ob, n);
            memcpy(work_p + ob, payload + oa, n);
            expect_fail("entry substitution", manifest, manifest_len, work_p,
                        payload_len, dst, dst_cap, RT_SEC_ERR_TAG);
            g_substitutions++;
        }
        rt_sec_package_free(&pkg);
    }

    CHECK(g_substitutions > 0, "no equal-length entries to substitute");
    printf("%s  %d checks, %d failure(s)\n", g_failures ? "FAIL" : "PASS",
           g_checks, g_failures);
    free(dst);
    free(work_m);
    free(work_p);
    free(manifest);
    free(payload);
    free(original);
    return g_failures ? 1 : 0;
}
