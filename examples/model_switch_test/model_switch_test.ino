// SPDX-License-Identifier: GPL-3.0-only
// Model switch test: the v0.2.0 deliverables on real hardware.
//
//   1. discover both models by manifest id, without naming a file
//   2. inspect each one, including whole-container integrity
//   3. load the reference model from SD and reproduce its published ids
//   4. load the second model from SD and reproduce its host ids
//   5. switch back and reproduce the reference ids again
//   6. fail a load on purpose and prove the active model still generates
//   7. report PSRAM and internal memory before and after
//
// Nothing here knows a dimension in advance: the shapes come from the
// manifests, and the runtime reads them from the container header.
//
// Capture until SWITCH_DONE. The final line is SWITCH pass=1|0.

#include <LlmRuntime.h>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "capture.h"

static const char *MODEL_DIR = "/sdcard/models";
static const char *ID_A = "stories260k-q8";
static const char *ID_B = "synthetic48-q8";

// Published MoE top-1 ids for the reference model, host build of the same core
// (logs/hw/moe_fourway_broad.log, arm t1A, first 8 tokens).
static const int EXPECT_A[8] = {378, 432, 383, 286, 261, 376, 298, 315};
// Host ids for the second model with an in-distribution prompt, recorded in
// docs/MODEL2.md. The independent fp32 reference agrees on 16 of 16 tokens
// after the head-size guard, so these are stable across the int8 kernels.
static const int EXPECT_B[8] = {410, 459, 423, 423, 412, 300, 419, 261};

static LlmRuntime rt;
static int g_checks;
static int g_fails;

// Keep the large structs off the 8 KiB loop stack.
static LlmRuntime::ModelInfo g_a, g_b, g_av, g_bv;
static Capture g_ca, g_cb, g_ca2, g_cfail;

