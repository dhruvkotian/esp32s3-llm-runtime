// SPDX-License-Identifier: GPL-3.0-only
// v0.6.0 serving contract: the backend interface an application or agent uses.
//
// This header is deliberately free of Arduino.h, FreeRTOS and the engine
// headers. An adapter (the local runtime, a remote provider, a test double)
// implements `Backend`; a consumer such as ParoClaw includes only this header
// and never sees a transformer type.
//
// Threading: `submit()` is non-blocking. A backend that runs a worker task
// calls `TokenSink::onToken()` and `TokenSink::onDone()` on that task, never
// on the caller's task. A backend that runs synchronously calls them on the
// caller's task before `submit()` returns. A sink must therefore either be
// thread-safe or be drained by the task that owns it. The interface does not
// promise which task runs the sink, only that the calls are serialised for one
// request.
//
// Ownership: the sink is borrowed and must outlive the request. The request
// payload is copied by `submit()`; the caller may release its buffers as soon
// as `submit()` returns. A request id identifies one submission for `cancel()`
// and `wait()`.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace llm {

// Feature bits. The first five mirror RT_FEAT_* in src/rt_manifest.h so a
// manifest and a capability report can be compared without translation. The
// serving bits describe the backend, not the model.
enum Feature : uint32_t {
  kFeatureMoe = 1u << 0,        // expert sidecar bound
  kFeatureTop1 = 1u << 1,       // top-1 routing supported
  kFeatureTop2 = 1u << 2,       // top-2 routing supported
  kFeatureStreaming = 1u << 3,  // tokens are delivered as they are produced
  kFeaturePrefixKv = 1u << 4,   // a repeated prompt prefix skips prefill
  kFeatureCancel = 1u << 5,     // cancel() is honoured at a token boundary
  kFeatureTimeout = 1u << 6,    // Request::timeoutMs is honoured
  kFeatureQueue = 1u << 7,      // submit() may queue behind another request
};

// What a backend can do with the model it currently holds. A backend with no
// model reports zero context and zero tokens; `features` may still carry the
// static bits.
struct Capabilities {
  uint32_t features = 0;
  int maxContext = 0;   // effective context in tokens, 0 when no model
  int maxTokens = 0;    // largest single generation, 0 when no model
  int queueDepth = 0;   // accepted outstanding requests, 0 when unqueued

  bool has(uint32_t feature) const { return (features & feature) != 0; }
};

// One request. `prompt` and `ids` are alternatives: when `prompt` is set the
// backend encodes it, otherwise it uses the `count` ids. `maxTokens` must be
// positive. `timeoutMs` is a wall-clock budget for the whole request, checked
// at token boundaries; 0 means no timeout.
struct Request {
  const char *prompt = nullptr;
  const int *ids = nullptr;
  int count = 0;
  int maxTokens = 0;
  uint32_t timeoutMs = 0;
};

// Terminal outcome, delivered through `TokenSink::onDone()` and returned by
// `wait()`. `kBusy` is only a wait result, never a terminal outcome.
enum class Result : int {
  kOk = 0,
  kCancelled = 1,
  kTimeout = 2,
  kBusy = 3,
  kError = 4,
};

// Receives the stream for one request. `onToken()` returns false to cancel,
// which is equivalent to calling `cancel()` for the same id. `piece` is
// NUL-terminated and valid only for the duration of the call. `onDone()` is
// called exactly once per accepted request.
class TokenSink {
 public:
  virtual ~TokenSink() = default;
  virtual bool onToken(int id, const char *piece) = 0;
  virtual void onDone(Result result, int tokens) = 0;
};

// Counters for a backend. They are cumulative since begin() and safe to read
// while a request runs; a backend may return a snapshot rather than a
// perfectly consistent set.
struct ServiceStats {
  uint32_t submitted = 0;
  uint32_t completed = 0;
  uint32_t cancelled = 0;
  uint32_t timedOut = 0;
  uint32_t rejected = 0;
  uint32_t queueDepth = 0;
  uint32_t queueHighWater = 0;
  uint64_t tokens = 0;
  // Prefill tokens skipped because a request repeated the previous prompt
  // prefix. The runtime retains the longest verified prefix; a cancel or
  // timeout drops it.
  uint64_t prefixReusedTokens = 0;
};

// A serving backend. `begin()` prepares the backend once; `capabilities()` is
// valid afterwards. `submit()` returns a request id greater than zero, or 0
// when the request is invalid, the queue is full, or the backend is not ready.
// `cancel()` succeeds only for an outstanding id owned by the caller.
class Backend {
 public:
  virtual ~Backend() = default;

  virtual bool begin() = 0;

  virtual Capabilities capabilities() const = 0;

  virtual uint32_t submit(const Request &request, TokenSink *sink) = 0;

  virtual bool cancel(uint32_t requestId) = 0;

  // Block until the request finishes or the wait budget expires. Returns
  // kBusy when the budget expires; the request keeps running. A completed id
  // stays readable until the backend reuses it, so a caller may wait after
  // onDone() has already fired.
  virtual Result wait(uint32_t requestId, uint32_t timeoutMs) = 0;

  virtual ServiceStats stats() const = 0;
};

}  // namespace llm
