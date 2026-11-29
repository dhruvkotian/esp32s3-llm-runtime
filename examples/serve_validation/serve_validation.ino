// SPDX-License-Identifier: GPL-3.0-only
// v0.6.x serving validation on the board.
//
// Exercises the v0.6.0 serving layer end to end and prints one line per check
// so a raw capture is the evidence. The sections match
// docs/SERVING-HARDWARE-VALIDATION.md:
//
//   A queue depth, rejection, drain and non-blocking submit
//   B queued cancel, running cancel, sink cancel, timeout and the state left
//     behind
//   C normal streaming, a slow consumer, bounded output saturation, separate
//     streams and id isolation
//   D queue high water, worker stack, SRAM and PSRAM low water, latency, a 100
//     request mixed run and repeated init/shutdown
//
// Every timing is printed in microseconds from esp_timer, so the capture can
// be re-read without trusting a rounded millisecond value. The final line is
// SERVE_VALIDATION pass=1|0.
//
// Capture until SERVE_VALIDATION_DONE. The sketch waits for one serial byte
// after the ready line so the host can attach before the run starts.

#include <LlmService.h>

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

static const char *MODEL = "/sdcard/models/default.m8";
static const int kQueueDepth = 4;
static const int kTrackSlots = 16;

LlmService service;

static int g_checks = 0;
static int g_fails = 0;
static uint32_t g_submitMaxUs = 0;

static inline int64_t nowUs() { return esp_timer_get_time(); }

static void check(bool ok, const char *what) {
  Serial.printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
  g_checks++;
  if (!ok) {
    g_fails++;
  }
}

// ---------------------------------------------------------------- sinks

// One request's stream. The fields are written on the worker task and read on
// the caller after wait(), which is the documented hand-off point.
struct Sink : public llm::TokenSink {
  const char *tag = "s";
  int firstId = 0;
  int lastId = 0;
  int tokens = 0;       // onToken calls seen
  int idMismatch = 0;
  int64_t firstUs = 0;
  int64_t lastUs = 0;
  int64_t doneUs = 0;
  llm::Result result = llm::Result::kError;
  int doneTokens = 0;
  int refuseAfter = -1;  // return false once tokens reaches this
  int delayMs = 0;
  char text[160] = {0};
  int textLen = 0;

  void reset(const char *t) {
    tag = t;
    firstId = 0;
    lastId = 0;
    tokens = 0;
    idMismatch = 0;
    firstUs = 0;
    lastUs = 0;
    doneUs = 0;
    result = llm::Result::kError;
    doneTokens = 0;
    refuseAfter = -1;
    delayMs = 0;
    text[0] = 0;
    textLen = 0;
  }

  bool onToken(int id, const char *piece) override {
    const int64_t t = nowUs();
    if (firstUs == 0) {
      firstUs = t;
    }
    lastUs = t;
    if (firstId == 0) {
      firstId = id;
    }
    if (id != firstId) {
      idMismatch++;
    }
    lastId = id;
    tokens++;
    const int n = (int)strlen(piece);
    if (textLen < (int)sizeof(text) - 1) {
      int room = (int)sizeof(text) - 1 - textLen;
      if (n < room) {
        room = n;
      }
      memcpy(text + textLen, piece, (size_t)room);
      textLen += room;
      text[textLen] = 0;
    }
    if (delayMs > 0) {
      delay((uint32_t)delayMs);
    }
    if (refuseAfter >= 0 && tokens >= refuseAfter) {
      return false;
    }
    return true;
  }

  void onDone(llm::Result r, int n) override {
    doneUs = nowUs();
    result = r;
    doneTokens = n;
  }
};

static Sink g_sink[6];

// ------------------------------------------------------------- start times

// The worker sets runningId_ at dequeue, so polling activeRequest() gives the
// moment a queued request starts without a library change.
struct Track {
  volatile uint32_t id;
  volatile int64_t startUs;
};

static Track g_track[kTrackSlots];
static volatile bool g_monitorRun = false;
static volatile bool g_monitorDone = false;

static void trackReset() {
  for (int i = 0; i < kTrackSlots; ++i) {
    g_track[i].id = 0;
    g_track[i].startUs = 0;
  }
}

