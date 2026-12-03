// SPDX-License-Identifier: GPL-3.0-only
// Hardening validation on a real S3.
//
// This sketch drives the paths that host gates cannot prove: the dual-core
// attention worker on two real cores, the bounded timeout fallback, recovery
// after a timeout, a failed sidecar replacement, a long cancelled generation,
// and repeated generate calls without a PSRAM leak.
//
// It is built with RT_TEST_ATTN so the worker can be delayed deterministically.
// The production build compiles those hooks out. A forced timeout must still
// acknowledge the quit before the 2 s join bound, so the delay is 2.5 s: the
// caller times out at 2 s, the worker reaches its quit check at 2.5 s, and the
// join succeeds inside the second 2 s window.
//
// Capture until HARDENING_DONE.

#include <LlmRuntime.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

static LlmRuntime rt;

// Frozen from the host build of the same core. The MoE sidecar routes the FFN
// through an expert, so its ids differ from the dense path.
static const int EXPECT_DENSE[4] = {432, 383, 286, 261};
static const int EXPECT_T1[4] = {378, 432, 383, 286};

static int g_ids[64];
static int g_n;
static int g_cancel_after;
static int fails;

static void reset_capture() {
  g_n = 0;
  g_cancel_after = 0;
}

static bool collect(void *, int token, const char *) {
  if (g_n < (int)(sizeof(g_ids) / sizeof(g_ids[0]))) {
    g_ids[g_n] = token;
  }
  g_n++;
  return !(g_cancel_after && g_n >= g_cancel_after);
}

static void check(const char *name, bool ok) {
  if (!ok) {
    fails++;
  }
  Serial.printf("STEP %-28s %s\n", name, ok ? "ok" : "FAIL");
}

static int gen(const char *prompt, int maxTokens, int cancelAfter = 0) {
  reset_capture();
  g_cancel_after = cancelAfter;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = maxTokens;
  opt.greedy = true;
  return rt.generate(prompt, opt, collect, nullptr);
}

static bool match(const int *want, int n) {
  if (g_n < n) {
    return false;
  }
  for (int i = 0; i < n; i++) {
    if (g_ids[i] != want[i]) {
      return false;
    }
  }
  return true;
}

static void print_ids() {
  Serial.print("      ids:");
  for (int i = 0; i < g_n && i < 8; i++) {
    Serial.printf(" %d", g_ids[i]);
  }
  Serial.println();
}

static uint32_t psram_free() {
  return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
}

