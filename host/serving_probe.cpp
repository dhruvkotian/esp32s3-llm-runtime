// SPDX-License-Identifier: GPL-3.0-only
// Host gate for the v0.6.0 serving contract.
//
// LlmBackend.h must be usable without Arduino.h, FreeRTOS or the engine
// headers: this file includes it first, then implements the interface with a
// fake backend. That is the compile test and the behaviour test in one.
//
// What it proves:
//   - the feature bits line up with RT_FEAT_* so a manifest and a capability
//     report can be compared without translation;
//   - Capabilities::has() and the default (no model) values are sane;
//   - the interface is implementable with plain C++ and no board headers;
//   - a synchronous backend can deliver tokens, honour onToken() == false as
//     a cancel, and report the terminal result through wait() and onDone().

#include "LlmBackend.h"

#include <stdio.h>
#include <string.h>

#include "rt_manifest.h"
#include "rt_serve.h"

static int failures = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

namespace {

class Recorder : public llm::TokenSink {
 public:
  int tokens = 0;
  int lastId = -1;
  char text[64] = {0};
  llm::Result done = llm::Result::kError;
  int doneTokens = -1;
  int stopAfter = -1;

  bool onToken(int id, const char *piece) override {
    ++tokens;
    lastId = id;
    strncat(text, piece, sizeof(text) - strlen(text) - 1);
    return stopAfter < 0 || tokens < stopAfter;
  }

  void onDone(llm::Result result, int count) override {
    done = result;
    doneTokens = count;
  }
};

// A synchronous backend: submit() runs to completion on the caller's task.
// It exists only to prove the interface does not assume a worker task.
class FakeBackend : public llm::Backend {
 public:
  bool begin() override { return true; }

  llm::Capabilities capabilities() const override {
    llm::Capabilities caps;
    caps.features = llm::kFeatureStreaming;
    caps.maxContext = 128;
    caps.maxTokens = 32;
    caps.queueDepth = 0;
    return caps;
  }

  uint32_t submit(const llm::Request &request, llm::TokenSink *sink) override {
    if (sink == nullptr || request.maxTokens <= 0) {
      ++stats_.rejected;
      return 0;
    }
    const uint32_t id = next_++;
    ++stats_.submitted;
    const char *pieces[] = {"a", "b", "c"};
    bool keepGoing = true;
    for (int i = 0; i < 3 && keepGoing; ++i) {
      keepGoing = sink->onToken((int)id, pieces[i]);
      if (keepGoing) {
        ++stats_.tokens;
      }
    }
    llm::Result result = keepGoing ? llm::Result::kOk : llm::Result::kCancelled;
    if (!keepGoing) {
      ++stats_.cancelled;
    } else {
      ++stats_.completed;
    }
    sink->onDone(result, keepGoing ? 3 : 0);
    last_ = result;
    return id;
  }

  bool cancel(uint32_t) override { return false; }

  llm::Result wait(uint32_t, uint32_t) override { return last_; }

  llm::ServiceStats stats() const override { return stats_; }

 private:
  uint32_t next_ = 1;
  llm::Result last_ = llm::Result::kError;
  llm::ServiceStats stats_;
};

}  // namespace

