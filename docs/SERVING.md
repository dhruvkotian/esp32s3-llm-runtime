# Serving layer

Status: **v0.6.3.** The serving contract is unchanged since v0.6.1. This document describes the backend contract, the
single-worker queue and the ownership rules. It is the reference for an
application that submits work instead of calling `generate()` directly. Board
results are in `docs/SERVING-HARDWARE-VALIDATION.md`.

## Why serving is separate

A single inference context can be correct while a concurrent request queue is
not. The runtime in `LlmRuntime` is deliberately single-task: it has one KV
cache, one retained prefix and no locking. The serving layer adds the parts an
agent loop needs, with their own semantics:

- a non-blocking submission path and a bounded queue;
- cancellation that is safe from another task;
- a wall-clock timeout that includes queue wait;
- one place that decides which request owns the context.

Batching is out of scope. One worker means one active context; requests are
serialised, not merged.

## Components

| Piece | Header | Role |
|---|---|---|
| Contract | `src/LlmBackend.h` | `llm::Backend`, `Request`, `TokenSink`, `Result`, `Capabilities`, `ServiceStats`. No Arduino or engine header. |
| Worker | `src/LlmService.h` | Arduino adapter: owns an `LlmRuntime`, one FreeRTOS task and a bounded FIFO. |
| Predicate | `src/rt_serve.h` | `rt_serve_stop()`, shared by the direct path and the worker. |

An application includes `LlmService.h` on the device. A consumer that only
needs the contract, or a remote backend, includes `LlmBackend.h`.

## Request lifecycle

1. `submit()` validates the request, copies the prompt or ids, and places a job
   in the FIFO. It never blocks on generation.
2. The worker pops jobs in FIFO order and runs one at a time on the worker
   task. `onToken()` and `onDone()` are called on that task, never the caller's.
3. `onDone()` fires exactly once for every accepted request. A request
   cancelled while still queued is skipped when it reaches the head and is
   reported there, so the sink does not need to be thread-safe across tasks.
4. `wait()` blocks the caller until the request finishes or its wait budget
   expires. It returns `kBusy` on a wait timeout; the request keeps running.
   A completed id stays readable until its result slot is reused.

`submit()` returns 0 when the request is invalid, the queue is full, or the
service has not started. That is a rejection, counted in `stats().rejected`; it
does not consume a queue slot.

## Queue behaviour under load

- Depth is `Config::queueDepth`, 1 to 8, default 4. The depth counts every
  accepted outstanding request, including the one currently owning the
  inference context, so depth 4 is one running plus three waiting.
- `submit()` never blocks. When the queue is full it returns 0 immediately.
  A producer should back off or drop, not spin.
- Queue wait adds latency but consumes no tokens. `stats().queueDepth` is the
  current outstanding count (running plus waiting) and `queueHighWater` the
  peak since `begin()`.
- A cancelled queued job still occupies its slot until it reaches the head. At
  the default depth that is bounded and keeps `onDone()` on the worker task.
- `end()` stops acceptance, cancels the running job at its next checkpoint,
  drains the queue as `kCancelled` and then stops the task. Every accepted
  request gets `onDone()`.

## Timeout semantics

`Request::timeoutMs` is a wall-clock budget that starts at `submit()`. The
worker computes the remaining budget before it starts the job:

- If the budget is already gone, the job finishes as `kTimeout` with zero
  tokens and the runtime is not entered.
- Otherwise the remaining budget is passed to `GenerateOptions::timeoutMs`, so
  a long queue wait shortens the generation budget rather than extending it.
- `0` means no timeout.

## Cancellation semantics

`cancel(id)` returns true only for an id that is still outstanding. Two cases:

| State | What happens |
|---|---|
| Queued | The slot is marked. When it reaches the head the worker skips it and calls `onDone(kCancelled, 0)`. |
| Running | A shared flag is set. The runtime polls it inside tokenization, before each prompt forward and before each generated token. |

