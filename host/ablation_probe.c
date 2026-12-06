// SPDX-License-Identifier: GPL-3.0-only
// Host ablation harness for the M2/M3 tile pipeline.
//
// This validates the ablation plumbing and the stage profiler with the
// deterministic test-only crypto backend. It is not a performance result: the
// crypto backend is not mbedTLS and the host is not an ESP32-S3. The device
// harness in examples/moe_ablation produces the published numbers.
//
// Modes:
//   full              read + HMAC + AES + matmul
//   plain_tiled       read + matmul
//   auth_only         read + HMAC + matmul
//   crypto_nocompute  read + HMAC + AES
//   read_only         read only
//
// The full mode must reproduce the resident dense greedy tokens. The other
// modes are timing-only and are expected to differ.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/llm.h"
#include "core/model_lib.h"
#include "core/moe.h"
#include "core/tokenizer.h"
#include "platform/rt_platform.h"
#include "secure/rt_sec_model.h"
#include "secure/rt_sec_moe.h"
#include "secure/rt_sec_profile.h"
#include "toy_crypto.h"

#define PROMPT "hello"
#define GEN 4
#define MAX_IDS 256

typedef struct {
    uint8_t *manifest;
    size_t manifest_len;
    uint8_t *payload;
    size_t payload_len;
} pkg_t;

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

static int load_pkg(pkg_t *p, const char *dir)
{
    char path[512];
    memset(p, 0, sizeof(*p));
    snprintf(path, sizeof(path), "%s/manifest.bin", dir);
    p->manifest = read_file(path, &p->manifest_len);
    snprintf(path, sizeof(path), "%s/payload.bin", dir);
    p->payload = read_file(path, &p->payload_len);
    return (p->manifest && p->payload) ? 0 : -1;
}

static void free_pkg(pkg_t *p)
{
    free(p->manifest);
    free(p->payload);
    memset(p, 0, sizeof(*p));
}

