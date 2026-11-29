// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 6: the no-PSRAM profile on real hardware.
//
// This sketch is built with PSRAM=disabled, so the external heap does not
// exist even though the part is fitted. It checks that the runtime detects
// that, refuses a model that needs the external tier before allocating, and
// still runs a small model entirely from internal SRAM.
//
//   1. the platform reports no PSRAM;
//   2. begin() works when the caller does not require PSRAM;
//   3. a 14 KB synthetic model plans as SUPPORTED with zero PSRAM bytes;
//   4. a 290 KB model is refused with a named internal-memory failure;
//   5. the small model loads and generates from internal memory;
//   6. a refused large load leaves the small model usable.
//
// Capture until NO_PSRAM_DONE. The final line is NO_PSRAM pass=1|0.

#include <LlmRuntime.h>
#include <stdio.h>

#include "platform/rt_platform.h"

static LlmRuntime rt;
static int g_checks;
static int g_fails;

static LlmRuntime::ModelInfo g_tiny;
static LlmRuntime::ModelInfo g_large;

static const char *TINY = "/sdcard/models/tiny.m8";
static const char *LARGE = "/sdcard/models/default.m8";

static void check(const char *name, bool ok) {
  g_checks++;
  if (!ok) {
    g_fails++;
  }
  Serial.printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static rt_mem_snapshot_t snap() {
  rt_mem_snapshot_t s;
  if (rt_mem_snapshot(&s) != 0) {
    memset(&s, 0, sizeof(s));
  }
  return s;
}

static void report(const char *tag,
                   const LlmRuntime::MemoryRequirements &r) {
  Serial.printf("PLAN %s status=%s err=%d int_load=%u psram_load=%u "
                "largest_i=%u largest_p=%u free_i=%u free_p=%u failed=%s\n",
                tag, r.statusName(), r.error, (unsigned)r.internalLoad,
                (unsigned)r.psramLoad, (unsigned)r.largestInternal,
                (unsigned)r.largestPsram, (unsigned)r.internalFree,
                (unsigned)r.psramFree, r.failedItem[0] ? r.failedItem : "-");
}

static bool generateProbe(int want) {
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = want;
  opt.greedy = true;
  int n = rt.generate("Once upon a time", opt, nullptr, nullptr);
  return n == want;
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("\nNO_PSRAM ready");
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  rt_mem_snapshot_t before = snap();
  Serial.printf("MEM boot has_psram=%d int_free=%u int_largest=%u "
                "psram_total=%u\n",
                (int)before.has_psram, (unsigned)before.internal.free,
                (unsigned)before.internal.largest,
                (unsigned)before.psram.total);
  check("the platform reports no PSRAM", !before.has_psram);

  LlmRuntime::Config cfg;
  cfg.mountSd = true;
  cfg.requirePsram = false;
  cfg.verbose = true;
  if (!rt.begin(cfg)) {
    Serial.printf("NO_PSRAM begin failed: %s\n", rt.lastErrorString());
    Serial.println("NO_PSRAM pass=0");
    Serial.println("NO_PSRAM_DONE");
    return;
  }
  check("begin works without PSRAM", true);

  if (!rt.inspectModel(TINY, &g_tiny, false) ||
      !rt.inspectModel(LARGE, &g_large, false)) {
    Serial.printf("NO_PSRAM inspect failed: %s\n", rt.lastErrorString());
    Serial.println("NO_PSRAM pass=0");
    Serial.println("NO_PSRAM_DONE");
    return;
  }
  Serial.printf("MODEL tiny bytes=%u weights=%u tok=%u ctx=%d\n",
                (unsigned)g_tiny.bytes, (unsigned)g_tiny.weightsBytes,
                (unsigned)g_tiny.tokBytes, g_tiny.ctx);
  Serial.printf("MODEL large bytes=%u weights=%u ctx=%d\n",
                (unsigned)g_large.bytes, (unsigned)g_large.weightsBytes,
                g_large.ctx);

  // 1. The small model fits internal memory and is planned with no PSRAM.
  LlmRuntime::MemoryRequirements rtiny = rt.requiredMemory(g_tiny, cfg);
  report("tiny", rtiny);
  check("the small model is supported", rtiny.ok());
  check("the small plan asks for no PSRAM",
        rtiny.psramLoad == 0 && rtiny.largestPsram == 0);

  // 2. The large model cannot fit internal memory and is refused by name.
  LlmRuntime::MemoryRequirements rlarge = rt.requiredMemory(g_large, cfg);
  report("large", rlarge);
  check("the large model is refused", !rlarge.ok());
  check("the refusal is an internal-memory failure",
        rlarge.status ==
            LlmRuntime::MemoryRequirements::INSUFFICIENT_INTERNAL);
  check("the refusal names the failing allocation",
        rlarge.failedItem[0] != '\0');

  // 3. Load and generate from internal memory.
  if (!rt.loadModel(TINY)) {
    Serial.printf("NO_PSRAM tiny load failed: %s\n", rt.lastErrorString());
    Serial.println("NO_PSRAM pass=0");
    Serial.println("NO_PSRAM_DONE");
    return;
  }
  rt_mem_snapshot_t loaded = snap();
  Serial.printf("MEM loaded int_free=%u int_largest=%u psram_total=%u\n",
                (unsigned)loaded.internal.free,
                (unsigned)loaded.internal.largest,
                (unsigned)loaded.psram.total);
  check("the small model loads from internal memory", true);
  check("no PSRAM was used for the load", loaded.psram.total == 0);
  check("the small model generates", generateProbe(8));

  // 4. A refused large load leaves the small model usable.
  bool largeOk = rt.loadModel(LARGE);
  Serial.printf("LOAD large ok=%d err=%d msg=%s\n", (int)largeOk,
                rt.lastError(), rt.lastErrorString());
  check("the large model is refused at load", !largeOk);
  check("the small model still generates after the refusal",
        generateProbe(8));

  Serial.printf("NO_PSRAM checks=%d fails=%d\n", g_checks, g_fails);
  Serial.printf("NO_PSRAM pass=%d\n", g_fails == 0 ? 1 : 0);
  rt.end();
  Serial.println("NO_PSRAM_DONE");
}

void loop() { delay(1000); }