int main() {
  // A manifest and a capability report must agree bit for bit.
  CHECK((uint32_t)llm::kFeatureMoe == (uint32_t)RT_FEAT_MOE);
  CHECK((uint32_t)llm::kFeatureTop1 == (uint32_t)RT_FEAT_TOP1);
  CHECK((uint32_t)llm::kFeatureTop2 == (uint32_t)RT_FEAT_TOP2);
  CHECK((uint32_t)llm::kFeatureStreaming == (uint32_t)RT_FEAT_STREAMING);
  CHECK((uint32_t)llm::kFeaturePrefixKv == (uint32_t)RT_FEAT_PREFIX_KV);

  // The serving bits are disjoint from the model bits.
  const uint32_t modelBits = (uint32_t)llm::kFeatureMoe |
                             (uint32_t)llm::kFeatureTop1 |
                             (uint32_t)llm::kFeatureTop2 |
                             (uint32_t)llm::kFeatureStreaming |
                             (uint32_t)llm::kFeaturePrefixKv;
  const uint32_t servingBits = (uint32_t)llm::kFeatureCancel |
                               (uint32_t)llm::kFeatureTimeout |
                               (uint32_t)llm::kFeatureQueue;
  CHECK((modelBits & servingBits) == 0);

  // A backend with no model reports zero geometry and no serving promises.
  llm::Capabilities empty;
  CHECK(!empty.has(llm::kFeatureStreaming));
  CHECK(empty.maxContext == 0 && empty.maxTokens == 0 && empty.queueDepth == 0);

  // A request defaults to "nothing set", so a caller must fill it in.
  llm::Request request;
  CHECK(request.prompt == nullptr && request.ids == nullptr);
  CHECK(request.count == 0 && request.maxTokens == 0 && request.timeoutMs == 0);

  FakeBackend backend;
  CHECK(backend.begin());
  llm::Capabilities caps = backend.capabilities();
  CHECK(caps.has(llm::kFeatureStreaming));
  CHECK(!caps.has(llm::kFeatureCancel));
  CHECK(caps.maxContext == 128 && caps.maxTokens == 32);

  Recorder ok;
  request.maxTokens = 4;
  const uint32_t id = backend.submit(request, &ok);
  CHECK(id > 0);
  CHECK(ok.tokens == 3);
  CHECK(strcmp(ok.text, "abc") == 0);
  CHECK(ok.done == llm::Result::kOk);
  CHECK(ok.doneTokens == 3);
  CHECK(backend.wait(id, 0) == llm::Result::kOk);
  CHECK(backend.stats().submitted == 1 && backend.stats().completed == 1);
  CHECK(backend.stats().tokens == 3);

  // onToken() == false is a cancel, and onDone() still fires exactly once.
  Recorder stopped;
  stopped.stopAfter = 2;
  const uint32_t id2 = backend.submit(request, &stopped);
  CHECK(id2 > 0 && id2 != id);
  CHECK(stopped.tokens == 2);
  CHECK(stopped.done == llm::Result::kCancelled);
  CHECK(stopped.doneTokens == 0);
  CHECK(backend.stats().cancelled == 1);

  // A rejected request returns 0 and never reaches the sink.
  Recorder rejected;
  llm::Request bad;
  bad.maxTokens = 0;
  CHECK(backend.submit(bad, &rejected) == 0);
  CHECK(rejected.tokens == 0 && rejected.doneTokens == -1);
  CHECK(backend.stats().rejected == 1);

  // The stop predicate is shared with the serving worker. Check the edges:
  // zero timeout never fires, the exact boundary fires, cancel wins.
  volatile bool cancel = false;
  CHECK(rt_serve_stop(1000000, 0, 0, nullptr) == RT_OK);
  CHECK(rt_serve_stop(1000000, 0, 0, &cancel) == RT_OK);
  CHECK(rt_serve_stop(999, 0, 1, &cancel) == RT_OK);        // 999 us
  CHECK(rt_serve_stop(1000, 0, 1, &cancel) == RT_ERR_TIMEOUT);  // 1 ms
  CHECK(rt_serve_stop(1001, 0, 1, &cancel) == RT_ERR_TIMEOUT);
  CHECK(rt_serve_stop(500, 1000, 1, &cancel) == RT_OK);  // clock did not advance
  cancel = true;
  CHECK(rt_serve_stop(0, 0, 0, &cancel) == RT_ERR_CANCELLED);
  CHECK(rt_serve_stop(5000000, 0, 1, &cancel) == RT_ERR_CANCELLED);
  cancel = false;

  if (failures != 0) {
    fprintf(stderr, "serving contract: %d failure(s)\n", failures);
    return 1;
  }
  printf("serving contract: ok (5 model bits, 3 serving bits, fake backend)\n");
  return 0;
}
