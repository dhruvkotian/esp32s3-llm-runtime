// SPDX-License-Identifier: GPL-3.0-only
// Layer 2 regression example: load the published model and sidecar through
// LlmRuntime, generate the frozen 24-token prompts for top-1 and top-2, and
// compare the ids with the ESP-IDF captures.
//
// This sketch contains no engine code and no transformer arithmetic. It sees
// only LlmRuntime.h.

#include <LlmRuntime.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Attention-worker affinity. Override at compile time, e.g.
//   -DWORKER_CORE=1
// -1 = auto (the core the loop task is not on), -2 = same core, 0/1 = pin.
#ifndef WORKER_CORE
#define WORKER_CORE (-1)
#endif

static LlmRuntime rt;

// Frozen in logs/hw/moe_fourway_broad.log (FOUR_IDS arm=t1A prompt=0).
static const int EXPECT_T1[24] = {
    378, 432, 383, 286, 261, 376, 298, 315, 421, 395, 317, 263,
    377, 267, 337, 426, 338, 394, 261, 370, 268, 315, 418, 322,
};
// Frozen in the same capture (FOUR_IDS arm=t2A prompt=0).
static const int EXPECT_T2[24] = {
    432, 383, 261, 378, 432, 383, 261, 376, 298, 315, 421, 395,
    317, 263, 377, 267, 265, 282, 295, 433, 335, 311, 357, 426,
};

static int g_ids[32];
static int g_n;
static char g_text[512];
static size_t g_text_len;

static bool collect(void *user, int token, const char *piece) {
  (void)user;
  if (g_n < (int)(sizeof(g_ids) / sizeof(g_ids[0]))) {
    g_ids[g_n++] = token;
  }
  size_t n = strlen(piece);
  if (g_text_len + n + 1 < sizeof(g_text)) {
    memcpy(g_text + g_text_len, piece, n);
    g_text_len += n;
    g_text[g_text_len] = '\0';
  }
  return true;
}

static void run_arm(const char *label, int topK, const int *expect) {
  if (!rt.setTopK(topK)) {
    Serial.printf("%s setTopK failed: %s\n", label, rt.lastErrorString());
    return;
  }

  g_n = 0;
  g_text_len = 0;
  g_text[0] = '\0';

  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 24;
  opt.greedy = true;

  int64_t t0 = esp_timer_get_time();
  int n = rt.generate("Once upon a time", opt, collect, nullptr);
  int64_t dt = esp_timer_get_time() - t0;
  Serial.printf("%s generated=%d ids=", label, n);
  for (int i = 0; i < g_n; i++) {
    Serial.printf("%s%d", i ? "," : "", g_ids[i]);
  }
  Serial.println();

  bool match = (n == 24);
  for (int i = 0; i < 24 && match; i++) {
    if (g_ids[i] != expect[i]) {
      match = false;
    }
  }
  Serial.printf("%s_vs_frozen=%s\n", label, match ? "MATCH" : "DIFF");
  // stats() excludes TTFT; dt includes it. Report both so top-1 and top-2 are
  // distinguishable in the capture instead of only the last arm surviving.
  Serial.printf("%s topK=%d us=%lld tok_s=%.2f\n", label, topK,
                (long long)dt, (double)rt.stats().tokensPerSecond);
  Serial.printf("%s text=%s\n", label, g_text);
}

