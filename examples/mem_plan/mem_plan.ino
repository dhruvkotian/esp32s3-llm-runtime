// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 2 acceptance test: the memory plan on real hardware.
//
// The planner is pure arithmetic, but its inputs are the live heaps. This
// sketch checks the parts that only the board can show:
//
//   1. requiredMemory() allocates nothing;
//   2. an oversized model is refused before allocation;
//   3. insufficient PSRAM is a distinct status and error;
//   4. a switch plan reports a peak larger than either model alone;
//   5. repeated inspection does not leak;
//   6. a failed load (bad manifest) leaves the active model usable.
//
// Capture until MEM_PLAN_DONE. The final line is MEM_PLAN pass=1|0.

#include <LlmRuntime.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/rt_platform.h"

static LlmRuntime rt;
static int g_checks;
static int g_fails;

// Keep the large structs off the loop stack.
static LlmRuntime::ModelInfo g_a, g_b;
static char g_copy[4096];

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

static bool sameFree(const rt_mem_snapshot_t &a, const rt_mem_snapshot_t &b) {
  return a.internal.free == b.internal.free && a.psram.free == b.psram.free;
}

static void report(const char *tag,
                   const LlmRuntime::MemoryRequirements &r) {
  Serial.printf("PLAN %s status=%s err=%d int_load=%u psram_load=%u "
                "switch_i=%u switch_p=%u largest_i=%u largest_p=%u "
                "free_i=%u free_p=%u stack=%u/%u stack_ok=%d failed=%s\n",
                tag, r.statusName(), r.error, (unsigned)r.internalLoad,
                (unsigned)r.psramLoad, (unsigned)r.switchInternal,
                (unsigned)r.switchPsram, (unsigned)r.largestInternal,
                (unsigned)r.largestPsram, (unsigned)r.internalFree,
                (unsigned)r.psramFree, (unsigned)r.stackHeadroom,
                (unsigned)r.stackFloor, (int)r.stackOk,
                r.failedItem[0] ? r.failedItem : "-");
}

// A synthetic ModelInfo for a model that is too large for internal SRAM but
// fits in PSRAM. The planner does not open a file, so this exercises the
// refusal path without generating multi-megabyte weights.
static LlmRuntime::ModelInfo bigInternal() {
  LlmRuntime::ModelInfo m;
  m.supported = true;
  m.dim = 1024;
  m.hidden = 4096;
  m.layers = 32;
  m.heads = 16;
  m.kvHeads = 16;
  m.vocab = 512;
  m.seq = 512;
  m.ctx = 512;
  m.bytes = 4 * 1024 * 1024;
  m.tokBytes = 6227;
  m.weightsBytes = 4 * 1024 * 1024;
  m.normBytes = 65536;
  m.maxTokenLength = 7;
  return m;
}

// Small weights, long context: the KV caches alone exceed 8 MB of PSRAM.
static LlmRuntime::ModelInfo bigPsram() {
  LlmRuntime::ModelInfo m;
  m.supported = true;
  m.dim = 64;
  m.hidden = 172;
  m.layers = 5;
  m.heads = 8;
  m.kvHeads = 4;
  m.vocab = 512;
  m.seq = 8192;
  m.ctx = 8192;
  m.bytes = 290816;
  m.tokBytes = 6227;
  m.weightsBytes = 274656;
  m.normBytes = 2816;
  m.maxTokenLength = 7;
  return m;
}

static bool copyFile(const char *from, const char *to) {
  int in = open(from, O_RDONLY);
  if (in < 0) {
    return false;
  }
  int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0) {
    close(in);
    return false;
  }
  bool ok = true;
  for (;;) {
    ssize_t n = read(in, g_copy, sizeof(g_copy));
    if (n == 0) {
      break;
    }
    if (n < 0) {
      ok = false;
      break;
    }
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(out, g_copy + off, (size_t)(n - off));
      if (w <= 0) {
        ok = false;
        break;
      }
      off += w;
    }
    if (!ok) {
      break;
    }
  }
  close(in);
  close(out);
  return ok;
}

