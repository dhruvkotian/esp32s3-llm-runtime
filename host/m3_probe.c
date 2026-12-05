// SPDX-License-Identifier: GPL-3.0-only
// Host harness for M3: selective authenticated MoE expert execution.
//
// It drives the real secure loader and the real int8 engine with the
// deterministic test-only crypto backend. It checks:
//   1. the secure MoE path produces the same tokens and logits as the dense
//      resident MoE path for top-1 and top-2;
//   2. an unselected expert's payload range is never read during inference;
//   3. the exposure counters describe bounded expert plaintext residency;
//   4. selected-expert tampering, expert-ID substitution, directory
//      modification, truncation and invalid routing all fail closed.
//
// The fixtures are synthetic. This proves the directory, selection, tile
// execution, straddle fix and negative-test coverage, not real MoE quality.

#include <math.h>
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
#include "toy_crypto.h"

static int g_failures;
static int g_checks;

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

typedef struct {
    uint8_t *manifest;
    size_t manifest_len;
    uint8_t *payload;
    size_t payload_len;
    rt_sec_model_t sm;
    rt_sec_moe_t smm;
    bool model_open;
    bool moe_open;
} sec_fixture_t;

static void sec_close(sec_fixture_t *fx)
{
    if (fx->moe_open) {
        rt_sec_moe_close(&fx->smm);
        fx->moe_open = false;
    }
    if (fx->model_open) {
        rt_sec_model_close(&fx->sm);
        fx->model_open = false;
    }
    free(fx->manifest);
    free(fx->payload);
    memset(fx, 0, sizeof(*fx));
}

static int sec_open(sec_fixture_t *fx, const char *pkg_dir)
{
    memset(fx, 0, sizeof(*fx));
    char manifest_path[512], payload_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", pkg_dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", pkg_dir);
    fx->manifest = read_file(manifest_path, &fx->manifest_len);
    fx->payload = read_file(payload_path, &fx->payload_len);
    if (!fx->manifest || !fx->payload) {
        return RT_SEC_ERR_IO;
    }
    int rc = rt_sec_model_open(&fx->sm, fx->manifest, fx->manifest_len,
                               fx->payload, fx->payload_len, "TESTPUB\n",
                               "TESTPRIV\n", &TOY_OPS, 0);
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

// ------------------------------------------------------- reference compare ---

static void compare_logits(const char *label, const float *a, const float *b,
                           int n)
{
    int diff = 0;
    float maxdiff = 0.0f;
    for (int i = 0; i < n; i++) {
        if (memcmp(&a[i], &b[i], sizeof(float)) != 0) {
            diff++;
        }
        float d = fabsf(a[i] - b[i]);
        if (d > maxdiff) {
            maxdiff = d;
        }
    }
    CHECK(diff == 0, "%s: %d logits differ (max |d|=%g)", label, diff,
          (double)maxdiff);
}

