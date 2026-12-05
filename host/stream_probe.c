// SPDX-License-Identifier: GPL-3.0-only
// Host harness for M2: bounded internal-memory tile execution.
//
// It checks four things with the deterministic test-only crypto backend:
//   1. the DMA/in-place AES-CTR probe runs and reports honestly;
//   2. rt_tile_matmul() is bit-identical to the dense int8 kernel for every
//      tile-aligned and tile-unaligned row window;
//   3. a streamed, authenticated model produces the same greedy tokens as the
//      resident dense model it was packaged from;
//   4. a tampered weight tile is rejected before the kernel can consume it,
//      and the exposure counters describe bounded plaintext residency.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/llm.h"
#include "core/model_lib.h"
#include "core/rt_tile_matmul.h"
#include "core/rt_tile_source.h"
#include "core/tokenizer.h"
#include "secure/rt_sec_dma.h"
#include "secure/rt_sec_model.h"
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

// ------------------------------------------------------- resident source ----

// A tile source over resident rows. Used to test the kernel seam without any
// package, so a failure here is a matmul bug and not a loader bug.
typedef struct {
    const int8_t *q;
    const float *scale;
    uint32_t stride;
    uint32_t rows;
    uint32_t per;
    uint32_t fetch_count;
    rt_tile_source_t api;
} resident_t;

static int resident_fetch(rt_tile_source_t *api, uint32_t tile_index,
                          rt_tile_rows_t *out)
{
    resident_t *r = (resident_t *)api->ctx;
    uint32_t start = tile_index * r->per;
    if (start >= r->rows) {
        return -1;
    }
    uint32_t count = r->rows - start;
    if (count > r->per) {
        count = r->per;
    }
    r->fetch_count++;
    out->q = r->q + (size_t)start * r->stride;
    out->scale = r->scale + start;
    out->rows = count;
    return 0;
}

static void resident_release(rt_tile_source_t *api)
{
    (void)api;
}

static void test_tile_matmul(void)
{
    enum { ROWS = 37, COLS = 48, STRIDE = 48 };
    int8_t q[ROWS * STRIDE];
    float scale[ROWS];
    int8_t act[STRIDE];
    for (int i = 0; i < ROWS * STRIDE; i++) {
        q[i] = (int8_t)((i * 37 + 11) % 255 - 127);
    }
    for (int i = 0; i < ROWS; i++) {
        scale[i] = 0.001f + 0.0005f * (float)(i % 7);
    }
    for (int i = 0; i < STRIDE; i++) {
        act[i] = (int8_t)((i * 13 + 5) % 200 - 100);
    }
    const float xs = 0.0073f;

    resident_t r = {
        .q = q, .scale = scale, .stride = STRIDE, .rows = ROWS, .per = 8,
    };
    r.api.rows = ROWS;
    r.api.cols = COLS;
    r.api.stride = STRIDE;
    r.api.rows_per_tile = r.per;
    r.api.fetch = resident_fetch;
    r.api.release = resident_release;
    r.api.ctx = &r;

    const uint32_t windows[][2] = {
        { 0, 37 }, { 0, 8 }, { 5, 13 }, { 8, 8 }, { 7, 17 }, { 36, 1 },
    };
    for (size_t w = 0; w < sizeof(windows) / sizeof(windows[0]); w++) {
        uint32_t row0 = windows[w][0];
        uint32_t nrows = windows[w][1];
        float dense[64];
        float tiled[64];
        llm_mm_s8_generic(act, q + (size_t)row0 * STRIDE, scale + row0, xs,
                          dense, (int)nrows, STRIDE);
        int rc = rt_tile_matmul(act, STRIDE, &r.api, row0, nrows, xs, tiled);
        CHECK(rc == 0, "tile matmul row0=%u nrows=%u rc=%d", row0, nrows, rc);
        int same = 1;
        for (uint32_t i = 0; i < nrows; i++) {
            if (memcmp(&dense[i], &tiled[i], sizeof(float)) != 0) {
                same = 0;
            }
        }
        CHECK(same, "tile matmul differs from dense row0=%u nrows=%u", row0,
              nrows);
    }
    // Bounds must be rejected, not read past the matrix.
    float out[4];
    CHECK(rt_tile_matmul(act, STRIDE, &r.api, 30, 8, xs, out) != 0,
          "tile matmul accepted an out-of-range window");
    CHECK(rt_tile_matmul(act, STRIDE, &r.api, 0, 0, xs, out) != 0,
          "tile matmul accepted an empty window");
}

