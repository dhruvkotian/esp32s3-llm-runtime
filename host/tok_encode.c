// SPDX-License-Identifier: GPL-3.0-only
// Tokenize a text file with the runtime's own encoder, so training data and
// inference see exactly the same token ids.
//
// The trainer runs on the host, but the encoder lives in src/core/tokenizer.c
// and is shared with the firmware. Using it here removes a whole class of
// train/inference mismatch that a Python reimplementation could introduce.
//
// Usage:
//   tok_encode <tokenizer.bin> <vocab_size> <input.txt> <output.u16>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tokenizer.h"

#define MAX_LINE 8192
#define MAX_IDS 16384

static unsigned char *read_all(const char *path, long *n) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  long sz = ftell(f);
  if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return NULL;
  }
  unsigned char *buf = malloc((size_t)sz);
  if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    fclose(f);
    free(buf);
    return NULL;
  }
  fclose(f);
  *n = sz;
  return buf;
}

int main(int argc, char **argv) {
  if (argc != 5) {
    fprintf(stderr,
            "usage: %s <tokenizer.bin> <vocab_size> <input.txt> <output.u16>\n",
            argv[0]);
    return 2;
  }
  int vocab = atoi(argv[2]);
  long tok_bytes = 0;
  unsigned char *blob = read_all(argv[1], &tok_bytes);
  if (!blob) {
    fprintf(stderr, "cannot read %s\n", argv[1]);
    return 1;
  }
  tokenizer_t t;
  if (tok_parse(&t, blob, (size_t)tok_bytes, vocab) != 0) {
    fprintf(stderr, "cannot parse tokenizer\n");
    return 1;
  }
  free(blob);

  FILE *in = fopen(argv[3], "rb");
  if (!in) {
    fprintf(stderr, "cannot read %s\n", argv[3]);
    return 1;
  }
  FILE *out = fopen(argv[4], "wb");
  if (!out) {
    fprintf(stderr, "cannot write %s\n", argv[4]);
    fclose(in);
    return 1;
  }

  char line[MAX_LINE];
  int *ids = malloc(sizeof(int) * MAX_IDS);
  if (!ids) {
    return 1;
  }
  long long total = 0;
  long long lines = 0;
  while (fgets(line, sizeof(line), in)) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
      line[--n] = '\0';
    }
    if (n == 0) {
      continue;
    }
    int got = tok_encode(&t, line, 1, ids, MAX_IDS);
    if (got <= 0) {
      continue;
    }
    for (int i = 0; i < got; i++) {
      uint16_t v = (uint16_t)ids[i];
      if (fwrite(&v, sizeof(v), 1, out) != 1) {
        fprintf(stderr, "write failed\n");
        return 1;
      }
    }
    total += got;
    lines++;
  }
  fclose(in);
  fclose(out);
  free(ids);
  tok_free(&t);
  printf("tokenized %lld lines, %lld tokens\n", lines, total);
  return 0;
}
