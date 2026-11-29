// SPDX-License-Identifier: GPL-3.0-only
// Host regression for the Layer 1 core.
//
// Runs the same two arms as examples/companion_probe on the host: load the
// published .m8 model and MOE1 sidecar, encode "Once upon a time" with BOS,
// and generate 24 greedy tokens at top-1 and top-2. Prints the ids and compares
// them with the frozen ESP-IDF capture. Exit status is non-zero on a mismatch.
//
// Usage: host_probe <default.m8> <moe.bin> [dense-logits.log]
//
// The optional third argument dumps the dense (no sidecar) logits for the
// sanity prompt in the firmware's LOGD format, before bind_moe() runs.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"

static const int EXPECT_T1[24] = {
    378, 432, 383, 286, 261, 376, 298, 315, 421, 395, 317, 263,
    377, 267, 337, 426, 338, 394, 261, 370, 268, 315, 418, 322,
};
static const int EXPECT_T2[24] = {
    432, 383, 261, 378, 432, 383, 261, 376, 298, 315, 421, 395,
    317, 263, 377, 267, 265, 282, 295, 433, 335, 311, 357, 426,
};

static int forward_prompt(rt_core_t *c, const char *text, int *ids, int cap) {
  int n = rt_core_encode(c, text, 1, ids, cap);
  if (n <= 0) {
    return n;
  }
  for (int i = 0; i < n; i++) {
    if (rt_core_forward(c, ids[i], i, c->llm.logits) != 0) {
      return -1;
    }
  }
  return n;
}

static int dump_dense_logits(rt_core_t *c, const char *path) {
  int prompt[64];
  int n = forward_prompt(c, "Once upon a time", prompt, 64);
  if (n <= 0) {
    fprintf(stderr, "sanity encode failed: %d\n", n);
    return -1;
  }

  FILE *f = fopen(path, "w");
  if (!f) {
    fprintf(stderr, "cannot write %s\n", path);
    return -1;
  }
  fprintf(f, "LOGD int8 0 %d\n", c->llm.vocab_size);
  for (int i = 0; i < c->llm.vocab_size; i++) {
    uint32_t bits;
    memcpy(&bits, &c->llm.logits[i], sizeof(bits));
    fprintf(f, "%08x%s", bits, (i % 16 == 15) ? "\n" : " ");
  }
  if (c->llm.vocab_size % 16 != 0) {
    fprintf(f, "\n");
  }
  fprintf(f, "LOGE int8 0\n");
  fclose(f);
  printf("dense logits dumped to %s\n", path);
  return 0;
}

static int run_arm(rt_core_t *c, const char *label, int top_k,
                   const int *expect) {
  int rc = rt_core_set_top_k(c, top_k);
  if (rc != RT_OK) {
    fprintf(stderr, "%s set_top_k failed: %d\n", label, rc);
    return -1;
  }

  int prompt[64];
  int n = forward_prompt(c, "Once upon a time", prompt, 64);
  if (n <= 0) {
    fprintf(stderr, "%s encode failed: %d\n", label, n);
    return -1;
  }

  float *logits = c->llm.logits;
  int ids[24];
  char text[512];
  size_t text_len = 0;
  text[0] = '\0';
  int pos = n;
  int prev = prompt[n - 1];

  for (int i = 0; i < 24; i++) {
    int tok = rt_core_argmax(logits, c->llm.vocab_size);
    if (tok < 0) {
      fprintf(stderr, "%s argmax failed at %d\n", label, i);
      return -1;
    }
    ids[i] = tok;

    char piece[64];
    int pn = rt_core_decode(c, prev, tok, piece, sizeof(piece));
    if (pn > 0 && text_len + (size_t)pn + 1 < sizeof(text)) {
      memcpy(text + text_len, piece, (size_t)pn);
      text_len += (size_t)pn;
      text[text_len] = '\0';
    }

    if (rt_core_forward(c, tok, pos, logits) != 0) {
      fprintf(stderr, "%s forward failed at %d\n", label, i);
      return -1;
    }
    pos++;
    prev = tok;
  }

  printf("%s generated=24 ids=", label);
  for (int i = 0; i < 24; i++) {
    printf("%s%d", i ? "," : "", ids[i]);
  }
  printf("\n");

  int match = 1;
  for (int i = 0; i < 24; i++) {
    if (ids[i] != expect[i]) {
      match = 0;
      break;
    }
  }
  printf("%s_vs_frozen=%s\n", label, match ? "MATCH" : "DIFF");
  printf("%s text=%s\n", label, text);
  return match ? 0 : 1;
}

int main(int argc, char **argv) {
  const char *model = argc > 1 ? argv[1] : "models/default.m8";
  const char *moe = argc > 2 ? argv[2] : "models/moe.bin";

  rt_core_t core;
  rt_core_init(&core);

  // Record the selected backend in every run. The host build must be
  // HOST_PORTABLE; check_backend.sh asserts this and the failure cases.
  printf("DOT_S8_BACKEND=%s\n", rt_core_dot_s8_backend());

  int rc = rt_core_load(&core, model);
  if (rc != RT_OK) {
    fprintf(stderr, "load %s failed: %d\n", model, rc);
    return 2;
  }
  printf("loaded %s: dim=%d hidden=%d layers=%d heads=%d kv=%d vocab=%d ctx=%d\n",
         model, core.llm.dim, core.llm.hidden_dim, core.llm.n_layers,
         core.llm.n_heads, core.llm.n_kv_heads, core.llm.vocab_size,
         core.llm.ctx);

  // RT_WORKER_CORE=auto|same|0|1 exercises the affinity policy. The host has
  // one core, so this proves the policy does not change results; placement is
  // checked on the board.
  const char *wc = getenv("RT_WORKER_CORE");
  if (wc) {
    int policy = strcmp(wc, "auto") == 0   ? LLM_WORKER_AUTO
                 : strcmp(wc, "same") == 0 ? LLM_WORKER_SAME
                                           : atoi(wc);
    if (rt_core_set_worker_core(&core, policy) != RT_OK) {
      fprintf(stderr, "worker core %s rejected\n", wc);
      rt_core_free(&core);
      return 2;
    }
    printf("worker_core=%d (%s)\n", rt_core_worker_core(&core), wc);
  }

  if (argc > 3 && dump_dense_logits(&core, argv[3]) != 0) {
    rt_core_free(&core);
    return 2;
  }

  rc = rt_core_bind_moe(&core, moe);
  if (rc != RT_OK) {
    fprintf(stderr, "bind %s failed: %d\n", moe, rc);
    rt_core_free(&core);
    return 2;
  }
  printf("moe bound: top_k=%d access=%d\n", rt_core_top_k(&core),
         rt_core_access(&core));

  if (rt_core_set_access(&core, 1) != RT_OK) {
    fprintf(stderr, "set_access failed\n");
    rt_core_free(&core);
    return 2;
  }

  int fail = 0;
  fail |= run_arm(&core, "t1A", 1, EXPECT_T1);
  fail |= run_arm(&core, "t2A", 2, EXPECT_T2);

  rt_core_free(&core);
  return fail ? 1 : 0;
}