// ------------------------------------------------------------ DMA probe ----

static void test_dma_probe(void)
{
    static const size_t sizes[] = { 4096, 8192, 16384, 32768 };
    uint8_t key[32];
    for (int i = 0; i < 32; i++) {
        key[i] = (uint8_t)(i * 3 + 1);
    }
    rt_sec_dma_report_t rep;
    int rc = rt_sec_dma_probe(&TOY_OPS, key, sizes, 4, &rep);
    CHECK(rc == 0, "dma probe rc=%d", rc);
    CHECK(rep.tile_count == 4, "dma probe tile_count=%u",
          (unsigned)rep.tile_count);
    for (size_t i = 0; i < 4; i++) {
        CHECK(rep.tiles[i].allocated, "dma probe tile %zu not allocated", i);
        CHECK(rep.tiles[i].aligned16, "dma probe tile %zu not aligned", i);
        CHECK(rep.tiles[i].ctr_round_trip, "dma probe tile %zu CTR failed", i);
    }
    CHECK(rep.largest_ok == 32768, "dma probe largest_ok=%u",
          (unsigned)rep.largest_ok);
}

// ------------------------------------------------------- greedy helpers ----

static int greedy(llm_t *m, tokenizer_t *tok, const char *prompt, int *out,
                  int cap)
{
    int ids[256];
    int n = tok_encode(tok, prompt, 1, ids, 256);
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

static void test_stream_matches_dense(const char *model_path,
                                      const char *pkg_dir)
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

    int dense_ids[8];
    int dn = greedy(&dense, &dtok, "hello", dense_ids, 8);
    CHECK(dn == 8, "dense greedy produced %d tokens", dn);

    char manifest_path[512];
    char payload_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", pkg_dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", pkg_dir);
    size_t manifest_len = 0, payload_len = 0;
    uint8_t *manifest = read_file(manifest_path, &manifest_len);
    uint8_t *payload = read_file(payload_path, &payload_len);
    CHECK(manifest && payload, "cannot read package files");
    if (!manifest || !payload) {
        free(manifest);
        free(payload);
        llm_free_state(&dense);
        tok_free(&dtok);
        return;
    }

    rt_sec_model_t sm;
    rc = rt_sec_model_open(&sm, manifest, manifest_len, payload, payload_len,
                           "TESTPUB\n", "TESTPRIV\n", &TOY_OPS, 0);
    CHECK(rc == RT_SEC_OK, "streaming open rc=%s", rt_sec_strerror(rc));
    if (rc == RT_SEC_OK) {
        int stream_ids[8];
        int sn = greedy(&sm.llm, &sm.tok, "hello", stream_ids, 8);
        CHECK(sn == dn, "streamed greedy produced %d tokens, dense %d", sn, dn);
        if (sn == dn) {
            int same = 1;
            for (int i = 0; i < sn; i++) {
                if (stream_ids[i] != dense_ids[i]) {
                    same = 0;
                }
            }
            CHECK(same, "streamed greedy tokens differ from dense");
            printf("INFO  greedy dense :");
            for (int i = 0; i < dn; i++) printf(" %d", dense_ids[i]);
            printf("\nINFO  greedy stream:");
            for (int i = 0; i < sn; i++) printf(" %d", stream_ids[i]);
            printf("\n");
        }

        const rt_sec_exposure_t *e = rt_sec_model_exposure(&sm);
        uint64_t straddles = 0;
        bool must_straddle = false;
        for (int i = 0; i < 8; i++) {
            const rt_sec_qmat_source_t *s = &sm.sources[i];
            straddles += s->straddles;
            if (s->rows > s->scale_rows_per_tile &&
                s->q8_rows_per_tile > 0 &&
                (s->q8_rows_per_tile >= s->scale_rows_per_tile ||
                 s->scale_rows_per_tile % s->q8_rows_per_tile != 0)) {
                must_straddle = true;
            }
        }
        printf("INFO  q8/scale straddles: %llu must=%d\n",
               (unsigned long long)straddles, (int)must_straddle);
        if (must_straddle) {
            CHECK(straddles > 0, "q8/scale straddle path was not exercised");
        }
        size_t tile = sm.pkg.tile_size + RT_SEC_TAG_BYTES;
        CHECK(e->decrypted_bytes > 0, "exposure recorded no decrypted bytes");
        CHECK(e->distinct_bytes > 0, "exposure recorded no distinct bytes");
        CHECK(e->distinct_bytes <= e->decrypted_bytes,
              "distinct bytes exceed decrypted bytes");
        // Two tiles plus at most one joined scale tile. The join holds
        // tile_size / row_stride floats, which is at most tile_size / 4 bytes
        // for a 16-byte minimum row stride. It is only used when a q8 tile
        // crosses a scale-tile boundary.
        size_t bound = 2 * tile + tile / 4;
        CHECK(e->peak_bytes <= bound,
              "peak residency %llu exceeds two tiles plus join (%zu)",
              (unsigned long long)e->peak_bytes, bound);
        CHECK(e->integrated_byte_us > 0, "no integrated exposure measured");
        printf("INFO  exposure: peak=%llu B integrated=%llu B.us "
               "decrypted=%llu B distinct=%llu B ciphertext=%llu B tiles=%llu\n",
               (unsigned long long)e->peak_bytes,
               (unsigned long long)e->integrated_byte_us,
               (unsigned long long)e->decrypted_bytes,
               (unsigned long long)e->distinct_bytes,
               (unsigned long long)e->ciphertext_bytes,
               (unsigned long long)e->tiles);
        rt_sec_model_close(&sm);
    }

    free(manifest);
    free(payload);
    llm_free_state(&dense);
    tok_free(&dtok);
}

