// SPDX-License-Identifier: GPL-3.0-only
// llama2.c tokenizer (SentencePiece BPE with byte fallback), ported from run.c.
//
// File layout: int32 max_token_length, then vocab_size entries of
// (float32 score, int32 length, bytes). Byte tokens live at ids 3..258
// because the first three entries are <unk>, <s>, </s>, hence the +3
// fallback offset used by run.c and reproduced here.

#include "tokenizer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/rt_platform.h"

#ifdef RT_TEST_TOKENIZER
size_t tok_test_index_req;
size_t tok_test_index_actual;
size_t tok_test_temp_req;
size_t tok_test_temp_actual;
size_t tok_test_pool_actual;
#endif

void tok_free(tokenizer_t *t)
{
    if (!t) {
        return;
    }
    free(t->vocab);
    free(t->scores);
    free(t->pool);
    rt_free(t->sorted);
    memset(t, 0, sizeof(*t));
}

int tok_parse(tokenizer_t *t, const uint8_t *blob, size_t size, int vocab_size)
{
    memset(t, 0, sizeof(*t));
    // The encoder emits a raw byte as id (byte + 3), so the vocabulary must
    // contain the 256 byte tokens at ids 3..258. A smaller vocab would make
    // tok_encode() index past vocab[], which the fuzz target found. Reject it
    // at the parse boundary instead of trusting the caller.
    if (size < 8 || vocab_size < 3 + 256) {
        return -1;
    }
    memcpy(&t->max_token_length, blob, 4);
    // tok_encode() sizes its scratch buffer from this field, so a negative or
    // absurd value turns into a huge allocation. Real tokenizers are far
    // below this bound; the fuzz target found the unbounded case.
    if (t->max_token_length <= 0 || t->max_token_length > 1024) {
        return -1;
    }
    t->vocab_size = vocab_size;
    t->vocab = calloc((size_t)vocab_size, sizeof(char *));
    t->scores = calloc((size_t)vocab_size, sizeof(float));
    t->pool = malloc(size + (size_t)vocab_size + 1);
    if (!t->vocab || !t->scores || !t->pool) {
        tok_free(t);
        return -2;
    }

    size_t off = 4;
    size_t poff = 0;
    for (int i = 0; i < vocab_size; i++) {
        if (off + 8 > size) {
            tok_free(t);
            return -3;
        }
        float score;
        int32_t len;
        memcpy(&score, blob + off, 4);
        off += 4;
        memcpy(&len, blob + off, 4);
        off += 4;
        if (len < 0 || off + (size_t)len > size) {
            tok_free(t);
            return -3;
        }
        t->scores[i] = score;
        memcpy(t->pool + poff, blob + off, (size_t)len);
        t->pool[poff + len] = '\0';
        t->vocab[i] = t->pool + poff;
        poff += (size_t)len + 1;
        off += (size_t)len;
    }

    // Build the lookup index once. A stable bottom-up merge sort keeps equal
    // strings in ascending id order, matching the old linear first-match scan.
    // The index lives in PSRAM: on a large vocabulary it is 4 bytes per entry
    // and must not compete with the model's internal-SRAM working set.
    uint32_t psram = RT_MEM_SPIRAM | RT_MEM_8BIT;
    t->sorted = rt_alloc((size_t)vocab_size * sizeof(int), psram);
    int *tmp = rt_alloc((size_t)vocab_size * sizeof(int), psram);
    if (!t->sorted || !tmp) {
        rt_free(tmp);
        tok_free(t);
        return -2;
    }
#ifdef RT_TEST_TOKENIZER
    tok_test_index_req = (size_t)vocab_size * sizeof(int);
    tok_test_index_actual = rt_alloc_size(t->sorted);
    tok_test_temp_req = (size_t)vocab_size * sizeof(int);
    tok_test_temp_actual = rt_alloc_size(tmp);
    tok_test_pool_actual = rt_alloc_size(t->pool);
#endif
    for (int i = 0; i < vocab_size; i++) {
        t->sorted[i] = i;
    }
    for (size_t width = 1; width < (size_t)vocab_size; width *= 2) {
        for (size_t lo = 0; lo < (size_t)vocab_size; lo += 2 * width) {
            size_t mid = lo + width < (size_t)vocab_size
                             ? lo + width : (size_t)vocab_size;
            size_t hi = lo + 2 * width < (size_t)vocab_size
                            ? lo + 2 * width : (size_t)vocab_size;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (strcmp(t->vocab[t->sorted[i]],
                           t->vocab[t->sorted[j]]) <= 0) {
                    tmp[k++] = t->sorted[i++];
                } else {
                    tmp[k++] = t->sorted[j++];
                }
            }
            while (i < mid) {
                tmp[k++] = t->sorted[i++];
            }
            while (j < hi) {
                tmp[k++] = t->sorted[j++];
            }
        }
        memcpy(t->sorted, tmp, (size_t)vocab_size * sizeof(int));
    }
    rt_free(tmp);
    return 0;
}