static void check(const char *name, bool ok) {
  g_checks++;
  if (!ok) {
    g_fails++;
  }
  Serial.printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static bool collect(void *user, int token, const char *piece) {
  Capture *c = (Capture *)user;
  if (c->n < 16) {
    c->ids[c->n] = token;
  }
  c->n++;
  size_t add = strlen(piece);
  if (c->len + add + 1 < sizeof(c->text)) {
    memcpy(c->text + c->len, piece, add);
    c->len += add;
    c->text[c->len] = '\0';
  }
  return true;
}

static bool generate(const char *prompt, Capture *out) {
  memset(out, 0, sizeof(*out));
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 8;
  opt.greedy = true;
  int n = rt.generate(prompt, opt, collect, out);
  return n == 8;
}

static bool idsEqual(const Capture &c, const int *want, int n) {
  if (c.n < n) {
    return false;
  }
  for (int i = 0; i < n; i++) {
    if (c.ids[i] != want[i]) {
      return false;
    }
  }
  return true;
}

static void printIds(const char *label, const Capture &c) {
  Serial.printf("%s:", label);
  for (int i = 0; i < c.n && i < 8; i++) {
    Serial.printf("%s%d", i ? "," : " ", c.ids[i]);
  }
  Serial.printf("  text=\"%s\"\n", c.text);
}

static void printMemory(const char *when) {
  multi_heap_info_t in, sp;
  heap_caps_get_info(&in, MALLOC_CAP_INTERNAL);
  heap_caps_get_info(&sp, MALLOC_CAP_SPIRAM);
  Serial.printf("MEM %s internal_free=%u internal_largest=%u "
                "psram_free=%u psram_largest=%u\n",
                when, (unsigned)in.total_free_bytes,
                (unsigned)in.largest_free_block, (unsigned)sp.total_free_bytes,
                (unsigned)sp.largest_free_block);
}

// Copy the first `keep` bytes of a model to a new path, so a truncated file
// can be fed to the loader without touching the good one.
static bool truncateCopy(const char *src, const char *dst, size_t keep) {
  int in = open(src, O_RDONLY);
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (in < 0 || out < 0) {
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return false;
  }
  uint8_t buf[1024];
  size_t left = keep;
  bool ok = true;
  while (left > 0) {
    size_t n = left < sizeof(buf) ? left : sizeof(buf);
    ssize_t got = read(in, buf, n);
    if (got != (ssize_t)n || write(out, buf, n) != (ssize_t)n) {
      ok = false;
      break;
    }
    left -= n;
  }
  close(in);
  close(out);
  return ok;
}

void setup() {
  Serial.begin(921600);
  uint32_t start = millis();
  while (!Serial && millis() - start < 3000) {
    delay(10);
  }
  Serial.println("SWITCH begin");

  LlmRuntime::Config cfg;
  cfg.verbose = false;
  cfg.mountSd = true;
  check("begin", rt.begin(cfg));

  printMemory("before_load");

  LlmRuntime::ModelInfo &a = g_a;
  LlmRuntime::ModelInfo &b = g_b;
  bool foundA = rt.findModel(MODEL_DIR, ID_A, &a);
  bool foundB = rt.findModel(MODEL_DIR, ID_B, &b);
  check("find reference by id", foundA && strcmp(a.id, ID_A) == 0);
  check("find second model by id", foundB && strcmp(b.id, ID_B) == 0);
  if (!foundA || !foundB) {
    Serial.printf("SWITCH pass=0\nSWITCH_DONE\n");
    return;
  }
  Serial.printf("A id=%s dim=%d layers=%d vocab=%d bytes=%u\n", a.id, a.dim,
                a.layers, a.vocab, (unsigned)a.bytes);
  Serial.printf("B id=%s dim=%d layers=%d vocab=%d bytes=%u\n", b.id, b.dim,
                b.layers, b.vocab, (unsigned)b.bytes);
  check("reference dimensions", a.dim == 64 && a.layers == 5);
  check("second model dimensions differ",
        b.dim == 48 && b.layers == 4 && b.dim != a.dim);

  LlmRuntime::ModelInfo &av = g_av;
  LlmRuntime::ModelInfo &bv = g_bv;
  bool okA = rt.inspectModel(a.path, &av, true);
  bool okB = rt.inspectModel(b.path, &bv, true);
  check("reference integrity", okA && av.verified);
  check("second model integrity", okB && bv.verified);
  check("second model is not the reference", a.bytes != b.bytes);

  Capture &ca = g_ca;
  Capture &cb = g_cb;
  Capture &ca2 = g_ca2;
  Capture &cfail = g_cfail;
  check("load reference by id", rt.loadModelById(MODEL_DIR, ID_A));
  check("reference generates", generate("Once upon a time", &ca));
  printIds("A ids", ca);
  check("reference ids match the published sequence",
        idsEqual(ca, EXPECT_A, 8));
  printMemory("after_load_A");

  check("load second model by id", rt.loadModelById(MODEL_DIR, ID_B));
  check("second model generates", generate("Ben has a blue flower.", &cb));
  printIds("B ids", cb);
  check("second model ids match the host sequence",
        idsEqual(cb, EXPECT_B, 8));
  check("second model is distinct from the reference",
        !idsEqual(cb, EXPECT_A, 8));
  LlmRuntime::Stats st = rt.stats();
  Serial.printf("STATS load=%u us ttft=%u us gen=%u us tokens=%u %.2f tok/s\n",
                (unsigned)st.loadUs, (unsigned)st.ttftUs, (unsigned)st.genUs,
                (unsigned)st.genTokens, st.tokensPerSecond);
  printMemory("after_load_B");

  check("switch back to the reference", rt.loadModelById(MODEL_DIR, ID_A));
  check("reference generates after switch back",
        generate("Once upon a time", &ca2));
  check("switch back reproduces the reference ids",
        idsEqual(ca2, EXPECT_A, 8));

  // Atomicity on the device: a candidate that fails validation must not
  // disturb the model that is already generating.
  const char *bad = "/sdcard/models/switch_truncated.m8";
  bool made = truncateCopy(b.path, bad, 8192);
  check("make a truncated candidate", made);
  bool loaded = rt.loadModel(bad);
  check("truncated candidate is rejected", !loaded);
  unlink(bad);
  check("failed switch leaves the model usable",
        generate("Once upon a time", &cfail) &&
            idsEqual(cfail, EXPECT_A, 8));

  check("missing candidate is rejected",
        !rt.loadModel("/sdcard/models/no-such-model.m8"));
  check("failed load leaves the model usable",
        generate("Once upon a time", &cfail) &&
            idsEqual(cfail, EXPECT_A, 8));

  printMemory("after_failures");

  Serial.printf("SWITCH checks=%d fails=%d pass=%d\n", g_checks, g_fails,
                g_fails == 0 ? 1 : 0);
  Serial.println("SWITCH_DONE");
  rt.end();
}

void loop() { delay(1000); }