static int64_t trackStart(uint32_t id) {
  if (id == 0) {
    return 0;
  }
  for (int i = 0; i < kTrackSlots; ++i) {
    if (g_track[i].id == id) {
      return g_track[i].startUs;
    }
  }
  return 0;
}

static void monitorTask(void *) {
  while (g_monitorRun) {
    const uint32_t active = service.activeRequest();
    if (active != 0) {
      int slot = -1;
      bool seen = false;
      for (int i = 0; i < kTrackSlots; ++i) {
        if (g_track[i].id == active) {
          seen = true;
          break;
        }
        if (slot < 0 && g_track[i].id == 0) {
          slot = i;
        }
      }
      if (!seen && slot >= 0) {
        g_track[slot].startUs = nowUs();
        g_track[slot].id = active;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1));
  }
  g_monitorDone = true;
  vTaskDelete(nullptr);
}

static void monitorStart() {
  if (g_monitorRun) {
    return;
  }
  g_monitorDone = false;
  g_monitorRun = true;
  xTaskCreatePinnedToCore(monitorTask, "serve_mon", 4096, nullptr, 1, nullptr, 1);
}

static void monitorStop() {
  if (!g_monitorRun) {
    return;
  }
  g_monitorRun = false;
  const uint32_t t0 = millis();
  while (!g_monitorDone && millis() - t0 < 2000) {
    delay(1);
  }
}

// --------------------------------------------------------- bounded output

// A fixed ring between the worker sink and a consumer task. The sink never
// blocks: when the ring is full it returns false, which the service maps to
// kCancelled. That is the explicit backpressure contract this validation
// records. A sink that blocks instead would stall the worker, which the slow
// consumer test measures.
static const int kRing = 8;
struct OutEvent {
  char piece[24];
};
static OutEvent g_ring[kRing];
// The ring indices and counters are protected by g_ringLock, so they are plain
// ints. The two run flags are polled by a task and stay volatile.
static int g_ringHead = 0;
static int g_ringTail = 0;
static int g_ringCount = 0;
static SemaphoreHandle_t g_ringLock = nullptr;
static volatile bool g_consumerRun = false;
static volatile bool g_consumerDone = false;
static uint32_t g_consumed = 0;
static uint32_t g_overflow = 0;

struct RingSink : public llm::TokenSink {
  int tokens = 0;
  int64_t doneUs = 0;
  llm::Result result = llm::Result::kError;
  int doneTokens = 0;

  bool onToken(int, const char *piece) override {
    bool stored = false;
    xSemaphoreTake(g_ringLock, portMAX_DELAY);
    if (g_ringCount < kRing) {
      strncpy(g_ring[g_ringHead].piece, piece, sizeof(g_ring[0].piece) - 1);
      g_ring[g_ringHead].piece[sizeof(g_ring[0].piece) - 1] = 0;
      g_ringHead = (g_ringHead + 1) % kRing;
      g_ringCount++;
      stored = true;
    } else {
      g_overflow++;
    }
    xSemaphoreGive(g_ringLock);
    if (stored) {
      tokens++;
    }
    return stored;
  }

  void onDone(llm::Result r, int n) override {
    doneUs = nowUs();
    result = r;
    doneTokens = n;
  }
};

static RingSink g_ringSink;

static void consumerTask(void *) {
  while (g_consumerRun) {
    bool have = false;
    xSemaphoreTake(g_ringLock, portMAX_DELAY);
    if (g_ringCount > 0) {
      g_ringTail = (g_ringTail + 1) % kRing;
      g_ringCount--;
      g_consumed++;
      have = true;
    }
    xSemaphoreGive(g_ringLock);
    vTaskDelay(pdMS_TO_TICKS(have ? 30 : 2));
  }
  g_consumerDone = true;
  vTaskDelete(nullptr);
}

static void consumerStart() {
  if (g_consumerRun) {
    return;
  }
  g_ringHead = g_ringTail = g_ringCount = 0;
  g_consumed = 0;
  g_overflow = 0;
  if (!g_ringLock) {
    g_ringLock = xSemaphoreCreateMutex();
  }
  g_consumerDone = false;
  g_consumerRun = true;
  xTaskCreatePinnedToCore(consumerTask, "serve_out", 4096, nullptr, 1, nullptr, 1);
}

