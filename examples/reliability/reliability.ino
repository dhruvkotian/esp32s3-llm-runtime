// SPDX-License-Identifier: GPL-3.0-only
// P4.2 reliability qualification capture (Arduino backend).
//
// One sketch runs one scenario selected at build time:
//   A  long-running inference, 1000 mixed requests
//   B  model lifecycle, 100 load and unload cycles plus failed operations
//   C  concurrency and cancellation, including the validation worker timeout
//   D  multi-hour endurance serving
//   R  recovery after the failed operations in B
//
// The host tool tools/reliability_suite.py builds, flashes and captures one
// scenario per image. Raw UART is the evidence. The sketch prints REL_ lines;
// a reset or watchdog ends the capture without RELIABILITY_END.
//
// Configuration macros: RELIABILITY_SCENARIO, RELIABILITY_MODEL,
// RELIABILITY_MOE, RELIABILITY_MOE_V3, RELIABILITY_SYNTHETIC,
// RELIABILITY_COMMIT, RELIABILITY_DURATION_S.

#include <Arduino.h>
#include <LlmRuntime.h>
#include <LlmService.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>
#include <rt_version.h>

#ifndef RELIABILITY_SCENARIO
#define RELIABILITY_SCENARIO "A"
#endif
#ifndef RELIABILITY_MODEL
#define RELIABILITY_MODEL "/sdcard/models/default.m8"
#endif
#ifndef RELIABILITY_MOE
#define RELIABILITY_MOE "/sdcard/models/reliability.moe"
#endif
#ifndef RELIABILITY_MOE_V3
#define RELIABILITY_MOE_V3 "/sdcard/models/reliability-v3.moe"
#endif
#ifndef RELIABILITY_SYNTHETIC
#define RELIABILITY_SYNTHETIC "/sdcard/models/synthetic48.m8"
#endif
#ifndef RELIABILITY_COMMIT
#define RELIABILITY_COMMIT "unknown"
#endif
#ifndef RELIABILITY_DURATION_S
#define RELIABILITY_DURATION_S 7200
#endif
#ifndef RELIABILITY_REQUESTS
#define RELIABILITY_REQUESTS 1000
#endif

static const char kScenario[] = RELIABILITY_SCENARIO;
static const char kMarker[] = "/sdcard/reliability_recovery.marker";
static const char kBad[] = "/sdcard/reliability_bad.m8";
static const char kTrunc[] = "/sdcard/reliability_trunc.m8";

static int g_checks;
static int g_fails;
static uint32_t g_heapStart;
static uint32_t g_psramStart;
static uint32_t g_workerStackMin = 0xFFFFFFFFu;

// Arduino inserts generated prototypes above the first definition, so the
// parameter type needs a forward declaration before those prototypes.
struct Sink;

// The dense model's first four greedy ids, frozen by the host build and used
// by examples/lifecycle_test.
static const int kGolden[4] = {432, 383, 286, 261};

static void check(bool ok, const char *name) {
  g_checks++;
  if (!ok) {
    g_fails++;
  }
  Serial.printf("REL_CHECK name=%s status=%s\n", name, ok ? "PASS" : "FAIL");
  Serial.flush();
}

static void feedWdt() {
  // The Arduino core may or may not subscribe loopTask. Feed the watchdog only
  // when this task is subscribed, so a build without it does not log errors.
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

static const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "other";
  }
}

static bool sha256File(const char *path, char out[65]) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    strlcpy(out, "missing", 65);
    return false;
  }
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  uint8_t buf[1024];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    mbedtls_sha256_update(&ctx, buf, n);
  }
  fclose(f);
  uint8_t digest[32];
  mbedtls_sha256_finish(&ctx, digest);
  mbedtls_sha256_free(&ctx);
  for (int i = 0; i < 32; ++i) {
    snprintf(out + 2 * i, 3, "%02x", digest[i]);
  }
  out[64] = '\0';
  return true;
}

