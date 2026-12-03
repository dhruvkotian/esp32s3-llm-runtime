// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// tok_encode_ex() returns one of these instead of a token count.
#define TOK_ERR_CANCELLED (-2)
#define TOK_ERR_CAPACITY  (-3)

typedef struct {
    int vocab_size;
    int max_token_length;
    char **vocab;
    float *scores;
    char *pool;
    // Indices into vocab[] sorted by string, so a lookup is a binary search.
    // Built once by tok_parse(); the vocabulary itself is not reordered.
    int *sorted;
} tokenizer_t;

// Parse a llama2.c tokenizer.bin image already resident in memory.
int tok_parse(tokenizer_t *t, const uint8_t *blob, size_t size, int vocab_size);

// Free everything tok_parse() allocated and zero the struct.
void tok_free(tokenizer_t *t);

// Encode text to token ids. Returns the number of tokens written.
int tok_encode(const tokenizer_t *t, const char *text, int bos, int *out, int cap);

// As tok_encode(), with a cancellation flag and an explicit capacity result.
// Returns TOK_ERR_CANCELLED when *cancel becomes non-zero, TOK_ERR_CAPACITY
// when the text does not fit, and -1 for an invalid tokenizer or allocation
// failure. On any negative result the caller must discard `out`.
int tok_encode_ex(const tokenizer_t *t, const char *text, int bos, int *out,
                  int cap, const volatile bool *cancel);

// Decode one token into buf (NUL terminated). Returns bytes written.
int tok_decode(const tokenizer_t *t, int prev, int token, char *buf, int cap);
