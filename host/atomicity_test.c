// SPDX-License-Identifier: GPL-3.0-only
// Atomic model-switch test. Host only, built with -DRT_TEST_FAULTS.
//
// The contract under test: a failed model switch leaves the previously active
// model loaded and able to generate the same tokens. Failures are injected at
// every stage that can fail after the old arena has been released:
//
//   validation   truncated file, bad magic, bad payload hash, bad header CRC
//   lookup       unknown manifest id
//   allocation   every rt_alloc/rt_alloc_aligned/rt_calloc call in turn
//   activation   a post-commit failure, to exercise the rollback path
//   rollback     the rollback itself failing, which is the one case allowed
//                to empty the context, reported as RT_ERR_ROLLBACK
//
// After every failure the harness generates 24 greedy tokens and compares
// them with the sequence recorded from the original model.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"
#include "rt_platform.h"

void rt_core_test_fail_commit_after(int n);
void rt_core_test_fail_rollback(int on);
void rt_fault_alloc_after(int n);

#define GEN_TOKENS 24
#define ID_CAP 128

static int fails = 0;
static int checks = 0;

static void pass(const char *what)
{
    checks++;
    printf("PASS  %s\n", what);
}

static void fail(const char *what, const char *detail)
{
    checks++;
    fails++;
    printf("FAIL  %s%s%s\n", what, detail && *detail ? ": " : "",
           detail ? detail : "");
}

static int forward_prompt(rt_core_t *c, const char *text, int *ids, int cap)
{
    int n = rt_core_encode(c, text, 1, ids, cap);
    if (n <= 0) {
        return n;
    }
    // The logits for the next token come from forwarding the last prompt id.
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(c, ids[i], i, c->llm.logits) != 0) {
            return -1;
        }
    }
    return n;
}

static int generate(rt_core_t *c, int *out, int n)
{
    int prompt[ID_CAP];
    int pn = forward_prompt(c, "Once upon a time", prompt, ID_CAP);
    if (pn <= 0) {
        return -1;
    }
    int pos = pn;
    for (int i = 0; i < n; i++) {
        int tok = rt_core_argmax(c->llm.logits, c->llm.vocab_size);
        if (tok < 0) {
            return -2;
        }
        out[i] = tok;
        if (rt_core_forward(c, tok, pos, c->llm.logits) != 0) {
            return -3;
        }
        pos++;
    }
    return 0;
}

static bool same(const int *a, const int *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static bool load(rt_core_t *c, const char *m8, const char *moe)
{
    int rc = rt_core_load(c, m8);
    if (rc != RT_OK) {
        printf("      load %s rc=%d\n", m8, rc);
        return false;
    }
    if (moe && strcmp(moe, "-") != 0) {
        rc = rt_core_bind_moe(c, moe);
        if (rc != RT_OK) {
            printf("      bind %s rc=%d\n", moe, rc);
            return false;
        }
        rt_core_set_top_k(c, 1);
    }
    return true;
}

// Switch to a candidate that must fail, then prove the old model still
// generates exactly what it generated before.
static void expect_failure_then_intact(rt_core_t *c, const char *label,
                                       const char *m8, const char *moe,
                                       const int *expect)
{
    int rc = rt_core_load(c, m8);
    if (rc == RT_OK) {
        char detail[96];
        snprintf(detail, sizeof(detail), "load unexpectedly succeeded (%s)", label);
        fail(label, detail);
        return;
    }
    if (!c->model_loaded) {
        char detail[96];
        snprintf(detail, sizeof(detail), "context empty after rc=%d", rc);
        fail(label, detail);
        return;
    }
    int ids[GEN_TOKENS];
    if (generate(c, ids, GEN_TOKENS) != 0) {
        fail(label, "generation failed after the rejected switch");
        return;
    }
    if (!same(ids, expect, GEN_TOKENS)) {
        fail(label, "previous model generated different tokens");
        return;
    }
    pass(label);
    (void)moe;
}

static int read_file(const char *path, unsigned char **out, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(buf);
        return -1;
    }
    fclose(f);
    *out = buf;
    *n = sz;
    return 0;
}

