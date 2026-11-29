// SPDX-License-Identifier: GPL-3.0-only
// libFuzzer target: the embedded tokenizer.
//
// tok_parse() reads a vocab count, then per-token (score, length, bytes). The
// length is attacker-controlled, so this target is the one that exercises the
// bounds checks that keep a malformed tokenizer from walking off the pool.
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/tokenizer.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 9) {
        return 0;
    }
    // Keep the vocabulary small: the real header stores u16, and a huge
    // calloc would only test the allocator.
    int vocab = (int)(data[0] | (data[1] << 8));
    if (vocab < 1) {
        vocab = 1;
    }
    if (vocab > 512) {
        vocab = 512;
    }
    tokenizer_t t;
    if (tok_parse(&t, data + 2, size - 2, vocab) != 0) {
        return 0;
    }

    // The encoder walks the vocab strings; give it a NUL-terminated input.
    size_t text_len = size - 2;
    if (text_len > 4096) {
        text_len = 4096;
    }
    char *text = malloc(text_len + 1);
    if (text) {
        memcpy(text, data + 2, text_len);
        text[text_len] = '\0';
        int ids[128];
        (void)tok_encode(&t, text, 1, ids, 128);
        free(text);
    }
    char out[64];
    for (int i = 0; i < vocab && i < 8; i++) {
        (void)tok_decode(&t, 1, i, out, sizeof(out));
    }
    tok_free(&t);
    return 0;
}