static bool write_bad_sidecar(const char *path) {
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

static void rearm() {
  // Re-applying the same policy is the documented retry path after a timeout.
  check("rearm worker", rt.setWorkerCore(rt.workerCore()));
}

void setup() {
  Serial.begin(115200);
  delay(800);
  Serial.println("\nHARDENING begin");
  Serial.printf("DOT_S8_BACKEND=%s loop_core=%d cpu_mhz=%d\n",
                LlmRuntime::dotS8Backend(), (int)xPortGetCoreID(),
                (int)getCpuFrequencyMhz());

  LlmRuntime::Config cfg;
  cfg.modelPath = "/sdcard/models/default.m8";
  cfg.moePath = "/sdcard/models/moe.bin";
  cfg.topK = 1;
  cfg.accessMode = 1;
  cfg.workerCore = -1;
  cfg.verbose = true;

  check("begin", rt.begin(cfg) && rt.state() == LlmRuntime::READY);
  check("load dense", rt.loadModel());
  if (rt.state() != LlmRuntime::MODEL) {
    Serial.println("HARDENING_DONE");
    return;
  }

  // 1. Dense load and frozen ids on the published dual-core path.
  check("dense generate", gen("Once upon a time", 4) == 4);
  check("dense frozen ids", match(EXPECT_DENSE, 4));
  check("dense worker ready", rt.workerReadyForTest());
  check("dense no timeout", rt.workerTimeoutsForTest() == 0);

  // 2. Dense split throughput before any fallback.
  gen("Once upon a time", 32);
  float tps_dense = rt.stats().tokensPerSecond;
  Serial.printf("PERF dense_tps=%.2f\n", tps_dense);

  // 3. MoE bind and frozen top-1 ids.
  check("bind moe", rt.bindMoe("/sdcard/models/moe.bin"));
  check("moe generate", gen("Once upon a time", 4) == 4);
  check("moe frozen ids", match(EXPECT_T1, 4));

  // 4. A failed replacement must leave the live sidecar usable.
  check("write bad sidecar", write_bad_sidecar("/sdcard/bad.moe"));
  int before = rt.workerTimeoutsForTest();
  check("bad moe is refused", !rt.bindMoe("/sdcard/bad.moe"));
  check("live moe survives", rt.state() == LlmRuntime::MOE);
  check("surviving moe generate", gen("Once upon a time", 4) == 4);
  check("surviving moe ids", match(EXPECT_T1, 4));
  check("bad bind kept worker", rt.workerReadyForTest());
  check("bad bind no timeout", rt.workerTimeoutsForTest() == before);
  check("rebind good moe", rt.bindMoe("/sdcard/models/moe.bin"));

  // Compare the fallback against the same MoE configuration, not the dense
  // model measured before the sidecar was bound.
  gen("Once upon a time", 32);
  float tps_moe = rt.stats().tokensPerSecond;
  Serial.printf("PERF moe_normal_tps=%.2f\n", tps_moe);

  // 5. Force a timeout while the worker is delayed inside its first head.
  check("set head delay", rt.setWorkerDelaysForTest(0, 2500000));
  before = rt.workerTimeoutsForTest();
  uint32_t t0 = (uint32_t)esp_timer_get_time();
  check("timeout generate", gen("Once upon a time", 4) == 4);
  uint32_t elapsed = (uint32_t)esp_timer_get_time() - t0;
  check("timeout frozen ids", match(EXPECT_T1, 4));
  check("timeout counted", rt.workerTimeoutsForTest() == before + 1);
  check("timeout released worker", !rt.workerReadyForTest());
  check("timeout bounded", elapsed < 8000000u);
  Serial.printf("TIMEOUT forced elapsed_us=%u\n", (unsigned)elapsed);

  // 6. Re-arm and prove the split comes back.
  check("clear head delay", rt.setWorkerDelaysForTest(0, 0));
  rearm();
  check("rearmed generate", gen("Once upon a time", 4) == 4);
  check("rearmed worker ready", rt.workerReadyForTest());
  check("rearmed frozen ids", match(EXPECT_T1, 4));

  // 7. Repeated timeout and recovery cycles.
  for (int cycle = 0; cycle < 3; cycle++) {
    char name[48];
    rt.setWorkerDelaysForTest(0, 2500000);
    before = rt.workerTimeoutsForTest();
    snprintf(name, sizeof(name), "cycle %d timeout", cycle);
    check(name, gen("Once upon a time", 4) == 4);
    snprintf(name, sizeof(name), "cycle %d ids", cycle);
    check(name, match(EXPECT_T1, 4));
    snprintf(name, sizeof(name), "cycle %d counted", cycle);
    check(name, rt.workerTimeoutsForTest() == before + 1);
    rt.setWorkerDelaysForTest(0, 0);
    rearm();
    snprintf(name, sizeof(name), "cycle %d rearmed", cycle);
    check(name, gen("Once upon a time", 4) == 4 && rt.workerReadyForTest() &&
                   match(EXPECT_T1, 4));
  }

  // 8. Fallback throughput, measured on a fresh generation so the one-off
  // timeout cost is not part of the decode rate.
  rt.setWorkerDelaysForTest(0, 2500000);
  gen("Once upon a time", 1);
  check("fallback engaged", !rt.workerReadyForTest());
  rt.setWorkerDelaysForTest(0, 0);
  gen("Once upon a time", 32);
  float tps_fallback = rt.stats().tokensPerSecond;
  Serial.printf("PERF fallback_tps=%.2f moe_normal_tps=%.2f\n", tps_fallback,
                tps_moe);
  check("fallback tokens", g_n == 32);

  // 9. Long generation cancelled mid-stream must stop promptly.
  rearm();
  uint32_t c0 = (uint32_t)esp_timer_get_time();
  int cancelled = gen(
      "Once upon a time there was a small robot that liked to count.", 128, 8);
  uint32_t cancel_us = (uint32_t)esp_timer_get_time() - c0;
  check("cancel returns short", cancelled == 8);
  check("cancel bounded", cancel_us < 10000000u);
  Serial.printf("CANCEL tokens=%d elapsed_us=%u\n", cancelled,
                (unsigned)cancel_us);

  // 10. Repeated generate calls must not leak PSRAM, and end() must return
  // the working set.
  uint32_t psram_start = psram_free();
  for (int i = 0; i < 5; i++) {
    gen("Once upon a time", 16);
  }
  uint32_t psram_after = psram_free();
  check("generate does not leak", psram_after + 4096 >= psram_start);
  Serial.printf("PSRAM start=%u after=%u delta=%d\n", (unsigned)psram_start,
                (unsigned)psram_after, (int)psram_start - (int)psram_after);

  rt.end();
  check("end clears state", rt.state() == LlmRuntime::UNINIT);
  uint32_t psram_end = psram_free();
  Serial.printf("PSRAM after end=%u\n", (unsigned)psram_end);

  Serial.printf("HARDENING fails=%d\n", fails);
  Serial.println(fails == 0 ? "HARDENING pass=1" : "HARDENING pass=0");
  Serial.println("HARDENING_DONE");
}

void loop() { delay(1000); }