void setup() {
  Serial.begin(115200);
  delay(800);
  // The core logs through esp_log_write; Arduino leaves those tags at none.
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);
  Serial.println("\nLLM_RUNTIME_PROBE begin");
  Serial.printf("arduino_core=%d.%d.%d loop_core=%d\n",
                ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
                ESP_ARDUINO_VERSION_PATCH, (int)xPortGetCoreID());
  Serial.printf("cpu_mhz=%d xtal_mhz=%d\n", (int)getCpuFrequencyMhz(),
                (int)getXtalFrequencyMhz());

  LlmRuntime::Config cfg;
  cfg.modelPath = nullptr;  // default search under /sdcard/models
  cfg.moePath = "/sdcard/models/moe.bin";
  cfg.topK = 1;
  cfg.accessMode = 1;
  cfg.workerCore = WORKER_CORE;
  cfg.verbose = true;

  Serial.printf("DOT_S8_BACKEND=%s\n", LlmRuntime::dotS8Backend());

  if (!rt.begin(cfg)) {
    Serial.printf("begin failed: %s\n", rt.lastErrorString());
    Serial.println("RUNTIME_DONE");
    return;
  }
  if (!rt.loadModel()) {
    Serial.printf("loadModel failed: %s\n", rt.lastErrorString());
    Serial.println("RUNTIME_DONE");
    return;
  }
  if (!rt.bindMoe()) {
    Serial.printf("bindMoe failed: %s\n", rt.lastErrorString());
    Serial.println("RUNTIME_DONE");
    return;
  }

  run_arm("t1A", 1, EXPECT_T1);
  run_arm("t2A", 2, EXPECT_T2);

  // Affinity sweep: identical prompt and token count under each policy, so the
  // only difference is where the attention worker runs. One sample each; this
  // is a probe, not a benchmark harness. The loop task is on core 1, so
  // "auto" and "0" should agree and "1" should lose the parallel second half.
  {
    static const int policies[3] = {-1, 0, 1};
    static const char *names[3] = {"auto", "0", "1"};
    LlmRuntime::GenerateOptions opt;
    opt.maxTokens = 24;
    opt.greedy = true;
    for (int i = 0; i < 3; i++) {
      if (!rt.setWorkerCore(policies[i])) {
        Serial.printf("AFFINITY policy=%s set failed: %s\n", names[i],
                      rt.lastErrorString());
        continue;
      }
      // The t2A arm above left the router at top-2; this sweep is top-1 so the
      // ids are comparable with EXPECT_T1.
      if (!rt.setTopK(1)) {
        Serial.printf("AFFINITY policy=%s setTopK failed: %s\n", names[i],
                      rt.lastErrorString());
        continue;
      }
      g_n = 0;
      g_text_len = 0;
      g_text[0] = '\0';
      int64_t t0 = esp_timer_get_time();
      int n = rt.generate("Once upon a time", opt, collect, nullptr);
      int64_t dt = esp_timer_get_time() - t0;
      bool match = (n == 24);
      for (int j = 0; j < 24 && match; j++) {
        if (g_ids[j] != EXPECT_T1[j]) {
          match = false;
        }
      }
      // stats() excludes TTFT from the rate; dt does not, so report both.
      // workerCore() is the configured policy, not the resolved core; the
      // "attn worker ready on core N" line above gives the placement.
      Serial.printf("AFFINITY policy=%s set=%d us=%lld tok_s=%.2f match=%d\n",
                    names[i], rt.workerCore(), (long long)dt,
                    (double)rt.stats().tokensPerSecond, match ? 1 : 0);
    }
    rt.setWorkerCore(WORKER_CORE);
  }

  const LlmRuntime::Stats &s = rt.stats();
  Serial.printf("stats: load=%u us ttft=%u us gen=%u us tok/s=%.2f\n",
                (unsigned)s.loadUs, (unsigned)s.ttftUs, (unsigned)s.genUs,
                (double)s.tokensPerSecond);
  Serial.printf("mem: psram free=%u largest=%u internal free=%u largest=%u\n",
                (unsigned)s.psramFree, (unsigned)s.psramLargest,
                (unsigned)s.internalFree, (unsigned)s.internalLargest);

  rt.end();
  Serial.printf("after end: psram free=%u internal free=%u\n",
                (unsigned)rt.stats().psramFree,
                (unsigned)rt.stats().internalFree);
  Serial.println("RUNTIME_DONE");
}

void loop() { delay(1000); }
