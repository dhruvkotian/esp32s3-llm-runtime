// SPDX-License-Identifier: GPL-3.0-only
// P4.1 performance regression capture (Arduino backend).
//
// One firmware image performs a fixed number of load, cold-prefill, warm and
// sustained-decode cycles and prints one PERF block per cycle. The host tool
// tools/perf_suite.py aggregates the raw capture into a committed record.
//
// Configuration is compiled in so the same capture format is reproducible:
//   PERF_CONFIG_ID, PERF_MODEL_PATH, PERF_MODEL_SHA256, PERF_MAX_TOKENS,
//   PERF_WARM_TOKENS, PERF_CONTEXT, PERF_MOE_PATH
//
// The sketch waits for one host byte before it starts, so the capture begins
// at PERF_START even when opening the port does not reset the board.

#include <Arduino.h>
#include <esp_timer.h>

#include <LlmRuntime.h>
#include <rt_version.h>

#ifndef PERF_CONFIG_ID
#define PERF_CONFIG_ID "stories260k-dense-arduino"
#endif
#ifndef PERF_BACKEND
#define PERF_BACKEND "arduino"
#endif
#ifndef PERF_MODEL_PATH
#define PERF_MODEL_PATH "/sdcard/models/default.m8"
#endif
#ifndef PERF_MODEL_SHA256
#define PERF_MODEL_SHA256 "unknown"
#endif
#ifndef PERF_MAX_TOKENS
#define PERF_MAX_TOKENS 256
#endif
#ifndef PERF_WARM_TOKENS
#define PERF_WARM_TOKENS 32
#endif
#ifndef PERF_CONTEXT
#define PERF_CONTEXT 0
#endif
#ifndef PERF_MOE_PATH
#define PERF_MOE_PATH ""
#endif

static const int kRuns = 5;
static const int kMaxSamples = 512;
static const uint32_t kGateMs = 60000;

static LlmRuntime rt;
static int64_t g_emitUs[kMaxSamples];
static int g_emitCount;

static bool emitToken(void *, int, const char *) {
  if (g_emitCount < kMaxSamples) {
    g_emitUs[g_emitCount++] = esp_timer_get_time();
  }
  return true;
}

static void resetSamples() { g_emitCount = 0; }

// Steady-state decode rate: intervals between consecutive emitted tokens.
// The first emit needs no forward pass, so it is the start of the window, not
// a sample of its own.
static void decodeWindow(int *tokens, int64_t *us, float *tokS) {
  if (g_emitCount < 2) {
    *tokens = 0;
    *us = 0;
    *tokS = 0.0f;
    return;
  }
  *tokens = g_emitCount - 1;
  *us = g_emitUs[g_emitCount - 1] - g_emitUs[0];
  *tokS = *us > 0 ? (float)((double)*tokens * 1e6 / (double)*us) : 0.0f;
}

// Sample the end-to-end token step that lands on an absolute KV position.
// The step after emit k runs the forward pass at position prompt + k.
static bool positionSample(int position, int promptTokens, int64_t *us,
                           float *tokS) {
  int index = position - promptTokens;
  if (index < 0 || index + 1 >= g_emitCount) {
    return false;
  }
  int64_t delta = g_emitUs[index + 1] - g_emitUs[index];
  if (delta <= 0) {
    return false;
  }
  *us = delta;
  *tokS = (float)(1e6 / (double)delta);
  return true;
}

static void report(const char *what) {
  Serial.printf("PERF_ERROR stage=%s message=%s code=%d\n", what,
                rt.lastErrorString(), rt.lastError());
}

static void printMetadata(int ctx) {
  Serial.printf(
      "PERF_META board=esp32s3 cpu_mhz=%u firmware=%s arduino_core=%d.%d.%d "
      "idf=5.4.4 context=%d psram_total=%u model_sha256=%s\n",
      (unsigned)getCpuFrequencyMhz(), RT_VERSION_STRING,
      ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
      ESP_ARDUINO_VERSION_PATCH, ctx, (unsigned)ESP.getPsramSize(),
      PERF_MODEL_SHA256);
}