static uint32_t largestInternal() {
  return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static uint32_t largestPsram() {
  return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
}

static uint32_t workerStackHighWater() {
#if configUSE_TRACE_FACILITY
  TaskStatus_t tasks[20];
  UBaseType_t count = uxTaskGetSystemState(tasks, 20, nullptr);
  for (UBaseType_t i = 0; i < count; ++i) {
    if (strcmp(tasks[i].pcTaskName, "llm_serve") == 0) {
      return (uint32_t)tasks[i].usStackHighWaterMark * sizeof(StackType_t);
    }
  }
#else
  (void)0;
#endif
  return 0;
}

static void printMem(const char *tag, int seq) {
  uint32_t stack = workerStackHighWater();
  if (stack > 0 && stack < g_workerStackMin) {
    g_workerStackMin = stack;
  }
  Serial.printf(
      "REL_MEM tag=%s seq=%d heap=%u heap_min=%u heap_largest=%u "
      "psram=%u psram_min=%u psram_largest=%u worker_stack=%u "
      "uptime_ms=%u\n",
      tag, seq, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
      (unsigned)largestInternal(), (unsigned)ESP.getFreePsram(),
      (unsigned)ESP.getMinFreePsram(), (unsigned)largestPsram(),
      (unsigned)stack, (unsigned)millis());
  Serial.flush();
}

struct Sink : public llm::TokenSink {
  int tokens = 0;
  int firstId = 0;
  int lastId = 0;
  int idMismatch = 0;
  int refuseAfter = -1;
  int delayMs = 0;
  llm::Result result = llm::Result::kError;
  int doneTokens = 0;
  uint32_t hash = 2166136261u;
  // The serving layer delivers the request id, not the token id, so the
  // reference stream is compared through the token text. A piece is at most
  // 7 bytes for this vocabulary; 12 keeps the terminator.
  char pieces[32][12] = {};
  int pieceLen[32] = {0};

  void reset() {
    tokens = 0;
    firstId = 0;
    lastId = 0;
    idMismatch = 0;
    refuseAfter = -1;
    delayMs = 0;
    result = llm::Result::kError;
    doneTokens = 0;
    hash = 2166136261u;
    memset(pieces, 0, sizeof(pieces));
    memset(pieceLen, 0, sizeof(pieceLen));
  }

  bool onToken(int id, const char *piece) override {
    if (tokens == 0) {
      firstId = id;
    }
    if (id != firstId) {
      idMismatch++;
    }
    const size_t n = strlen(piece);
    for (size_t i = 0; i < n; ++i) {
      hash = (hash ^ (uint8_t)piece[i]) * 16777619u;
    }
    hash = (hash ^ 0xFFu) * 16777619u;
    if (tokens < 32) {
      const size_t copy = n < 11 ? n : 11;
      memcpy(pieces[tokens], piece, copy);
      pieces[tokens][copy] = '\0';
      pieceLen[tokens] = (int)n;
    }
    lastId = id;
    tokens++;
    if (delayMs > 0) {
      delay((uint32_t)delayMs);
    }
    if (refuseAfter >= 0 && tokens >= refuseAfter) {
      return false;
    }
    return true;
  }

  void onDone(llm::Result r, int n) override {
    result = r;
    doneTokens = n;
  }
};

static const char *resultName(llm::Result r) {
  switch (r) {
    case llm::Result::kOk: return "ok";
    case llm::Result::kCancelled: return "cancelled";
    case llm::Result::kTimeout: return "timeout";
    case llm::Result::kBusy: return "busy";
    default: return "error";
  }
}

static bool writeJunk(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    return false;
  }
  uint8_t junk[256];
  memset(junk, 0xA5, sizeof(junk));
  size_t n = fwrite(junk, 1, sizeof(junk), f);
  fclose(f);
  return n == sizeof(junk);
}

static bool writeTruncated(const char *src, const char *dst) {
  FILE *in = fopen(src, "rb");
  if (!in) {
    return false;
  }
  uint8_t buf[1024];
  size_t n = fread(buf, 1, sizeof(buf), in);
  fclose(in);
  FILE *out = fopen(dst, "wb");
  if (!out) {
    return false;
  }
  size_t wrote = fwrite(buf, 1, n, out);
  fclose(out);
  return wrote == n && n > 0;
}

static LlmService::Config serviceConfig(int depth) {
  LlmService::Config cfg;
  cfg.runtime.modelPath = RELIABILITY_MODEL;
  cfg.runtime.contextLength = 0;
  cfg.runtime.verbose = true;
  cfg.runtime.mountSd = true;
  cfg.runtime.requirePsram = true;
  cfg.queueDepth = depth;
  cfg.workerCore = -1;
  cfg.workerStack = 8192;
  return cfg;
}

static LlmRuntime::Config runtimeConfig() {
  LlmRuntime::Config cfg;
  cfg.modelPath = RELIABILITY_MODEL;
  cfg.contextLength = 0;
  cfg.verbose = true;
  cfg.mountSd = true;
  cfg.requirePsram = true;
  cfg.workerCore = -1;
  return cfg;
}

static int generateOnce(LlmRuntime &rt, const char *prompt, int maxTokens,
                        int cancelAfter, uint16_t *seq, int *seqN) {
  struct Ctx {
    int n;
    int cancelAfter;
    uint16_t *seq;
  } ctx = {0, cancelAfter, seq};
  auto cb = [](void *user, int id, const char *) -> bool {
    Ctx *c = static_cast<Ctx *>(user);
    if (c->seq && c->n < 64) {
      c->seq[c->n] = (uint16_t)id;
    }
    c->n++;
    return !(c->cancelAfter > 0 && c->n >= c->cancelAfter);
  };
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = maxTokens;
  opt.greedy = true;
  int n = rt.generate(prompt, opt, cb, &ctx);
  if (seqN) {
    *seqN = ctx.n;
  }
  return n;
}

// ---------------------------------------------------------------- scenario A

