// SPDX-License-Identifier: GPL-3.0-only
// v0.6.0 single-worker serving layer over LlmRuntime.
//
// One dedicated FreeRTOS task owns the runtime and drains a bounded FIFO.
// submit() is non-blocking and copies the request, so the caller may release
// its buffers as soon as submit() returns. The worker calls the sink, never the
// caller's task. A backend with one worker has one active inference context:
// requests are serialised, not batched.
//
// Cancellation is delivered through the sink on the worker task, including
// when the request is cancelled while still queued. onDone() therefore fires
// exactly once for every accepted request, and always on the worker task.
//
// This header is the Arduino adapter. Layer 3 applications include it; a
// consumer that only needs the contract includes LlmBackend.h instead.

#pragma once

#include <stdint.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "LlmBackend.h"
#include "LlmRuntime.h"

class LlmService : public llm::Backend {
 public:
  struct Config {
    // Model, board and MoE settings. begin() calls LlmRuntime::begin() and
    // then loadModel(runtime.modelPath); a null path uses the default
    // candidates.
    LlmRuntime::Config runtime;
    // Accepted outstanding requests, 1..8. The default is the roadmap's 4.
    int queueDepth = 4;
    // Worker affinity, using the LlmRuntime convention: -1 = the core the
    // caller is not on (default), -2 = the caller's core, 0 or 1 = pin.
    int workerCore = -1;
    int workerPriority = 2;
    uint32_t workerStack = 8192;
  };

  static const int kMaxQueueDepth = 8;

  LlmService() = default;
  ~LlmService();

  LlmService(const LlmService &) = delete;
  LlmService &operator=(const LlmService &) = delete;

  // Start the runtime, load the model and start the worker. Returns false and
  // leaves the service unstarted on failure.
  bool begin(const Config &cfg);

  // llm::Backend. Uses the default Config, which needs a model at one of the
  // default paths.
  bool begin() override;

  // Stop accepting requests, drain the queue as cancelled, stop the worker and
  // release the model. Do not call from a token sink or the worker task.
  void end();

  llm::Capabilities capabilities() const override;
  uint32_t submit(const llm::Request &request, llm::TokenSink *sink) override;
  bool cancel(uint32_t requestId) override;
  llm::Result wait(uint32_t requestId, uint32_t timeoutMs) override;
  llm::ServiceStats stats() const override;

  // The request currently owning the inference context, 0 when idle. A
  // queued request does not own the context yet.
  uint32_t activeRequest() const;
  // True when nothing is running or queued, so the context is reusable. The
  // context becomes reusable when onDone() fires for the last request.
  bool idle() const;

  // Read-only access to the owned runtime for diagnostics. Do not mutate it
  // while the worker is running: it is not synchronised with the worker.
  const LlmRuntime &runtime() const { return runtime_; }
  bool started() const { return started_; }

 private:
  struct Job {
    uint32_t id = 0;
    char *prompt = nullptr;
    int *ids = nullptr;
    int count = 0;
    int maxTokens = 0;
    int64_t deadlineUs = 0;  // 0 = no timeout
    llm::TokenSink *sink = nullptr;
    volatile bool cancel = false;
  };

  struct Done {
    uint32_t id = 0;
    llm::Result result = llm::Result::kError;
    bool valid = false;
    bool notified = false;  // onDone() has returned
  };

  static void taskEntry(void *arg);
  void worker();
  void runJob(Job &job);
  void finish(const Job &job, llm::Result result, int tokens);
  void reject();
  bool findDone(uint32_t id, llm::Result *out) const;
  bool isOutstanding(uint32_t id) const;
  void drainCancelled();
  void releaseState();

  LlmRuntime runtime_;
  Config cfg_;
  bool started_ = false;

  Job *jobs_ = nullptr;
  int capacity_ = 0;
  int head_ = 0;
  int tail_ = 0;
  int queued_ = 0;
  uint32_t nextId_ = 1;
  uint32_t runningId_ = 0;
  volatile bool runningCancel_ = false;
  bool finishing_ = false;
  bool stopping_ = false;

  Done *done_ = nullptr;
  int doneCapacity_ = 0;
  int doneHead_ = 0;

  mutable SemaphoreHandle_t lock_ = nullptr;
  SemaphoreHandle_t wake_ = nullptr;
  SemaphoreHandle_t doneSem_ = nullptr;
  SemaphoreHandle_t exited_ = nullptr;
  TaskHandle_t task_ = nullptr;

  mutable llm::ServiceStats stats_;
};
