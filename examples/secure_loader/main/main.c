// SPDX-License-Identifier: GPL-3.0-only
// On-device acceptance app for the confidential loader (M1c).
//
// Test 1: read manifest.bin and payload.bin from SD, verify the RSA-3072
//         publisher signature, unwrap the DEK with the device key, verify
//         every tile and root, reconstruct the .m8 into PSRAM, and compare
//         its SHA-256 and bytes with the unencrypted baseline.
// Test 2: tamper with ciphertext, tags, manifest metadata, roots, offsets,
//         lengths and entry labels. Every case must fail before any plaintext
//         is returned, and the destination must stay wiped.
// Test 3: load the reconstructed blob through the existing runtime and
//         compare greedy tokens with the same model loaded unencrypted.
//
// The app prints only PASS, FAIL or SKIPPED as a qualification status.

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>

#include "platform/rt_platform.h"
#include "rt_core.h"
#include "secure/rt_sec_format.h"
#include "secure/rt_sec_load.h"
#include "secure/rt_sec_payload.h"
#include "secure/rt_sec_verify.h"

static const char *TAG = "secure_loader";

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const char *MANIFEST_PATH = "/sdcard/secure/manifest.bin";
static const char *PAYLOAD_PATH = "/sdcard/secure/payload.bin";
static const char *PUBLISHER_PATH = "/sdcard/secure/publisher_pub.pem";
static const char *DEVICE_KEY_PATH = "/sdcard/secure/device_key.pem";
static const char *ORIGINAL_PATH = "/sdcard/secure/original.m8";
static const char *BASELINE_PATH = "/sdcard/models/synthetic48-q8.m8";

static const char *PROMPT = "Once upon a time";
static const int MAX_TOKENS = 16;
static const int MAX_PROMPT_IDS = 128;
static const size_t MAX_MANIFEST = 4u * 1024u * 1024u;
static const size_t MAX_KEY = 8u * 1024u;
static const size_t MAX_MODEL = 512u * 1024u;

static sdmmc_card_t *s_card = NULL;
static int g_failures;

static bool mount_sd(void)
{
    struct stat st;
    if (stat("/sdcard", &st) == 0) {
        return true;
    }
    esp_vfs_fat_sdmmc_mount_config_t mc = {};
    mc.format_if_mount_failed = false;
    mc.max_files = 6;
    mc.allocation_unit_size = 16 * 1024;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = (gpio_num_t)PIN_CLK;
    slot.cmd = (gpio_num_t)PIN_CMD;
    slot.d0 = (gpio_num_t)PIN_D0;
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc,
                                            &s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

static uint8_t *read_file(const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed", path);
        return NULL;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0 ||
        (size_t)sb.st_size > max) {
        ESP_LOGE(TAG, "%s: bad size", path);
        close(fd);
        return NULL;
    }
    size_t n = (size_t)sb.st_size;
    uint8_t *buf = rt_alloc(n + 1, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < n) {
        ssize_t got = read(fd, buf + off, n - off);
        if (got <= 0) {
            rt_free(buf);
            close(fd);
            return NULL;
        }
        off += (size_t)got;
    }
    close(fd);
    buf[n] = 0;
    *len = n;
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

static void hex(const uint8_t *p, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[p[i] >> 4];
        out[i * 2 + 1] = digits[p[i] & 0x0F];
    }
    out[n * 2] = 0;
}