static void test_matches_dense(const char *model_path, const char *moe_path,
                               const char *pkg_dir, int k)
{
    llm_t dense;
    tokenizer_t dtok;
    memset(&dense, 0, sizeof(dense));
    memset(&dtok, 0, sizeof(dtok));
    int rc = model_load_m8(model_path, &dense, &dtok);
    CHECK(rc == MODEL_OK, "dense load rc=%d", rc);
    if (rc != MODEL_OK) {
        return;
    }
    moe_stage_t st;
    rc = moe_stage_file(moe_path, &st);
    CHECK(rc == MOE_OK, "moe stage rc=%d", rc);
    if (rc != MOE_OK) {
        llm_free_state(&dense);
        tok_free(&dtok);
        return;
    }
    rc = moe_bind(&dense, &st);
    CHECK(rc == MOE_OK, "moe bind rc=%d", rc);
    if (rc != MOE_OK) {
        llm_free_state(&dense);
        tok_free(&dtok);
        return;
    }
    moe_set_top_k(&dense, k);

    sec_fixture_t fx;
    rc = sec_open(&fx, pkg_dir);
    CHECK(rc == RT_SEC_OK, "secure open k=%d rc=%s", k, rt_sec_strerror(rc));
    if (rc != RT_SEC_OK) {
        sec_close(&fx);
        llm_free_state(&dense);
        tok_free(&dtok);
        return;
    }
    rc = rt_sec_moe_set_top_k(&fx.smm, k);
    CHECK(rc == RT_SEC_OK, "secure set_top_k k=%d rc=%s", k,
          rt_sec_strerror(rc));

    int ids[256];
    int n = tok_encode(&dtok, "hello", 1, ids, 256);
    CHECK(n > 0, "encode produced %d ids", n);
    int sids[256];
    int sn = rt_sec_model_encode(&fx.sm, "hello", 1, sids, 256);
    CHECK(sn == n, "tokenizers disagree: dense %d secure %d", n, sn);
    for (int i = 0; i < n && i < sn; i++) {
        CHECK(ids[i] == sids[i], "token %d differs: %d vs %d", i, ids[i],
              sids[i]);
    }

    int pos = 0;
    for (int i = 0; i < n; i++) {
        rc = llm_forward_int8(&dense, ids[i], pos, dense.logits);
        CHECK(rc == 0, "dense forward %d rc=%d", i, rc);
        rc = rt_sec_model_forward(&fx.sm, ids[i], pos, fx.sm.llm.logits);
        CHECK(rc == RT_SEC_OK, "secure forward %d rc=%s", i,
              rt_sec_strerror(rc));
        compare_logits("prompt", dense.logits, fx.sm.llm.logits,
                       dense.vocab_size);
        pos++;
    }
    for (int g = 0; g < 4; g++) {
        int tok = argmax(dense.logits, dense.vocab_size);
        rc = llm_forward_int8(&dense, tok, pos, dense.logits);
        CHECK(rc == 0, "dense generate %d rc=%d", g, rc);
        rc = rt_sec_model_forward(&fx.sm, tok, pos, fx.sm.llm.logits);
        CHECK(rc == RT_SEC_OK, "secure generate %d rc=%s", g,
              rt_sec_strerror(rc));
        compare_logits("generate", dense.logits, fx.sm.llm.logits,
                       dense.vocab_size);
        int dbest = argmax(dense.logits, dense.vocab_size);
        int sbest = argmax(fx.sm.llm.logits, fx.sm.llm.vocab_size);
        CHECK(sbest == dbest, "greedy id differs at %d: %d vs %d", g, dbest,
              sbest);
        pos++;
    }

    rt_sec_moe_stats_t stats;
    rt_sec_moe_get_stats(&fx.smm, &stats);
    printf("INFO  k=%d route_calls=%u selected=%u unselected=%u "
           "distinct_selected=%u distinct_unselected=%u\n", k,
           stats.route_calls, stats.selected_experts, stats.unselected_experts,
           stats.distinct_selected, stats.distinct_unselected);
    CHECK(stats.route_calls > 0, "secure MoE hook never ran");
    CHECK(stats.selected_experts == stats.route_calls * (uint32_t)k,
          "selected count %u does not match calls %u * k %d",
          stats.selected_experts, stats.route_calls, k);
    CHECK(stats.expert_decrypted_bytes > 0, "no expert plaintext decrypted");
    CHECK(stats.expert_ciphertext_bytes >= stats.expert_decrypted_bytes,
          "ciphertext %llu < decrypted %llu",
          (unsigned long long)stats.expert_ciphertext_bytes,
          (unsigned long long)stats.expert_decrypted_bytes);
    CHECK(stats.expert_distinct_bytes <= stats.expert_decrypted_bytes,
          "distinct expert bytes exceed decrypted");

    // Straddle coverage. A q8 tile crosses a scale-tile boundary when the
    // matrix is taller than one scale tile and the row counts do not divide.
    // The wide fixture (hidden=520) triggers it; the small fixture does not.
    uint64_t straddles = 0;
    bool must_straddle = false;
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        for (uint32_t r = 0; r < 3; r++) {
            const rt_sec_qmat_source_t *s = &fx.smm.src[e][r];
            straddles += s->straddles;
            if (s->rows > s->scale_rows_per_tile &&
                s->q8_rows_per_tile > 0 &&
                (s->q8_rows_per_tile >= s->scale_rows_per_tile ||
                 s->scale_rows_per_tile % s->q8_rows_per_tile != 0)) {
                must_straddle = true;
            }
        }
    }
    printf("INFO  q8/scale straddles=%llu must=%d\n",
           (unsigned long long)straddles, (int)must_straddle);
    if (must_straddle) {
        CHECK(straddles > 0, "straddle path was not exercised");
    }

    sec_close(&fx);
    llm_free_state(&dense);
    tok_free(&dtok);
}

// ------------------------------------------------------ selectivity proof ---

