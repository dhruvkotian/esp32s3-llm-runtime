// SPDX-License-Identifier: GPL-3.0-only
// Tokenizer memory and time probe.
//
// The sorted lookup index is built once at parse time in PSRAM. This probe
// measures it instead of inferring it from the source:
//
//   * requested and allocator-rounded bytes for the live index;
//   * requested and allocator-rounded bytes for the merge-sort scratch buffer,
//     which is freed before tok_parse() returns;
//   * the vocabulary pool and the parse wall time;
//   * encode time for 16, 128 and 512 tokens on 259, 4096 and 16384 entries;
//   * cancellation through tok_encode_ex().
//
// The host has one heap, so the snapshot's PSRAM fields are zero here. On a
// board the same numbers are the PSRAM before/after and the largest free PSRAM
// block; the index request is V*4 and the transient peak is one extra V*4.
//
// Usage: tokenizer_probe

#include <stdbool.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/tokenizer.h"
#include "platform/rt_platform.h"

static int g_checks;
static int g_fails;

static void check(bool ok, const char *name)
{
    g_checks++;
    if (!ok) {
        g_fails++;
    }
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

// A structurally valid llama2.c tokenizer: the three control pieces, the 256
// byte tokens, then `extra` unique filler pieces. Scores descend so the merge
// loop has a defined order, but the filler never occurs in the probe text.
static uint8_t *make_vocab(int vocab, size_t *out_size, int *out_max_len)
{
    const int extra = vocab - 259;
    char **text = calloc((size_t)vocab, sizeof(char *));
    if (!text) {
        return NULL;
    }
    text[0] = strdup("<unk>");
    text[1] = strdup("<s>");
    text[2] = strdup("</s>");
    for (int i = 0; i < 256; i++) {
        char b[8];
        snprintf(b, sizeof(b), "<0x%02X>", i);
        text[3 + i] = strdup(b);
    }
    for (int i = 0; i < extra; i++) {
        char b[16];
        snprintf(b, sizeof(b), "x%05d", i);
        text[259 + i] = strdup(b);
    }

    size_t size = 4;
    int max_len = 0;
    for (int i = 0; i < vocab; i++) {
        size += 8 + strlen(text[i]);
        if ((int)strlen(text[i]) > max_len) {
            max_len = (int)strlen(text[i]);
        }
    }
    uint8_t *blob = malloc(size);
    if (!blob) {
        for (int i = 0; i < vocab; i++) {
            free(text[i]);
        }
        free(text);
        return NULL;
    }
    put32(blob, (uint32_t)max_len);
    size_t off = 4;
    for (int i = 0; i < vocab; i++) {
        float score = 10.0f - (float)i * 0.001f;
        int32_t len = (int32_t)strlen(text[i]);
        memcpy(blob + off, &score, 4);
        memcpy(blob + off + 4, &len, 4);
        memcpy(blob + off + 8, text[i], (size_t)len);
        off += 8 + (size_t)len;
        free(text[i]);
    }
    free(text);
    *out_size = size;
    *out_max_len = max_len;
    return blob;
}

typedef struct {
    const volatile bool *cancel;
    int64_t delay_us;
} cancel_arg_t;

static void *cancel_thread(void *p)
{
    cancel_arg_t *a = (cancel_arg_t *)p;
    int64_t until = rt_now_us() + a->delay_us;
    while (rt_now_us() < until) {
    }
    *(volatile bool *)a->cancel = true;
    return NULL;
}

static void measure(int vocab)
{
    size_t size = 0;
    int max_len = 0;
    uint8_t *blob = make_vocab(vocab, &size, &max_len);
    check(blob != NULL, "build a synthetic vocabulary blob");
    if (!blob) {
        return;
    }

    rt_mem_snapshot_t before;
    rt_mem_snapshot_t after;
    rt_mem_snapshot(&before);

    tokenizer_t tok;
    int64_t t0 = rt_now_us();
    int rc = tok_parse(&tok, blob, size, vocab);
    int64_t parse_us = rt_now_us() - t0;
    rt_mem_snapshot(&after);
    check(rc == 0, "parse the synthetic vocabulary");
    if (rc != 0) {
        free(blob);
        return;
    }

    check(tok.max_token_length == max_len, "max token length survives");
    // The index must actually be sorted, otherwise the binary search can miss
    // a present piece. Sample consecutive entries rather than the whole list.
    bool sorted = true;
    for (int i = 1; i < vocab; i++) {
        if (strcmp(tok.vocab[tok.sorted[i - 1]], tok.vocab[tok.sorted[i]]) > 0) {
            sorted = false;
            break;
        }
    }
    check(sorted, "the lookup index is sorted");
    check(tok_test_index_req == (size_t)vocab * sizeof(int),
          "index request is four bytes per entry");
    check(tok_test_temp_req == (size_t)vocab * sizeof(int),
          "merge-sort scratch is four bytes per entry");
    check(tok_test_index_actual >= tok_test_index_req,
          "allocator kept at least the requested index");

    // Encode at three prompt lengths. One ASCII byte becomes one byte-fallback
    // token, so the text length is the token count.
    const int lens[3] = {16, 128, 512};
    int *out = malloc(8192 * sizeof(int));
    check(out != NULL, "allocate the encode buffer");
    int64_t enc_us[3] = {0, 0, 0};
    int enc_n[3] = {0, 0, 0};
    if (out) {
        for (int k = 0; k < 3; k++) {
            char *text = malloc((size_t)lens[k] + 1);
            if (!text) {
                check(false, "allocate the prompt");
                continue;
            }
            for (int i = 0; i < lens[k]; i++) {
                text[i] = (char)('a' + (i % 26));
            }
            text[lens[k]] = '\0';
            t0 = rt_now_us();
            int n = tok_encode(&tok, text, 0, out, 8192);
            enc_us[k] = rt_now_us() - t0;
            enc_n[k] = n;
            free(text);
        }
        check(enc_n[0] > 0 && enc_n[1] > 0 && enc_n[2] > 0,
              "encode all three prompt lengths");
        check(enc_n[2] > enc_n[1] && enc_n[1] > enc_n[0],
              "token count grows with the prompt");

        // A pre-set cancel flag is noticed before any work is done.
        volatile bool cancel = true;
        int crc = tok_encode_ex(&tok, "abcdefghij", 0, out, 8192, &cancel);
        check(crc == TOK_ERR_CANCELLED, "a cancelled encode is refused");

        // A cancel that arrives during a long encode must stop it without
        // waiting for the whole merge loop. The thread only sets a flag.
        cancel = false;
        cancel_arg_t arg = {&cancel, 50};
        pthread_t th;
        if (pthread_create(&th, NULL, cancel_thread, &arg) == 0) {
            char *longtext = malloc(4097);
            if (longtext) {
                for (int i = 0; i < 4096; i++) {
                    longtext[i] = (char)('A' + (i % 26));
                }
                longtext[4096] = '\0';
                t0 = rt_now_us();
                int n = tok_encode_ex(&tok, longtext, 0, out, 8192, &cancel);
                int64_t us = rt_now_us() - t0;
                check(n == TOK_ERR_CANCELLED, "a mid-encode cancel is honoured");
                check(us < 2000000, "a mid-encode cancel is bounded");
                free(longtext);
            } else {
                check(false, "allocate the long prompt");
            }
            pthread_join(th, NULL);
        } else {
            check(false, "start the cancel thread");
        }
    }
    free(out);

    size_t pointers = (size_t)vocab * sizeof(char *);
    size_t scores = (size_t)vocab * sizeof(float);
    printf("TOKENIZER vocab=%d parse_us=%lld index_req=%zu index_alloc=%zu "
           "temp_req=%zu temp_alloc=%zu pool_alloc=%zu "
           "pointers=%zu scores=%zu heap_before=%zu heap_after=%zu "
           "largest_before=%zu largest_after=%zu "
           "enc16=%lld enc128=%lld enc512=%lld tok16=%d tok128=%d tok512=%d\n",
           vocab, (long long)parse_us, tok_test_index_req,
           tok_test_index_actual, tok_test_temp_req, tok_test_temp_actual,
           tok_test_pool_actual, pointers, scores, before.internal.free,
           after.internal.free, before.internal.largest,
           after.internal.largest, (long long)enc_us[0],
           (long long)enc_us[1], (long long)enc_us[2], enc_n[0], enc_n[1],
           enc_n[2]);

    tok_free(&tok);
    free(blob);
}

int main(void)
{
    const int vocabs[3] = {259, 4096, 16384};
    for (int i = 0; i < 3; i++) {
        measure(vocabs[i]);
    }
    printf("tokenizer checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
