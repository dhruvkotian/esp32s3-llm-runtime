// SPDX-License-Identifier: GPL-3.0-only
// Layer 2 lifecycle test: exercises every public LlmRuntime path, including
// the ones the happy-path probe never touches. No engine headers, no
// transformer code.
//
// Checks:
//   begin() twice, loadModel() with a missing and a corrupt blob, dense
//   generation, failed load keeping the old model, failed bindMoe keeping the
//   model usable, top-1/top-2 generation, cancellation mid-stream, model
//   switching, argument validation, end() twice, begin() again after end(),
//   and PSRAM returning to its starting level.
//
// Prints STEP lines and a final LIFECYCLE pass=1|0. Capture until
// LIFECYCLE_DONE.

#include <LlmRuntime.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

static LlmRuntime rt;

// Dense (no sidecar) greedy ids, from the host build of the same core. The
// MoE path routes the FFN through an expert, so its ids differ from these.
static const int EXPECT_DENSE[4] = {432, 383, 286, 261};
// Frozen MoE top-1 ids (logs/hw/moe_fourway_broad.log, arm t1A).
static const int EXPECT_T1[4] = {378, 432, 383, 286};

static int g_ids[32];
static int g_n;
static int g_cancel_after;  // 0 = never; N = stop after N tokens
static char g_text[256];
static size_t g_text_len;

static bool collect(void *user, int token, const char *piece) {
  (void)user;
  if (g_n < (int)(sizeof(g_ids) / sizeof(g_ids[0]))) {
    g_ids[g_n] = token;
  }
  g_n++;
  size_t n = strlen(piece);
  if (g_text_len + n + 1 < sizeof(g_text)) {
    memcpy(g_text + g_text_len, piece, n);
    g_text_len += n;
    g_text[g_text_len] = '\0';
  }
  return !(g_cancel_after && g_n >= g_cancel_after);
}

static void reset_capture() {
  g_n = 0;
  g_cancel_after = 0;
  g_text_len = 0;
  g_text[0] = '\0';
}

static int gen(const char *prompt, int maxTokens, int cancelAfter = 0) {
  reset_capture();
  g_cancel_after = cancelAfter;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = maxTokens;
  opt.greedy = true;
  return rt.generate(prompt, opt, collect, nullptr);
}

static int fails = 0;
static void check(const char *name, bool ok) {
  if (!ok) {
    fails++;
  }
  Serial.printf("STEP %-16s %s\n", name, ok ? "ok" : "FAIL");
}

// A file that exists but is not an .m8 blob: validation must reject it before
// the working model is touched.
static bool write_bad_blob(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    return false;
  }
  uint8_t junk[128];
  memset(junk, 0xA5, sizeof(junk));
  size_t n = fwrite(junk, 1, sizeof(junk), f);
  fclose(f);
  return n == sizeof(junk);
}

void setup() {
  Serial.begin(115200);
  delay(800);
#ifdef LIFECYCLE_WAIT_FOR_GO
  // Local hardware qualification test hook. Normal builds run immediately.
  Serial.println("LIFECYCLE_READY");
  unsigned long wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }
