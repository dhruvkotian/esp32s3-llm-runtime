// SPDX-License-Identifier: GPL-3.0-only
// On-device performance attribution for the M2/M3 tile pipeline.
//
// This app runs the same model, prompt, context and timing boundary through
// five configurations and records stage totals and per-event percentiles:
//
//   full              read + HMAC + AES + matmul
//   plain_tiled       read + matmul
//   auth_only         read + HMAC + matmul
//   crypto_nocompute  read + HMAC + AES
//   read_only         read only
//
// The resident dense MoE path is timed in the same run as the reference.
// Open, signature verification, key unwrap and package-root verification are
// excluded from every timing window. Only the full mode is expected to
// reproduce the dense greedy tokens; the other modes are timing-only.
//
// The profiler is compiled in with RT_SEC_PROFILE=1. It records one duration
// per event and prints an aggregate at the end of each run, never per tile.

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
#include "core/moe.h"
#include "core/tokenizer.h"
#include "platform/rt_platform.h"
#include "secure/rt_sec_model.h"
#include "secure/rt_sec_moe.h"
#include "secure/rt_sec_profile.h"

#ifndef ABLATION_M8
#define ABLATION_M8 "/sdcard/m3/base.m8"
#endif
#ifndef ABLATION_MOE
#define ABLATION_MOE "/sdcard/m3/base.moe"
#endif
#ifndef ABLATION_PKG_A
#define ABLATION_PKG_A "/sdcard/m3/pkg8k"
#endif
#ifndef ABLATION_PKG_B
#define ABLATION_PKG_B "/sdcard/m3/pkg4k"
#endif
#ifndef ABLATION_FILE_PAYLOAD
#define ABLATION_FILE_PAYLOAD 0
#endif

static const char *TAG = "moe_ablation";

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const char *PROMPT = "Once upon a time";
static const int MAX_TOKENS = 16;
static const int MAX_PROMPT_IDS = 128;
static const size_t MAX_MANIFEST = 4u * 1024u * 1024u;
static const size_t MAX_PAYLOAD = 8u * 1024u * 1024u;
static const size_t MAX_KEY = 8u * 1024u;
static const int RUNS = 3;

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
    mc.max_files = 64;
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

static int argmax(const float *v, int n)
{
    int best = 0;
    for (int i = 1; i < n; i++) {
        if (v[i] > v[best]) {
            best = i;
        }
    }
    return best;
}

static void print_ids(const char *label, const int *ids, int count)
{
    printf("%s", label);
    for (int i = 0; i < count; i++) {
        printf("%s%d", i ? "," : "", ids[i]);
    }
    printf("\n");
}

