# v0.6.0: serving layer and ParoClaw integration

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD or a flash
partition, generates greedy tokens, and reports memory and timing.

**v0.6.0 is the serving release.** The runtime still generates one sequence at
a time, but an application no longer has to drive it directly. A backend
contract describes streaming, cancellation, timeouts and capabilities; a
single-worker service owns the context, queues requests and reports what it
did. ParoClaw gains an optional adapter that uses only that contract.

The engine, the model format and the frozen v0.1.0 reference ids are unchanged.

## What is new

| Area | Change |
|---|---|
| Contract | `src/LlmBackend.h` defines `llm::Backend`, `Request`, `TokenSink`, `Result`, `Capabilities` and `ServiceStats` with no Arduino, FreeRTOS or engine header. |
| Capabilities | `LlmRuntime::capabilities()` reports the model bits, and `LlmService` adds the serving bits. The first five bits match `RT_FEAT_*`, enforced by static asserts. |
| Cancellation | `GenerateOptions::cancelFlag`, checked before each prompt forward and each generated token. `RT_ERR_CANCELLED` (-117) is new. |
| Timeouts | `GenerateOptions::timeoutMs`, a whole-call budget including prefill. `RT_ERR_TIMEOUT` (-118) is new. |
| Context state | A cancel or timeout clears the KV cache and the retained prefix, keeps the model loaded and records the partial statistics. |
| Worker | `src/LlmService.h` implements the contract with one pinned FreeRTOS task and a bounded FIFO, default depth 4, maximum 8. `submit()` copies and never blocks. |
| Ownership | `activeRequest()` and `idle()` make the single-context rule explicit. `cancel()` handles a queued or running id, and `wait()` reports `kBusy` on its own budget. |
| Prefix reuse | The worker does not reset between successful requests, and `ServiceStats::prefixReusedTokens` reports the skipped prefill. |
| ParoClaw | `src/ParoclawLocalBackend.h` in the ParoClaw repository adapts `llm::Backend` behind a guarded include and a blocking `complete()`. |
| Docs | `docs/SERVING.md`, the API error table and `examples/serve_demo`. |

## Serving semantics

- One worker, one active context. Requests are serialised, not batched.
- `submit()` returns 0 when the request is invalid, the queue is full or the
  service is not started. That is a rejection, not a queued request.
- `onToken()` and `onDone()` run on the worker task, never the caller's task.
  `onDone()` fires exactly once for every accepted request, including one
  cancelled while queued.
- `Request::timeoutMs` starts at `submit()`, so queue wait shortens the
  generation budget rather than extending it.
- The worst-case delay after `cancel()` or a timeout is one forward pass.
  Prefill is not interruptible inside a single forward.
- A token sink returning false is a normal stop on the direct API and a
  `kCancelled` result through the service.

## Evidence

Host gates, no board:

| Gate | Result |
|---|---|
| `make check-serving` | pass: 5 model bits and 3 serving bits agree with `RT_FEAT_*`, fake backend streams, sink cancel and rejection covered, timeout boundary covered |
| `make check-version` | pass: `rt_version.h`, `library.properties` and `library.json` agree at 0.6.0 |
| `arduino-lint --library-manager submit --compliance specification` | 0 errors, 1 warning (LP015, spaces in the name) |
| `examples/serve_demo` compile | pass, ESP32-S3 PSRAM FQBN, no new warnings |
| Existing host gates | unchanged; no engine or model path changed |

Board acceptance for `serve_demo` has not been run for this release. The sketch
prints the queue high-water mark, the cancel result and the timeout result so
the first board run can be recorded without guessing. Until that capture is in
the release notes, the serving numbers are host-only and the throughput claims
stay at the v0.5.0 values.

## Correctness

No model path changed. The frozen reference ids still hold:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model still produces `410,459,423,423,412,300,419,261` for
`"Ben has a blue flower."` on the host and on the board.

## Version numbers

| Number | Value |
|---|---|
| Container format | `m8` version 1 |
| Manifest schema | `manifest_version` 1 |
| Runtime API | 0.6.0 |

`src/rt_version.h`, `library.properties` and `library.json` agree, and
`check-version` enforces it.

## Upgrade notes

- Existing sketches need no change. `capabilities()` and the two
  `GenerateOptions` fields are additive, and the direct API keeps its v0.5.0
  behaviour.
- `LlmService` is new. An application that wants a queue includes
  `LlmService.h`; one that only needs the contract includes `LlmBackend.h`.
- The serving bits are not set by `LlmRuntime::capabilities()`. They are set by
  `LlmService::capabilities()`, so feature detection reflects the backend in
  use.
- `RT_ERR_CANCELLED` and `RT_ERR_TIMEOUT` are new negative values. They are
  appended after `RT_ERR_CTX` and do not renumber existing codes.
- The Library Manager entry was accepted for v0.5.0. v0.6.0 is picked up from
  the existing repository URL by the next indexer run; no new submission is
  needed.

## Known limitations

- No batching and no second context. Multi-request fairness is FIFO only.
- A queued job that is cancelled keeps its slot until it reaches the head.
  That is deliberate: it keeps `onDone()` on the worker task.
- The ParoClaw adapter is a component, not an automatic replacement for the
  Ollama chat loop. Tool calling with a local model needs a model that emits
  the tool JSON the loop expects; that integration is a separate change.
- Board acceptance for `serve_demo`, including cancel latency and queue high
  water, is still pending.
- Energy per token is still not measured. The timing half is recorded and the
  missing instrument is documented as the blocker.
- One board profile: ESP32-S3, 8 MB OPI PSRAM, 16 MB flash, context 512.

## Licensing

The runtime is GPL-3.0-only. The committed model bundle records its own
licences: CC0-1.0 for the weights and manifest metadata, MIT for the embedded
tokenizer. The runtime licence does not grant redistribution rights for weights
or tokenizer assets, and an SPDX identifier in a manifest is metadata rather
than a redistribution grant.