static void consumerStop() {
  if (!g_consumerRun) {
    return;
  }
  g_consumerRun = false;
  const uint32_t t0 = millis();
  while (!g_consumerDone && millis() - t0 < 3000) {
    delay(1);
  }
}

// -------------------------------------------------------------- requests

static uint32_t submitPrompt(const char *prompt, int maxTokens,
                             llm::TokenSink *sink, uint32_t timeoutMs,
                             int64_t *submitUs) {
  llm::Request r;
  r.prompt = prompt;
  r.maxTokens = maxTokens;
  r.timeoutMs = timeoutMs;
  const int64_t t0 = nowUs();
  const uint32_t id = service.submit(r, sink);
  const int64_t t1 = nowUs();
  if (submitUs != nullptr) {
    *submitUs = t0;
  }
  if ((uint32_t)(t1 - t0) > g_submitMaxUs) {
    g_submitMaxUs = (uint32_t)(t1 - t0);
  }
  return id;
}

static uint32_t workerStackFree() {
  TaskStatus_t buf[24];
  const UBaseType_t n = uxTaskGetSystemState(buf, 24, nullptr);
  for (UBaseType_t i = 0; i < n; ++i) {
    if (buf[i].pcTaskName != nullptr && strcmp(buf[i].pcTaskName, "llm_serve") == 0) {
      return (uint32_t)buf[i].usStackHighWaterMark;
    }
  }
  return 0;
}

// ------------------------------------------------------------------ A

static void testQueue() {
  Serial.println("TEST A queue");
  trackReset();
  const char *prompts[4] = {"Once upon a time", "The little fox",
                            "A blue flower", "Ben has a dog"};
  uint32_t id[5] = {0, 0, 0, 0, 0};
  int64_t sub[5] = {0, 0, 0, 0, 0};

  for (int i = 0; i < 4; ++i) {
    g_sink[i].reset("q");
    id[i] = submitPrompt(prompts[i], 24, &g_sink[i], 0, &sub[i]);
  }
  g_sink[4].reset("q5");
  id[4] = submitPrompt("This one should be rejected", 8, &g_sink[4], 0, &sub[4]);

  bool accepted = id[0] != 0 && id[1] != 0 && id[2] != 0 && id[3] != 0;
  check(accepted, "A1 the first four requests are accepted");
  check(id[4] == 0, "A2 the fifth request is rejected while four are outstanding");

  llm::Result r[4];
  for (int i = 0; i < 4; ++i) {
    r[i] = service.wait(id[i], 60000);
  }
  bool allOk = true;
  bool anyToken = true;
  for (int i = 0; i < 4; ++i) {
    allOk = allOk && (r[i] == llm::Result::kOk);
    anyToken = anyToken && (g_sink[i].tokens > 0);
  }
  check(allOk, "A3 all four complete with ok");
  check(anyToken, "A4 every request produced at least one token");
  check(service.idle(), "A5 the service is idle after the queue drains");

  bool ordered = true;
  for (int i = 0; i < 3; ++i) {
    const int64_t a = trackStart(id[i]);
    const int64_t b = trackStart(id[i + 1]);
    ordered = ordered && (a != 0) && (b != 0) && (b >= a);
    // The next request must not start before the previous one finished.
    ordered = ordered && (b + 2000 >= g_sink[i].doneUs);
  }
  check(ordered, "A6 requests start in FIFO order, one at a time");

  bool isolated = true;
  for (int i = 0; i < 4; ++i) {
    isolated = isolated && (g_sink[i].idMismatch == 0) &&
               (g_sink[i].firstId == (int)id[i]);
  }
  check(isolated, "A7 each stream carries only its own request id");

  for (int i = 0; i < 4; ++i) {
    const int64_t start = trackStart(id[i]);
    Serial.printf("SERVE queue id=%u submit_us=%lld", (unsigned)id[i],
                  (long long)sub[i]);
    if (start != 0) {
      Serial.printf(" queue_us=%lld ttft_us=%lld exec_us=%lld",
                    (long long)(start - sub[i]),
                    (long long)(g_sink[i].firstUs - start),
                    (long long)(g_sink[i].doneUs - start));
    }
    Serial.println();
  }
  Serial.printf("SERVE submit_max_us=%u\n", (unsigned)g_submitMaxUs);
  check(g_submitMaxUs < 5000, "A8 submit stays non-blocking (under 5 ms)");
}