static int dense_tokens(const char *m8, const char *moe, int *out, int cap)
{
    llm_t llm;
    tokenizer_t tok;
    memset(&llm, 0, sizeof(llm));
    memset(&tok, 0, sizeof(tok));
    if (model_load_m8(m8, &llm, &tok) != MODEL_OK) {
        return -1;
    }
    moe_stage_t st;
    memset(&st, 0, sizeof(st));
    if (moe_stage_file(moe, &st) != MOE_OK) {
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    if (moe_bind(&llm, &st) != MOE_OK) {
        moe_stage_free(&st);
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    moe_set_top_k(&llm, 1);
    int ids[MAX_IDS];
    int n = tok_encode(&tok, PROMPT, 1, ids, MAX_IDS);
    if (n <= 0) {
        moe_unbind(&llm);
        llm_free_state(&llm);
        tok_free(&tok);
        return -1;
    }
    int pos = 0;
    for (int i = 0; i < n; i++) {
        if (llm_forward_int8(&llm, ids[i], pos++, llm.logits) != 0) {
            n = -1;
            goto out;
        }
    }
    for (int g = 0; g < GEN && g < cap; g++) {
        out[g] = argmax(llm.logits, llm.vocab_size);
        if (llm_forward_int8(&llm, out[g], pos++, llm.logits) != 0) {
            n = -1;
            goto out;
        }
    }
    n = GEN < cap ? GEN : cap;
out:
    moe_unbind(&llm);
    llm_free_state(&llm);
    tok_free(&tok);
    return n;
}

static void print_profile(const char *mode)
{
    for (int s = 0; s < RT_SEC_PROF_COUNT; s++) {
        rt_sec_prof_summary_t sum;
        rt_sec_profile_summary(s, &sum);
        if (sum.count == 0) {
            continue;
        }
        printf("PROF mode=%s stage=%s count=%u total_us=%llu median_us=%u "
               "p95_us=%u max_us=%u overflow=%u\n",
               mode, rt_sec_profile_name(s), sum.count,
               (unsigned long long)sum.total_us, sum.median_us, sum.p95_us,
               sum.max_us, sum.overflow);
    }
}

static int run_mode(const char *mode, uint32_t bench, const pkg_t *pkg,
                    const int *ref, int ref_n)
{
    rt_sec_model_t sm;
    rt_sec_moe_t smm;
    memset(&sm, 0, sizeof(sm));
    memset(&smm, 0, sizeof(smm));
    int rc = rt_sec_model_open_ex(&sm, pkg->manifest, pkg->manifest_len,
                                  pkg->payload, pkg->payload_len, "TESTPUB\n",
                                  "TESTPRIV\n", &TOY_OPS, 0, bench);
    if (rc != RT_SEC_OK) {
        printf("FAIL  mode=%s open rc=%s\n", mode, rt_sec_strerror(rc));
        return 1;
    }
    rc = rt_sec_moe_open_ex(&smm, &sm, bench);
    if (rc != RT_SEC_OK) {
        printf("FAIL  mode=%s moe open rc=%s\n", mode, rt_sec_strerror(rc));
        rt_sec_model_close(&sm);
        return 1;
    }
    rt_sec_moe_set_top_k(&smm, 1);

    int ids[MAX_IDS];
    int n = rt_sec_model_encode(&sm, PROMPT, 1, ids, MAX_IDS);
    if (n <= 0) {
        printf("FAIL  mode=%s encode rc=%d\n", mode, n);
        rt_sec_moe_close(&smm);
        rt_sec_model_close(&sm);
        return 1;
    }

    rt_sec_profile_reset();
    int64_t t0 = rt_now_us();
    int pos = 0;
    for (int i = 0; i < n; i++) {
        rc = rt_sec_model_forward(&sm, ids[i], pos++, sm.llm.logits);
        if (rc != RT_SEC_OK) {
            printf("FAIL  mode=%s forward rc=%s\n", mode,
                   rt_sec_strerror(rc));
            return 1;
        }
    }
    int gen[GEN];
    for (int g = 0; g < GEN; g++) {
        gen[g] = argmax(sm.llm.logits, sm.llm.vocab_size);
        rc = rt_sec_model_forward(&sm, gen[g], pos++, sm.llm.logits);
        if (rc != RT_SEC_OK) {
            printf("FAIL  mode=%s generate rc=%s\n", mode,
                   rt_sec_strerror(rc));
            return 1;
        }
    }
    int64_t us = rt_now_us() - t0;

    int fail = 0;
    if (bench == 0) {
        for (int g = 0; g < GEN && g < ref_n; g++) {
            if (gen[g] != ref[g]) {
                printf("FAIL  mode=%s token %d %d != dense %d\n", mode, g,
                       gen[g], ref[g]);
                fail++;
            }
        }
    }
    printf("MODE  %-16s us=%lld tok_per_s=%.2f tokens=%d,%d,%d,%d\n", mode,
           (long long)us, (double)(GEN * 1e6) / (double)us, gen[0], gen[1],
           gen[2], gen[3]);
    const rt_sec_exposure_t *be = rt_sec_model_exposure(&sm);
    rt_sec_moe_stats_t st;
    rt_sec_moe_get_stats(&smm, &st);
    printf("EXPO  %-16s backbone_cipher=%llu expert_cipher=%llu "
           "expert_plain=%llu expert_distinct=%llu\n",
           mode, (unsigned long long)be->ciphertext_bytes,
           (unsigned long long)st.expert_ciphertext_bytes,
           (unsigned long long)st.expert_decrypted_bytes,
           (unsigned long long)st.expert_distinct_bytes);
    print_profile(mode);

    rt_sec_moe_close(&smm);
    rt_sec_model_close(&sm);
    return fail;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s model.m8 model.moe package_dir\n", argv[0]);
        return 2;
    }
    pkg_t pkg;
    if (load_pkg(&pkg, argv[3]) != 0) {
        fprintf(stderr, "cannot read package in %s\n", argv[3]);
        return 2;
    }
    int ref[GEN];
    int rn = dense_tokens(argv[1], argv[2], ref, GEN);
    if (rn <= 0) {
        fprintf(stderr, "dense reference failed\n");
        free_pkg(&pkg);
        return 2;
    }
    printf("DENSE tokens=%d,%d,%d,%d\n", ref[0], ref[1], ref[2], ref[3]);

    struct {
        const char *name;
        uint32_t bench;
    } modes[] = {
        { "full", 0 },
        { "plain_tiled", RT_SEC_BENCH_NO_AUTH | RT_SEC_BENCH_NO_DECRYPT },
        { "auth_only", RT_SEC_BENCH_NO_DECRYPT },
        { "crypto_nocompute", RT_SEC_BENCH_NO_MATMUL },
        { "read_only", RT_SEC_BENCH_NO_AUTH | RT_SEC_BENCH_NO_DECRYPT |
                           RT_SEC_BENCH_NO_MATMUL },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        fails += run_mode(modes[i].name, modes[i].bench, &pkg, ref, rn);
    }
    free_pkg(&pkg);
    printf("%s  %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