#endif
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);

  Serial.println("\nLIFECYCLE begin");
  Serial.printf("DOT_S8_BACKEND=%s\n", LlmRuntime::dotS8Backend());
  Serial.printf("loop_core=%d cpu_mhz=%d\n", (int)xPortGetCoreID(),
                (int)getCpuFrequencyMhz());

  LlmRuntime::Config cfg;
  cfg.modelPath = "/sdcard/models/default.m8";
  cfg.moePath = "/sdcard/models/moe.bin";
  cfg.topK = 1;
  cfg.accessMode = 1;
  cfg.workerCore = -1;
  cfg.verbose = true;

  // --- begin is idempotent ------------------------------------------------
  check("begin1", rt.begin(cfg) && rt.state() == LlmRuntime::READY);
  uint32_t freeAtStart = rt.stats().psramFree;
  check("begin2", rt.begin(cfg) && rt.state() == LlmRuntime::READY);

  // --- generation before a model is a clean error -------------------------
  check("gen_nomodel", gen("Once upon a time", 1) == RT_ERR_NOT_READY);
  check("state_ready", rt.state() == LlmRuntime::READY);

  // --- failed load with no model -----------------------------------------
  check("load_missing", !rt.loadModel("/sdcard/models/nope.m8"));
  check("err_missing", rt.lastError() != RT_OK);
  check("state_ready2", rt.state() == LlmRuntime::READY);

  // --- valid load ---------------------------------------------------------
  check("load_ok", rt.loadModel() && rt.state() == LlmRuntime::MODEL);

  // --- dense generation ---------------------------------------------------
  int n = gen("Once upon a time", 4);
  check("gen_dense", n == 4);
  check("gen_dense_ids", n == 4 && g_ids[0] == EXPECT_DENSE[0] &&
                             g_ids[1] == EXPECT_DENSE[1] &&
                             g_ids[2] == EXPECT_DENSE[2] &&
                             g_ids[3] == EXPECT_DENSE[3]);

  // --- a bad blob must not destroy the loaded model ----------------------
  const char *bad = "/sdcard/lifecycle_bad.m8";
  bool wrote = write_bad_blob(bad);
  if (wrote) {
    check("load_corrupt", !rt.loadModel(bad));
    check("state_after_bad", rt.state() == LlmRuntime::MODEL);
    check("gen_after_bad", gen("Once upon a time", 1) == 1);
    remove(bad);
  } else {
    Serial.println("STEP load_corrupt    skip (no card write)");
  }

  // --- failed bindMoe leaves the model usable ----------------------------
  check("bind_missing", !rt.bindMoe("/sdcard/models/nope.moe"));
  check("state_model2", rt.state() == LlmRuntime::MODEL);
  check("gen_after_bind", gen("Once upon a time", 1) == 1);

  // --- valid bind and top-1 / top-2 --------------------------------------
  check("bind_ok", rt.bindMoe() && rt.state() == LlmRuntime::MOE);
  // The sidecar has four experts, so top-k 3 is valid and must be accepted.
  // The rejected value is one past the expert count; the failed call must
  // leave top-k at the bound default so the next arm is still top-1.
  check("topk_valid", rt.setTopK(3) && rt.setTopK(1));
  LlmRuntime::MoeStats ms;
  bool topk_rejected = !rt.setTopK(5);
  rt.moeStats(&ms);
  check("topk_bad", topk_rejected && ms.topK == 1);
  check("access_bad", !rt.setAccess(0));
  check("worker_bad", !rt.setWorkerCore(5));

  n = gen("Once upon a time", 4);
  check("gen_t1", n == 4 && g_ids[0] == EXPECT_T1[0] &&
                      g_ids[1] == EXPECT_T1[1] &&
                      g_ids[2] == EXPECT_T1[2] && g_ids[3] == EXPECT_T1[3]);
  Serial.printf("T1 ids=%d,%d,%d,%d\n", g_ids[0], g_ids[1], g_ids[2], g_ids[3]);

  check("sett2", rt.setTopK(2));
  n = gen("Once upon a time", 4);
  check("gen_t2", n == 4 && g_ids[0] == 432 && g_ids[1] == 383);
  Serial.printf("T2 ids=%d,%d,%d,%d\n", g_ids[0], g_ids[1], g_ids[2], g_ids[3]);
  check("sett1", rt.setTopK(1));

  // --- cancellation -------------------------------------------------------
  n = gen("Once upon a time", 24, 3);
  check("cancel", n == 3);
  check("state_after_cancel", rt.state() == LlmRuntime::MOE);

  // --- argument validation ------------------------------------------------
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 0;
  check("maxtok_zero", rt.generateTokens(EXPECT_T1, 1, opt) == RT_ERR_ARG);
  opt.maxTokens = 4;
  opt.greedy = false;
  check("nongreedy", rt.generateTokens(EXPECT_T1, 1, opt) == RT_ERR_UNSUPPORTED);
  opt.greedy = true;
  check("null_ids", rt.generateTokens(nullptr, 1, opt) == RT_ERR_ARG);

  // --- model switching: reload drops the sidecar -------------------------
  check("switch", rt.loadModel() && rt.state() == LlmRuntime::MODEL);
  check("gen_after_switch", gen("Once upon a time", 1) == 1);

  // --- end, twice, then start again --------------------------------------
  rt.end();
  check("end1", rt.state() == LlmRuntime::UNINIT);
  uint32_t freeAfterEnd = rt.stats().psramFree;
  rt.end();
  check("end2", rt.state() == LlmRuntime::UNINIT);
  check("end_stable", rt.stats().psramFree == freeAfterEnd);

  check("rebegin", rt.begin(cfg) && rt.state() == LlmRuntime::READY);
  check("reload", rt.loadModel() && rt.state() == LlmRuntime::MODEL);
  check("gen_final", gen("Once upon a time", 1) == 1);
  rt.end();
  check("end3", rt.state() == LlmRuntime::UNINIT);

  // --- memory ------------------------------------------------------------
  uint32_t freeFinal = rt.stats().psramFree;
  Serial.printf("MEM start=%u after_end=%u final=%u delta=%d\n",
                (unsigned)freeAtStart, (unsigned)freeAfterEnd,
                (unsigned)freeFinal, (int)freeFinal - (int)freeAtStart);
  check("mem_restored", freeFinal + 4096 >= freeAtStart);

  Serial.printf("LIFECYCLE pass=%d fails=%d\n", fails == 0 ? 1 : 0, fails);
  Serial.println("LIFECYCLE_DONE");
}

void loop() { delay(1000); }