static void printMemory() {
  Serial.printf(
      "PERF_MEM internal_total=%u internal_free=%u internal_min_free=%u "
      "psram_total=%u psram_free=%u psram_min_free=%u\n",
      (unsigned)ESP.getHeapSize(), (unsigned)ESP.getFreeHeap(),
      (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getPsramSize(),
      (unsigned)ESP.getFreePsram(), (unsigned)ESP.getMinFreePsram());
}

static bool runCycle(int run) {
  int64_t t0 = esp_timer_get_time();
  if (!rt.loadModel(PERF_MODEL_PATH)) {
    report("load");
    return false;
  }
  int64_t loadUs = esp_timer_get_time() - t0;

  if (PERF_MOE_PATH[0] != '\0') {
    if (!rt.bindMoe(PERF_MOE_PATH)) {
      report("bind_moe");
      return false;
    }
  }

  int ctx = rt.contextLength();
  Serial.printf("PERF_BEGIN run=%d config=" PERF_CONFIG_ID " backend="
                PERF_BACKEND "\n",
                run);
  Serial.printf("PERF_LOAD run=%d us=%lld\n", run, (long long)loadUs);
  printMetadata(ctx);

  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = PERF_MAX_TOKENS;
  resetSamples();
  int cold = rt.generate("Once upon a time", opt, emitToken, nullptr);
  if (cold <= 0) {
    report("cold");
    return false;
  }
  const LlmRuntime::Stats coldStats = rt.stats();
  int coldTokens = 0;
  int64_t coldUs = 0;
  float coldTokS = 0.0f;
  decodeWindow(&coldTokens, &coldUs, &coldTokS);
  int promptTokens = (int)coldStats.promptTokens;
  int coldPrefill = promptTokens - (int)coldStats.prefixReused;
  Serial.printf(
      "PERF_COLD run=%d ttft_us=%u prefill_us=%u prefill_tokens=%d tokens=%d "
      "decode_us=%lld tok_s=%.3f\n",
      run, (unsigned)coldStats.ttftUs, (unsigned)coldStats.ttftUs,
      coldPrefill, cold, (long long)coldUs, coldTokS);

  for (int position : {16, 32, 64, 128, 192}) {
    int64_t us = 0;
    float tokS = 0.0f;
    if (positionSample(position, promptTokens, &us, &tokS)) {
      Serial.printf("PERF_POS run=%d position=%d us=%lld tok_s=%.3f\n", run,
                    position, (long long)us, tokS);
    }
  }

  opt.maxTokens = PERF_WARM_TOKENS;
  resetSamples();
  int warm = rt.generate("Once upon a time", opt, emitToken, nullptr);
  if (warm <= 0) {
    report("warm");
    return false;
  }
  const LlmRuntime::Stats warmStats = rt.stats();
  int warmTokens = 0;
  int64_t warmUs = 0;
  float warmTokS = 0.0f;
  decodeWindow(&warmTokens, &warmUs, &warmTokS);
  int warmPrefill = (int)warmStats.promptTokens - (int)warmStats.prefixReused;
  Serial.printf(
      "PERF_WARM run=%d ttft_us=%u prefill_us=%u prefill_tokens=%d tokens=%d "
      "decode_us=%lld tok_s=%.3f reused=%u\n",
      run, (unsigned)warmStats.ttftUs, (unsigned)warmStats.ttftUs,
      warmPrefill, warm, (long long)warmUs, warmTokS,
      (unsigned)warmStats.prefixReused);

  Serial.printf("PERF_SUSTAINED run=%d tokens=%d us=%lld tok_s=%.3f\n", run,
                coldTokens, (long long)coldUs, coldTokS);
  printMemory();
  Serial.printf("PERF_END run=%d status=OK\n", run);
  return true;
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.printf("PERF_WAIT firmware=%s config=" PERF_CONFIG_ID "\n",
                RT_VERSION_STRING);

  uint32_t gate = millis();
  while (!Serial.available() && millis() - gate < kGateMs) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  LlmRuntime::Config cfg;
  cfg.modelPath = PERF_MODEL_PATH;
  cfg.contextLength = PERF_CONTEXT;
  cfg.verbose = false;
  cfg.mountSd = true;
  cfg.requirePsram = true;

  Serial.println("PERF_START");
  if (!rt.begin(cfg)) {
    report("begin");
    Serial.println("PERF_DONE");
    return;
  }

  for (int run = 1; run <= kRuns; run++) {
    if (!runCycle(run)) {
      Serial.printf("PERF_FAIL run=%d\n", run);
      break;
    }
  }

  rt.end();
  Serial.println("PERF_DONE");
}

void loop() { delay(1000); }