static bool same_ids(const int *a, const int *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------------- dense baseline --

static int dense_generate(int *out, int cap, int64_t *us_out)
{
    *us_out = 0;
    llm_t llm;
    tokenizer_t tok;
    memset(&llm, 0, sizeof(llm));
    memset(&tok, 0, sizeof(tok));
    int rc = model_load_m8(ABLATION_M8, &llm, &tok);
    if (rc != MODEL_OK) {
        printf("FAIL  dense load rc=%d\n", rc);
        g_failures++;
        return -1;
    }
    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    rc = moe_stage_file(ABLATION_MOE, &st);
    if (rc != MOE_OK) {
        printf("FAIL  dense sidecar rc=%d\n", rc);
        g_failures++;
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    rc = moe_bind(&llm, &st);
    if (rc != MOE_OK) {
        printf("FAIL  dense bind rc=%d\n", rc);
        g_failures++;
        moe_stage_free(&st);
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    moe_set_top_k(&llm, 1);

    int ids[MAX_PROMPT_IDS];
    int n = tok_encode(&tok, PROMPT, 1, ids, MAX_PROMPT_IDS);
    if (n <= 0) {
        printf("FAIL  dense encode rc=%d\n", n);
        g_failures++;
        moe_unbind(&llm);
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }

    int64_t t0 = rt_now_us();
    int pos = 0;
    for (int i = 0; i < n; i++) {
        rc = llm_forward_int8(&llm, ids[i], pos++, llm.logits);
        if (rc != 0) {
            printf("FAIL  dense prefill %d rc=%d\n", i, rc);
            g_failures++;
            moe_unbind(&llm);
            llm_free_state(&llm);
            tok_free(&tok);
            return -1;
        }
    }
    int produced = 0;
    for (int g = 0; g < MAX_TOKENS && produced < cap; g++) {
        out[produced++] = argmax(llm.logits, llm.vocab_size);
        rc = llm_forward_int8(&llm, out[produced - 1], pos++, llm.logits);
        if (rc != 0) {
            printf("FAIL  dense decode %d rc=%d\n", g, rc);
            g_failures++;
            moe_unbind(&llm);
            llm_free_state(&llm);
            tok_free(&tok);
            return -1;
        }
    }
    *us_out = rt_now_us() - t0;
    moe_unbind(&llm);
    llm_free_state(&llm);
    tok_free(&tok);
    return produced;
}

// ------------------------------------------------------------- package load --

typedef struct {
    uint8_t *manifest;
    size_t manifest_len;
    uint8_t *payload;
    size_t payload_len;
    char payload_path[256];
    bool payload_file;
    char *publisher;
    char *device;
} pkg_files_t;

static void pkg_free(pkg_files_t *p)
{
    if (p->manifest) {
        rt_free(p->manifest);
    }
    if (p->payload) {
        rt_free(p->payload);
    }
    if (p->publisher) {
        rt_free(p->publisher);
    }
    if (p->device) {
        rt_free(p->device);
    }
    memset(p, 0, sizeof(*p));
}

static int pkg_load(pkg_files_t *p, const char *dir)
{
    char path[256];
    memset(p, 0, sizeof(*p));
    snprintf(path, sizeof(path), "%s/manifest.bin", dir);
    p->manifest = read_file(path, MAX_MANIFEST, &p->manifest_len);
    snprintf(path, sizeof(path), "%s/payload.bin", dir);
    snprintf(p->payload_path, sizeof(p->payload_path), "%s", path);
    p->payload_file = ABLATION_FILE_PAYLOAD != 0;
    if (!p->payload_file) {
        p->payload = read_file(path, MAX_PAYLOAD, &p->payload_len);
    }
    size_t klen = 0;
    snprintf(path, sizeof(path), "%s/publisher_pub.pem", dir);
    p->publisher = (char *)read_file(path, MAX_KEY, &klen);
    snprintf(path, sizeof(path), "%s/device_key.pem", dir);
    p->device = (char *)read_file(path, MAX_KEY, &klen);
    if (!p->manifest || (!p->payload && !p->payload_file) || !p->publisher ||
        !p->device) {
        pkg_free(p);
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- ablation ---

static const struct {
    const char *name;
    uint32_t bench;
} MODES[] = {
    { "full", 0 },
    { "plain_tiled", RT_SEC_BENCH_NO_AUTH | RT_SEC_BENCH_NO_DECRYPT },
    { "auth_only", RT_SEC_BENCH_NO_DECRYPT },
    { "crypto_nocompute", RT_SEC_BENCH_NO_MATMUL },
    { "read_only", RT_SEC_BENCH_NO_AUTH | RT_SEC_BENCH_NO_DECRYPT |
                       RT_SEC_BENCH_NO_MATMUL },
};

static void print_profile(const char *pkg, const char *mode, int run)
{
#if RT_SEC_PROFILE
    for (int s = 0; s < RT_SEC_PROF_COUNT; s++) {
        rt_sec_prof_summary_t sum;
        rt_sec_profile_summary(s, &sum);
        if (sum.count == 0) {
            continue;
        }
        printf("PROF  pkg=%s mode=%s run=%d stage=%s count=%u "
               "total_us=%llu median_us=%u p95_us=%u max_us=%u overflow=%u\n",
               pkg, mode, run, rt_sec_profile_name(s), (unsigned)sum.count,
               (unsigned long long)sum.total_us, (unsigned)sum.median_us,
               (unsigned)sum.p95_us, (unsigned)sum.max_us,
               (unsigned)sum.overflow);
    }
#else
    (void)pkg;
    (void)mode;
    (void)run;
#endif
}

static void run_mode(const pkg_files_t *p, const char *pkg, const char *mode,
                     uint32_t bench, int run, const int *ref, int ref_n)
{
    // These two structures are roughly 15 KiB together. Keeping them on the
    // 16 KiB main-task stack left no headroom once the per-reader state grew,
    // so they live in static storage. run_mode is called sequentially.
    static rt_sec_model_t sm;
    static rt_sec_moe_t smm;
    memset(&sm, 0, sizeof(sm));
    memset(&smm, 0, sizeof(smm));
    int rc;
    if (p->payload_file) {
        rc = rt_sec_model_open_file_ex(&sm, p->manifest, p->manifest_len,
                                       p->payload_path, p->publisher, p->device,
                                       &rt_sec_crypto_mbedtls, 0, bench);
    } else {
        rc = rt_sec_model_open_ex(&sm, p->manifest, p->manifest_len, p->payload,
                                  p->payload_len, p->publisher, p->device,
                                  &rt_sec_crypto_mbedtls, 0, bench);
    }
    if (rc != RT_SEC_OK) {
        printf("FAIL  pkg=%s mode=%s run=%d open rc=%s\n", pkg, mode, run,
               rt_sec_strerror(rc));
        g_failures++;
        return;
    }
    rc = rt_sec_moe_open_ex(&smm, &sm, bench);
    if (rc != RT_SEC_OK) {
        printf("FAIL  pkg=%s mode=%s run=%d moe open rc=%s\n", pkg, mode, run,
               rt_sec_strerror(rc));
        g_failures++;
        rt_sec_model_close(&sm);
        return;
    }
    rc = rt_sec_moe_set_top_k(&smm, 1);
    if (rc != RT_SEC_OK) {
        printf("FAIL  pkg=%s mode=%s run=%d top_k rc=%s\n", pkg, mode, run,
               rt_sec_strerror(rc));
        g_failures++;
        rt_sec_moe_close(&smm);
        rt_sec_model_close(&sm);
        return;
    }

    int ids[MAX_PROMPT_IDS];
    int n = rt_sec_model_encode(&sm, PROMPT, 1, ids, MAX_PROMPT_IDS);
    if (n <= 0) {
        printf("FAIL  pkg=%s mode=%s run=%d encode rc=%d\n", pkg, mode, run,
               n);
        g_failures++;
        rt_sec_moe_close(&smm);
        rt_sec_model_close(&sm);
        return;
    }

    int out[MAX_TOKENS];
#if RT_SEC_PROFILE
    rt_sec_profile_reset();
#endif
    int64_t t0 = rt_now_us();
    int pos = 0;
    for (int i = 0; i < n; i++) {
        rc = rt_sec_model_forward(&sm, ids[i], pos++, sm.llm.logits);
        if (rc != RT_SEC_OK) {
            printf("FAIL  pkg=%s mode=%s run=%d prefill %d rc=%s\n", pkg, mode,
                   run, i, rt_sec_strerror(rc));
            g_failures++;
            rt_sec_moe_close(&smm);
            rt_sec_model_close(&sm);
            return;
        }
    }
    for (int g = 0; g < MAX_TOKENS; g++) {
        out[g] = argmax(sm.llm.logits, sm.llm.vocab_size);
        rc = rt_sec_model_forward(&sm, out[g], pos++, sm.llm.logits);
        if (rc != RT_SEC_OK) {
            printf("FAIL  pkg=%s mode=%s run=%d decode %d rc=%s\n", pkg, mode,
                   run, g, rt_sec_strerror(rc));
            g_failures++;
            rt_sec_moe_close(&smm);
            rt_sec_model_close(&sm);
            return;
        }
    }
    int64_t dt = rt_now_us() - t0;
    double tps = dt > 0 ? (double)MAX_TOKENS * 1e6 / (double)dt : 0.0;

    if (bench == 0 && !same_ids(out, ref, ref_n)) {
        printf("FAIL  pkg=%s mode=%s run=%d tokens differ from dense\n", pkg,
               mode, run);
        print_ids("INFO  secure tokens:", out, MAX_TOKENS);
        print_ids("INFO  dense tokens: ", ref, ref_n);
        g_failures++;
    }

    rt_sec_moe_stats_t st;
    rt_sec_moe_get_stats(&smm, &st);
    const rt_sec_exposure_t *be = rt_sec_model_exposure(&sm);
    printf("MODE  pkg=%s mode=%s run=%d tile=%u us=%lld tok_per_s=%.2f "
           "route_calls=%u selected=%u unselected=%u\n",
           pkg, mode, run, (unsigned)sm.pkg.tile_size, (long long)dt, tps,
           (unsigned)st.route_calls, (unsigned)st.selected_experts,
           (unsigned)st.unselected_experts);
    printf("EXPO  pkg=%s mode=%s run=%d backbone_cipher=%llu "
           "expert_cipher=%llu expert_plain=%llu expert_distinct=%llu "
           "expert_peak=%llu\n",
           pkg, mode, run, (unsigned long long)be->ciphertext_bytes,
           (unsigned long long)st.expert_ciphertext_bytes,
           (unsigned long long)st.expert_decrypted_bytes,
           (unsigned long long)st.expert_distinct_bytes,
           (unsigned long long)st.expert_peak_bytes);
    print_profile(pkg, mode, run);

    rt_sec_moe_close(&smm);
    rt_sec_model_close(&sm);
}

static void run_package(const char *dir, const int *ref, int ref_n)
{
    if (!dir || dir[0] == '\0') {
        return;
    }
    pkg_files_t p;
    if (pkg_load(&p, dir) != 0) {
        printf("FAIL  package load %s\n", dir);
        g_failures++;
        return;
    }
    const char *pkg = strrchr(dir, '/');
    pkg = pkg ? pkg + 1 : dir;
    for (size_t m = 0; m < sizeof(MODES) / sizeof(MODES[0]); m++) {
        for (int r = 1; r <= RUNS; r++) {
            run_mode(&p, pkg, MODES[m].name, MODES[m].bench, r, ref, ref_n);
        }
    }
    pkg_free(&p);
}

void app_main(void)
{
    printf("\n=== M2/M3 performance attribution ===\n");
    printf("INFO  model=%s sidecar=%s pkgA=%s pkgB=%s payload=%s\n", ABLATION_M8,
           ABLATION_MOE, ABLATION_PKG_A, ABLATION_PKG_B,
           ABLATION_FILE_PAYLOAD ? "file" : "memory");
    if (!mount_sd()) {
        printf("BLOCKED  SD card not mounted\n");
        printf("ABLATION_DONE\n");
        return;
    }

    int ref[MAX_TOKENS];
    int64_t dense_us = 0;
    int rn = dense_generate(ref, MAX_TOKENS, &dense_us);
    if (rn <= 0) {
        printf("BLOCKED  dense reference failed\n");
        printf("ABLATION_DONE\n");
        return;
    }
    print_ids("INFO  dense tokens:", ref, rn);
    printf("DENSE us=%lld tok_per_s=%.2f\n", (long long)dense_us,
           dense_us > 0 ? (double)rn * 1e6 / (double)dense_us : 0.0);

    run_package(ABLATION_PKG_A, ref, rn);
    if (strcmp(ABLATION_PKG_A, ABLATION_PKG_B) != 0) {
        run_package(ABLATION_PKG_B, ref, rn);
    }

    printf("QUAL  full-mode token equivalence: %s\n",
           g_failures ? "FAIL" : "PASS");
    printf("QUAL  energy per token: BLOCKED (no current-sense instrument)\n");
    printf("%s  %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    printf("ABLATION_DONE\n");
}
