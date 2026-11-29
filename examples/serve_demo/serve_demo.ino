// SPDX-License-Identifier: GPL-3.0-only
// Single-worker serving with LlmService.
//
// Shows the v0.6.0 serving path: two requests are queued, the worker runs them
// one at a time, then a request with a 1 ms budget reports a timeout and a
// request cancelled immediately reports a cancel. Every result arrives through
// onDone() on the worker task.
//
// The model path is the same default as the other examples. Build with:
//   arduino-cli compile --library . examples/serve_demo
// and the usual PSRAM FQBN from examples/minimal_generate.

#include <LlmService.h>

static const char *resultName(llm::Result r) {
  switch (r) {
    case llm::Result::kOk: return "ok";
    case llm::Result::kCancelled: return "cancelled";
    case llm::Result::kTimeout: return "timeout";
    case llm::Result::kBusy: return "busy";
    case llm::Result::kError: return "error";
  }
  return "?";
}

class PrintSink : public llm::TokenSink {
 public:
  explicit PrintSink(const char *tag) : tag_(tag) {}

  bool onToken(int, const char *piece) override {
    Serial.printf("%s%s", tag_, piece);
    return true;
  }

  void onDone(llm::Result result, int tokens) override {
    Serial.printf("\nSERVE %s done=%s tokens=%d\n", tag_, resultName(result),
                  tokens);
  }

 private:
  const char *tag_;
};

LlmService service;
PrintSink sinkA("A| ");
PrintSink sinkB("B| ");
PrintSink sinkC("C| ");
PrintSink sinkD("D| ");

static llm::Request makeRequest(const char *prompt, int maxTokens) {
  llm::Request r;
  r.prompt = prompt;
  r.maxTokens = maxTokens;
  return r;
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("SERVE begin");

  LlmService::Config cfg;
  cfg.runtime.modelPath = "/sdcard/models/default.m8";
  cfg.queueDepth = 4;
  if (!service.begin(cfg)) {
    Serial.printf("SERVE begin failed: %s (%d)\n",
                  service.runtime().lastErrorString(),
                  service.runtime().lastError());
    Serial.println("SERVE_DONE");
    return;
  }

  const llm::Capabilities caps = service.capabilities();
  Serial.printf("SERVE ctx=%d maxTokens=%d queue=%d features=0x%08x\n",
                caps.maxContext, caps.maxTokens, caps.queueDepth,
                (unsigned)caps.features);

  // Two requests: the second waits behind the first in the one-worker queue.
  const uint32_t a = service.submit(makeRequest("Once upon a time", 16), &sinkA);
  const uint32_t b = service.submit(makeRequest("The fox", 8), &sinkB);
  if (a == 0 || b == 0) {
    Serial.printf("SERVE submit rejected: a=%u b=%u\n", (unsigned)a,
                  (unsigned)b);
  } else {
    Serial.printf("SERVE wait A=%s B=%s\n",
                  resultName(service.wait(a, 120000)),
                  resultName(service.wait(b, 120000)));
  }

  // A 1 ms budget expires before the worker starts, so onDone fires with
  // kTimeout and no tokens.
  llm::Request timed = makeRequest("A short one", 8);
  timed.timeoutMs = 1;
  const uint32_t c = service.submit(timed, &sinkC);
  if (c != 0) {
    Serial.printf("SERVE wait C=%s\n", resultName(service.wait(c, 120000)));
  }

  // Cancel immediately: either the request is still queued or it is running,
  // and both paths deliver kCancelled on the worker task.
  const uint32_t d = service.submit(makeRequest("Cancel me", 8), &sinkD);
  if (d != 0) {
    const bool cancelled = service.cancel(d);
    Serial.printf("SERVE cancel D=%d wait=%s\n", cancelled ? 1 : 0,
                  resultName(service.wait(d, 120000)));
  }

  const llm::ServiceStats s = service.stats();
  Serial.printf(
      "SERVE stats submitted=%u completed=%u cancelled=%u timedOut=%u "
      "rejected=%u highWater=%u tokens=%llu prefixReused=%llu idle=%d\n",
      (unsigned)s.submitted, (unsigned)s.completed, (unsigned)s.cancelled,
      (unsigned)s.timedOut, (unsigned)s.rejected, (unsigned)s.queueHighWater,
      (unsigned long long)s.tokens,
      (unsigned long long)s.prefixReusedTokens, service.idle() ? 1 : 0);

  service.end();
  Serial.println("SERVE_DONE");
}

void loop() { delay(1000); }