// ------------------------------------------------------------------ B

static void testCancelAndTimeout() {
  Serial.println("TEST B cancellation and timeout");

  // B1: cancel a queued request. The running request must be unaffected and
  // its retained prefix must survive.
  trackReset();
  int64_t sa = 0;
  int64_t sb = 0;
  g_sink[0].reset("b1a");
  g_sink[1].reset("b1b");
  const uint32_t a = submitPrompt("The quick brown fox jumps", 32, &g_sink[0], 0, &sa);
  const uint32_t b = submitPrompt("A completely different line", 32, &g_sink[1], 0, &sb);
  const bool cancelQueued = service.cancel(b);
  const llm::Result ra = service.wait(a, 60000);
  const llm::Result rb = service.wait(b, 60000);
  check(cancelQueued, "B1 a queued request id can be cancelled");
  check(ra == llm::Result::kOk && g_sink[0].tokens > 0,
        "B2 the running request still completes normally");
  check(rb == llm::Result::kCancelled && g_sink[1].tokens == 0,
        "B3 the queued request reports cancelled with no tokens");

  g_sink[2].reset("b1c");
  int64_t sc = 0;
  const uint32_t c =
      submitPrompt("The quick brown fox jumps", 8, &g_sink[2], 0, &sc);
  const llm::Result rc = service.wait(c, 60000);
  const uint32_t reuse = service.runtime().stats().prefixReused;
  check(rc == llm::Result::kOk, "B4 the request after a queued cancel succeeds");
  check(reuse > 0, "B5 a queued cancel leaves the running prefix reusable");

  // B2: cancel a running request during generation.
  g_sink[0].reset("b2");
  int64_t sd = 0;
  const uint32_t d =
      submitPrompt("Cancel the running request now", 64, &g_sink[0], 0, &sd);
  const uint32_t waitStart = millis();
  while (g_sink[0].tokens == 0 && millis() - waitStart < 10000) {
    delay(1);
  }
  const int64_t cancelUs = nowUs();
  const bool cancelRunning = service.cancel(d);
  const llm::Result rd = service.wait(d, 60000);
  const int64_t cancelLatency = g_sink[0].doneUs - cancelUs;
  check(cancelRunning, "B6 a running request id can be cancelled");
  check(rd == llm::Result::kCancelled, "B7 the running request reports cancelled");
  check(g_sink[0].tokens > 0 && g_sink[0].tokens < 64,
        "B8 cancellation keeps the tokens already delivered");
  check(service.idle(), "B9 the service returns to idle after a cancel");
  check(service.runtime().state() >= LlmRuntime::MODEL,
        "B10 the model stays loaded after a cancel");
  check(service.runtime().kvBytes().total() > 0,
        "B11 the KV capacity stays allocated after a cancel");
  Serial.printf("SERVE cancel running tokens=%d latency_us=%lld\n",
                g_sink[0].tokens, (long long)cancelLatency);

  g_sink[1].reset("b2next");
  int64_t se = 0;
  const uint32_t e =
      submitPrompt("Cancel the running request now", 8, &g_sink[1], 0, &se);
  const llm::Result re = service.wait(e, 60000);
  const uint32_t reuseAfterCancel = service.runtime().stats().prefixReused;
  check(re == llm::Result::kOk, "B12 the request after a running cancel succeeds");
  check(reuseAfterCancel == 0, "B13 a running cancel cleared the retained prefix");

  // B3: the sink itself stops the stream.
  g_sink[0].reset("b3");
  g_sink[0].refuseAfter = 3;
  int64_t sf = 0;
  const uint32_t f = submitPrompt("Stop me in the middle", 64, &g_sink[0], 0, &sf);
  const llm::Result rf = service.wait(f, 60000);
  check(rf == llm::Result::kCancelled, "B14 a sink returning false maps to cancelled");
  check(g_sink[0].doneTokens > 0 && g_sink[0].doneTokens < 64,
        "B15 the sink stop ends generation early");
  g_sink[0].refuseAfter = -1;

  // B4: a whole-request timeout that expires during generation.
  g_sink[0].reset("b4");
  int64_t sg = 0;
  const uint32_t g = submitPrompt("Timeout during generation", 64, &g_sink[0], 40, &sg);
  const llm::Result rg = service.wait(g, 60000);
  const int64_t deadline = sg + 40000;
  const int64_t lateUs = g_sink[0].doneUs - deadline;
  check(rg == llm::Result::kTimeout, "B16 a timeout mid generation reports timeout");
  check(g_sink[0].tokens > 0 && g_sink[0].tokens < 64,
        "B17 a timeout keeps the tokens already delivered");
  check(lateUs >= 0 && lateUs < 30000,
        "B18 the timeout fires within one forward pass of the deadline");
  Serial.printf("SERVE timeout tokens=%d late_us=%lld\n", g_sink[0].tokens,
                (long long)lateUs);

  g_sink[1].reset("b4next");
  int64_t sh = 0;
  const uint32_t h =
      submitPrompt("Timeout during generation", 8, &g_sink[1], 0, &sh);
  const llm::Result rh = service.wait(h, 60000);
  const uint32_t reuseAfterTimeout = service.runtime().stats().prefixReused;
  check(rh == llm::Result::kOk, "B19 the request after a timeout succeeds");
  check(reuseAfterTimeout == 0, "B20 a timeout cleared the retained prefix");
}