typedef struct {
    uint64_t off;
    size_t len;
} read_rec_t;

#define MAX_READS 200000
static read_rec_t g_reads[MAX_READS];
static size_t g_nreads;

static void record_read(void *ctx, uint64_t off, size_t bytes)
{
    (void)ctx;
    if (g_nreads < MAX_READS) {
        g_reads[g_nreads].off = off;
        g_reads[g_nreads].len = bytes;
        g_nreads++;
    }
}

static bool read_overlaps(uint64_t start, uint64_t end)
{
    for (size_t i = 0; i < g_nreads; i++) {
        uint64_t off = g_reads[i].off;
        uint64_t len = g_reads[i].len;
        if (off < end && off + len > start) {
            return true;
        }
    }
    return false;
}

static void test_selectivity(const char *pkg_dir)
{
    sec_fixture_t fx;
    int rc = sec_open(&fx, pkg_dir);
    CHECK(rc == RT_SEC_OK, "selectivity open rc=%s", rt_sec_strerror(rc));
    if (rc != RT_SEC_OK) {
        sec_close(&fx);
        return;
    }

    // Pin expert 0 for every layer. Experts 1..E-1 are unselected by
    // construction, so any read in their payload range is a failure.
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    CHECK(rc == RT_SEC_OK, "force expert rc=%s", rt_sec_strerror(rc));

    // The selective verifier authenticates expert 0's six roots without
    // decrypting. It must not move the expert plaintext counters.
    rt_sec_moe_stats_t before, after;
    rt_sec_moe_get_stats(&fx.smm, &before);
    rc = rt_sec_moe_verify_expert(&fx.smm, 0);
    CHECK(rc == RT_SEC_OK, "verify expert 0 rc=%s", rt_sec_strerror(rc));
    rt_sec_moe_get_stats(&fx.smm, &after);
    CHECK(after.expert_decrypted_bytes == before.expert_decrypted_bytes,
          "selective verify decrypted plaintext");

    g_nreads = 0;
    fx.sm.payload.on_read = record_read;
    fx.sm.payload.read_ctx = NULL;
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    CHECK(rc == RT_SEC_OK, "selectivity forward rc=%s", rt_sec_strerror(rc));
    fx.sm.payload.on_read = NULL;

    rt_sec_moe_get_stats(&fx.smm, &after);
    printf("INFO  selectivity: reads=%zu expert_cipher=%llu expert_plain=%llu "
           "expert_distinct=%llu expert_peak=%llu integrated=%llu\n",
           g_nreads, (unsigned long long)after.expert_ciphertext_bytes,
           (unsigned long long)after.expert_decrypted_bytes,
           (unsigned long long)after.expert_distinct_bytes,
           (unsigned long long)after.expert_peak_bytes,
           (unsigned long long)after.expert_integrated_byte_us);
    CHECK(after.selected_experts > 0, "no selected expert recorded");
    CHECK(after.distinct_unselected > 0, "the fixture selected every expert");

    int unselected_reads = 0;
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        if (after.route_count[e] != 0) {
            continue;
        }
        for (uint32_t t = 0; t < 6; t++) {
            const rt_sec_entry_t *en =
                &fx.sm.pkg.entries[fx.smm.expert_entry[e][t]];
            if (read_overlaps(en->offset, en->offset + en->length)) {
                unselected_reads++;
            }
        }
    }
    CHECK(unselected_reads == 0,
          "%d unselected expert regions were read during inference",
          unselected_reads);
    // One expert source holds one q8 tile plus one scale tile at a time, plus
    // the optional joined scale rows. The join is at most one q8 tile of fp32
    // scales, so tile_size / 4 is a safe upper bound on its bytes.
    size_t expert_bound = 2u * (size_t)fx.sm.pkg.tile_size +
                          (size_t)fx.sm.pkg.tile_size / 4u;
    CHECK(after.expert_peak_bytes > 0, "no expert plaintext residency measured");
    CHECK(after.expert_peak_bytes <= expert_bound,
          "expert peak %llu exceeds q8+scale+join (%zu)",
          (unsigned long long)after.expert_peak_bytes, expert_bound);

    // Learned top-2 routing: the union of selected experts may grow, but an
    // expert that is never selected must still have no reads.
    rc = rt_sec_moe_force_expert(&fx.smm, -1);
    CHECK(rc == RT_SEC_OK, "unpin expert rc=%s", rt_sec_strerror(rc));
    rc = rt_sec_moe_set_top_k(&fx.smm, 2);
    CHECK(rc == RT_SEC_OK, "top-2 rc=%s", rt_sec_strerror(rc));
    g_nreads = 0;
    fx.sm.payload.on_read = record_read;
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    CHECK(rc == RT_SEC_OK, "top-2 forward rc=%s", rt_sec_strerror(rc));
    fx.sm.payload.on_read = NULL;
    rt_sec_moe_get_stats(&fx.smm, &after);
    unselected_reads = 0;
    for (uint32_t e = 0; e < fx.smm.experts; e++) {
        if (after.route_count[e] != 0) {
            continue;
        }
        for (uint32_t t = 0; t < 6; t++) {
            const rt_sec_entry_t *en =
                &fx.sm.pkg.entries[fx.smm.expert_entry[e][t]];
            if (read_overlaps(en->offset, en->offset + en->length)) {
                unselected_reads++;
            }
        }
    }
    CHECK(unselected_reads == 0,
          "%d unselected expert regions were read under top-2",
          unselected_reads);

    // Throughput on the host. This is not an S3 number.
    int64_t t0 = rt_now_us();
    int forwards = 0;
    for (int i = 0; i < 8; i++) {
        rc = rt_sec_model_forward(&fx.sm, 1, i, fx.sm.llm.logits);
        if (rc != RT_SEC_OK) {
            break;
        }
        rt_sec_moe_note_token(&fx.smm);
        forwards++;
    }
    int64_t dt = rt_now_us() - t0;
    rt_sec_moe_get_stats(&fx.smm, &after);
    double tps = dt > 0 ? (double)forwards * 1e6 / (double)dt : 0.0;
    printf("INFO  throughput: %d forwards in %lld us = %.2f tok/s (host)\n",
           forwards, (long long)dt, tps);
    CHECK(forwards > 0, "throughput loop produced no forwards");

    sec_close(&fx);
}