static int str_lookup(const tokenizer_t *t, const char *s)
{
    int lo = 0, hi = t->vocab_size;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        int c = strcmp(t->vocab[t->sorted[mid]], s);
        if (c < 0) {
            lo = mid + 1;
        } else if (c > 0) {
            hi = mid;
        } else {
            // Duplicate strings are possible. Walk back to the lowest id so a
            // repeated lookup resolves the same way every time.
            while (mid > 0 &&
                   strcmp(t->vocab[t->sorted[mid - 1]], s) == 0) {
                mid--;
            }
            return t->sorted[mid];
        }
    }
    return -1;
}

int tok_encode(const tokenizer_t *t, const char *text, int bos, int *out,
               int cap)
{
    return tok_encode_ex(t, text, bos, out, cap, NULL);
}

int tok_encode_ex(const tokenizer_t *t, const char *text, int bos, int *out,
                  int cap, const volatile bool *cancel)
{
    if (!t || !text || !out || !t->sorted || cap < 0 ||
        t->vocab_size < 3 + 256 || t->max_token_length <= 0 ||
        t->max_token_length > 1024) {
        return -1;
    }
    int rc = 0;
    int n = 0;
    char *buf = NULL;
    char *cand = NULL;
#define EMIT(v)                                                              \
    do {                                                                     \
        if (n >= cap) {                                                      \
            rc = TOK_ERR_CAPACITY;                                           \
            goto done;                                                       \
        }                                                                    \
        out[n++] = (v);                                                      \
    } while (0)

    if (cancel && *cancel) {
        return TOK_ERR_CANCELLED;
    }
    if (bos) {
        EMIT(1);
    }
    if (text[0] != '\0') {
        int dummy = str_lookup(t, " ");
        if (dummy >= 0) {
            EMIT(dummy);
        }
    }

    size_t buf_cap = (size_t)t->max_token_length * 2 + 4;
    buf = malloc(buf_cap);
    cand = malloc(buf_cap);
    if (!buf || !cand) {
        free(buf);
        free(cand);
        return -1;
    }
    size_t buf_len = 0;

    for (const char *c = text; *c != '\0'; c++) {
        if (cancel && *cancel) {
            rc = TOK_ERR_CANCELLED;
            goto done;
        }
        if (((unsigned char)*c & 0xC0) != 0x80) {
            buf_len = 0;
        }
        if (buf_len + 1 >= buf_cap) {
            buf_len = 0;
        }
        buf[buf_len++] = *c;
        buf[buf_len] = '\0';

        if (((unsigned char)*(c + 1) & 0xC0) == 0x80 && buf_len < 4) {
            continue;
        }

        int id = str_lookup(t, buf);
        if (id >= 0) {
            EMIT(id);
        } else {
            for (size_t i = 0; i < buf_len; i++) {
                EMIT((unsigned char)buf[i] + 3);
            }
        }
        buf_len = 0;
    }

    // Merge the best consecutive pair each round, highest score first. The
    // search is bounded per round, so a cancellation request is noticed
    // without waiting for the whole prompt to settle.
    while (1) {
        float best_score = -1e10f;
        int best_id = -1;
        int best_idx = -1;
        for (int i = 0; i < n - 1; i++) {
            if ((i & 31) == 0 && cancel && *cancel) {
                rc = TOK_ERR_CANCELLED;
                goto done;
            }
            snprintf(cand, buf_cap, "%s%s", t->vocab[out[i]], t->vocab[out[i + 1]]);
            int id = str_lookup(t, cand);
            if (id >= 0 && t->scores[id] > best_score) {
                best_score = t->scores[id];
                best_id = id;
                best_idx = i;
            }
        }
        if (best_idx < 0) {
            break;
        }
        out[best_idx] = best_id;
        for (int i = best_idx + 1; i < n - 1; i++) {
            out[i] = out[i + 1];
        }
        n--;
    }
    rc = n;

done:
    free(buf);
    free(cand);
#undef EMIT
    return rc;
}

int tok_decode(const tokenizer_t *t, int prev, int token, char *buf, int cap)
{
    if (!t || !buf || cap < 1 || token < 0 || token >= t->vocab_size) {
        if (buf && cap > 0) {
            buf[0] = '\0';
        }
        return 0;
    }
    const char *p = t->vocab[token];
    if (prev == 1 && p[0] == ' ') {
        p++;
    }
    unsigned int byte_val;
    if (strlen(p) == 6 && p[0] == '<' && p[1] == '0' && p[2] == 'x' && p[5] == '>' &&
        sscanf(p, "<0x%02X>", &byte_val) == 1) {
        buf[0] = (char)byte_val;
        buf[1] = '\0';
        return 1;
    }
    int n = (int)strlen(p);
    if (n > cap - 1) {
        n = cap - 1;
    }
    memcpy(buf, p, (size_t)n);
    buf[n] = '\0';
    return n;
}