// ------------------------------------------------------------------ C

static void testStreaming() {
  Serial.println("TEST C streaming and output");

  g_sink[0].reset("c1");
  int64_t s1 = 0;
  const uint32_t a = submitPrompt("A short normal stream", 12, &g_sink[0], 0, &s1);
  const llm::Result ra = service.wait(a, 60000);
  check(ra == llm::Result::kOk, "C1 a normal request streams to completion");
  check(g_sink[0].tokens == g_sink[0].doneTokens,
        "C2 the sink and onDone agree on the token count");
  check(g_sink[0].textLen > 0, "C3 the streamed text is non-empty");

  // Slow consumer baseline: same prompt and length, no delay, then 20 ms per
  // token. A sink runs on the worker, so a slow sink must slow the request.
  g_sink[0].reset("c4fast");
  int64_t s2 = 0;
  const uint32_t fast = submitPrompt("Count this slowly", 12, &g_sink[0], 0, &s2);
  const llm::Result rfast = service.wait(fast, 60000);
  const int64_t fastStart = trackStart(fast);
  const int64_t fastExec = fastStart ? g_sink[0].doneUs - fastStart : 0;

  g_sink[1].reset("c4slow");
  g_sink[1].delayMs = 20;
  int64_t s3 = 0;
  const uint32_t slow = submitPrompt("Count this slowly", 12, &g_sink[1], 0, &s3);
  const llm::Result rslow = service.wait(slow, 60000);
  const int64_t slowStart = trackStart(slow);
  const int64_t slowExec = slowStart ? g_sink[1].doneUs - slowStart : 0;
  check(rfast == llm::Result::kOk && rslow == llm::Result::kOk,
        "C4 a slow consumer still completes");
  check(g_sink[1].tokens == 12, "C5 a slow consumer loses no tokens");
  check(slowExec > fastExec + 12 * 15000,
        "C6 a slow consumer lengthens the request, so the sink blocks inference");
  Serial.printf("SERVE consumer fast_exec_us=%lld slow_exec_us=%lld\n",
                (long long)fastExec, (long long)slowExec);

  // Bounded output: an 8 event ring with a 30 ms consumer. The sink refuses
  // instead of blocking, so the request is cancelled at the overflow.
  consumerStart();
  g_ringSink.tokens = 0;
  g_ringSink.result = llm::Result::kError;
  g_ringSink.doneTokens = 0;
  int64_t s4 = 0;
  const uint32_t sat =
      submitPrompt("Overflow the output ring", 64, &g_ringSink, 0, &s4);
  const llm::Result rsat = service.wait(sat, 60000);
  consumerStop();
  check(rsat == llm::Result::kCancelled,
        "C7 a full output ring returns false and maps to cancelled");
  check(g_overflow > 0, "C8 the bounded ring reported an overflow");
  check(g_consumed > 0, "C9 the consumer drained the events already queued");
  Serial.printf("SERVE ring capacity=%d stored=%d consumed=%u overflow=%u\n",
                kRing, g_ringSink.tokens, (unsigned)g_consumed,
                (unsigned)g_overflow);

  // Two outstanding requests, separate sinks: no token crosses ids.
  trackReset();
  g_sink[0].reset("c10a");
  g_sink[1].reset("c10b");
  int64_t s5 = 0;
  int64_t s6 = 0;
  const uint32_t x = submitPrompt("First stream", 16, &g_sink[0], 0, &s5);
  const uint32_t y = submitPrompt("Second stream", 16, &g_sink[1], 0, &s6);
  const llm::Result rx = service.wait(x, 60000);
  const llm::Result ry = service.wait(y, 60000);
  check(rx == llm::Result::kOk && ry == llm::Result::kOk,
        "C10 two queued requests both complete");
  check(g_sink[0].idMismatch == 0 && g_sink[1].idMismatch == 0 &&
            g_sink[0].firstId == (int)x && g_sink[1].firstId == (int)y,
        "C11 the two output streams never mix request ids");
}

