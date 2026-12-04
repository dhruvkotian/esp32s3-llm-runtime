// SPDX-License-Identifier: GPL-3.0-only
// Single-worker serving layer. See LlmService.h.

#include "LlmService.h"

#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"

namespace {

struct Bridge {
  llm::TokenSink *sink;
  uint32_t id;
  int tokens;
  bool stopped;
};

bool bridgeToken(void *user, int id, const char *piece) {
  (void)id;
  Bridge *b = static_cast<Bridge *>(user);
  if (!b->sink->onToken((int)b->id, piece)) {
    b->stopped = true;
    return false;
  }
  b->tokens++;
  return true;
}

int oppositeCore(int caller) { return caller == 0 ? 1 : 0; }

}  // namespace

LlmService::~LlmService() { end(); }

bool LlmService::begin() {
  Config cfg;
  return begin(cfg);
}

bool LlmService::begin(const Config &cfg) {
  if (started_) {
    return true;
  }
  if (cfg.queueDepth < 1 || cfg.queueDepth > kMaxQueueDepth) {
    return false;
  }
  cfg_ = cfg;
  capacity_ = cfg.queueDepth;
  doneCapacity_ = capacity_ * 2;
  if (doneCapacity_ < 8) {
    doneCapacity_ = 8;
  }

  jobs_ = static_cast<Job *>(calloc((size_t)capacity_, sizeof(Job)));
  done_ = static_cast<Done *>(calloc((size_t)doneCapacity_, sizeof(Done)));
  lock_ = xSemaphoreCreateMutex();
  wake_ = xSemaphoreCreateBinary();
  doneSem_ = xSemaphoreCreateCounting((UBaseType_t)doneCapacity_, 0);
  exited_ = xSemaphoreCreateBinary();
  if (!jobs_ || !done_ || !lock_ || !wake_ || !doneSem_ || !exited_) {
    releaseState();
    return false;
  }

  if (!runtime_.begin(cfg.runtime)) {
    runtime_.end();
    releaseState();
    return false;
  }
  if (!runtime_.loadModel(cfg.runtime.modelPath)) {
    runtime_.end();
    releaseState();
    return false;
  }
  if (cfg.runtime.moePath && !runtime_.bindMoe(cfg.runtime.moePath)) {
    runtime_.end();
    releaseState();
    return false;
  }

  const int caller = xPortGetCoreID();
  int core = cfg.workerCore;
  if (core == -1) {
    core = oppositeCore(caller);
  } else if (core == -2) {
    core = caller;
  }
  if (core != 0 && core != 1) {
    runtime_.end();
    releaseState();
    return false;
  }

  if (xTaskCreatePinnedToCore(taskEntry, "llm_serve", cfg.workerStack, this,
                              cfg.workerPriority, &task_, core) != pdPASS) {
    task_ = nullptr;
    runtime_.end();
    releaseState();
    return false;
  }

  started_ = true;
  return true;
}

void LlmService::taskEntry(void *arg) {
  static_cast<LlmService *>(arg)->worker();
  vTaskDelete(nullptr);
}

void LlmService::worker() {
  for (;;) {
    // Sleep until a submit() or end() wakes the task. A spurious wake with an
    // empty queue is harmless: the inner loop breaks and waits again.
    xSemaphoreTake(wake_, portMAX_DELAY);

    for (;;) {
      Job job;
      bool have = false;
      bool stop = false;
      xSemaphoreTake(lock_, portMAX_DELAY);
      if (queued_ > 0) {
        job = jobs_[head_];
        memset(&jobs_[head_], 0, sizeof(Job));
        head_ = (head_ + 1) % capacity_;
        queued_--;
        // end() may have set stopping_ and runningCancel_ before this job was
        // dequeued. Preserve that cancel: clearing it here let the first
        // queued job run to completion after shutdown was requested.
        runningCancel_ = stopping_;
        runningId_ = job.id;
        stats_.queueDepth = (uint32_t)(queued_ + 1);
        have = true;
      }
      stop = stopping_;
      xSemaphoreGive(lock_);

      if (!have) {
        if (stop) {
          xSemaphoreGive(exited_);
          return;
        }
        break;
      }

      runJob(job);
      free(job.prompt);
      free(job.ids);
      xSemaphoreTake(lock_, portMAX_DELAY);
      runningId_ = 0;
      xSemaphoreGive(lock_);

      if (stop) {
        drainCancelled();
        xSemaphoreGive(exited_);
        return;
      }
    }
  }
}