static const char *kPrompts[] = {
    "Once upon a time",
    "Once upon a time, there was a little fox",
    "Once upon a time, there was a little fox who lived in a green forest",
    "The little fox ran through the green forest",
    "The little fox found a blue flower near the river",
    "Ben has a blue flower",
};
static const int kPromptCount = (int)(sizeof(kPrompts) / sizeof(kPrompts[0]));
static int g_expectedIds[6][32];
static char g_expectedPiece[6][32][12];
static int g_expectedN[6];

static bool expectedToken(void *user, int token, const char *piece) {
  const int p = *static_cast<int *>(user);
  const int i = g_expectedN[p];
  if (i >= 32) {
    return true;
  }
  g_expectedIds[p][i] = token;
  const size_t n = strlen(piece);
  const size_t copy = n < 11 ? n : 11;
  memcpy(g_expectedPiece[p][i], piece, copy);
  g_expectedPiece[p][i][copy] = '\0';
  g_expectedN[p] = i + 1;
  return true;
}

// Builds the reference stream with the direct runtime. The direct callback
// carries the token id, so the frozen golden ids validate the reference before
// the serving path is compared to it.
static bool buildExpected() {
  LlmRuntime rt;
  LlmRuntime::Config cfg = runtimeConfig();
  if (!rt.begin(cfg) || !rt.loadModel()) {
    return false;
  }
  bool ok = true;
  for (int p = 0; p < kPromptCount; ++p) {
    g_expectedN[p] = 0;
    int n = rt.generate(kPrompts[p], 32, expectedToken, &p);
    if (n < 0 || g_expectedN[p] == 0) {
      ok = false;
    }
  }
  bool golden = g_expectedN[0] >= 4;
  for (int i = 0; golden && i < 4; ++i) {
    golden = g_expectedIds[0][i] == kGolden[i];
  }
  if (!golden) {
    Serial.printf("REL_DEBUG reference golden ids=%d,%d,%d,%d\n",
                  g_expectedIds[0][0], g_expectedIds[0][1],
                  g_expectedIds[0][2], g_expectedIds[0][3]);
  }
  check(golden, "golden_ids");
  rt.end();
  return ok;
}

static bool expectedMatches(int p, const Sink &s) {
  int n = s.tokens < g_expectedN[p] ? s.tokens : g_expectedN[p];
  if (n > 32) {
    n = 32;
  }
  for (int i = 0; i < n; ++i) {
    if (s.pieceLen[i] != (int)strlen(g_expectedPiece[p][i]) ||
        strcmp(s.pieces[i], g_expectedPiece[p][i]) != 0) {
      static int shown = 0;
      if (shown < 3) {
        Serial.printf(
            "REL_DEBUG sequence prompt=%d index=%d expected=%s got=%s "
            "expected_n=%d tokens=%d\n",
            p, i, g_expectedPiece[p][i], s.pieces[i], g_expectedN[p],
            s.tokens);
        shown++;
      }
      return false;
    }
  }
  return true;
}