After a cancel or timeout the runtime clears the KV cache and the retained
prefix, keeps the model loaded and records the partial statistics. The next
request starts a clean sequence. The worst-case delay after `cancel()` is one
forward pass, because prefill is not interruptible inside a single forward.
Tokenization checks the flag between characters and during each merge round,
so a long prompt does not hold the cancel until encoding finishes. A single
forward pass remains the granularity the serving layer exposes.

A sink that returns false from `onToken()` is a cancel for its own request and
is mapped to `kCancelled`. The runtime's direct API keeps its v0.5.0 behaviour
for that case and returns the produced count.

## Ownership rules

- The sink is borrowed and must outlive the request. It is called on the worker
  task only.
- `submit()` owns its copy of the prompt or ids. The caller may free its
  buffers as soon as `submit()` returns.
- The caller owns the request id. It may cancel and wait only for ids it
  submitted. The service does not authenticate ids; a shared service is a
  trusted component.
- Do not call `wait()` from inside a sink: it would block the worker that must
  complete the request.
- Do not call `end()` from a sink. It is refused, but the request is still
  running.
- Do not mutate `runtime()` while the worker is running.

## Session and context ownership

There is one inference context. The request id is the session handle for it:

- `activeRequest()` names the id that owns the context, or 0 when idle.
- `idle()` is true when nothing is running or queued, so the context is
  reusable.
- The context becomes reusable when `onDone()` fires for the last request. A
  request that is queued does not own the context yet.
- `cancel()` and `wait()` are accepted only for ids the caller holds. The
  service trusts the caller; it does not authenticate ids.
- A cancel or timeout clears the KV cache and the retained prefix, so the next
  request starts clean. A successful request leaves the context usable and the
  prefix available for reuse.

## Prefix reuse across requests

The runtime already retains the longest verified prompt prefix from the
previous call. The worker does not reset between successful requests, so a
follow-up that repeats the prefix skips that prefill. `stats().prefixReusedTokens`
is the running total of skipped prefill tokens since `begin()`.

Reuse is verified by exact token ids plus the model, tokenizer and cache
identity. It is not a string match, and a model switch, a policy change or a
cancel drops it. A request that shares no prefix simply prefills in full. The
saving is reported, not guessed.

## Capabilities

`LlmService::capabilities()` reports the model bits from
`LlmRuntime::capabilities()` plus `kFeatureCancel`, `kFeatureTimeout` and
`kFeatureQueue`, and sets `queueDepth`. The model bits come from the loaded
model, so call it after `begin()`. A caller should feature-detect rather than
assume that a header being present means the feature is implemented.

## Error mapping

| Runtime outcome | `llm::Result` |
|---|---|
| `generate()` returned a token count | `kOk` |
| `RT_ERR_CANCELLED` or sink returned false | `kCancelled` |
| `RT_ERR_TIMEOUT`, or the budget expired before start | `kTimeout` |
| Any other negative code | `kError` |
| `wait()` budget expired | `kBusy` |

The runtime error code itself is not in `Result`; read
`runtime().lastError()` after a `kError` if you need the detail, on the worker
or after it is idle.

## Not in this layer

- Batching more than one request per forward pass.
- More than one active context.
- Persistent sessions or conversation storage. That is Layer 3 (ParoClaw).
- Authentication, quotas or multi-tenant fairness.

## Test plan

- `make check-serving` compiles the contract without board headers and checks
  the feature bits, the fake backend and the timeout boundary.
- `examples/serve_demo` exercises two queued requests, a 1 ms timeout and an
  immediate cancel on hardware.
- `examples/serve_validation` is the full board acceptance: queue, cancel,
  timeout, streaming, backpressure, resources, 100 mixed requests and
  init/shutdown cycles. The run and the raw capture are recorded in
  `docs/SERVING-HARDWARE-VALIDATION.md`; the current result is 51 checks and 0
  failures.
