# Serving hardware validation

v0.6.x board acceptance for the single-worker serving layer. The sketch
`examples/serve_validation/` drives `LlmService` through the queue,
cancellation, timeout, streaming and ownership contract, then runs 100 mixed
requests and three init/shutdown cycles. Every check prints one line, so the
raw capture is the evidence.

- Sketch: `examples/serve_validation/serve_validation.ino`
- Raw capture: `logs/hw/serve_validation_2026-11-29.log`
- SHA-256: `e410a41305f3c5f3cd955309f52feb67824227071995ba56ecddfe61af25eac0`
- Pre-fix capture: `logs/hw/serve_validation_2026-11-29_pre_fix.log`
- SHA-256: `2e418759d8f270e16f21b500a45bf8ae213f7ef66ec9a77a3148569e42b5b91c`
- Capture: `python3 tools/capture_gate.py /dev/ttyACM0 921600 <out> SERVE_VALIDATION_DONE 600`
- Result: 51 checks, 0 failures, `SERVE_VALIDATION pass=1`

## Board and software

| Item | Value |
|---|---|
| Board | ESP32-S3, rev v0.2, MAC `3c:dc:75:6f:09:ac`, 16 MB flash, 8 MB octal PSRAM |
| Serial | `/dev/ttyACM0`, 921600 baud |
| ESP-IDF | 5.4.4 (pinned by Arduino Core 3.3.12) |
| Arduino Core | 3.3.12 |
| arduino-cli | 1.5.1 |
| CPU | 240 MHz |
| Dot-product backend | `XTENSA_PIE_ASM` |
| Model | `/sdcard/models/default.m8` (dim 64, hidden 172, 5 layers, 8 heads, 4 KV heads, vocab 512, ctx 512) |
| MoE sidecar | none bound |

The boot line reports `SERVE caps ctx=512 maxTokens=512 queue=4
features=0x000000f8`, `kv_bytes=1058272`, `state=2` (`MODEL`). The model load
took 257,330 us. The default model is not MoE, so the model capability bits
stay clear and only the serving bits are set. The expert cache is therefore
not exercised by this run.

## Defects found and fixed

The v0.6.0 tag passed the host gates and the example compile but had never
served a request on the board. The first board run hung, and this validation
found two real defects. Both are fixed in v0.6.1.

### 1. Dual-core attention worker lost its notification target

Symptom: the first request dequeued, entered prefill, and stopped at position
0. The serving worker stayed in `eSuspended` (`worker_state=3`) with
`prompt=0 gen=0`, no token and no `onDone()`. Pinning the worker to the
caller's core did not change it, so the fault was below the serving task.

Cause: the int8 engine splits attention across a second task. `dc_start()`
created that task on the first forward pass and recorded the calling task as
the completion target. The model loader runs a sanity forward on the task that
called `loadModel()`, so the target became the loader task. A later forward
from a different task, the serving worker, notified the old handle and then
waited for a notification on its own handle forever.

Fix in `src/core/llm.c`: refresh the notification target on every forward
pass, remember the core the live worker was created on, and recreate the
worker when the caller moves to another core. A same-core caller keeps the
existing worker, so the normal path still creates it once.

Evidence: a minimal probe that generates from a second task now returns the
reference ids `432,383,286,261`. The pre-fix capture shows the hang; the fixed
capture completes all 51 checks.

### 2. Queue depth admitted one extra request

Symptom: with `queueDepth = 4`, the first four requests were accepted and the
fifth was also accepted. Check A2 failed and the queue high-water mark reached
5.

Cause: `submit()` compared `queued_`, the waiting jobs only, with `capacity_`.
The running job had already left `queued_`, so the configured depth allowed
one running job plus `capacity_` waiting jobs.

Fix in `src/LlmService.cpp`: the limit is now the outstanding count,
`queued_ + (runningId_ != 0 ? 1 : 0) >= capacity_`. `stats().queueDepth` and
`queueHighWater` report the same outstanding count, so depth 4 is one running
plus three waiting.

Evidence: A2 passes and `highWater=4`. `docs/SERVING.md` now states the
counting rule.

## What was measured

- A: four requests fill a depth-4 queue, the fifth is rejected with a zero id,
  the four drain in FIFO order one at a time, each stream carries only its own
  request id, and `submit()` stays non-blocking.
- B: a queued cancel, a running cancel during generation, a sink that returns
  false, a whole-request timeout during generation, and the request after each
  stop. The state after a stop is checked through the public API.
- C: normal streaming, a slow consumer, a bounded output ring that refuses on
  overflow, two separate streams, and id isolation between them.
- D: queue high-water, worker stack free, internal SRAM and PSRAM low-water,
  latency, 100 mixed sequential requests, leak deltas and three init/shutdown
  cycles.

Timings come from `esp_timer_get_time()` and are printed in microseconds. A
1 ms monitor task samples `activeRequest()` to timestamp the dequeue of each
request, because the service does not expose a start callback.

Timeout is a whole-request wall-clock budget that starts at `submit()`. The
worker subtracts the queue wait before it enters the runtime, so a long wait
shortens generation rather than extending the request. Queue wait, TTFT and
execution are reported separately.

The output ring is bounded at 8 events. The sink never blocks: when the ring is
full it returns false, which the service maps to `kCancelled`. That is the
explicit backpressure contract. The slow-consumer test measures the other
choice, a blocking sink, by showing that a 20 ms delay per token lengthens the
request instead of dropping tokens.

## A. Queue