static void scenarioA() {
  // The reference stream is generated before the service starts so the two
  // paths do not share a runtime or a cache.
  if (!buildExpected()) {
    check(false, "reference_generate");
  }

  LlmService svc;
  if (!svc.begin(serviceConfig(4))) {
    check(false, "service_begin");
    return;
  }
  printMem("A_base", 0);

  // The service must reproduce the reference stream for the canonical prompt.
  Sink golden;
  llm::Request gr;
  gr.prompt = "Once upon a time";
  gr.maxTokens = 4;
  uint32_t gid = svc.submit(gr, &golden);
  if (gid == 0) {
    check(false, "golden_submit");
  } else {
    svc.wait(gid, 30000);
    bool ok = golden.result == llm::Result::kOk && golden.doneTokens == 4 &&
              golden.tokens == 4 && expectedMatches(0, golden);
    if (!ok) {
      Serial.printf("REL_DEBUG golden result=%s done=%d tokens=%d\n",
                    resultName(golden.result), golden.doneTokens, golden.tokens);
    }
    check(ok, "golden_service_parity");
  }

  int requests = 0, okCount = 0, cancelCount = 0, timeoutCount = 0, errorCount = 0;
  int seqMismatch = 0, doneMismatch = 0;
  uint64_t tokensTotal = 0;

  for (int n = 1; n <= RELIABILITY_REQUESTS; ++n) {
    feedWdt();
    const int p = n % kPromptCount;
    const int maxTokens = 1 + ((n * 7) % 24);
    const int kind = n % 20;  // 0,1 normal; 2 cancel; 3 timeout
    Sink s;
    llm::Request req;
    req.prompt = kPrompts[p];
    req.maxTokens = maxTokens;
    req.timeoutMs = 0;
    if (kind == 2) {
      s.refuseAfter = 1 + (n % 4);
    } else if (kind == 3) {
      req.timeoutMs = 2 + (n % 5);
    }

    uint32_t id = svc.submit(req, &s);
    if (id == 0) {
      errorCount++;
      check(false, "submit_accepted");
      break;
    }
    requests++;
    int64_t t0 = esp_timer_get_time();
    llm::Result wr = svc.wait(id, 30000);
    int64_t elapsedMs = (esp_timer_get_time() - t0) / 1000;
    if (wr == llm::Result::kBusy) {
      svc.cancel(id);
      svc.wait(id, 5000);
      errorCount++;
      check(false, "request_deadline");
    }

    const char *outcome = resultName(s.result);
    if (s.result == llm::Result::kOk) {
      okCount++;
      if (!expectedMatches(p, s)) {
        seqMismatch++;
      }
      if (s.doneTokens != maxTokens) {
        doneMismatch++;
      }
      if (kind == 2 || kind == 3) {
        // A cancel or timeout case must not end as success.
        errorCount++;
      }
    } else if (s.result == llm::Result::kCancelled) {
      cancelCount++;
      if (kind != 2 && kind != 3) {
        errorCount++;
      }
      if (!expectedMatches(p, s)) {
        seqMismatch++;
      }
    } else if (s.result == llm::Result::kTimeout) {
      timeoutCount++;
      if (kind != 3) {
        errorCount++;
      }
      if (!expectedMatches(p, s)) {
        seqMismatch++;
      }
    } else {
      errorCount++;
    }
    tokensTotal += (uint64_t)s.doneTokens;
    Serial.printf(
        "REL_REQUEST n=%d prompt=%d max=%d kind=%d outcome=%s tokens=%d "
        "done=%d id_mismatch=%d hash=%08x elapsed_ms=%lld\n",
        n, p, maxTokens, kind, outcome, s.tokens, s.doneTokens, s.idMismatch,
        (unsigned)s.hash, (long long)elapsedMs);
    if ((n % 100) == 0) {
      printMem("A", n);
    }
    if (errorCount > 0) {
      break;
    }
  }

  LlmRuntime::Stats st = svc.runtime().stats();
  llm::ServiceStats ss = svc.stats();
  Serial.printf(
      "REL_SUMMARY scenario=A requests=%d ok=%d cancelled=%d timeout=%d "
      "error=%d seq_mismatch=%d done_mismatch=%d tokens=%llu reused=%llu "
      "checks=%d fails=%d\n",
      requests, okCount, cancelCount, timeoutCount, errorCount, seqMismatch,
      doneMismatch, (unsigned long long)tokensTotal,
      (unsigned long long)ss.prefixReusedTokens, g_checks, g_fails);
  check(requests == RELIABILITY_REQUESTS, "requests_complete");
  check(errorCount == 0, "no_unexplained_outcome");
  check(seqMismatch == 0, "greedy_sequences_stable");
  check(doneMismatch == 0, "normal_token_counts");
  check(ss.rejected == 0, "no_queue_rejection");
  check(st.psramFree > 0, "psram_available");
  printMem("A_end", 0);
  svc.end();
}

// ---------------------------------------------------------------- scenario B