void LlmService::runJob(Job &job) {
  if (job.cancel) {
    finish(job, llm::Result::kCancelled, 0);
    return;
  }

  int64_t now = esp_timer_get_time();
  if (job.deadlineUs != 0 && now >= job.deadlineUs) {
    finish(job, llm::Result::kTimeout, 0);
    return;
  }
  uint32_t timeoutMs = 0;
  if (job.deadlineUs != 0) {
    const int64_t left = job.deadlineUs - now;
    timeoutMs = (uint32_t)((left + 999) / 1000);
    if (timeoutMs == 0) {
      timeoutMs = 1;
    }
  }

  Bridge bridge = {job.sink, job.id, 0, false};
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = job.maxTokens;
  opt.cancelFlag = &runningCancel_;
  opt.timeoutMs = timeoutMs;

  int rc;
  if (job.prompt != nullptr) {
    rc = runtime_.generate(job.prompt, opt, bridgeToken, &bridge);
  } else {
    rc = runtime_.generateTokens(job.ids, job.count, opt, bridgeToken, &bridge);
  }

  llm::Result result;
  if (bridge.stopped || rc == RT_ERR_CANCELLED) {
    result = llm::Result::kCancelled;
  } else if (rc == RT_ERR_TIMEOUT) {
    result = llm::Result::kTimeout;
  } else if (rc >= 0) {
    result = llm::Result::kOk;
  } else {
    result = llm::Result::kError;
  }
  finish(job, result, bridge.tokens);
}

void LlmService::finish(const Job &job, llm::Result result, int tokens) {
  // Record the outcome before onDone(), then mark it notified after. wait()
  // only accepts a notified entry, so it never returns while the sink is still
  // on the stack of a caller that is about to destroy it.
  xSemaphoreTake(lock_, portMAX_DELAY);
  if (result == llm::Result::kOk) {
    stats_.completed++;
    stats_.tokens += (uint64_t)(tokens > 0 ? tokens : 0);
    stats_.prefixReusedTokens += runtime_.stats().prefixReused;
  } else if (result == llm::Result::kCancelled) {
    stats_.cancelled++;
  } else if (result == llm::Result::kTimeout) {
    stats_.timedOut++;
  }
  Done &d = done_[doneHead_];
  d.id = job.id;
  d.result = result;
  d.valid = true;
  d.notified = false;
  doneHead_ = (doneHead_ + 1) % doneCapacity_;
  finishing_ = (runningId_ == job.id);
  xSemaphoreGive(lock_);

  // onDone() runs on the worker task, outside the lock, so a sink may submit a
  // follow-up request without deadlocking. wait() is not safe from the sink.
  job.sink->onDone(result, tokens);

  xSemaphoreTake(lock_, portMAX_DELAY);
  d.notified = true;
  runningId_ = 0;
  finishing_ = false;
  stats_.queueDepth = (uint32_t)queued_;
  xSemaphoreGive(lock_);
  xSemaphoreGive(doneSem_);
}