Four prompts were submitted back to back, then a fifth. `submit_us` is the
absolute submit timestamp; `queue_us` is the wait until the monitor saw the
request own the context; `ttft_us` is the first token after that; `exec_us` is
`onDone()` minus the start.

| Request | Queue wait us | TTFT us | Execution us |
|---:|---:|---:|---:|
| 1 | 312 | 22,574 | 90,487 |
| 2 | 91,490 | 19,073 | 88,145 |
| 3 | 180,462 | 27,016 | 100,966 |
| 4 | 281,473 | 22,451 | 93,682 |

Mean TTFT was 22,779 us and mean execution 93,320 us. The queue wait grows by
roughly one execution per position, which is the expected serial behaviour.
The maximum `submit()` call took 42 us, so submission does not wait for the
worker.

All eight A checks passed: acceptance of 1 to 4, rejection of 5, completion,
tokens, idle drain, FIFO start order with no overlap, and per-id isolation.

## B. Cancellation and timeout

| Case | Result | Observed |
|---|---|---|
| Queued cancel | pass | The running request completed normally. The cancelled request reported `kCancelled` with zero tokens. |
| Prefix after a queued cancel | pass | `prefixReused` stayed above zero, so the active request's context was not cleared. |
| Running cancel | pass | `cancel()` returned true, the request reported `kCancelled`, and the one delivered token was kept. |
| Cancel latency | 3,242 us | `cancel()` to `onDone()`, one forward-pass granularity. |
| State after a running cancel | pass | Model stayed `MODEL`, KV capacity stayed allocated, the service returned idle, `prefixReused` was 0 for the next request and that request succeeded. |
| Expert cache after a running cancel | not exercised | The default model is dense, so the expert cache path is a no-op. The cache is not cleared by the cancel path. |
| Sink returns false | pass | Mapped to `kCancelled`; generation stopped after 3 tokens. |
| Timeout during generation | pass | 40 ms budget, 4 tokens delivered, reported `kTimeout`. |
| Timeout overshoot | 22,065 us | `onDone()` after the deadline, within one forward pass. |
| Prefix after a timeout | pass | `prefixReused` was 0 for the next request, which succeeded. |

The public API has no KV-length accessor, so "KV cache empty" is observed
through `prefixReused == 0` on the next request plus the successful clean
sequence. The KV capacity itself stays allocated, which is why the model does
not reload. The expert cache is not involved on this non-MoE model; the cancel
path only resets the KV sequence and the retained prefix.

## C. Streaming and output

| Case | Result | Observed |
|---|---|---|
| Normal stream | pass | Sink and `onDone()` agreed on the token count, and the text was non-empty. |
| Slow consumer | pass | 12 tokens at 20 ms per token, no token lost. |
| Blocking sink cost | 283,702 us | Fast run 67,545 us; the difference is 18,013 us per token, so a blocking sink stalls the worker. |
| Bounded ring overflow | pass | Ring capacity 8, 9 events stored, 1 consumed, 1 overflow, mapped to `kCancelled`. |
| Cancel during streaming | pass | The running-cancel case (B6 to B8) stopped mid stream, kept the one token already delivered and called `onDone(kCancelled)`. |
| Two streams | pass | Both requests completed and neither sink saw the other request id. |

## D. Resources and reliability

| Metric | Value |
|---|---:|
| Queue high-water | 4 |
| Worker stack free (high-water mark) | 5,756 B of 8,192 B |
| Worker stack peak use | 2,436 B |
| Internal SRAM low-water | 36,620 B |
| PSRAM low-water | 6,727,760 B |
| Rejected submits | 1 |
| Prefix tokens reused before the batch | 39 |

Service statistics before the 100-request batch: submitted 18, completed 13,
cancelled 4, timed out 1, rejected 1, tokens 220.

The mixed run submitted 100 sequential requests: 70 completed, 20 were
cancelled, 10 timed out, and 0 reported another result. The service accepted
all 100 and was idle afterwards. The internal heap delta and the PSRAM delta
were both 0 bytes, so the run did not leak. Three full `end()` and `begin()`
cycles each loaded the model and served a request.

All 51 checks passed, including the four memory and leak checks and the
init/shutdown cycle check.

## Limits

- This is a correctness and resource validation, not a throughput benchmark.
  The model is the small 5-layer fixture, so the absolute latencies are not
  comparable to the published compatibility numbers.
- Energy per token is not measured. The board has no current-sense
  instrumentation in this setup.
- The expert cache path is not exercised because no MoE sidecar was bound.
- One board and one model were used. The run does not claim behaviour across
  SD cards, power modes or other ESP32-S3 modules.
- The 1 ms monitor adds up to 1 ms of sampling error to the start of a request,
  so queue wait, TTFT and execution share that boundary. Their end points come
  from the token callback and `onDone()` and are not sampled.

## Reproduce

```sh
cd /path/to/esp32s3-llm-runtime
arduino-cli compile \
  --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240" \
  --library . examples/serve_validation --output-dir /var/tmp/out-serveval
arduino-cli upload -p /dev/ttyACM0 \
  --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240" \
  --input-dir /var/tmp/out-serveval
python3 tools/capture_gate.py /dev/ttyACM0 921600 logs/hw/serve_validation_2026-11-29.log \
  SERVE_VALIDATION_DONE 600
```

The sketch waits for one serial byte after `SERVE_VALIDATION ready`, which
`capture_gate.py` sends when it opens the port. The run ends at
`SERVE_VALIDATION_DONE`.