static void scenarioB() {
  LlmRuntime rt;
  LlmRuntime::Config cfg = runtimeConfig();
  // Match the published D11 streamed configuration: four experts, top-2, and
  // an explicit two-block hot set.
  cfg.topK = 2;
  const uint32_t kTwoBlocks = 349120;

  if (!rt.begin(cfg) || !rt.loadModel()) {
    check(false, "lifecycle_initial_load");
    return;
  }
  check(rt.state() == LlmRuntime::MODEL, "state_model");
  printMem("B_base", 0);

  // MoE bind, streamed rebind and return to resident, before the repeated
  // load cycles so a streamed plan is not charged for cycle fragmentation.
  // Do the streamed rebind before the first generate: the reused encoding
  // workspace is a 2 KiB internal allocation that only exists after a
  // generation, and the published two-block hot set needs those bytes.
  bool moe = rt.bindMoe(RELIABILITY_MOE);
  check(moe, "moe_bind_resident");

  bool streamed = rt.rebindMoe(1, 1, kTwoBlocks, 0, RELIABILITY_MOE_V3);
  if (!streamed) {
    Serial.printf("REL_DEBUG moe_streamed error=%d %s\n", rt.lastError(),
                  rt.lastErrorString());
  }
  check(streamed, "moe_rebind_streamed");
  int got = streamed ? generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr) : -1;
  check(got == 2, "moe_streamed_generate");

  // Reopen before the resident arm: the streamed generate created the 2 KiB
  // encoding workspace, and the resident plan still reserves the hot window
  // that the published configuration declares. A fresh load keeps the two
  // arms independent and covers another lifecycle.
  rt.end();
  bool reopened = rt.begin(cfg) && rt.loadModel();
  check(reopened, "moe_reopen_resident");
  bool resident = reopened && rt.bindMoe(RELIABILITY_MOE);
  if (!resident) {
    Serial.printf("REL_DEBUG moe_resident error=%d %s\n", rt.lastError(),
                  rt.lastErrorString());
  }
  check(resident, "moe_rebind_resident");
  got = resident ? generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr) : -1;
  check(got == 2, "moe_resident_generate");

  check(!rt.bindMoe("/sdcard/models/missing.moe"), "moe_missing_refused");
  got = generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr);
  check(got == 2, "moe_failure_keeps_model");

  // Corrupt, truncated and missing replacements must leave the model usable.
  bool wroteBad = writeJunk(kBad);
  check(wroteBad, "write_bad_model");
  check(!rt.loadModel(kBad), "corrupt_model_refused");
  got = generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr);
  check(got == 2, "corrupt_model_keeps_previous");

  bool wroteTrunc = writeTruncated(RELIABILITY_MODEL, kTrunc);
  check(wroteTrunc, "write_truncated_model");
  check(!rt.loadModel(kTrunc), "truncated_model_refused");
  got = generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr);
  check(got == 2, "truncated_model_keeps_previous");

  check(!rt.loadModel("/sdcard/models/missing.m8"), "missing_model_refused");
  got = generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr);
  check(got == 2, "missing_model_keeps_previous");

  // A memory-plan refusal is a controlled failure at the load stage. The
  // plan inputs are fixed at begin(), so this case needs a fresh runtime. The
  // allocator failures at other stages are covered by tests/fault-injection.
  rt.end();
  LlmRuntime::Config huge = cfg;
  huge.reserveInternal = 0x40000000u;  // 1 GiB, far above the internal pool
  bool planBegin = rt.begin(huge);
  bool planRefused = planBegin && !rt.loadModel(RELIABILITY_SYNTHETIC);
  check(planRefused, "plan_refusal");
  rt.end();
  bool recovered = rt.begin(cfg) && rt.loadModel(RELIABILITY_MODEL);
  check(recovered, "plan_refusal_recovery");
  got = recovered ? generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr)
                  : -1;
  check(got == 2, "plan_refusal_generate");

  // Leave a marker for scenario R, which runs after a real reboot.
  FILE *m = fopen(kMarker, "wb");
  if (m) {
    fputs("P4.2 recovery\n", m);
    fclose(m);
  }
  check(m != nullptr, "recovery_marker");
  rt.end();

  // 100 repeated load, generate and unload cycles.
  int cycleFails = 0;
  for (int n = 1; n <= 100; ++n) {
    feedWdt();
    bool ok = rt.begin(cfg) && rt.loadModel();
    int nget =
        ok ? generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr) : -1;
    rt.end();
    Serial.printf("REL_CYCLE n=%d begin_load=%s generated=%d ok=%s\n", n,
                  ok ? "PASS" : "FAIL", nget,
                  (ok && nget == 2) ? "PASS" : "FAIL");
    if (!ok || nget != 2) {
      cycleFails++;
      check(false, "lifecycle_cycle");
      break;
    }
    if ((n % 10) == 0) {
      printMem("B", n);
    }
  }
  check(cycleFails == 0, "lifecycle_100");

  // Leave the runtime with a loaded model so the final memory sample uses the
  // same steady state as B_base.
  bool finalLoad = rt.begin(cfg) && rt.loadModel();
  check(finalLoad, "lifecycle_final_load");
  printMem("B_end", 0);
  Serial.printf(
      "REL_SUMMARY scenario=B cycles=100 moe_bind=%d streamed=%d "
      "failed_loads=4 recovery_marker=%d checks=%d fails=%d\n",
      moe ? 1 : 0, streamed ? 1 : 0, m ? 1 : 0, g_checks, g_fails);
  rt.end();
}

// ---------------------------------------------------------------- scenario C

static void waitIdle(LlmService &svc, int waitMs) {
  uint32_t t0 = millis();
  while (!svc.idle() && millis() - t0 < (uint32_t)waitMs) {
    feedWdt();
    delay(1);
  }
}

