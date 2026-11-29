// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 4D: compare expert-cache policies on the board.
//
// Every arm loads the same model, binds the same version 3 sidecar and
// generates the same 24 greedy tokens with top-k 2. The only change is the
// expert source and hot-set policy. The output must be identical in every arm,
// because the payload and router are identical.
//
// The sketch prints one PLAN line from requiredMemory() and one STATS line per
// arm. The plan is the Stage 4C prediction; the stats are the observed cache
// behavior. Compare tok/s against the uncached streamed arm, not against the
// resident arm alone.
//
// The sidecar on the card is the published 4-expert file upgraded to version 3
// by tools/moe_upgrade_v3.py, so the payload is byte-identical to the resident
// baseline.

#include <LlmRuntime.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>

static LlmRuntime rt;
static LlmRuntime::Config g_cfg;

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

struct Arm {
  const char *label;
  int source;
  int policy;
  uint32_t capacity;
  uint32_t staticMask;
};

static bool runArm(const Arm &arm, int *ids, int *n);

static void printPlan(const char *label) {
  LlmRuntime::ModelInfo mi;
  if (!rt.findModel("/sdcard/models", "stories260k-q8", &mi)) {
    Serial.printf("PLAN %s unavailable: %s\n", label,
                  rt.lastErrorString());
    return;
  }
  LlmRuntime::MemoryRequirements r = rt.requiredMemory(mi, g_cfg);
  Serial.printf("PLAN %s ok=%d kv=%u sidecar=%u cache=%u slots=%u "
                "staging=%u psram_load=%u psram_free=%u\n",
                label, r.ok() ? 1 : 0, (unsigned)r.kvPsram,
                (unsigned)r.moeSidecarPsram, (unsigned)r.moeCachePsram,
                (unsigned)r.moeCacheSlots, (unsigned)r.moeStagingPsram,
                (unsigned)r.psramLoad, (unsigned)r.psramFree);
}

static void printStats(const char *label) {
  LlmRuntime::MoeStats ms;
  if (!rt.moeStats(&ms)) {
    Serial.printf("STATS %s unavailable\n", label);
    return;
  }
  Serial.printf("STATS %s source=%d policy=%d slots=%u cap=%u req=%u "
                "hits=%u misses=%u rate=%.3f evict=%u occ=%u peak=%u "
                "fetch=%u bytes=%llu read_us=%llu io_err=%u\n",
                label, ms.source, ms.policy, (unsigned)ms.cacheSlots,
                (unsigned)ms.cacheCapacityBytes,
                (unsigned)ms.expertRequests, (unsigned)ms.cacheHits,
                (unsigned)ms.cacheMisses, (double)ms.hitRate,
                (unsigned)ms.cacheEvictions, (unsigned)ms.cacheOccupancy,
                (unsigned)ms.cachePeakOccupancy, (unsigned)ms.expertFetches,
                (unsigned long long)ms.cacheBytesRead,
                (unsigned long long)ms.cacheReadUs,
                (unsigned)ms.cacheIoErrors);
}

static bool runArm(const Arm &arm, int *ids, int *n) {
  g_cfg.moePath = "/sdcard/models/moe_v3.bin";
  g_cfg.moeSource = arm.source;
  g_cfg.moePolicy = arm.policy;
  g_cfg.moeCacheBytes = arm.capacity;
  g_cfg.moeStaticMask = arm.staticMask;
  g_cfg.topK = 2;
  g_cfg.accessMode = 1;

  printPlan(arm.label);
  if (!rt.rebindMoe(arm.source, arm.policy, arm.capacity, arm.staticMask,
                    g_cfg.moePath)) {
    Serial.printf("ARM %s rebind failed: %s\n", arm.label,
                  rt.lastErrorString());
    return false;
  }
  if (!rt.setTopK(2)) {
    Serial.printf("ARM %s setTopK failed: %s\n", arm.label,
                  rt.lastErrorString());
    return false;
  }

  g_n = 0;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 24;
  opt.greedy = true;
  int64_t t0 = esp_timer_get_time();
  int got = rt.generate("Once upon a time", opt, collect, nullptr);
  int64_t dt = esp_timer_get_time() - t0;
  Serial.printf("ARM %s generated=%d us=%lld tok_s=%.2f\n", arm.label, got,
                (long long)dt, (double)rt.stats().tokensPerSecond);
  printStats(arm.label);
  *n = g_n;
  memcpy(ids, g_ids, sizeof(g_ids));
  return got == 24 && g_n == 24;
}

