// SPDX-License-Identifier: GPL-3.0-only
// v0.3.0 device regression: top-k from 1 to the expert count, a per-layer
// mask, expert-cache statistics, and the dense control.
//
// This sketch contains no engine code. It sees only LlmRuntime.h.
//
// The model and sidecar are the published stories260K pair on the SD card.
// Top-1 and top-2 are checked against the v0.2.0 frozen ids. Top-3, top-4 and
// the masked arms print their ids so a capture can freeze them. A mask of 0
// is compared with a fresh load of the same model without a sidecar; the two
// 24-token sequences must agree.

#include <LlmRuntime.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>

static LlmRuntime rt;

static const int EXPECT_T1[24] = {
    378, 432, 383, 286, 261, 376, 298, 315, 421, 395, 317, 263,
    377, 267, 337, 426, 338, 394, 261, 370, 268, 315, 418, 322,
};
static const int EXPECT_T2[24] = {
    432, 383, 261, 378, 432, 383, 261, 376, 298, 315, 421, 395,
    317, 263, 377, 267, 265, 282, 295, 433, 335, 311, 357, 426,
};

static int g_ids[32];
static int g_n;

static bool collect(void *user, int token, const char *piece) {
  (void)user;
  (void)piece;
  if (g_n < (int)(sizeof(g_ids) / sizeof(g_ids[0]))) {
    g_ids[g_n++] = token;
  }
  return true;
}

static int generate24(const char *label) {
  g_n = 0;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 24;
  opt.greedy = true;
  int64_t t0 = esp_timer_get_time();
  int n = rt.generate("Once upon a time", opt, collect, nullptr);
  int64_t dt = esp_timer_get_time() - t0;
  Serial.printf("%s generated=%d us=%lld tok_s=%.2f ids=", label, n,
                (long long)dt, (double)rt.stats().tokensPerSecond);
  for (int i = 0; i < g_n; i++) {
    Serial.printf("%s%d", i ? "," : "", g_ids[i]);
  }
  Serial.println();
  return n;
}

static int match24(const int *expect) {
  for (int i = 0; i < 24; i++) {
    if (g_ids[i] != expect[i]) {
      return 0;
    }
  }
  return 1;
}

static void print_stats(const char *label) {
  LlmRuntime::MoeStats ms;
  if (!rt.moeStats(&ms)) {
    Serial.printf("STATS %s unavailable\n", label);
    return;
  }
  Serial.printf("STATS %s k=%d experts=%d enabled=%d req=%u hits=%u "
                "misses=%u rate=%.3f evict=%u occ=%u peak=%u fetch=%u "
                "bytes=%llu us=%llu\n",
                label, ms.topK, ms.experts, ms.enabledLayers,
                (unsigned)ms.expertRequests, (unsigned)ms.hits,
                (unsigned)ms.misses, (double)ms.hitRate,
                (unsigned)ms.evictions, (unsigned)ms.occupancy,
                (unsigned)ms.peakOccupancy, (unsigned)ms.expertFetches,
                (unsigned long long)ms.expertFetchBytes,
                (unsigned long long)ms.expertFetchUs);
}

static bool start(bool with_moe) {
  LlmRuntime::Config cfg;
  cfg.modelPath = nullptr;
  cfg.moePath = with_moe ? "/sdcard/models/moe.bin" : nullptr;
  cfg.topK = 1;
  cfg.accessMode = 1;
  cfg.workerCore = -1;
  cfg.verbose = false;
  if (!rt.begin(cfg)) {
    Serial.printf("begin failed: %s\n", rt.lastErrorString());
    return false;
  }
  if (!rt.loadModel()) {
    Serial.printf("loadModel failed: %s\n", rt.lastErrorString());
    return false;
  }
  if (with_moe && !rt.bindMoe()) {
    Serial.printf("bindMoe failed: %s\n", rt.lastErrorString());
    return false;
  }
  return true;
}

void setup() {
  Serial.begin(921600);
  delay(800);
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);
  Serial.println("\nMOE_GEN begin");
  Serial.printf("arduino_core=%d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
                ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  Serial.printf("DOT_S8_BACKEND=%s\n", LlmRuntime::dotS8Backend());

  int checks = 0;
  int fails = 0;

  if (!start(true)) {
    Serial.println("MOE_GEN_DONE");
    return;
  }
  const int experts = rt.expertCount();
  Serial.printf("MOE_GEN experts=%d\n", experts);
  if (experts < 2) {
    Serial.println("MOE_GEN needs at least two experts");
    Serial.println("MOE_GEN_DONE");
    return;
  }

  generate24("ARM k=1");
  checks++;
  if (!match24(EXPECT_T1)) {
    fails++;
  }
  Serial.printf("CHECK k1_vs_frozen=%s\n", match24(EXPECT_T1) ? "MATCH" : "DIFF");
  print_stats("k=1");

  for (int k = 2; k <= experts; k++) {
    char label[32];
    snprintf(label, sizeof(label), "ARM k=%d", k);
    if (!rt.setTopK(k)) {
      Serial.printf("%s setTopK failed: %s\n", label, rt.lastErrorString());
      fails++;
      continue;
    }
    generate24(label);
    if (k == 2) {
      checks++;
      if (!match24(EXPECT_T2)) {
        fails++;
      }
      Serial.printf("CHECK k2_vs_frozen=%s\n",
                    match24(EXPECT_T2) ? "MATCH" : "DIFF");
    }
    print_stats(label);
  }

  // One layer dense, then the whole sidecar dense.
  if (!rt.setTopK(1)) {
    fails++;
  }
  if (!rt.setLayerEnabled(0, false)) {
    Serial.printf("setLayerEnabled(0,false) failed: %s\n",
                  rt.lastErrorString());
    fails++;
  }
  generate24("ARM layer0_off k=1");
  print_stats("layer0_off");
  if (!rt.layerEnabled(0)) {
    Serial.println("CHECK layer0_reported=DISABLED");
  } else {
    Serial.println("CHECK layer0_reported=ENABLED");
    fails++;
  }
  checks++;

  for (int l = 0; l < 32; l++) {
    rt.setLayerEnabled(l, false);
  }
  generate24("ARM mask0 k=1");
  print_stats("mask0");
  int mask_ids[32];
  int mask_n = g_n;
  memcpy(mask_ids, g_ids, sizeof(mask_ids));

  // Fresh dense load, no sidecar.
  rt.end();
  if (!start(false)) {
    Serial.println("MOE_GEN_DONE");
    return;
  }
  generate24("ARM dense k=1");
  int dense_n = g_n;
  bool same = (mask_n == dense_n) && dense_n == 24;
  for (int i = 0; i < 24 && same; i++) {
    if (mask_ids[i] != g_ids[i]) {
      same = false;
    }
  }
  checks++;
  if (!same) {
    fails++;
  }
  Serial.printf("CHECK mask0_vs_dense=%s\n", same ? "MATCH" : "DIFF");

  Serial.printf("MOE_GEN checks=%d fails=%d\n", checks, fails);
  rt.end();
  Serial.println("MOE_GEN_DONE");
}

void loop() { delay(1000); }
