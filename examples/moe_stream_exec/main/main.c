// SPDX-License-Identifier: GPL-3.0-only
// On-device acceptance app for M3: selective encrypted MoE expert execution.
//
// This is the hardware counterpart of host/check_m3.sh. It uses the real
// mbedTLS backend, the real RSA-3072 package and the real ESP32-S3 engine.
// The fixtures are synthetic, so this validates the selective execution path
// on hardware, not real MoE quality or real checkpoint compatibility.
//
// Test A: load a synthetic .m8 plus its MOE1 sidecar through the resident
//         dense MoE path and record the greedy tokens for top-1 and top-2.
// Test B: open a revision 2 package carrying the same pair, bind the secure
//         MoE hook, run greedy generation and require the same tokens.
// Test C: pin one expert and prove that no read falls inside an unselected
//         expert's payload range. Report bounded expert plaintext residency.
// Test D: selected-expert tampering, expert-ID substitution, directory
//         modification, truncated payload and invalid routing fail closed.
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
#include "core/moe.h"
#include "core/tokenizer.h"
#include "platform/rt_platform.h"
#include "secure/rt_sec_model.h"
#include "secure/rt_sec_moe.h"

static const char *TAG = "moe_stream_exec";

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

#ifndef MOE_ACCEPT_M8
#define MOE_ACCEPT_M8 "/sdcard/m3/base.m8"
#endif
#ifndef MOE_ACCEPT_MOE
#define MOE_ACCEPT_MOE "/sdcard/m3/base.moe"
#endif
#ifndef MOE_ACCEPT_PKG_A
#define MOE_ACCEPT_PKG_A "/sdcard/m3/pkg8k"
#endif
#ifndef MOE_ACCEPT_PKG_B
#define MOE_ACCEPT_PKG_B "/sdcard/m3/pkg4k"
#endif
#ifndef MOE_ACCEPT_TOKENS
#define MOE_ACCEPT_TOKENS 16
#endif

static const char *M8_PATH = MOE_ACCEPT_M8;
static const char *MOE_PATH = MOE_ACCEPT_MOE;

static const char *PROMPT = "Once upon a time";
static const int MAX_TOKENS = MOE_ACCEPT_TOKENS;
static const int MAX_PROMPT_IDS = 128;
static const size_t MAX_MANIFEST = 4u * 1024u * 1024u;
static const size_t MAX_PAYLOAD = 8u * 1024u * 1024u;
static const size_t MAX_KEY = 8u * 1024u;