static bool generateProbe() {
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 4;
  opt.greedy = true;
  int n = rt.generate("Once upon a time", opt, nullptr, nullptr);
  return n == 4;
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("\nMEM_PLAN ready");
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  LlmRuntime::Config cfg;
  cfg.mountSd = true;
  cfg.requirePsram = true;
  cfg.verbose = true;
  if (!rt.begin(cfg)) {
    Serial.printf("MEM_PLAN begin failed: %s\n", rt.lastErrorString());
    Serial.println("MEM_PLAN pass=0");
    Serial.println("MEM_PLAN_DONE");
    return;
  }

  if (!rt.findModel("/sdcard/models", "stories260k-q8", &g_a) ||
      !rt.findModel("/sdcard/models", "synthetic48-q8", &g_b)) {
    Serial.printf("MEM_PLAN find failed: %s\n", rt.lastErrorString());
    Serial.println("MEM_PLAN pass=0");
    Serial.println("MEM_PLAN_DONE");
    return;
  }

  // 1. requiredMemory() is pure.
  rt_mem_snapshot_t before = snap();
  LlmRuntime::MemoryRequirements ra = rt.requiredMemory(g_a, cfg);
  LlmRuntime::MemoryRequirements rb = rt.requiredMemory(g_b, cfg);
  rt_mem_snapshot_t after = snap();
  report("stories260k", ra);
  report("synthetic48", rb);
  check("first-load plans are supported", ra.ok() && rb.ok());
  check("requiredMemory allocates nothing", sameFree(before, after));
  check("plan reports a largest internal block",
        ra.largestInternal > 0 && ra.largestPsram > 0);
  check("plan keeps stack separate", ra.stackFloor == cfg.stackFloor &&
                                         ra.stackHeadroom > 0);

  // 2. Oversized internal model.
  before = snap();
  LlmRuntime::MemoryRequirements rbig = rt.requiredMemory(bigInternal(), cfg);
  after = snap();
  report("big internal", rbig);
  check("oversized internal is refused",
        rbig.status == LlmRuntime::MemoryRequirements::INSUFFICIENT_INTERNAL);
  check("oversized internal names the failing allocation",
        rbig.failedItem[0] != '\0');
  check("refused plan allocates nothing", sameFree(before, after));

  // 3. Insufficient PSRAM is its own status and error.
  before = snap();
  LlmRuntime::MemoryRequirements rps = rt.requiredMemory(bigPsram(), cfg);
  after = snap();
  report("big psram", rps);
  check("insufficient PSRAM is refused",
        rps.status == LlmRuntime::MemoryRequirements::INSUFFICIENT_PSRAM);
  check("insufficient PSRAM has its own error",
        rps.error == RT_ERR_PLAN_PSRAM);
  check("refused PSRAM plan allocates nothing", sameFree(before, after));

  // 4. Load A, then plan the switch to B.
  if (!rt.loadModel(g_a.path)) {
    Serial.printf("MEM_PLAN load A failed: %s\n", rt.lastErrorString());
    Serial.println("MEM_PLAN pass=0");
    Serial.println("MEM_PLAN_DONE");
    return;
  }
  check("model A loads after a supported plan", generateProbe());

  LlmRuntime::MemoryRequirements rswitch = rt.requiredMemory(g_b, cfg);
  report("switch A to B", rswitch);
  check("switch plan is supported", rswitch.ok());
  check("switch peak is larger than the candidate alone",
        rswitch.switchInternal > rswitch.internalLoad &&
            rswitch.switchPsram > rswitch.psramLoad);

  if (!rt.loadModel(g_b.path)) {
    Serial.printf("MEM_PLAN switch to B failed: %s\n", rt.lastErrorString());
    Serial.println("MEM_PLAN pass=0");
    Serial.println("MEM_PLAN_DONE");
    return;
  }
  check("model B loads after a supported switch plan", generateProbe());
  if (!rt.loadModel(g_a.path)) {
    Serial.printf("MEM_PLAN switch back failed: %s\n", rt.lastErrorString());
    Serial.println("MEM_PLAN pass=0");
    Serial.println("MEM_PLAN_DONE");
    return;
  }
  check("model A loads again", generateProbe());

  // 5. Repeated inspection does not leak. Warm up once, then compare.
  rt.inspectModel(g_a.path, &g_a, false);
  before = snap();
  for (int i = 0; i < 50; i++) {
    LlmRuntime::ModelInfo tmp;
    if (!rt.inspectModel(g_a.path, &tmp, false)) {
      break;
    }
  }
  after = snap();
  Serial.printf("INSPECT free_before int=%u psram=%u free_after int=%u "
                "psram=%u\n",
                (unsigned)before.internal.free, (unsigned)before.psram.free,
                (unsigned)after.internal.free, (unsigned)after.psram.free);
  check("50 inspections do not leak", sameFree(before, after));

  // 6. A malformed manifest is refused before allocation, and the active
  // model still generates.
  const char *badModel = "/sdcard/models/plan_bad.m8";
  const char *badManifest = "/sdcard/models/plan_bad.manifest.json";
  bool made = copyFile(g_a.path, badModel);
  if (made) {
    int fd = open(badManifest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
      const char *junk = "{\"manifest_version\":1,";
      made = write(fd, junk, strlen(junk)) == (ssize_t)strlen(junk);
      close(fd);
    } else {
      made = false;
    }
  }
  if (made) {
    before = snap();
    bool loaded = rt.loadModel(badModel);
    after = snap();
    Serial.printf("BADMANIFEST loaded=%d err=%d msg=%s\n", (int)loaded,
                  rt.lastError(), rt.lastErrorString());
    check("malformed manifest is refused", !loaded);
    check("malformed manifest allocates nothing", sameFree(before, after));
    check("active model still generates after a refused load",
          generateProbe());
    unlink(badManifest);
    unlink(badModel);
  } else {
    Serial.println("SKIP  malformed manifest: could not create the test copy");
  }

  Serial.printf("MEM_PLAN checks=%d fails=%d\n", g_checks, g_fails);
  Serial.printf("MEM_PLAN pass=%d\n", g_fails == 0 ? 1 : 0);
  rt.end();
  Serial.println("MEM_PLAN_DONE");
}

void loop() { delay(1000); }