void LlmService::drainCancelled() {
  for (;;) {
    Job job;
    bool have = false;
    xSemaphoreTake(lock_, portMAX_DELAY);
    if (queued_ > 0) {
      job = jobs_[head_];
      memset(&jobs_[head_], 0, sizeof(Job));
      head_ = (head_ + 1) % capacity_;
      queued_--;
      stats_.queueDepth =
          (uint32_t)(queued_ + (runningId_ != 0 ? 1 : 0));
      have = true;
    }
    xSemaphoreGive(lock_);
    if (!have) {
      return;
    }
    finish(job, llm::Result::kCancelled, 0);
    free(job.prompt);
    free(job.ids);
  }
}

uint32_t LlmService::submit(const llm::Request &request, llm::TokenSink *sink) {
  if (!started_ || sink == nullptr || request.maxTokens <= 0) {
    reject();
    return 0;
  }
  if (request.prompt == nullptr && (request.ids == nullptr || request.count <= 0)) {
    reject();
    return 0;
  }

  char *prompt = nullptr;
  int *ids = nullptr;
  if (request.prompt != nullptr) {
    const size_t len = strlen(request.prompt);
    prompt = static_cast<char *>(malloc(len + 1));
    if (!prompt) {
      reject();
      return 0;
    }
    memcpy(prompt, request.prompt, len + 1);
  } else {
    ids = static_cast<int *>(malloc(sizeof(int) * (size_t)request.count));
    if (!ids) {
      reject();
      return 0;
    }
    memcpy(ids, request.ids, sizeof(int) * (size_t)request.count);
  }

  xSemaphoreTake(lock_, portMAX_DELAY);
  // capacity_ counts every accepted outstanding request, including the one
  // owning the context. queued_ alone excludes the running job, so checking it
  // against capacity_ would admit one extra request.
  const int outstanding = queued_ + (runningId_ != 0 ? 1 : 0);
  if (stopping_ || outstanding >= capacity_) {
    xSemaphoreGive(lock_);
    free(prompt);
    free(ids);
    reject();
    return 0;
  }

  Job &job = jobs_[tail_];
  job.id = nextId_++;
  if (nextId_ == 0) {
    nextId_ = 1;
  }
  job.prompt = prompt;
  job.ids = ids;
  job.count = request.count;
  job.maxTokens = request.maxTokens;
  job.deadlineUs = request.timeoutMs
                       ? esp_timer_get_time() +
                             (int64_t)request.timeoutMs * 1000
                       : 0;
  job.sink = sink;
  job.cancel = false;
  tail_ = (tail_ + 1) % capacity_;
  queued_++;
  stats_.submitted++;
  const uint32_t depth =
      (uint32_t)(queued_ + (runningId_ != 0 ? 1 : 0));
  stats_.queueDepth = depth;
  if (depth > stats_.queueHighWater) {
    stats_.queueHighWater = depth;
  }
  const uint32_t id = job.id;
  xSemaphoreGive(lock_);
  xSemaphoreGive(wake_);
  return id;
}

bool LlmService::cancel(uint32_t requestId) {
  if (!started_ || requestId == 0) {
    return false;
  }
  bool found = false;
  xSemaphoreTake(lock_, portMAX_DELAY);
  if (runningId_ == requestId && !finishing_) {
    // The running job polls this flag at token boundaries.
    runningCancel_ = true;
    found = true;
  } else if (runningId_ != requestId) {
    for (int i = 0, idx = head_; i < queued_; ++i,
             idx = (idx + 1) % capacity_) {
      if (jobs_[idx].id == requestId) {
        jobs_[idx].cancel = true;
        found = true;
        break;
      }
    }
  }
  xSemaphoreGive(lock_);
  // A queued job is skipped when it reaches the head, so no extra wake is
  // needed; the worker is already draining.
  return found;
}