static void scenarioC() {
  LlmService svc;
  if (!svc.begin(serviceConfig(4))) {
    check(false, "service_begin");
    return;
  }
  printMem("C_base", 0);
  Serial.printf("REL_CPU loop_core=%d cpu_mhz=%u\n", (int)xPortGetCoreID(),
                (unsigned)getCpuFrequencyMhz());

  // Queue saturation: four outstanding slots, then one immediate rejection.
  static Sink q[5];
  uint32_t ids[5] = {0};
  int accepted = 0, rejected = 0;
  for (int i = 0; i < 5; ++i) {
    llm::Request r;
    r.prompt = "Once upon a time";
    r.maxTokens = 64;
    ids[i] = svc.submit(r, &q[i]);
    if (ids[i]) {
      accepted++;
    } else {
      rejected++;
    }
  }
  for (int i = 0; i < 5; ++i) {
    if (ids[i]) {
      svc.wait(ids[i], 30000);
    }
  }
  check(accepted == 4 && rejected == 1, "queue_saturation");
  Serial.printf("REL_QUEUE accepted=%d rejected=%d high_water=%u\n", accepted,
                rejected, (unsigned)svc.stats().queueHighWater);
  waitIdle(svc, 5000);
  check(svc.idle(), "queue_drained");

  // Queued cancel: B is behind A.
  static Sink a, b;
  llm::Request r;
  r.prompt = "Once upon a time";
  r.maxTokens = 64;
  uint32_t ida = svc.submit(r, &a);
  uint32_t idb = svc.submit(r, &b);
  bool cancelledQueued = idb != 0 && svc.cancel(idb);
  svc.wait(ida, 30000);
  svc.wait(idb, 30000);
  check(cancelledQueued && b.result == llm::Result::kCancelled && b.tokens == 0,
        "cancel_queued");
  Serial.printf("REL_CANCEL stage=queued accepted=%d result=%s tokens=%d\n",
                cancelledQueued ? 1 : 0, resultName(b.result), b.tokens);
  waitIdle(svc, 5000);
  check(svc.idle(), "cancel_queued_idle");

  // A long prompt makes the prefill window observable. Eight repeats stay
  // well below the 512-token context after tokenisation; a longer prompt
  // would be refused with RT_ERR_CTX before the cancel window exists.
  static char longPrompt[1024];
  longPrompt[0] = '\0';
  for (int i = 0; i < 8; ++i) {
    strlcat(longPrompt, "The little fox ran through the green forest. ",
            sizeof(longPrompt));
  }

  // Tokenisation window: cancel as soon as the worker owns the request.
  static Sink t;
  r.prompt = longPrompt;
  r.maxTokens = 32;
  uint32_t idt = svc.submit(r, &t);
  uint32_t tokStart = millis();
  while (idt != 0 && svc.activeRequest() != idt && millis() - tokStart < 5000) {
    feedWdt();
    delay(1);
  }
  bool tokActive = idt != 0 && svc.activeRequest() == idt;
  bool cancelledTokenize = idt != 0 && svc.cancel(idt);
  svc.wait(idt, 30000);
  check(cancelledTokenize && t.result == llm::Result::kCancelled,
        "cancel_tokenize");
  Serial.printf(
      "REL_CANCEL stage=tokenize accepted=%d active=%d result=%s tokens=%d\n",
      cancelledTokenize ? 1 : 0, tokActive ? 1 : 0, resultName(t.result),
      t.tokens);
  waitIdle(svc, 5000);
  check(svc.idle(), "cancel_tokenize_idle");

  // Prefill window: wait for the worker to own the request, then cancel a few
  // milliseconds into the long prompt before the first decode token.
  static Sink p;
  uint32_t idp = svc.submit(r, &p);
  uint32_t preStart = millis();
  while (idp != 0 && svc.activeRequest() != idp && millis() - preStart < 5000) {
    feedWdt();
    delay(1);
  }
  delay(5);
  bool preActive = idp != 0 && svc.activeRequest() == idp;
  bool cancelledPrefill = idp != 0 && svc.cancel(idp);
  svc.wait(idp, 30000);
  check(cancelledPrefill && p.result == llm::Result::kCancelled,
        "cancel_prefill");
  Serial.printf(
      "REL_CANCEL stage=prefill accepted=%d active=%d result=%s tokens=%d\n",
      cancelledPrefill ? 1 : 0, preActive ? 1 : 0, resultName(p.result),
      p.tokens);
  waitIdle(svc, 5000);
  check(svc.idle(), "cancel_prefill_idle");

  // Decode window: cancel after the first streamed token.
  static Sink d;
  r.prompt = "Once upon a time";
  r.maxTokens = 64;
  uint32_t idd = svc.submit(r, &d);
  uint32_t t0 = millis();
  while (d.tokens == 0 && millis() - t0 < 10000) {
    feedWdt();
    delay(1);
  }
  bool cancelledDecode = idd != 0 && svc.cancel(idd);
  svc.wait(idd, 30000);
  check(cancelledDecode && d.result == llm::Result::kCancelled && d.tokens >= 1,
        "cancel_decode");
  Serial.printf("REL_CANCEL stage=decode accepted=%d result=%s tokens=%d\n",
                cancelledDecode ? 1 : 0, resultName(d.result), d.tokens);
  waitIdle(svc, 5000);
  check(svc.idle(), "cancel_decode_idle");

  // Shutdown with pending work must drain as cancelled and then restart.
  static Sink s[4];
  uint32_t sid[4] = {0};
  r.prompt = "Once upon a time";
  r.maxTokens = 64;
  for (int i = 0; i < 4; ++i) {
    sid[i] = svc.submit(r, &s[i]);
  }
  uint32_t endStart = millis();
  svc.end();
  uint32_t endMs = millis() - endStart;
  bool drained = true;
  for (int i = 0; i < 4; ++i) {
    if (sid[i] && s[i].result != llm::Result::kCancelled) {
      drained = false;
    }
  }
  check(drained, "shutdown_drains_pending");
  check(endMs < 10000, "shutdown_bounded");
  Serial.printf("REL_SHUTDOWN accepted=4 drained=%d elapsed_ms=%u\n",
                drained ? 1 : 0, (unsigned)endMs);

  check(svc.begin(serviceConfig(4)), "service_rebegin");
  static Sink after;
  r.maxTokens = 8;
  uint32_t ida2 = svc.submit(r, &after);
  svc.wait(ida2, 30000);
  check(after.result == llm::Result::kOk && after.doneTokens == 8,
        "service_after_shutdown");
  svc.end();

#ifdef RT_TEST_ATTN
  // Forced attention-worker timeout and recovery on a real board.
  LlmRuntime rt;
  LlmRuntime::Config cfg = runtimeConfig();
  if (!rt.begin(cfg) || !rt.loadModel()) {
    check(false, "worker_runtime");
    return;
  }
  int cycles = 5;
  int recovered = 0;
  for (int i = 0; i < cycles; ++i) {
    feedWdt();
    // A head delay makes the worker miss the 2 s bound while the caller still
    // computes its own half. Re-applying the same policy is the documented
    // re-arm path after the split is retired.
    bool armed = rt.setWorkerDelaysForTest(0, 3000000);
    int64_t t0 = esp_timer_get_time();
    int got = generateOnce(rt, "Once upon a time", 2, 0, nullptr, nullptr);
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    int timeouts = rt.workerTimeoutsForTest();
    rt.setWorkerDelaysForTest(0, 0);
    bool rearmed = rt.setWorkerCore(rt.workerCore());
    int after = rearmed
                    ? generateOnce(rt, "Once upon a time", 2, 0, nullptr,
                                   nullptr)
                    : -1;
    bool ready = rt.workerReadyForTest();
    if (armed && got > 0 && timeouts > 0 && rearmed && after > 0 && ready) {
      recovered++;
    }
    Serial.printf(
        "REL_WORKER cycle=%d armed=%d generated=%d timeouts=%d rearmed=%d "
        "after=%d ready=%d elapsed_ms=%lld\n",
        i + 1, armed ? 1 : 0, got, timeouts, rearmed ? 1 : 0, after,
        ready ? 1 : 0, (long long)ms);
  }
  check(recovered == cycles, "worker_timeout_recovery");
  printMem("C_end", 0);
  Serial.printf(
      "REL_SUMMARY scenario=C queue_accept=%d queue_reject=%d "
      "cancel_stages=4 worker_cycles=%d worker_recovered=%d checks=%d "
      "fails=%d\n",
      accepted, rejected, cycles, recovered, g_checks, g_fails);
  rt.end();
#else
  printMem("C_end", 0);
  Serial.printf(
      "REL_SUMMARY scenario=C queue_accept=%d queue_reject=%d "
      "cancel_stages=4 worker_cycles=0 worker_recovered=0 checks=%d "
      "fails=%d\n",
      accepted, rejected, g_checks, g_fails);
#endif
}