static int write_file(const char *path, const unsigned char *buf, long n)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    size_t w = fwrite(buf, 1, (size_t)n, f);
    fclose(f);
    return w == (size_t)n ? 0 : -1;
}

// Write a copy of `src` with one byte changed at `off`, or truncated to `len`.
static int variant(const char *src, const char *dst, long off, int xor_byte,
                   long len)
{
    unsigned char *buf = NULL;
    long n = 0;
    if (read_file(src, &buf, &n) != 0) {
        return -1;
    }
    if (len > 0 && len < n) {
        n = len;
    }
    if (off >= 0 && off < n) {
        buf[off] ^= (unsigned char)xor_byte;
    }
    int rc = write_file(dst, buf, n);
    free(buf);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr,
                "usage: %s <modelA.m8> <moeA|-> <modelB.m8> <moeB|-> <tmpdir>\n",
                argv[0]);
        return 2;
    }
    const char *mA = argv[1], *moeA = argv[2];
    const char *mB = argv[3], *moeB = argv[4];
    const char *tmp = argv[5];

    char p[512];
    rt_core_t c;
    rt_core_init(&c);

    printf("largest free before: psram=%u internal=%u\n",
           (unsigned)rt_largest_free(RT_MEM_SPIRAM),
           (unsigned)rt_largest_free(RT_MEM_INTERNAL));

    if (!load(&c, mA, moeA)) {
        printf("FAIL  cannot load the reference model\n");
        return 1;
    }
    int idsA[GEN_TOKENS];
    if (generate(&c, idsA, GEN_TOKENS) != 0) {
        printf("FAIL  reference model cannot generate\n");
        return 1;
    }
    printf("reference ids:");
    for (int i = 0; i < GEN_TOKENS; i++) {
        printf("%s%d", i ? "," : " ", idsA[i]);
    }
    printf("largest free after load: psram=%u internal=%u\n",
           (unsigned)rt_largest_free(RT_MEM_SPIRAM),
           (unsigned)rt_largest_free(RT_MEM_INTERNAL));

    // A successful switch, so the reference is not trivially unique.
    if (!load(&c, mB, moeB)) {
        printf("FAIL  cannot load the second model\n");
        return 1;
    }
    int idsB[GEN_TOKENS];
    if (generate(&c, idsB, GEN_TOKENS) != 0) {
        printf("FAIL  second model cannot generate\n");
        return 1;
    }
    if (same(idsA, idsB, GEN_TOKENS)) {
        fail("second model is distinct", "it produced the reference ids");
    } else {
        pass("second model loads and produces different tokens");
    }
    if (!load(&c, mA, moeA)) {
        printf("FAIL  cannot switch back to the reference model\n");
        return 1;
    }
    {
        int again[GEN_TOKENS];
        if (generate(&c, again, GEN_TOKENS) == 0 &&
            same(again, idsA, GEN_TOKENS)) {
            pass("switching back reproduces the reference ids");
        } else {
            fail("switching back reproduces the reference ids", "");
        }
    }

    // --- validation failures ---------------------------------------------
    snprintf(p, sizeof(p), "%s/trunc.m8", tmp);
    if (variant(mB, p, -1, 0, 4160) == 0) {
        expect_failure_then_intact(&c, "truncated candidate", p, moeB, idsA);
    }
    snprintf(p, sizeof(p), "%s/magic.m8", tmp);
    if (variant(mB, p, 0, 0xFF, -1) == 0) {
        expect_failure_then_intact(&c, "bad magic candidate", p, moeB, idsA);
    }
    snprintf(p, sizeof(p), "%s/payload.m8", tmp);
    if (variant(mB, p, 4096 + 16, 0xFF, -1) == 0) {
        expect_failure_then_intact(&c, "corrupt payload candidate", p, moeB, idsA);
    }
    snprintf(p, sizeof(p), "%s/header.m8", tmp);
    if (variant(mB, p, 20, 0xFF, -1) == 0) {
        expect_failure_then_intact(&c, "bad header CRC candidate", p, moeB, idsA);
    }
    {
        int rc = rt_core_load_id(&c, tmp, "no-such-id");
        if (rc == RT_ERR_NOTFOUND && c.model_loaded) {
            int ids[GEN_TOKENS];
            if (generate(&c, ids, GEN_TOKENS) == 0 &&
                same(ids, idsA, GEN_TOKENS)) {
                pass("unknown manifest id leaves the model intact");
            } else {
                fail("unknown manifest id leaves the model intact", "");
            }
        } else {
            fail("unknown manifest id leaves the model intact", "wrong rc");
        }
    }

    // --- allocation failures ---------------------------------------------
    int alloc_points = 0;
    bool stopped = false;
    for (int n = 1; n <= 128 && !stopped; n++) {
        rt_fault_alloc_after(n);
        int rc = rt_core_load(&c, mB);
        rt_fault_alloc_after(0);
        if (rc == RT_OK) {
            // Fewer than n allocations happen in a load; the sweep is done.
            stopped = true;
            if (!load(&c, mA, moeA)) {
                fail("allocation sweep restores the reference", "");
                break;
            }
            break;
        }
        alloc_points++;
        if (!c.model_loaded) {
            char detail[96];
            snprintf(detail, sizeof(detail), "context empty at allocation %d", n);
            fail("allocation failure keeps the model", detail);
            break;
        }
        int ids[GEN_TOKENS];
        if (generate(&c, ids, GEN_TOKENS) != 0 ||
            !same(ids, idsA, GEN_TOKENS)) {
            char detail[96];
            snprintf(detail, sizeof(detail), "wrong tokens at allocation %d", n);
            fail("allocation failure keeps the model", detail);
            break;
        }
    }
    if (alloc_points > 0 && !fails) {
        char detail[96];
        snprintf(detail, sizeof(detail), "%d allocation points", alloc_points);
        pass(detail);
    } else if (alloc_points == 0) {
        fail("allocation fault injection", "no allocation was intercepted");
    }

    // --- post-commit failure ---------------------------------------------
    rt_core_test_fail_commit_after(1);
    {
        int rc = rt_core_load(&c, mB);
        if (rc != RT_OK && c.model_loaded) {
            int ids[GEN_TOKENS];
            if (generate(&c, ids, GEN_TOKENS) == 0 &&
                same(ids, idsA, GEN_TOKENS)) {
                pass("post-commit failure rolls back to the reference");
            } else {
                fail("post-commit failure rolls back to the reference",
                     "wrong tokens");
            }
        } else {
            fail("post-commit failure rolls back to the reference",
                 "load succeeded or context empty");
        }
    }

    // --- rollback failure is the one documented loss ---------------------
    // Force the candidate to fail on its first allocation, then force the
    // rollback itself to fail. That is the only path allowed to empty the
    // context, and it must say so with RT_ERR_ROLLBACK.
    rt_core_test_fail_commit_after(1);
    rt_core_test_fail_rollback(1);
    {
        int rc = rt_core_load(&c, mB);
        rt_core_test_fail_rollback(0);
        if (rc == RT_ERR_ROLLBACK && !c.model_loaded) {
            pass("failed rollback reports RT_ERR_ROLLBACK and empties the context");
        } else {
            char detail[96];
            snprintf(detail, sizeof(detail), "rc=%d loaded=%d", rc,
                     c.model_loaded ? 1 : 0);
            fail("failed rollback is reported explicitly", detail);
        }
    }

    // Reload and confirm the context is still usable after that path.
    if (load(&c, mA, moeA)) {
        int ids[GEN_TOKENS];
        if (generate(&c, ids, GEN_TOKENS) == 0 &&
            same(ids, idsA, GEN_TOKENS)) {
            pass("reload after a failed rollback reproduces the reference");
        } else {
            fail("reload after a failed rollback reproduces the reference", "");
        }
    } else {
        fail("reload after a failed rollback reproduces the reference", "");
    }

    printf("largest free after free: psram=%u internal=%u\n",
           (unsigned)rt_largest_free(RT_MEM_SPIRAM),
           (unsigned)rt_largest_free(RT_MEM_INTERNAL));
    rt_core_free(&c);

    printf("\natomicity checks=%d fails=%d\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
