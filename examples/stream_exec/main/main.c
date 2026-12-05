// SPDX-License-Identifier: GPL-3.0-only
// On-device acceptance app for M2: bounded internal-memory tile execution.
//
// Test A: measure the largest contiguous internal DMA block and validate
//         in-place AES-256-CTR at 4, 8, 16 and 32 KiB after the runtime has
//         allocated its state.
// Test B: open one authenticated package per tile size, run the dense int8
//         engine with streamed weights, and compare greedy tokens with the
//         same model loaded unencrypted.
// Test C: tamper with a weight tile and prove the package root rejects it
//         before the kernel runs.
//
// The app prints only PASS, FAIL, BLOCKED or SKIPPED as a qualification
// status. Timing and exposure numbers are printed as INFO. Energy is not
// measured on this board (no current-sense instrument); see docs/ENERGY.md.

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

#include "core/llm.h"
#include "core/model_lib.h"
#include "core/tokenizer.h"
#include "platform/rt_platform.h"
#include "secure/rt_sec_dma.h"
#include "secure/rt_sec_model.h"

static const char *TAG = "stream_exec";

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const char *BASELINE_PATH = "/sdcard/models/synthetic48-q8.m8";
static const char *PROMPT = "Once upon a time";
static const int MAX_TOKENS = 16;
static const int MAX_PROMPT_IDS = 128;
static const size_t MAX_MANIFEST = 4u * 1024u * 1024u;
static const size_t MAX_KEY = 8u * 1024u;