// The bound tracks the package tile. A and B are the acceptance pair; C is the
// optional third point of the tile-size sweep.
static const struct {
    const char *dir;
    size_t tile;
} PACKAGES[] = {
    { MOE_ACCEPT_PKG_A, 8192 },
    { MOE_ACCEPT_PKG_B, 4096 },
#ifdef MOE_ACCEPT_PKG_C
    { MOE_ACCEPT_PKG_C, MOE_ACCEPT_TILE_C },
#endif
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
    mc.max_files = 8;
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

// Run greedy generation on the resident dense MoE path. Returns the token
// count, or a negative value on failure. `k` is the top-k setting and
// `us_out` receives the encode, prefill and decode wall time so the caller can
// compare it with the secure path on the same run.
static int dense_generate(int k, int *out, int cap, int64_t *us_out)
{
    *us_out = 0;
    llm_t llm;
    tokenizer_t tok;
    memset(&llm, 0, sizeof(llm));
    memset(&tok, 0, sizeof(tok));
    int rc = model_load_m8(M8_PATH, &llm, &tok);
    if (rc != MODEL_OK) {
        printf("FAIL  dense load rc=%d\n", rc);
        g_failures++;
        return -1;
    }
    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    rc = moe_stage_file(MOE_PATH, &st);
    if (rc != MOE_OK) {
        printf("FAIL  moe stage rc=%d\n", rc);
        g_failures++;
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    rc = moe_bind(&llm, &st);
    if (rc != MOE_OK) {
        printf("FAIL  moe bind rc=%d\n", rc);
        g_failures++;
        moe_stage_free(&st);
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    moe_set_top_k(&llm, k);

    // Time encode, prefill and decode, the same span secure_generate covers.
    int64_t t0 = rt_now_us();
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
    int pos = 0;
    for (int i = 0; i < n; i++) {
        if (llm_forward_int8(&llm, ids[i], pos++, llm.logits) != 0) {
            printf("FAIL  dense prompt forward %d\n", i);
            g_failures++;
            moe_unbind(&llm);
            llm_free_state(&llm);
            tok_free(&tok);
            return -1;
        }
    }
    int produced = 0;
    while (produced < cap && pos < llm.ctx) {
        int best = argmax(llm.logits, llm.vocab_size);
        out[produced++] = best;
        if (llm_forward_int8(&llm, best, pos++, llm.logits) != 0) {
            printf("FAIL  dense generate %d\n", produced);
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

// ---------------------------------------------------------- secure fixture --

typedef struct {
    uint8_t *manifest;
    size_t manifest_len;
    uint8_t *payload;
    size_t payload_len;
    uint8_t *pub;
    size_t pub_len;
    uint8_t *key;
    size_t key_len;
    rt_sec_model_t sm;
    rt_sec_moe_t smm;
    bool model_open;
    bool moe_open;
} fixture_t;

static void fixture_close(fixture_t *fx)
{
    if (fx->moe_open) {
        rt_sec_moe_close(&fx->smm);
        fx->moe_open = false;
    }
    if (fx->model_open) {
        rt_sec_model_close(&fx->sm);
        fx->model_open = false;
    }
    rt_free(fx->manifest);
    rt_free(fx->payload);
    rt_free(fx->pub);
    rt_free(fx->key);
    memset(fx, 0, sizeof(*fx));
}

static int fixture_read(fixture_t *fx, const char *dir)
{
    char manifest_path[256], payload_path[256], pub_path[256], key_path[256];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", dir);
    snprintf(pub_path, sizeof(pub_path), "%s/publisher_pub.pem", dir);
    snprintf(key_path, sizeof(key_path), "%s/device_key.pem", dir);
    fx->manifest = read_file(manifest_path, MAX_MANIFEST, &fx->manifest_len);
    fx->payload = read_file(payload_path, MAX_PAYLOAD, &fx->payload_len);
    fx->pub = read_file(pub_path, MAX_KEY, &fx->pub_len);
    fx->key = read_file(key_path, MAX_KEY, &fx->key_len);
    if (!fx->manifest || !fx->payload || !fx->pub || !fx->key) {
        return RT_SEC_ERR_IO;
    }
    return RT_SEC_OK;
}

static int fixture_open(fixture_t *fx, const char *dir)
{
    memset(fx, 0, sizeof(*fx));
    int rc = fixture_read(fx, dir);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    rc = rt_sec_model_open(&fx->sm, fx->manifest, fx->manifest_len,
                           fx->payload, fx->payload_len,
                           (const char *)fx->pub, (const char *)fx->key,
                           &rt_sec_crypto_mbedtls, 0);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    fx->model_open = true;
    rc = rt_sec_moe_open(&fx->smm, &fx->sm);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    fx->moe_open = true;
    return RT_SEC_OK;
}

// Greedy generation through the secure selective path. Notes each generated
// token so the MoE throughput counter reflects the generation loop.
static int secure_generate(fixture_t *fx, int *out, int cap)
{
    int ids[MAX_PROMPT_IDS];
    int n = rt_sec_model_encode(&fx->sm, PROMPT, 1, ids, MAX_PROMPT_IDS);
    if (n <= 0) {
        return n;
    }
    int pos = 0;
    for (int i = 0; i < n; i++) {
        int rc = rt_sec_model_forward(&fx->sm, ids[i], pos++,
                                      fx->sm.llm.logits);
        if (rc != RT_SEC_OK) {
            return rc;
        }
    }
    int produced = 0;
    while (produced < cap && pos < fx->sm.llm.ctx) {
        int best = argmax(fx->sm.llm.logits, fx->sm.llm.vocab_size);
        out[produced++] = best;
        int rc = rt_sec_model_forward(&fx->sm, best, pos++,
                                      fx->sm.llm.logits);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        rt_sec_moe_note_token(&fx->smm);
    }
    return produced;
}

// --------------------------------------------------------- selectivity guard --

typedef struct {
    const rt_sec_package_t *pkg;
    const rt_sec_moe_t *mm;
    uint32_t selected;
    uint32_t reads;
    uint32_t unselected_hits;
} guard_t;

static void guard_read(void *ctx, uint64_t off, size_t bytes)
{
    guard_t *g = (guard_t *)ctx;
    g->reads++;
    for (uint32_t e = 0; e < g->mm->experts; e++) {
        if (e == g->selected) {
            continue;
        }
        for (uint32_t t = 0; t < 6; t++) {
            uint32_t idx = g->mm->expert_entry[e][t];
            if (idx >= g->pkg->entry_count) {
                continue;
            }
            const rt_sec_entry_t *en = &g->pkg->entries[idx];
            uint64_t start = en->offset;
            uint64_t end = en->offset + en->length;
            if (off < end && off + bytes > start) {
                g->unselected_hits++;
            }
        }
    }
}

// ---------------------------------------------------------------- test B/C --

static bool run_package(const char *dir, size_t expect_tile, int k,
                        const int *base_ids, int base_count)
{
    char manifest_path[256];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", dir);
    if (access(manifest_path, R_OK) != 0) {
        printf("SKIPPED  %s not installed\n", dir);
        return false;
    }

    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    int rc = fixture_open(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("FAIL  %s: open %s\n", dir, rt_sec_strerror(rc));
        g_failures++;
        fixture_close(&fx);
        return true;
    }
    if (fx.sm.pkg.tile_size != expect_tile) {
        printf("FAIL  %s: package tile %u, expected %u\n", dir,
               (unsigned)fx.sm.pkg.tile_size, (unsigned)expect_tile);
        g_failures++;
    }
    rc = rt_sec_moe_set_top_k(&fx.smm, k);
    if (rc != RT_SEC_OK) {
        printf("FAIL  %s: top_k=%d rc=%s\n", dir, k, rt_sec_strerror(rc));
        g_failures++;
        fixture_close(&fx);
        return true;
    }

    int ids[MAX_TOKENS];
    int64_t t0 = rt_now_us();
    int n = secure_generate(&fx, ids, MAX_TOKENS);
    int64_t dt = rt_now_us() - t0;
    if (n <= 0) {
        printf("FAIL  %s: secure greedy rc=%s\n", dir, rt_sec_strerror(n));
        g_failures++;
        fixture_close(&fx);
        return true;
    }
    if (n == base_count && same_ids(ids, base_ids, n)) {
        printf("PASS  %s: top-%d %d greedy tokens match the dense baseline\n",
               dir, k, n);
    } else {
        printf("FAIL  %s: top-%d greedy tokens differ from the dense baseline\n",
               dir, k);
        print_ids("INFO  secure tokens:", ids, n);
        g_failures++;
    }

    rt_sec_moe_stats_t st;
    rt_sec_moe_get_stats(&fx.smm, &st);
    const rt_sec_exposure_t *be = rt_sec_model_exposure(&fx.sm);
    double secs = (double)dt / 1e6;
    double tps = secs > 0 ? (double)n / secs : 0.0;
    printf("INFO  %s: top=%d tile=%u us=%lld tok_per_s=%.2f "
           "route_calls=%u selected=%u unselected=%u\n",
           dir, k, (unsigned)fx.sm.pkg.tile_size, (long long)dt, tps,
           (unsigned)st.route_calls, (unsigned)st.selected_experts,
           (unsigned)st.unselected_experts);
    printf("INFO  %s: expert cipher=%llu B plain=%llu B distinct=%llu B "
           "peak=%llu B integrated=%llu B.us\n",
           dir, (unsigned long long)st.expert_ciphertext_bytes,
           (unsigned long long)st.expert_decrypted_bytes,
           (unsigned long long)st.expert_distinct_bytes,
           (unsigned long long)st.expert_peak_bytes,
           (unsigned long long)st.expert_integrated_byte_us);
    printf("INFO  %s: backbone cipher=%llu B plain=%llu B distinct=%llu B "
           "peak=%llu B integrated=%llu B.us\n",
           dir, (unsigned long long)be->ciphertext_bytes,
           (unsigned long long)be->decrypted_bytes,
           (unsigned long long)be->distinct_bytes,
           (unsigned long long)be->peak_bytes,
           (unsigned long long)be->integrated_byte_us);

    // Per-expert accounting. distinct is the sum of unique entry plaintext
    // bytes ever decrypted; route_count is how often each expert was selected.
    // selected_full is the full plaintext of the experts that were selected at
    // least once, so distinct can never exceed it.
    printf("INFO  %s: expert selection", dir);
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        printf(" e%u=%u", (unsigned)e, (unsigned)st.route_count[e]);
    }
    printf(" distinct_selected=%u\n", (unsigned)st.distinct_selected);
    printf("INFO  %s: expert plaintext per id", dir);
    uint64_t selected_full = 0;
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        uint64_t bytes = 0;
        for (uint32_t t = 0; t < 6; t++) {
            bytes += fx.sm.pkg.entries[fx.smm.expert_entry[e][t]]
                         .plaintext_bytes;
        }
        printf(" e%u=%llu", (unsigned)e, (unsigned long long)bytes);
        if (st.route_count[e] != 0) {
            selected_full += bytes;
        }
    }
    printf(" selected_full=%llu B distinct=%llu B\n",
           (unsigned long long)selected_full,
           (unsigned long long)st.expert_distinct_bytes);
    if (st.expert_distinct_bytes > selected_full) {
        printf("FAIL  %s: distinct exceeds the selected experts' plaintext\n",
               dir);
        g_failures++;
    }

    const rt_sec_exposure_t *re = &fx.smm.router_exposure;
    printf("INFO  %s: router cipher=%llu B plain=%llu B distinct=%llu B "
           "peak=%llu B integrated=%llu B.us\n",
           dir, (unsigned long long)re->ciphertext_bytes,
           (unsigned long long)re->decrypted_bytes,
           (unsigned long long)re->distinct_bytes,
           (unsigned long long)re->peak_bytes,
           (unsigned long long)re->integrated_byte_us);

    // Loader plaintext high-water components. The q8 and scale tile buffers
    // are shared by the backbone and expert sources, so the sum below is a
    // conservative bound that assumes every component peaks at once.
    uint64_t resident = (uint64_t)fx.sm.header_bytes +
                        (uint64_t)fx.sm.tokenizer_bytes +
                        (uint64_t)fx.sm.norms_bytes;
    uint64_t loader_peak = resident + be->peak_bytes + st.expert_peak_bytes +
                           re->peak_bytes + (uint64_t)fx.smm.scratch_bytes;
    printf("INFO  %s: buffers q8=%u scale=%u verify=%u join=%u scratch=%u\n",
           dir, (unsigned)fx.sm.q8_cap, (unsigned)fx.sm.scale_cap,
           (unsigned)fx.sm.verify_cap, (unsigned)fx.sm.scale_join_bytes,
           (unsigned)fx.smm.scratch_bytes);
    printf("INFO  %s: resident plaintext header=%u tokenizer=%u norms=%u\n",
           dir, (unsigned)fx.sm.header_bytes,
           (unsigned)fx.sm.tokenizer_bytes, (unsigned)fx.sm.norms_bytes);
    printf("INFO  %s: loader plaintext peak bound=%llu B "
           "(resident=%llu + backbone=%llu + expert=%llu + router=%llu + "
           "scratch=%u)\n",
           dir, (unsigned long long)loader_peak,
           (unsigned long long)resident,
           (unsigned long long)be->peak_bytes,
           (unsigned long long)st.expert_peak_bytes,
           (unsigned long long)re->peak_bytes,
           (unsigned)fx.smm.scratch_bytes);

    if (st.route_calls == 0) {
        printf("FAIL  %s: the secure MoE hook never ran\n", dir);
        g_failures++;
    }
    if (st.selected_experts != st.route_calls * (uint32_t)k) {
        printf("FAIL  %s: selected %u != calls %u * k %d\n", dir,
               (unsigned)st.selected_experts, (unsigned)st.route_calls, k);
        g_failures++;
    }
    if (st.expert_decrypted_bytes == 0) {
        printf("FAIL  %s: no expert plaintext was decrypted\n", dir);
        g_failures++;
    }
    // One q8 tile plus one scale tile, plus at most one q8 tile of joined
    // fp32 scales. This is the same bound the host gate uses.
    uint64_t expert_bound = 2ull * (uint64_t)fx.sm.pkg.tile_size +
                            (uint64_t)fx.sm.pkg.tile_size / 4ull;
    if (st.expert_peak_bytes == 0 || st.expert_peak_bytes > expert_bound) {
        printf("FAIL  %s: expert peak %llu exceeds bound %llu\n", dir,
               (unsigned long long)st.expert_peak_bytes,
               (unsigned long long)expert_bound);
        g_failures++;
    }

    // Test C: pin expert 0, run one forward with a read guard installed and
    // require that no unselected expert range is touched.
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    if (rc != RT_SEC_OK) {
        printf("FAIL  %s: force expert rc=%s\n", dir, rt_sec_strerror(rc));
        g_failures++;
    } else {
        guard_t g;
        memset(&g, 0, sizeof(g));
        g.pkg = &fx.sm.pkg;
        g.mm = &fx.smm;
        g.selected = 0;
        fx.sm.payload.on_read = guard_read;
        fx.sm.payload.read_ctx = &g;
        rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
        fx.sm.payload.on_read = NULL;
        fx.sm.payload.read_ctx = NULL;
        printf("INFO  %s: selectivity reads=%u unselected_hits=%u\n", dir,
               (unsigned)g.reads, (unsigned)g.unselected_hits);
        if (rc != RT_SEC_OK) {
            printf("FAIL  %s: selectivity forward rc=%s\n", dir,
                   rt_sec_strerror(rc));
            g_failures++;
        } else if (g.unselected_hits != 0) {
            printf("FAIL  %s: %u unselected expert reads\n", dir,
                   (unsigned)g.unselected_hits);
            g_failures++;
        } else if (g.reads == 0) {
            printf("FAIL  %s: read guard observed no reads\n", dir);
            g_failures++;
        } else {
            printf("PASS  %s: unselected expert ranges were not read\n", dir);
        }
    }

    fixture_close(&fx);
    return true;
}

// ------------------------------------------------------- routing study --

#if MOE_ROUTING_STUDY
// Several TinyStories-style openings, fed through one context in order. The
// exposure counters are cumulative, so a snapshot after every generated token
// gives both the per-prompt delta and the exact cumulative union of decrypted
// bytes. A separate fixture per package keeps each tile size independent.
static const char *STUDY_PROMPTS[] = {
    "Once upon a time",
    "One day, a little girl named Lily",
    "The big dog ran to the park",
    "Tom and Sam went to the river",
    "The cat was happy, so",
    "In the morning, a small bird",
};

static void routing_study(const char *dir, size_t expect_tile)
{
    static fixture_t fx;
    int rc = fixture_open(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("SKIPPED  study %s: open %s\n", dir, rt_sec_strerror(rc));
        fixture_close(&fx);
        return;
    }
    if (fx.sm.pkg.tile_size != expect_tile) {
        printf("FAIL  study %s: package tile %u, expected %u\n", dir,
               (unsigned)fx.sm.pkg.tile_size, (unsigned)expect_tile);
        g_failures++;
    }
    rc = rt_sec_moe_set_top_k(&fx.smm, 1);
    if (rc != RT_SEC_OK) {
        printf("FAIL  study %s: top_k=1 rc=%s\n", dir, rt_sec_strerror(rc));
        g_failures++;
        fixture_close(&fx);
        return;
    }

    uint64_t full = 0;
    printf("STUDY pkg=%s tile=%u experts=%u tokens=%d prompts=%u expert_full=",
           dir, (unsigned)fx.sm.pkg.tile_size, (unsigned)fx.smm.experts,
           MOE_STUDY_TOKENS,
           (unsigned)(sizeof(STUDY_PROMPTS) / sizeof(STUDY_PROMPTS[0])));
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        uint64_t bytes = 0;
        for (uint32_t t = 0; t < 6; t++) {
            bytes += fx.sm.pkg.entries[fx.smm.expert_entry[e][t]]
                         .plaintext_bytes;
        }
        full += bytes;
        printf("%se%u:%llu", e ? "," : "", (unsigned)e,
               (unsigned long long)bytes);
    }
    printf(" full_total=%llu B\n", (unsigned long long)full);

    int pos = 0;
    for (uint32_t p = 0;
         p < sizeof(STUDY_PROMPTS) / sizeof(STUDY_PROMPTS[0]); p++) {
        int ids[MAX_PROMPT_IDS];
        int n = rt_sec_model_encode(&fx.sm, STUDY_PROMPTS[p], 1, ids,
                                    MAX_PROMPT_IDS);
        if (n <= 0) {
            printf("FAIL  study %s: prompt %u encode rc=%s\n", dir,
                   (unsigned)p, rt_sec_strerror(n));
            g_failures++;
            break;
        }
        rc = RT_SEC_OK;
        for (int i = 0; i < n; i++) {
            rc = rt_sec_model_forward(&fx.sm, ids[i], pos++,
                                      fx.sm.llm.logits);
            if (rc != RT_SEC_OK) {
                printf("FAIL  study %s: prefill rc=%s\n", dir,
                       rt_sec_strerror(rc));
                g_failures++;
                break;
            }
        }
        if (rc != RT_SEC_OK) {
            break;
        }

        rt_sec_moe_stats_t start;
        rt_sec_moe_get_stats(&fx.smm, &start);
        printf("STUDY pkg=%s prompt=%u start pos=%d distinct=%llu "
               "decrypted=%llu counts=",
               dir, (unsigned)p, pos,
               (unsigned long long)start.expert_distinct_bytes,
               (unsigned long long)start.expert_decrypted_bytes);
        for (uint32_t e = 0; e < fx.smm.experts; e++) {
            printf("%s%u", e ? "," : "", (unsigned)start.route_count[e]);
        }
        printf("\n");

        for (int t = 0; t < MOE_STUDY_TOKENS && pos < fx.sm.llm.ctx; t++) {
            int best = argmax(fx.sm.llm.logits, fx.sm.llm.vocab_size);
            rc = rt_sec_model_forward(&fx.sm, best, pos++, fx.sm.llm.logits);
            if (rc != RT_SEC_OK) {
                printf("FAIL  study %s: forward rc=%s\n", dir,
                       rt_sec_strerror(rc));
                g_failures++;
                break;
            }
            rt_sec_moe_note_token(&fx.smm);
            rt_sec_moe_stats_t st;
            rt_sec_moe_get_stats(&fx.smm, &st);
            printf("STUDY pkg=%s prompt=%u token=%d pos=%d distinct=%llu "
                   "decrypted=%llu peak=%llu integrated=%llu calls=%u "
                   "distinct_selected=%u counts=",
                   dir, (unsigned)p, t + 1, pos,
                   (unsigned long long)st.expert_distinct_bytes,
                   (unsigned long long)st.expert_decrypted_bytes,
                   (unsigned long long)st.expert_peak_bytes,
                   (unsigned long long)st.expert_integrated_byte_us,
                   (unsigned)st.route_calls, (unsigned)st.distinct_selected);
            for (uint32_t e = 0; e < fx.smm.experts; e++) {
                printf("%s%u", e ? "," : "",
                       (unsigned)st.route_count[e]);
            }
            printf("\n");
        }
        if (rc != RT_SEC_OK) {
            break;
        }
    }
    fixture_close(&fx);
}
#endif

// ----------------------------------------------------------- test D: negatives --

static void test_tamper_selected(const char *dir)
{
    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    int rc = fixture_open(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("SKIPPED  tamper: open %s\n", rt_sec_strerror(rc));
        fixture_close(&fx);
        return;
    }
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    if (rc != RT_SEC_OK) {
        printf("FAIL  tamper: force rc=%s\n", rt_sec_strerror(rc));
        g_failures++;
        fixture_close(&fx);
        return;
    }
    const rt_sec_entry_t *en = &fx.sm.pkg.entries[fx.smm.expert_entry[0][0]];
    fx.payload[en->offset] ^= 0x40;
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    fx.payload[en->offset] ^= 0x40;
    if (rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT) {
        printf("PASS  tamper: selected expert rejected (%s)\n",
               rt_sec_strerror(rc));
    } else {
        printf("FAIL  tamper: selected expert gave %s\n",
               rt_sec_strerror(rc));
        g_failures++;
    }
    fixture_close(&fx);
}

static void test_expert_substitution(const char *dir)
{
    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    int rc = fixture_open(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("SKIPPED  substitution: open %s\n", rt_sec_strerror(rc));
        fixture_close(&fx);
        return;
    }
    if (fx.smm.experts < 2) {
        printf("SKIPPED  substitution: fixture has %u expert(s)\n",
               (unsigned)fx.smm.experts);
        fixture_close(&fx);
        return;
    }
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    if (rc != RT_SEC_OK) {
        printf("FAIL  substitution: force rc=%s\n", rt_sec_strerror(rc));
        g_failures++;
        fixture_close(&fx);
        return;
    }
    const rt_sec_entry_t *a = &fx.sm.pkg.entries[fx.smm.expert_entry[0][0]];
    const rt_sec_entry_t *b = &fx.sm.pkg.entries[fx.smm.expert_entry[1][0]];
    uint32_t plain = a->tile_bytes < a->plaintext_bytes ? a->tile_bytes
                                                        : a->plaintext_bytes;
    // Keep a copy so the fixture can be reused after the test.
    uint8_t *saved = rt_alloc((size_t)plain + RT_SEC_TAG_BYTES, RT_MEM_SPIRAM);
    if (!saved) {
        printf("SKIPPED  substitution: no memory for the saved tile\n");
        fixture_close(&fx);
        return;
    }
    memcpy(saved, fx.payload + a->offset, (size_t)plain + RT_SEC_TAG_BYTES);
    memcpy(fx.payload + a->offset, fx.payload + b->offset,
           (size_t)plain + RT_SEC_TAG_BYTES);
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    memcpy(fx.payload + a->offset, saved, (size_t)plain + RT_SEC_TAG_BYTES);
    rt_free(saved);
    if (rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT) {
        printf("PASS  substitution: expert-ID swap rejected (%s)\n",
               rt_sec_strerror(rc));
    } else {
        printf("FAIL  substitution: expert-ID swap gave %s\n",
               rt_sec_strerror(rc));
        g_failures++;
    }
    fixture_close(&fx);
}

static void test_directory_modification(const char *dir)
{
    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    memset(&fx, 0, sizeof(fx));
    int rc = fixture_read(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("SKIPPED  directory: cannot read package\n");
        fixture_close(&fx);
        return;
    }
    // Entry 0's layer field is covered by the publisher signature but is not
    // part of the geometry consistency check, so the signature must reject it.
    fx.manifest[RT_SEC_HEADER_BYTES + 2] ^= 0x01;
    rc = rt_sec_model_open(&fx.sm, fx.manifest, fx.manifest_len, fx.payload,
                           fx.payload_len, (const char *)fx.pub,
                           (const char *)fx.key, &rt_sec_crypto_mbedtls, 0);
    if (rc == RT_SEC_ERR_SIGNATURE) {
        printf("PASS  directory: modified entry rejected by signature\n");
    } else {
        printf("FAIL  directory: modified entry gave %s\n",
               rt_sec_strerror(rc));
        if (rc == RT_SEC_OK) {
            rt_sec_model_close(&fx.sm);
        }
        g_failures++;
    }
    fixture_close(&fx);
}

static void test_truncated_payload(const char *dir)
{
    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    memset(&fx, 0, sizeof(fx));
    int rc = fixture_read(&fx, dir);
    if (rc != RT_SEC_OK || fx.payload_len < 2) {
        printf("SKIPPED  truncation: cannot read package\n");
        fixture_close(&fx);
        return;
    }
    rc = rt_sec_model_open(&fx.sm, fx.manifest, fx.manifest_len, fx.payload,
                           fx.payload_len - 1, (const char *)fx.pub,
                           (const char *)fx.key, &rt_sec_crypto_mbedtls, 0);
    if (rc == RT_SEC_ERR_BOUNDS || rc == RT_SEC_ERR_FORMAT) {
        printf("PASS  truncation: short payload rejected (%s)\n",
               rt_sec_strerror(rc));
    } else {
        printf("FAIL  truncation: short payload gave %s\n",
               rt_sec_strerror(rc));
        if (rc == RT_SEC_OK) {
            rt_sec_model_close(&fx.sm);
        }
        g_failures++;
    }
    fixture_close(&fx);
}

static void test_invalid_routing(const char *dir)
{
    // The fixture holds the model and MoE state, about 15 KiB. Keep it out of
    // the 16 KiB main-task stack.
    static fixture_t fx;
    int rc = fixture_open(&fx, dir);
    if (rc != RT_SEC_OK) {
        printf("SKIPPED  routing: open %s\n", rt_sec_strerror(rc));
        fixture_close(&fx);
        return;
    }
    bool ok = rt_sec_moe_set_top_k(&fx.smm, 0) == RT_SEC_ERR_ARG &&
              rt_sec_moe_set_top_k(&fx.smm, (int)fx.smm.experts + 1) ==
                  RT_SEC_ERR_ARG &&
              rt_sec_moe_force_expert(&fx.smm, (int)fx.smm.experts) ==
                  RT_SEC_ERR_ARG &&
              rt_sec_moe_open(&fx.smm, &fx.sm) == RT_SEC_ERR_ARG;
    if (ok) {
        printf("PASS  routing: invalid top-k, expert id and double bind "
               "rejected\n");
    } else {
        printf("FAIL  routing: an invalid routing call was accepted\n");
        g_failures++;
    }
    fixture_close(&fx);
}

// ------------------------------------------------------------------- main --

void app_main(void)
{
    printf("MOE_STREAM_EXEC ready\n");
    fflush(stdout);

    if (!mount_sd()) {
        printf("FAIL  SD mount\n");
        printf("MOE_STREAM_EXEC_DONE\n");
        return;
    }

    if (access(M8_PATH, R_OK) != 0 || access(MOE_PATH, R_OK) != 0) {
        printf("BLOCKED  synthetic .m8/MOE1 pair not installed\n");
        printf("MOE_STREAM_EXEC_DONE\n");
        return;
    }

    int base1[MAX_TOKENS], base2[MAX_TOKENS];
    int64_t dense_us1 = 0, dense_us2 = 0;
    int n1 = dense_generate(1, base1, MAX_TOKENS, &dense_us1);
    int n2 = dense_generate(2, base2, MAX_TOKENS, &dense_us2);
    if (n1 <= 0 || n2 <= 0) {
        printf("MOE_STREAM_EXEC_DONE\n");
        return;
    }
    print_ids("INFO  dense top-1 tokens:", base1, n1);
    print_ids("INFO  dense top-2 tokens:", base2, n2);
    printf("INFO  dense top-1: us=%lld tok_per_s=%.2f\n", (long long)dense_us1,
           dense_us1 > 0 ? (double)n1 * 1e6 / (double)dense_us1 : 0.0);
    printf("INFO  dense top-2: us=%lld tok_per_s=%.2f\n", (long long)dense_us2,
           dense_us2 > 0 ? (double)n2 * 1e6 / (double)dense_us2 : 0.0);

    bool any = false;
    for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
        if (run_package(PACKAGES[i].dir, PACKAGES[i].tile, 1, base1, n1)) {
            any = true;
        }
    }
    for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
        if (run_package(PACKAGES[i].dir, PACKAGES[i].tile, 2, base2, n2)) {
            any = true;
        }
    }

    if (!any) {
        printf("BLOCKED  no M3 package directories installed\n");
    } else {
        // Negative tests need only the first installed package.
        for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
            char path[256];
            snprintf(path, sizeof(path), "%s/manifest.bin", PACKAGES[i].dir);
            if (access(path, R_OK) == 0) {
                test_tamper_selected(PACKAGES[i].dir);
                test_expert_substitution(PACKAGES[i].dir);
                test_directory_modification(PACKAGES[i].dir);
                test_truncated_payload(PACKAGES[i].dir);
                test_invalid_routing(PACKAGES[i].dir);
                break;
            }
        }
    }

#if MOE_ROUTING_STUDY
    if (any) {
        for (size_t i = 0; i < sizeof(PACKAGES) / sizeof(PACKAGES[0]); i++) {
            char path[256];
            snprintf(path, sizeof(path), "%s/manifest.bin", PACKAGES[i].dir);
            if (access(path, R_OK) == 0) {
                routing_study(PACKAGES[i].dir, PACKAGES[i].tile);
            }
        }
    }
#endif

    printf("INFO  energy: BLOCKED, no current-sense instrument (docs/ENERGY.md)\n");
    printf(g_failures ? "FAIL  %d failure(s)\n" : "PASS  0 failure(s)\n",
           g_failures);
    printf("MOE_STREAM_EXEC_DONE\n");
}