static bool sameIds(const int *a, int an, const int *b, int bn) {
  if (an != bn) {
    return false;
  }
  for (int i = 0; i < an; i++) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

void setup() {
  Serial.begin(921600);
  delay(800);
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);

  // Gate: wait for one host byte before printing anything, so the capture
  // starts at the first line even when the port open does not reset the board.
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  Serial.println("\nMOE_POLICY begin");
  Serial.printf("arduino_core=%d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
                ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  Serial.printf("DOT_S8_BACKEND=%s\n", LlmRuntime::dotS8Backend());

  g_cfg.modelPath = nullptr;
  g_cfg.moePath = "/sdcard/models/moe_v3.bin";
  g_cfg.topK = 2;
  g_cfg.accessMode = 1;
  g_cfg.moeSource = 0;
  g_cfg.moePolicy = 0;
  g_cfg.workerCore = -1;
  g_cfg.verbose = false;
  g_cfg.mountSd = true;
  g_cfg.requirePsram = true;

  // Mount and load once. Each arm rebinds the sidecar, so the comparison does
  // not include the model load or the SD mount.
  if (!rt.begin(g_cfg)) {
    Serial.printf("MOE_POLICY begin failed: %s\n", rt.lastErrorString());
    Serial.println("MOE_POLICY pass=0");
    Serial.println("MOE_POLICY_DONE");
    return;
  }
  if (!rt.loadModel()) {
    Serial.printf("MOE_POLICY load failed: %s\n", rt.lastErrorString());
    Serial.println("MOE_POLICY pass=0");
    Serial.println("MOE_POLICY_DONE");
    return;
  }

  // capacity is in bytes. The published expert block is 174,560 B, so two
  // blocks is 349,120 B and four blocks is 698,240 B.
  const uint32_t TWO = 349120;
  const uint32_t THREE = 523680;
  const uint32_t FOUR = 698240;

  const Arm arms[] = {
      {"resident", 0, 0, 0, 0},
      {"stream_disabled", 1, 0, 0, 0},
      {"stream_lru_2", 1, 1, TWO, 0},
      {"stream_lru_4", 1, 1, FOUR, 0},
      {"stream_order_2", 1, 2, TWO, 0},
      {"stream_static_3", 1, 3, THREE, 0x3},
  };

  int checks = 0;
  int fails = 0;
  int baseIds[32];
  int baseN = 0;

  for (size_t i = 0; i < sizeof(arms) / sizeof(arms[0]); i++) {
    int ids[32];
    int n = 0;
    if (!runArm(arms[i], ids, &n)) {
      fails++;
      continue;
    }
    if (i == 0) {
      memcpy(baseIds, ids, sizeof(baseIds));
      baseN = n;
      checks++;
      bool frozen = sameIds(ids, n, EXPECT_T2, 24);
      Serial.printf("CHECK %s_vs_frozen=%s\n", arms[i].label,
                    frozen ? "MATCH" : "DIFF");
      if (!frozen) {
        fails++;
      }
    } else {
      checks++;
      bool same = sameIds(ids, n, baseIds, baseN);
      Serial.printf("CHECK %s_vs_resident=%s\n", arms[i].label,
                    same ? "MATCH" : "DIFF");
      if (!same) {
        fails++;
      }
    }
  }

  rt.end();
  Serial.printf("MOE_POLICY checks=%d fails=%d\n", checks, fails);
  Serial.printf("MOE_POLICY pass=%d\n", fails == 0 ? 1 : 0);
  Serial.println("MOE_POLICY_DONE");
}

void loop() { delay(1000); }