// One package per swept tile size. A missing directory is SKIPPED.
static const struct {
    const char *dir;
    size_t tile;
} PACKAGES[] = {
    { "/sdcard/stream4k", 4096 },
    { "/sdcard/stream8k", 8192 },
    { "/sdcard/stream16k", 16384 },
    { "/sdcard/stream32k", 32768 },
};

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
        return NULL;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0 ||
        (size_t)sb.st_size > max) {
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

static int greedy(llm_t *m, tokenizer_t *tok, const char *prompt, int *out,
                  int cap)
{
    int ids[MAX_PROMPT_IDS];
    int n = tok_encode(tok, prompt, 1, ids, MAX_PROMPT_IDS);
    if (n <= 0) {
        return n;
    }
    int pos = 0;
    for (int i = 0; i < n; i++) {
        if (llm_forward_int8(m, ids[i], pos++, m->logits) != 0) {
            return -1000;
        }
    }
    int produced = 0;
    while (produced < cap && pos < m->ctx) {
        int best = 0;
        for (int i = 1; i < m->vocab_size; i++) {
            if (m->logits[i] > m->logits[best]) {
                best = i;
            }
        }
        out[produced++] = best;
        if (llm_forward_int8(m, best, pos++, m->logits) != 0) {
            return -1000;
        }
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

static void test_dma(void)
{
    static const size_t sizes[] = { 4096, 8192, 16384, 32768 };
    uint8_t key[32];
    for (int i = 0; i < 32; i++) {
        key[i] = (uint8_t)(i * 7 + 3);
    }
    rt_sec_dma_report_t rep;
    int rc = rt_sec_dma_probe(&rt_sec_crypto_mbedtls, key, sizes, 4, &rep);
    if (rc != 0) {
        printf("FAIL  DMA probe rc=%d\n", rc);
        g_failures++;
        return;
    }
    printf("INFO  dma largest before=%u after=%u internal free before=%u "
           "after=%u\n",
           (unsigned)rep.dma_largest_before, (unsigned)rep.dma_largest_after,
           (unsigned)rep.internal_free_before,
           (unsigned)rep.internal_free_after);
    bool all = true;
    for (size_t i = 0; i < rep.tile_count; i++) {
        const rt_sec_dma_tile_t *t = &rep.tiles[i];
        printf("INFO  tile %u alloc=%d actual=%u align16=%d internal=%d "
               "ctr=%d\n",
               (unsigned)t->requested, (int)t->allocated, (unsigned)t->actual,
               (int)t->aligned16, (int)t->internal, (int)t->ctr_round_trip);
        if (!t->allocated || !t->aligned16 || !t->internal ||
            !t->ctr_round_trip) {
            all = false;
        }
    }
    if (all && rep.largest_ok == 32768) {
        printf("PASS  DMA probe 4/8/16/32 KiB in-place AES-CTR\n");
    } else {
        printf("FAIL  DMA probe could not validate every tile size\n");
        g_failures++;
    }
}

static bool load_baseline(int *ids, int *count)
{
    llm_t llm;
    tokenizer_t tok;
    memset(&llm, 0, sizeof(llm));
    memset(&tok, 0, sizeof(tok));
    int rc = model_load_m8(BASELINE_PATH, &llm, &tok);
    if (rc != MODEL_OK) {
        printf("FAIL  baseline load rc=%d\n", rc);
        g_failures++;
        return false;
    }
    int64_t t0 = rt_now_us();
    int n = greedy(&llm, &tok, PROMPT, ids, MAX_TOKENS);
    int64_t t1 = rt_now_us();
    llm_free_state(&llm);
    tok_free(&tok);
    if (n <= 0) {
        printf("FAIL  baseline greedy rc=%d\n", n);
        g_failures++;
        return false;
    }
    double secs = (double)(t1 - t0) / 1e6;
    printf("INFO  baseline: us=%lld tok_per_s=%.2f\n", (long long)(t1 - t0),
           secs > 0 ? (double)n / secs : 0.0);
    *count = n;
    print_ids("INFO  baseline tokens:", ids, n);
    return true;
}

// Run one package. Returns true when the directory existed.
static bool run_package(const char *dir, size_t expect_tile,
                        const int *base_ids, int base_count)
{
    char manifest_path[256], payload_path[256];
    char pub_path[256], key_path[256];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", dir);
    snprintf(pub_path, sizeof(pub_path), "%s/publisher_pub.pem", dir);
    snprintf(key_path, sizeof(key_path), "%s/device_key.pem", dir);
    if (access(manifest_path, R_OK) != 0) {
        printf("SKIPPED  %s not installed\n", dir);
        return false;
    }

    size_t manifest_len = 0, payload_len = 0, pub_len = 0, key_len = 0;
    uint8_t *manifest = read_file(manifest_path, MAX_MANIFEST, &manifest_len);
    uint8_t *payload = read_file(payload_path, MAX_MANIFEST, &payload_len);
    uint8_t *pub = read_file(pub_path, MAX_KEY, &pub_len);
    uint8_t *key = read_file(key_path, MAX_KEY, &key_len);
    if (!manifest || !payload || !pub || !key) {
        printf("FAIL  %s: cannot read package files\n", dir);
        g_failures++;
        rt_free(manifest);
        rt_free(payload);
        rt_free(pub);
        rt_free(key);
        return true;
    }
    (void)pub_len;
    (void)key_len;

    rt_sec_model_t m;
    int rc = rt_sec_model_open(&m, manifest, manifest_len, payload, payload_len,
                               (const char *)pub, (const char *)key,
                               &rt_sec_crypto_mbedtls, 0);
    if (rc != RT_SEC_OK) {
        printf("FAIL  %s: open %s\n", dir, rt_sec_strerror(rc));
        g_failures++;
        rt_free(manifest);
        rt_free(payload);
        rt_free(pub);
        rt_free(key);
        return true;
    }
    if (m.pkg.tile_size != expect_tile) {
        printf("FAIL  %s: package tile %u, expected %u\n", dir,
               (unsigned)m.pkg.tile_size, (unsigned)expect_tile);
        g_failures++;
    }

    rt_mem_snapshot_t before, after;
    rt_mem_snapshot(&before);
    int64_t t0 = rt_now_us();
    int ids[MAX_TOKENS];
    int n = greedy(&m.llm, &m.tok, PROMPT, ids, MAX_TOKENS);
    int64_t t1 = rt_now_us();
    rt_mem_snapshot(&after);

    if (n <= 0) {
        printf("FAIL  %s: greedy rc=%d\n", dir, n);
        g_failures++;
    } else {
        bool same = n == base_count;
        for (int i = 0; same && i < n; i++) {
            if (ids[i] != base_ids[i]) {
                same = false;
            }
        }
        if (same) {
            printf("PASS  %s: %d greedy tokens match the dense baseline\n",
                   dir, n);
        } else {
            printf("FAIL  %s: greedy tokens differ from the dense baseline\n",
                   dir);
            print_ids("INFO  streamed tokens:", ids, n);
            g_failures++;
        }
    }

    const rt_sec_exposure_t *e = rt_sec_model_exposure(&m);
    double secs = (double)(t1 - t0) / 1e6;
    double tps = secs > 0 ? (double)n / secs : 0.0;
    double ms_per_token = n > 0 ? (double)(t1 - t0) / 1000.0 / (double)n : 0.0;
    printf("INFO  %s: tile=%u us=%lld tok_per_s=%.2f ms_per_token=%.3f\n", dir,
           (unsigned)m.pkg.tile_size, (long long)(t1 - t0), tps,
           ms_per_token);
    printf("INFO  %s: exposure peak=%llu B integrated=%llu B.us "
           "decrypted=%llu B distinct=%llu B tiles=%llu "
           "max_residency_us=%llu mean_residency_us=%llu\n",
           dir, (unsigned long long)e->peak_bytes,
           (unsigned long long)e->integrated_byte_us,
           (unsigned long long)e->decrypted_bytes,
           (unsigned long long)e->distinct_bytes,
           (unsigned long long)e->tiles,
           (unsigned long long)e->max_residency_us,
           (unsigned long long)(e->tiles ? e->total_residency_us / e->tiles
                                         : 0));
    printf("INFO  %s: internal free %u -> %u, psram free %u -> %u\n", dir,
           (unsigned)before.internal.free, (unsigned)after.internal.free,
           (unsigned)before.psram.free, (unsigned)after.psram.free);

    rt_sec_model_close(&m);
    rt_free(manifest);
    rt_free(payload);
    rt_free(pub);
    rt_free(key);
    return true;
}

static void test_tamper(const char *dir)
{
    char manifest_path[256], payload_path[256];
    char pub_path[256], key_path[256];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", dir);
    snprintf(pub_path, sizeof(pub_path), "%s/publisher_pub.pem", dir);
    snprintf(key_path, sizeof(key_path), "%s/device_key.pem", dir);
    size_t manifest_len = 0, payload_len = 0, pub_len = 0, key_len = 0;
    uint8_t *manifest = read_file(manifest_path, MAX_MANIFEST, &manifest_len);
    uint8_t *payload = read_file(payload_path, MAX_MANIFEST, &payload_len);
    uint8_t *pub = read_file(pub_path, MAX_KEY, &pub_len);
    uint8_t *key = read_file(key_path, MAX_KEY, &key_len);
    if (!manifest || !payload || !pub || !key) {
        printf("SKIPPED  tamper: package files missing\n");
        rt_free(manifest);
        rt_free(payload);
        rt_free(pub);
        rt_free(key);
        return;
    }
    (void)pub_len;
    (void)key_len;

    payload[payload_len / 2] ^= 0x40;
    rt_sec_model_t m;
    int rc = rt_sec_model_open(&m, manifest, manifest_len, payload, payload_len,
                               (const char *)pub, (const char *)key,
                               &rt_sec_crypto_mbedtls, 0);
    if (rc == RT_SEC_OK) {
        printf("FAIL  tamper: corrupted tile was accepted\n");
        rt_sec_model_close(&m);
        g_failures++;
    } else if (rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT ||
               rc == RT_SEC_ERR_PACKAGE_ROOT) {
        printf("PASS  tamper: rejected before execution (%s)\n",
               rt_sec_strerror(rc));
    } else {
        printf("FAIL  tamper: unexpected %s\n", rt_sec_strerror(rc));
        g_failures++;
    }
    rt_free(manifest);
    rt_free(payload);
    rt_free(pub);
    rt_free(key);
}

void app_main(void)
{
    printf("STREAM_EXEC ready\n");
    fflush(stdout);

    if (!mount_sd()) {
        printf("FAIL  SD mount\n");
        printf("STREAM_EXEC_DONE\n");
        return;
    }

    // M2.1 runs before any model allocation, so it reports the largest block
    // the runtime can actually obtain on an idle board.
    test_dma();

    int base_ids[MAX_TOKENS];
    int base_count = 0;
    if (!load_baseline(base_ids, &base_count)) {
        printf("STREAM_EXEC_DONE\n");
        return;
    }

    bool any = false;
    for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
        if (run_package(PACKAGES[i].dir, PACKAGES[i].tile, base_ids,
                        base_count)) {
            any = true;
        }
    }
    if (!any) {
        printf("BLOCKED  no M2 package directories installed\n");
    } else {
        // The first installed package is enough for the fail-closed check.
        for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
            char path[256];
            snprintf(path, sizeof(path), "%s/manifest.bin", PACKAGES[i].dir);
            if (access(path, R_OK) == 0) {
                test_tamper(PACKAGES[i].dir);
                break;
            }
        }
    }

    printf("INFO  energy: BLOCKED, no current-sense instrument (docs/ENERGY.md)\n");
    printf(g_failures ? "FAIL  %d failure(s)\n" : "PASS  0 failure(s)\n",
           g_failures);
    printf("STREAM_EXEC_DONE\n");
}