static void test_tamper_rejected(const char *pkg_dir)
{
    char manifest_path[512];
    char payload_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.bin", pkg_dir);
    snprintf(payload_path, sizeof(payload_path), "%s/payload.bin", pkg_dir);
    size_t manifest_len = 0, payload_len = 0;
    uint8_t *manifest = read_file(manifest_path, &manifest_len);
    uint8_t *payload = read_file(payload_path, &payload_len);
    CHECK(manifest && payload, "cannot read package for tamper test");
    if (!manifest || !payload) {
        free(manifest);
        free(payload);
        return;
    }

    // Flip one byte in the first ciphertext tile record. The package root pass
    // reads tags only, so this must fail before any tile is decrypted.
    uint8_t *bad = malloc(payload_len);
    CHECK(bad != NULL, "no memory for tamper copy");
    if (bad) {
        memcpy(bad, payload, payload_len);
        // Payload offsets in a revision 2 package start after the manifest and
        // envelope, so any byte in the middle is ciphertext or a tag.
        bad[payload_len / 2] ^= 0x40;
        rt_sec_model_t sm;
        int rc = rt_sec_model_open(&sm, manifest, manifest_len, bad,
                                   payload_len, "TESTPUB\n", "TESTPRIV\n",
                                   &TOY_OPS, 0);
        CHECK(rc != RT_SEC_OK, "tampered payload was accepted");
        CHECK(rc == RT_SEC_ERR_TAG || rc == RT_SEC_ERR_ROOT ||
                  rc == RT_SEC_ERR_PACKAGE_ROOT,
              "tampered payload failed with unexpected %s",
              rt_sec_strerror(rc));
        if (rc == RT_SEC_OK) {
            rt_sec_model_close(&sm);
        }
        free(bad);
    }

    // A bad publisher signature must be rejected before key unwrap.
    rt_sec_model_t sm;
    int rc = rt_sec_model_open(&sm, manifest, manifest_len, payload,
                               payload_len, "OTHERPUB\n", "TESTPRIV\n",
                               &TOY_OPS, 0);
    CHECK(rc == RT_SEC_ERR_SIGNATURE,
          "bad publisher signature gave %s", rt_sec_strerror(rc));

    free(manifest);
    free(payload);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s MODEL.m8 PACKAGE_DIR\n", argv[0]);
        return 2;
    }
    test_tile_matmul();
    test_dma_probe();
    test_stream_matches_dense(argv[1], argv[2]);
    test_tamper_rejected(argv[2]);

    printf("%s %d checks, %d failure(s)\n", g_failures ? "FAIL" : "PASS",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