// ---------------------------------------------------------------- scenario D

static void scenarioD() {
  LlmService svc;
  if (!svc.begin(serviceConfig(4))) {
    check(false, "service_begin");
    return;
  }
  printMem("D_base", 0);
  const uint32_t durationMs = (uint32_t)RELIABILITY_DURATION_S * 1000u;
  const uint32_t start = millis();
  uint32_t lastMem = start;
  int n = 0, okCount = 0, cancelCount = 0, timeoutCount = 0, errorCount = 0;
  uint64_t tokensTotal = 0;

  while ((millis() - start) < durationMs) {
    feedWdt();
    n++;
    const int kind = n % 50;  // 0 cancel, 1 timeout, rest normal
    Sink s;
    llm::Request r;
    r.prompt = kPrompts[n % kPromptCount];
    r.maxTokens = 8 + (n % 25);
    r.timeoutMs = 0;
    if (kind == 0) {
      s.refuseAfter = 2;
    } else if (kind == 1) {
      r.timeoutMs = 5;
    }
    uint32_t id = svc.submit(r, &s);
    if (id == 0) {
      errorCount++;
      check(false, "endurance_submit");
      break;
    }
    llm::Result wr = svc.wait(id, 30000);
    if (wr == llm::Result::kBusy) {
      svc.cancel(id);
      svc.wait(id, 5000);
      errorCount++;
      check(false, "endurance_deadline");
      break;
    }
    if (s.result == llm::Result::kOk) {
      okCount++;
      if (kind == 0 || kind == 1) {
        errorCount++;
      }
    } else if (s.result == llm::Result::kCancelled) {
      cancelCount++;
      if (kind != 0) {
        errorCount++;
      }
    } else if (s.result == llm::Result::kTimeout) {
      timeoutCount++;
      if (kind != 1) {
        errorCount++;
      }
    } else {
      errorCount++;
    }
    tokensTotal += (uint64_t)s.doneTokens;
    if ((n % 1000) == 0) {
      // Repeated lifecycle inside the endurance window: drain, unload and
      // reload without losing the counters or the memory trace.
      svc.end();
      bool re = svc.begin(serviceConfig(4));
      check(re, "endurance_rebegin");
      if (!re) {
        errorCount++;
        break;
      }
      printMem("D_rebegin", n);
    }
    if ((n % 100) == 0) {
      Serial.printf(
          "REL_PROGRESS n=%d ok=%d cancelled=%d timeout=%d error=%d "
          "elapsed_ms=%u\n",
          n, okCount, cancelCount, timeoutCount, errorCount,
          (unsigned)(millis() - start));
      printMem("D", n);
    } else if (millis() - lastMem >= 60000) {
      lastMem = millis();
      printMem("D_time", n);
    }
  }

  uint32_t elapsed = millis() - start;
  printMem("D_end", n);
  Serial.printf(
      "REL_SUMMARY scenario=D requests=%d ok=%d cancelled=%d timeout=%d "
      "error=%d tokens=%llu elapsed_ms=%u duration_s=%d checks=%d fails=%d\n",
      n, okCount, cancelCount, timeoutCount, errorCount,
      (unsigned long long)tokensTotal, (unsigned)elapsed,
      (int)RELIABILITY_DURATION_S, g_checks, g_fails);
  check(n > 0, "endurance_requests");
  check(errorCount == 0, "endurance_no_errors");
  check((millis() - start) >= durationMs, "endurance_duration");
  svc.end();
}