// Parse, verify, unwrap, reconstruct. The destination is zeroed first so a
// failure can be checked for "no plaintext released".
static int secure_run(const uint8_t *manifest, size_t manifest_len,
                      const uint8_t *payload, size_t payload_len,
                      const char *publisher_pem, const char *device_pem,
                      uint8_t *dst, size_t dst_cap, size_t *out_len,
                      uint8_t sha[32])
{
    memset(dst, 0, dst_cap);
    *out_len = 0;
    memset(sha, 0, 32);

    rt_sec_package_t pkg;
    int rc = rt_sec_package_parse(manifest, manifest_len, payload_len, &pkg);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    rc = rt_sec_verify_publisher(&pkg, publisher_pem,
                                 &rt_sec_crypto_mbedtls);
    if (rc != RT_SEC_OK) {
        rt_sec_package_free(&pkg);
        return rc;
    }
    rt_sec_keys_t keys;
    rc = rt_sec_keys_open(&keys, &pkg, device_pem, &rt_sec_crypto_mbedtls);
    if (rc != RT_SEC_OK) {
        rt_sec_package_free(&pkg);
        return rc;
    }
    rt_sec_payload_t src;
    rt_sec_payload_open_mem(&src, payload, payload_len);
    size_t tile_cap = (size_t)pkg.tile_size + RT_SEC_TAG_BYTES;
    uint8_t *tile = rt_alloc(tile_cap, RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (!tile) {
        rc = RT_SEC_ERR_NOMEM;
    } else {
        rc = rt_sec_reconstruct(&pkg, &keys, &rt_sec_crypto_mbedtls, &src,
                                RT_SEC_ARTIFACT_M8, dst, dst_cap, out_len, sha,
                                tile, tile_cap);
        rt_free(tile);
    }
    rt_sec_keys_wipe(&keys);
    rt_sec_package_free(&pkg);
    return rc;
}

static void expect_fail(const char *name, const uint8_t *manifest,
                        size_t manifest_len, const uint8_t *payload,
                        size_t payload_len, const char *publisher_pem,
                        const char *device_pem, uint8_t *dst, size_t dst_cap,
                        int want)
{
    size_t out_len = 0;
    uint8_t sha[32];
    int rc = secure_run(manifest, manifest_len, payload, payload_len,
                        publisher_pem, device_pem, dst, dst_cap, &out_len, sha);
    bool ok = rc != RT_SEC_OK && out_len == 0 && all_zero(dst, dst_cap) &&
              (want == 0 || rc == want);
    if (!ok) {
        g_failures++;
        printf("FAIL  %s rc=%s out=%u wiped=%d\n", name, rt_sec_strerror(rc),
               (unsigned)out_len, all_zero(dst, dst_cap));
    } else {
        printf("PASS  %s (%s)\n", name, rt_sec_strerror(rc));
    }
}

static int generate(rt_core_t *c, const char *prompt, int max_tokens,
                    int *out, int cap)
{
    int ids[MAX_PROMPT_IDS];
    int count = rt_core_encode(c, prompt, 1, ids, MAX_PROMPT_IDS);
    if (count <= 0) {
        return count;
    }
    int start = rt_core_begin_prompt(c, ids, count);
    if (start < 0) {
        return start;
    }
    for (int i = start; i < count; i++) {
        int rc = rt_core_forward(c, ids[i], i, c->llm.logits);
        if (rc != RT_OK) {
            return rc;
        }
    }
    rt_core_end_prompt(c, ids, count);

    int pos = count;
    int produced = 0;
    while (produced < max_tokens && produced < cap && pos < c->ctx) {
        int tok = rt_core_argmax(c->llm.logits, c->llm.vocab_size);
        if (tok < 0) {
            break;
        }
        out[produced++] = tok;
        if (produced >= max_tokens || pos >= c->ctx) {
            break;
        }
        int rc = rt_core_forward(c, tok, pos, c->llm.logits);
        if (rc != RT_OK) {
            return rc;
        }
        pos++;
    }
    return produced;
}

static void print_ids(const char *label, const int *ids, int count)
{
    printf("%s", label);
    for (int i = 0; i < count; i++) {
        printf("%s%d", i ? "," : "", ids[i]);
    }
    printf("\n");
}

void app_main(void)
{
    printf("SECURE_LOADER ready\n");
    fflush(stdout);

    if (!mount_sd()) {
        printf("FAIL  SD mount\n");
        printf("SECURE_LOADER_DONE\n");
        return;
    }

    size_t manifest_len = 0, original_len = 0;
    size_t pub_len = 0, key_len = 0;
    uint8_t *manifest = read_file(MANIFEST_PATH, MAX_MANIFEST, &manifest_len);
    uint8_t *publisher = read_file(PUBLISHER_PATH, MAX_KEY, &pub_len);
    uint8_t *device = read_file(DEVICE_KEY_PATH, MAX_KEY, &key_len);
    uint8_t *original = read_file(ORIGINAL_PATH, MAX_MODEL, &original_len);
    if (!manifest || !publisher || !device || !original) {
        printf("FAIL  fixture files are missing\n");
        printf("SECURE_LOADER_DONE\n");
        return;
    }
    (void)pub_len;
    (void)key_len;

    size_t dst_cap = original_len + 8192;
    uint8_t *dst = rt_alloc(dst_cap, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!dst) {
        printf("FAIL  no PSRAM for reconstruction\n");
        printf("SECURE_LOADER_DONE\n");
        return;
    }

    // ------------------------------------------------------------- Test 1 --
    struct stat payload_stat;
    if (stat(PAYLOAD_PATH, &payload_stat) != 0 || payload_stat.st_size <= 0) {
        printf("FAIL  payload stat\n");
        printf("SECURE_LOADER_DONE\n");
        return;
    }
    rt_sec_package_t pkg;
    int rc = rt_sec_package_parse(manifest, manifest_len,
                                  (uint64_t)payload_stat.st_size, &pkg);
    if (rc != RT_SEC_OK) {
        printf("FAIL  package parse: %s\n", rt_sec_strerror(rc));
        printf("SECURE_LOADER_DONE\n");
        return;
    }

    rc = rt_sec_verify_publisher(&pkg, (const char *)publisher,
                                 &rt_sec_crypto_mbedtls);
    if (rc != RT_SEC_OK) {
        printf("FAIL  publisher signature: %s\n", rt_sec_strerror(rc));
        rt_sec_package_free(&pkg);
        printf("SECURE_LOADER_DONE\n");
        return;
    }
    rt_sec_keys_t keys;
    rc = rt_sec_keys_open(&keys, &pkg, (const char *)device,
                          &rt_sec_crypto_mbedtls);
    if (rc != RT_SEC_OK) {
        printf("FAIL  envelope: %s\n", rt_sec_strerror(rc));
        rt_sec_package_free(&pkg);
        printf("SECURE_LOADER_DONE\n");
        return;
    }
    rt_sec_payload_t payload_file;
    rc = rt_sec_payload_open_file(&payload_file, PAYLOAD_PATH,
                                  pkg.payload_bytes);
    if (rc != RT_SEC_OK) {
        printf("FAIL  payload open: %s\n", rt_sec_strerror(rc));
        rt_sec_keys_wipe(&keys);
        rt_sec_package_free(&pkg);
        printf("SECURE_LOADER_DONE\n");
        return;
    }
    size_t tile_cap = (size_t)pkg.tile_size + RT_SEC_TAG_BYTES;
    uint8_t *tile = rt_alloc(tile_cap, RT_MEM_INTERNAL | RT_MEM_8BIT);
    size_t out_len = 0;
    uint8_t out_sha[32];
    if (!tile) {
        rc = RT_SEC_ERR_NOMEM;
    } else {
        rc = rt_sec_reconstruct(&pkg, &keys, &rt_sec_crypto_mbedtls,
                                &payload_file, RT_SEC_ARTIFACT_M8, dst,
                                dst_cap, &out_len, out_sha, tile, tile_cap);
        rt_free(tile);
    }
    rt_sec_payload_close(&payload_file);
    rt_sec_keys_wipe(&keys);
    rt_sec_package_free(&pkg);

    bool test1_ok = false;
    if (rc != RT_SEC_OK) {
        printf("FAIL  reconstruct: %s\n", rt_sec_strerror(rc));
        g_failures++;
    } else {
        char sha_text[65];
        hex(out_sha, 32, sha_text);
        bool same = out_len == original_len &&
                    memcmp(dst, original, original_len) == 0;
        if (!same) {
            printf("FAIL  reconstructed bytes differ from the baseline\n");
            g_failures++;
        } else {
            printf("PASS  reconstructed %u bytes sha256=%s\n",
                   (unsigned)out_len, sha_text);
            test1_ok = true;
        }
    }

    // ------------------------------------------------------------- Test 2 --
    size_t pmem_len = 0;
    uint8_t *pmem = read_file(PAYLOAD_PATH, MAX_MANIFEST, &pmem_len);
    uint8_t *work_m = rt_alloc(manifest_len, RT_MEM_SPIRAM | RT_MEM_8BIT);
    uint8_t *work_p = rt_alloc(pmem_len, RT_MEM_SPIRAM | RT_MEM_8BIT);
    uint8_t *tamper_dst = rt_alloc(dst_cap, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!pmem || !work_m || !work_p || !tamper_dst) {
        printf("FAIL  no memory for tamper tests\n");
        g_failures++;
    } else {
        const char *pub = (const char *)publisher;
        const char *dev = (const char *)device;

        memcpy(work_m, manifest, manifest_len);
        work_m[0] ^= 0xFF;
        expect_fail("bad magic", work_m, manifest_len, pmem, pmem_len, pub,
                    dev, tamper_dst, dst_cap, RT_SEC_ERR_FORMAT);

        memcpy(work_m, manifest, manifest_len);
        work_m[4] = 3;
        work_m[5] = 0;
        expect_fail("bad version", work_m, manifest_len, pmem, pmem_len, pub,
                    dev, tamper_dst, dst_cap, RT_SEC_ERR_UNSUPPORTED);

        memcpy(work_m, manifest, manifest_len);
        work_m[40] ^= 0x01;
        expect_fail("model_id tamper", work_m, manifest_len, pmem, pmem_len,
                    pub, dev, tamper_dst, dst_cap, RT_SEC_ERR_SIGNATURE);

        memcpy(work_m, manifest, manifest_len);
        work_m[RT_SEC_HEADER_BYTES + 50] ^= 0x01;
        expect_fail("entry root tamper", work_m, manifest_len, pmem, pmem_len,
                    pub, dev, tamper_dst, dst_cap, RT_SEC_ERR_SIGNATURE);

        memcpy(work_m, manifest, manifest_len);
        work_m[88] ^= 0x01;
        expect_fail("package root tamper", work_m, manifest_len, pmem,
                    pmem_len, pub, dev, tamper_dst, dst_cap,
                    RT_SEC_ERR_SIGNATURE);

        memcpy(work_m, manifest, manifest_len);
        work_m[RT_SEC_HEADER_BYTES + 34] ^= 0x01;
        expect_fail("entry offset tamper", work_m, manifest_len, pmem,
                    pmem_len, pub, dev, tamper_dst, dst_cap, 0);

        expect_fail("manifest truncation", manifest, manifest_len - 1, pmem,
                    pmem_len, pub, dev, tamper_dst, dst_cap,
                    RT_SEC_ERR_BOUNDS);
        expect_fail("payload truncation", manifest, manifest_len, pmem,
                    pmem_len - 1, pub, dev, tamper_dst, dst_cap,
                    RT_SEC_ERR_BOUNDS);

        memcpy(work_p, pmem, pmem_len);
        work_p[0] ^= 0x01;
        expect_fail("first ciphertext byte", manifest, manifest_len, work_p,
                    pmem_len, pub, dev, tamper_dst, dst_cap, RT_SEC_ERR_TAG);

        memcpy(work_p, pmem, pmem_len);
        work_p[pmem_len - 1] ^= 0x01;
        expect_fail("last tag byte", manifest, manifest_len, work_p, pmem_len,
                    pub, dev, tamper_dst, dst_cap, RT_SEC_ERR_TAG);

        memcpy(work_p, pmem, pmem_len);
        work_p[pmem_len - 64] ^= 0x01;
        expect_fail("late ciphertext byte", manifest, manifest_len, work_p,
                    pmem_len, pub, dev, tamper_dst, dst_cap, RT_SEC_ERR_TAG);

        // Re-label two equal-length entries. Prefer a same-tensor pair from
        // different experts, which is the M3 expert-substitution case.
        rt_sec_package_t clean;
        rc = rt_sec_package_parse(manifest, manifest_len, pmem_len, &clean);
        if (rc == RT_SEC_OK) {
            int a = -1, b = -1;
            bool expert_pair = false;
            for (uint32_t i = 0; i < clean.entry_count && b < 0; i++) {
                for (uint32_t j = i + 1; j < clean.entry_count; j++) {
                    if (clean.entries[i].length == clean.entries[j].length &&
                        clean.entries[i].length > 0 &&
                        clean.entries[i].kind != RT_SEC_KIND_SOURCE &&
                        clean.entries[j].kind != RT_SEC_KIND_SOURCE &&
                        clean.entries[i].tensor_id ==
                            clean.entries[j].tensor_id &&
                        clean.entries[i].expert_id !=
                            clean.entries[j].expert_id) {
                        a = (int)i;
                        b = (int)j;
                        expert_pair = true;
                        break;
                    }
                }
            }
            if (a < 0) {
                for (uint32_t i = 0; i < clean.entry_count && b < 0; i++) {
                    for (uint32_t j = i + 1; j < clean.entry_count; j++) {
                        if (clean.entries[i].length ==
                                clean.entries[j].length &&
                            clean.entries[i].length > 0 &&
                            clean.entries[i].kind != RT_SEC_KIND_SOURCE &&
                            clean.entries[j].kind != RT_SEC_KIND_SOURCE) {
                            a = (int)i;
                            b = (int)j;
                            break;
                        }
                    }
                }
            }
            if (a >= 0 && b >= 0) {
                memcpy(work_p, pmem, pmem_len);
                uint64_t oa = clean.entries[a].offset;
                uint64_t ob = clean.entries[b].offset;
                size_t n = (size_t)clean.entries[a].length;
                memcpy(work_p + oa, pmem + ob, n);
                memcpy(work_p + ob, pmem + oa, n);
                expect_fail(expert_pair ? "expert substitution"
                                        : "entry substitution",
                            manifest, manifest_len, work_p, pmem_len, pub, dev,
                            tamper_dst, dst_cap, RT_SEC_ERR_TAG);
            } else {
                printf("SKIPPED  entry substitution (no equal-length pair)\n");
            }
            rt_sec_package_free(&clean);
        }
    }
    rt_free(pmem);
    rt_free(work_m);
    rt_free(work_p);
    rt_free(tamper_dst);

    // ------------------------------------------------------------- Test 3 --
    if (!test1_ok) {
        printf("SKIPPED  inference comparison (reconstruction failed)\n");
    } else {
        int base_ids[MAX_TOKENS];
        int secure_ids[MAX_TOKENS];
        rt_core_t base;
        rt_core_init(&base);
        int bn = -1;
        int lrc = rt_core_load(&base, BASELINE_PATH);
        if (lrc == RT_OK) {
            bn = generate(&base, PROMPT, MAX_TOKENS, base_ids, MAX_TOKENS);
        }
        rt_core_free(&base);

        rt_core_t secure;
        rt_core_init(&secure);
        int sn = -1;
        // Takes ownership of dst on success and frees it on failure, so the
        // pointer must not be used (or freed) again either way.
        lrc = rt_core_load_blob(&secure, dst, out_len, "secure:artifact", 0);
        dst = NULL;
        if (lrc == RT_OK) {
            sn = generate(&secure, PROMPT, MAX_TOKENS, secure_ids,
                          MAX_TOKENS);
        }
        rt_core_free(&secure);

        if (bn <= 0 || sn <= 0) {
            printf("FAIL  inference: baseline=%d secure=%d\n", bn, sn);
            g_failures++;
        } else {
            print_ids("baseline ids ", base_ids, bn);
            print_ids("secure ids   ", secure_ids, sn);
            bool same = bn == sn &&
                        memcmp(base_ids, secure_ids,
                               (size_t)bn * sizeof(int)) == 0;
            if (!same) {
                printf("FAIL  greedy tokens differ\n");
                g_failures++;
            } else {
                printf("PASS  greedy tokens match (%d tokens)\n", bn);
            }
        }
    }

    if (dst) {
        rt_free(dst);
    }
    rt_free(manifest);
    rt_free(publisher);
    rt_free(device);
    rt_free(original);

    printf("%s  SECURE_LOADER done, %d failure(s)\n",
           g_failures ? "FAIL" : "PASS", g_failures);
    printf("SECURE_LOADER_DONE\n");
    fflush(stdout);
    vTaskDelay(portMAX_DELAY);
}