// ----------------------------------------------------------- negative tests --

static uint32_t entry_first_tile_offset(const rt_sec_entry_t *e)
{
    return (uint32_t)e->offset;
}

static void test_tamper_selected(const char *pkg_dir)
{
    sec_fixture_t fx;
    int rc = sec_open(&fx, pkg_dir);
    CHECK(rc == RT_SEC_OK, "tamper open rc=%s", rt_sec_strerror(rc));
    if (rc != RT_SEC_OK) {
        sec_close(&fx);
        return;
    }
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    CHECK(rc == RT_SEC_OK, "tamper force rc=%s", rt_sec_strerror(rc));
    const rt_sec_entry_t *en = &fx.sm.pkg.entries[fx.smm.expert_entry[0][0]];
    uint32_t off = entry_first_tile_offset(en);
    fx.payload[off] ^= 0x40;
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    CHECK(rc != RT_SEC_OK, "tampered selected expert was accepted");
    CHECK(rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT,
          "tampered expert failed with %s", rt_sec_strerror(rc));
    fx.payload[off] ^= 0x40;
    sec_close(&fx);
}

static void test_expert_substitution(const char *pkg_dir)
{
    sec_fixture_t fx;
    int rc = sec_open(&fx, pkg_dir);
    CHECK(rc == RT_SEC_OK, "substitution open rc=%s", rt_sec_strerror(rc));
    if (rc != RT_SEC_OK) {
        sec_close(&fx);
        return;
    }
    if (fx.smm.experts < 2) {
        sec_close(&fx);
        return;
    }
    rc = rt_sec_moe_force_expert(&fx.smm, 0);
    CHECK(rc == RT_SEC_OK, "substitution force rc=%s", rt_sec_strerror(rc));
    const rt_sec_entry_t *a = &fx.sm.pkg.entries[fx.smm.expert_entry[0][0]];
    const rt_sec_entry_t *b = &fx.sm.pkg.entries[fx.smm.expert_entry[1][0]];
    // The two entries have the same geometry, so their first tile lengths
    // match. Copy expert 1's first tile ciphertext over expert 0's.
    uint32_t plain = a->tile_bytes < a->plaintext_bytes ? a->tile_bytes
                                                        : a->plaintext_bytes;
    memcpy(fx.payload + a->offset, fx.payload + b->offset,
           (size_t)plain + RT_SEC_TAG_BYTES);
    rc = rt_sec_model_forward(&fx.sm, 1, 0, fx.sm.llm.logits);
    CHECK(rc != RT_SEC_OK, "expert-ID substitution was accepted");
    CHECK(rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT,
          "substitution failed with %s", rt_sec_strerror(rc));
    sec_close(&fx);
}