// ---------------------------------------------------------------- scenario R

static void scenarioR() {
  LlmRuntime rt;
  LlmRuntime::Config cfg = runtimeConfig();
  // begin() mounts the card. The marker must have survived the reboot, so it
  // is read from the mounted filesystem rather than through a separate mount.
  bool began = rt.begin(cfg);
  FILE *m = began ? fopen(kMarker, "rb") : nullptr;
  bool marker = m != nullptr;
  if (m) {
    fclose(m);
  }
  check(marker, "recovery_marker_present");

  bool ok = began && rt.loadModel();
  check(ok, "recovery_load");
  printMem("R_base", 0);
  int got = ok ? generateOnce(rt, "Once upon a time", 4, 0, nullptr, nullptr) : -1;
  check(got == 4, "recovery_generate");
  printMem("R_end", 0);
  Serial.printf("REL_SUMMARY scenario=R marker=%d load=%d generated=%d "
                "checks=%d fails=%d\n",
                marker ? 1 : 0, ok ? 1 : 0, got, g_checks, g_fails);
  remove(kMarker);
  remove(kBad);
  remove(kTrunc);
  rt.end();
}

void setup() {
  Serial.begin(115200);
  delay(500);
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);

  char modelSha[65];
  char moeSha[65];
  char moeV3Sha[65];
  // Hash the artifacts before a scenario starts. The runtime mount is what
  // makes /sdcard readable; end() unmounts it again before the scenario begins.
  LlmRuntime prep;
  prep.begin(runtimeConfig());
  bool modelOk = sha256File(RELIABILITY_MODEL, modelSha);
  sha256File(RELIABILITY_MOE, moeSha);
  sha256File(RELIABILITY_MOE_V3, moeV3Sha);
  prep.end();

  g_heapStart = ESP.getFreeHeap();
  g_psramStart = ESP.getFreePsram();
  Serial.printf(
      "RELIABILITY_START scenario=%s firmware=%s commit=%s board=esp32s3 "
      "cpu_mhz=%u reset=%s model=%s model_sha=%s moe_sha=%s moe_v3_sha=%s\n",
      kScenario, RT_VERSION_STRING, RELIABILITY_COMMIT,
      (unsigned)getCpuFrequencyMhz(), resetReason(), RELIABILITY_MODEL,
      modelSha, moeSha, moeV3Sha);
  Serial.flush();

  if (!modelOk) {
    check(false, "model_present");
    Serial.printf("RELIABILITY_END scenario=%s status=BLOCKED\n", kScenario);
    Serial.flush();
    return;
  }

  Serial.printf("RELIABILITY_READY scenario=%s\n", kScenario);
  Serial.flush();
  uint32_t gate = millis();
  while (!Serial.available() && millis() - gate < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  printMem("start", 0);
  if (strcmp(kScenario, "A") == 0) {
    scenarioA();
  } else if (strcmp(kScenario, "B") == 0) {
    scenarioB();
  } else if (strcmp(kScenario, "C") == 0) {
    scenarioC();
  } else if (strcmp(kScenario, "D") == 0) {
    scenarioD();
  } else if (strcmp(kScenario, "R") == 0) {
    scenarioR();
  } else {
    check(false, "scenario_name");
  }

  uint32_t heapEnd = ESP.getFreeHeap();
  uint32_t psramEnd = ESP.getFreePsram();
  Serial.printf(
      "REL_FINAL heap_start=%u heap_end=%u heap_min=%u psram_start=%u "
      "psram_end=%u psram_min=%u worker_stack_min=%u uptime_ms=%u\n",
      (unsigned)g_heapStart, (unsigned)heapEnd, (unsigned)ESP.getMinFreeHeap(),
      (unsigned)g_psramStart, (unsigned)psramEnd,
      (unsigned)ESP.getMinFreePsram(),
      (unsigned)(g_workerStackMin == 0xFFFFFFFFu ? 0 : g_workerStackMin),
      (unsigned)millis());
  Serial.printf("RELIABILITY_END scenario=%s status=%s checks=%d fails=%d\n",
                kScenario, g_fails == 0 ? "PASS" : "FAIL", g_checks, g_fails);
  Serial.flush();
}

void loop() { delay(1000); }