llm::Result LlmService::wait(uint32_t requestId, uint32_t timeoutMs) {
  if (!started_ || requestId == 0) {
    return llm::Result::kError;
  }
  const int64_t deadline =
      timeoutMs ? esp_timer_get_time() + (int64_t)timeoutMs * 1000 : 0;

  for (;;) {
    xSemaphoreTake(lock_, portMAX_DELAY);
    llm::Result done;
    const bool haveDone = findDone(requestId, &done);
    const bool outstanding = isOutstanding(requestId);
    xSemaphoreGive(lock_);
    if (haveDone) {
      return done;
    }
    if (!outstanding) {
      return llm::Result::kError;
    }

    TickType_t ticks = portMAX_DELAY;
    if (deadline != 0) {
      const int64_t left = deadline - esp_timer_get_time();
      if (left <= 0) {
        return llm::Result::kBusy;
      }
      ticks = pdMS_TO_TICKS((uint32_t)(left / 1000) + 1);
    }
    if (xSemaphoreTake(doneSem_, ticks) != pdTRUE) {
      return llm::Result::kBusy;
    }
  }
}

llm::Capabilities LlmService::capabilities() const {
  llm::Capabilities caps = runtime_.capabilities();
  if (!started_) {
    return caps;
  }
  caps.features |= llm::kFeatureCancel | llm::kFeatureTimeout |
                   llm::kFeatureQueue;
  caps.queueDepth = capacity_;
  return caps;
}

llm::ServiceStats LlmService::stats() const {
  llm::ServiceStats copy;
  if (!lock_) {
    return copy;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  copy = stats_;
  xSemaphoreGive(lock_);
  return copy;
}

uint32_t LlmService::activeRequest() const {
  if (!lock_) {
    return 0;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  const uint32_t id = runningId_;
  xSemaphoreGive(lock_);
  return id;
}

bool LlmService::idle() const {
  if (!lock_) {
    return true;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  const bool idle = (runningId_ == 0 && queued_ == 0);
  xSemaphoreGive(lock_);
  return idle;
}

void LlmService::end() {
  if (!started_) {
    if (runtime_.state() != LlmRuntime::UNINIT) {
      runtime_.end();
    }
    releaseState();
    return;
  }
  if (xTaskGetCurrentTaskHandle() == task_) {
    // Calling end() from a sink would wait on the task that is running it.
    return;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  stopping_ = true;
  runningCancel_ = true;
  xSemaphoreGive(lock_);
  xSemaphoreGive(wake_);
  xSemaphoreTake(exited_, portMAX_DELAY);
  task_ = nullptr;
  started_ = false;
  runtime_.end();
  releaseState();
}

void LlmService::reject() {
  if (!lock_) {
    return;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  stats_.rejected++;
  xSemaphoreGive(lock_);
}

bool LlmService::findDone(uint32_t id, llm::Result *out) const {
  for (int i = 0; i < doneCapacity_; ++i) {
    if (done_[i].valid && done_[i].notified && done_[i].id == id) {
      *out = done_[i].result;
      return true;
    }
  }
  return false;
}

bool LlmService::isOutstanding(uint32_t id) const {
  if (runningId_ == id) {
    return true;
  }
  for (int i = 0, idx = head_; i < queued_; ++i, idx = (idx + 1) % capacity_) {
    if (jobs_[idx].id == id) {
      return true;
    }
  }
  return false;
}

void LlmService::releaseState() {
  free(jobs_);
  jobs_ = nullptr;
  free(done_);
  done_ = nullptr;
  if (lock_) {
    vSemaphoreDelete(lock_);
    lock_ = nullptr;
  }
  if (wake_) {
    vSemaphoreDelete(wake_);
    wake_ = nullptr;
  }
  if (doneSem_) {
    vSemaphoreDelete(doneSem_);
    doneSem_ = nullptr;
  }
  if (exited_) {
    vSemaphoreDelete(exited_);
    exited_ = nullptr;
  }
  capacity_ = 0;
  doneCapacity_ = 0;
  head_ = tail_ = queued_ = doneHead_ = 0;
  runningId_ = 0;
  runningCancel_ = false;
  finishing_ = false;
  stopping_ = false;
  nextId_ = 1;
  stats_ = llm::ServiceStats();
}