static void test_directory_modification(const char *pkg_dir)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/manifest.bin", pkg_dir);
    size_t len = 0;
    uint8_t *manifest = read_file(path, &len);
    CHECK(manifest != NULL, "cannot read manifest");
    if (!manifest) {
        return;
    }
    // Entry 0's layer field sits at header_bytes + 2. It is covered by the
    // publisher signature but is not part of the geometry consistency check,
    // so parse succeeds and the signature check is the thing that rejects it.
    manifest[RT_SEC_HEADER_BYTES + 2] ^= 0x01;
    sec_fixture_t fx;
    memset(&fx, 0, sizeof(fx));
    snprintf(path, sizeof(path), "%s/payload.bin", pkg_dir);
    fx.payload = read_file(path, &fx.payload_len);
    CHECK(fx.payload != NULL, "cannot read payload");
    if (fx.payload) {
        int rc = rt_sec_model_open(&fx.sm, manifest, len, fx.payload,
                                   fx.payload_len, "TESTPUB\n", "TESTPRIV\n",
                                   &TOY_OPS, 0);
        CHECK(rc == RT_SEC_ERR_SIGNATURE,
              "modified directory gave %s", rt_sec_strerror(rc));
    }
    free(manifest);
    sec_close(&fx);
}

static void test_truncated_payload(const char *pkg_dir)
{
    sec_fixture_t fx;
    memset(&fx, 0, sizeof(fx));
    char path[512];
    snprintf(path, sizeof(path), "%s/manifest.bin", pkg_dir);
    fx.manifest = read_file(path, &fx.manifest_len);
    snprintf(path, sizeof(path), "%s/payload.bin", pkg_dir);
    fx.payload = read_file(path, &fx.payload_len);
    CHECK(fx.manifest && fx.payload, "cannot read package");
    if (fx.manifest && fx.payload) {
        int rc = rt_sec_model_open(&fx.sm, fx.manifest, fx.manifest_len,
                                   fx.payload, fx.payload_len - 1, "TESTPUB\n",
                                   "TESTPRIV\n", &TOY_OPS, 0);
        CHECK(rc != RT_SEC_OK, "truncated payload was accepted");
        CHECK(rc == RT_SEC_ERR_BOUNDS || rc == RT_SEC_ERR_FORMAT,
              "truncated payload gave %s", rt_sec_strerror(rc));
    }
    sec_close(&fx);
}

static void test_invalid_routing(const char *pkg_dir)
{
    sec_fixture_t fx;
    int rc = sec_open(&fx, pkg_dir);
    CHECK(rc == RT_SEC_OK, "routing open rc=%s", rt_sec_strerror(rc));
    if (rc != RT_SEC_OK) {
        sec_close(&fx);
        return;
    }
    CHECK(rt_sec_moe_set_top_k(&fx.smm, 0) == RT_SEC_ERR_ARG,
          "top_k=0 was accepted");
    CHECK(rt_sec_moe_set_top_k(&fx.smm, (int)fx.smm.experts + 1) ==
              RT_SEC_ERR_ARG,
          "top_k above experts was accepted");
    CHECK(rt_sec_moe_force_expert(&fx.smm, (int)fx.smm.experts) ==
              RT_SEC_ERR_ARG,
          "force expert out of range was accepted");
    CHECK(rt_sec_moe_set_top_k(&fx.smm, (int)fx.smm.experts) == RT_SEC_OK,
          "top_k at experts was rejected");
    CHECK(rt_sec_moe_open(&fx.smm, &fx.sm) == RT_SEC_ERR_ARG,
          "a second MoE bind was accepted");
    sec_close(&fx);
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s MODEL.m8 MOE1 PACKAGE_DIR\n", argv[0]);
        return 2;
    }
    test_matches_dense(argv[1], argv[2], argv[3], 1);
    test_matches_dense(argv[1], argv[2], argv[3], 2);
    test_selectivity(argv[3]);
    test_tamper_selected(argv[3]);
    test_expert_substitution(argv[3]);
    test_directory_modification(argv[3]);
    test_truncated_payload(argv[3]);
    test_invalid_routing(argv[3]);

    printf("%s %d checks, %d failure(s)\n", g_failures ? "FAIL" : "PASS",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