// ------------------------------------------------------------------ D

static void testResources() {
  Serial.println("TEST D resources and reliability");

  const llm::ServiceStats s = service.stats();
  Serial.printf(
      "SERVE stats submitted=%u completed=%u cancelled=%u timedOut=%u "
      "rejected=%u highWater=%u tokens=%llu prefixReused=%llu\n",
      (unsigned)s.submitted, (unsigned)s.completed, (unsigned)s.cancelled,
      (unsigned)s.timedOut, (unsigned)s.rejected, (unsigned)s.queueHighWater,
      (unsigned long long)s.tokens,
      (unsigned long long)s.prefixReusedTokens);
  check(s.queueHighWater >= (uint32_t)kQueueDepth,
        "D1 the queue high water reached the configured depth");
  check(s.rejected >= 1, "D2 the rejected submit was counted");

  const uint32_t stack = workerStackFree();
  Serial.printf("SERVE worker stack_free=%u bytes\n", (unsigned)stack);
  check(stack > 1024, "D3 the worker stack kept at least 1 KiB free");

  const uint32_t internalMin = (uint32_t)heap_caps_get_minimum_free_size(
      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t psramMin = (uint32_t)ESP.getMinFreePsram();
  Serial.printf("SERVE memory internal_min_free=%u psram_min_free=%u\n",
                (unsigned)internalMin, (unsigned)psramMin);
  check(internalMin > 16384, "D4 internal SRAM low water stayed above 16 KiB");
  check(psramMin > 65536, "D5 PSRAM low water stayed above 64 KiB");

  // 100 sequential requests: 70 normal, 20 cancelled, 10 timed out.
  const llm::ServiceStats before = service.stats();
  const uint32_t heapBefore = (uint32_t)ESP.getFreeHeap();
  const uint32_t psramBefore = (uint32_t)ESP.getFreePsram();
  int okCount = 0;
  int cancelCount = 0;
  int timeoutCount = 0;
  int otherCount = 0;
  trackReset();
  for (int i = 0; i < 100; ++i) {
    g_sink[0].reset("batch");
    const int mode = i % 10;
    int64_t sub = 0;
    uint32_t id;
    if (mode < 7) {
      id = submitPrompt("Batch request number", 8, &g_sink[0], 0, &sub);
    } else if (mode < 9) {
      id = submitPrompt("Cancel this batch request", 32, &g_sink[0], 0, &sub);
      if (id != 0) {
        service.cancel(id);
      }
    } else {
      id = submitPrompt("Time this batch request out", 32, &g_sink[0], 1, &sub);
    }
    if (id == 0) {
      otherCount++;
      continue;
    }
    const llm::Result r = service.wait(id, 60000);
    if (r == llm::Result::kOk) {
      okCount++;
    } else if (r == llm::Result::kCancelled) {
      cancelCount++;
    } else if (r == llm::Result::kTimeout) {
      timeoutCount++;
    } else {
      otherCount++;
    }
  }
  const llm::ServiceStats after = service.stats();
  const uint32_t heapAfter = (uint32_t)ESP.getFreeHeap();
  const uint32_t psramAfter = (uint32_t)ESP.getFreePsram();
  Serial.printf(
      "SERVE batch ok=%d cancelled=%d timeout=%d other=%d submitted_delta=%u\n",
      okCount, cancelCount, timeoutCount, otherCount,
      (unsigned)(after.submitted - before.submitted));
  check(okCount + cancelCount + timeoutCount + otherCount == 100,
        "D6 all 100 mixed requests reported a terminal result");
  check(after.submitted - before.submitted == 100,
        "D7 the service accepted all 100 requests");
  check(cancelCount >= 1 && timeoutCount >= 1,
        "D8 the mixed run exercised cancel and timeout");
  check(service.idle(), "D9 the service is idle after the mixed run");
  check(heapAfter + 4096 >= heapBefore,
        "D10 no internal heap leak across 100 requests");
  check(psramAfter + 4096 >= psramBefore,
        "D11 no PSRAM leak across 100 requests");
  Serial.printf("SERVE batch heap_delta=%d psram_delta=%d\n",
                (int)heapAfter - (int)heapBefore,
                (int)psramAfter - (int)psramBefore);

  // Repeated init and shutdown: three cycles, one request each.
  monitorStop();
  consumerStop();
  bool cyclesOk = true;
  for (int cycle = 0; cycle < 3; ++cycle) {
    service.end();
    LlmService::Config cfg;
    cfg.runtime.modelPath = MODEL;
    cfg.queueDepth = kQueueDepth;
    if (!service.begin(cfg)) {
      cyclesOk = false;
      break;
    }
    g_sink[0].reset("cycle");
    int64_t sub = 0;
    const uint32_t id = submitPrompt("A cycle request", 4, &g_sink[0], 0, &sub);
    const llm::Result r = id ? service.wait(id, 60000) : llm::Result::kError;
    if (r != llm::Result::kOk || g_sink[0].tokens == 0) {
      cyclesOk = false;
      break;
    }
  }
  check(cyclesOk, "D12 three init and shutdown cycles each serve a request");
  monitorStart();
}

// ------------------------------------------------------------------ main

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("\nSERVE_VALIDATION ready");
  const uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }
  Serial.println("SERVE_VALIDATION begin");
  Serial.printf("arduino_core=%d.%d.%d cpu_mhz=%d backend=%s\n",
                ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
                ESP_ARDUINO_VERSION_PATCH, (int)getCpuFrequencyMhz(),
                LlmRuntime::dotS8Backend());

  LlmService::Config cfg;
  cfg.runtime.modelPath = MODEL;
  cfg.queueDepth = kQueueDepth;
  if (!service.begin(cfg)) {
    Serial.printf("SERVE begin_failed=%d %s\n", service.runtime().lastError(),
                  service.runtime().lastErrorString());
    Serial.println("SERVE_VALIDATION_DONE");
    return;
  }

  const llm::Capabilities caps = service.capabilities();
  Serial.printf("SERVE caps ctx=%d maxTokens=%d queue=%d features=0x%08x\n",
                caps.maxContext, caps.maxTokens, caps.queueDepth,
                (unsigned)caps.features);
  Serial.printf("SERVE model loaded=%d kv_bytes=%u state=%d\n",
                service.runtime().state() >= LlmRuntime::MODEL ? 1 : 0,
                (unsigned)service.runtime().kvBytes().total(),
                (int)service.runtime().state());

  trackReset();
  monitorStart();

  testQueue();
  testCancelAndTimeout();
  testStreaming();
  testResources();

  monitorStop();
  consumerStop();
  Serial.printf("SERVE_VALIDATION checks=%d fails=%d\n", g_checks, g_fails);
  Serial.printf("SERVE_VALIDATION pass=%d\n", g_fails == 0 ? 1 : 0);
  Serial.println("SERVE_VALIDATION_DONE");
}

void loop() { delay(1000); }
