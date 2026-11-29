# v0.6.1: serving defects found on the board

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD or a flash
partition, generates greedy tokens, and reports memory and timing.

**v0.6.1 is a patch release for the serving layer.** The v0.6.0 host gates and
example compiles passed, but the serving path had never run a request on the
board. The first hardware validation found two defects, both fixed here. No
API, container, manifest or inference behaviour changes.

## Defects fixed

### 1. Dual-core attention worker lost its notification target

The first request was dequeued, entered prefill, and stopped at position 0.
The serving worker stayed in `eSuspended` with `prompt=0 gen=0`, no token and
no `onDone()`. Pinning the worker to the caller's core did not change it, so
the fault was below the serving task.

The int8 engine splits attention across a second task. `dc_start()` created
that task on the first forward pass and recorded the calling task as the
completion target. The model loader runs a sanity forward on the task that
calls `loadModel()`, so the target became the loader task. A later forward
from a different task, the serving worker, notified the old handle and then
waited forever for a notification on its own handle.

The worker now refreshes `attn_main` on every pass, remembers the core it was
created on, and recreates the worker if the caller moves to another core. A
same-core caller keeps the existing worker, so the normal path still creates
it once.

### 2. Queue depth admitted one extra request

With `queueDepth = 4`, the first four requests were accepted and the fifth was
also accepted. `submit()` compared `queued_`, the waiting jobs only, with
`capacity_`. The running job had already left `queued_`, so the configured
depth allowed one running job plus `capacity_` waiting jobs.

The limit is now the outstanding count, `queued_ + (runningId_ != 0 ? 1 : 0)`,
and `stats().queueDepth` and `queueHighWater` report the same count. Depth 4 is
one running plus three waiting.

## Board validation

`examples/serve_validation/` drives the service through queue, cancellation,
timeout, streaming, backpressure, ownership and prefix reuse, then runs 100
mixed requests and three init/shutdown cycles.

| Item | Value |
|---|---|
| Board | ESP32-S3, rev v0.2, MAC `3c:dc:75:6f:09:ac`, 16 MB flash, 8 MB octal PSRAM |
| ESP-IDF | 5.4.4, pinned by Arduino Core 3.3.12 |
| arduino-cli | 1.5.1 |
| Model | `/sdcard/models/default.m8`, ctx 512, 5 layers, not MoE |
| Result | 51 checks, 0 failures, `SERVE_VALIDATION pass=1` |

Selected measurements:

| Metric | Value |
|---|---:|
| Queue high-water at depth 4 | 4 |
| `submit()` maximum | 42 us |
| Mean TTFT | 22,779 us |
| Mean execution | 93,320 us |
| Cancel latency | 3,242 us |
| Timeout overshoot | 22,065 us |
| Worker stack free | 5,756 B of 8,192 B |
| Internal SRAM low-water | 36,620 B |
| PSRAM low-water | 6,727,760 B |
| 100 mixed requests | 70 ok, 20 cancelled, 10 timed out, 0 other |
| Heap and PSRAM delta after 100 requests | 0 B and 0 B |

After a running cancel the model stays loaded, the KV capacity stays
allocated, the retained prefix is cleared (`prefixReused == 0` on the next
request), the service returns idle and the next request succeeds. The expert
cache is not exercised because the default model is not MoE.

The raw capture is `logs/hw/serve_validation_2026-11-29.log`. The failed
pre-fix capture is `logs/hw/serve_validation_2026-11-29_pre_fix.log`. The
method, the full tables and the limits are in
`docs/SERVING-HARDWARE-VALIDATION.md`.

## Evidence

| Gate | Result |
|---|---|
| `make check-version` | pass at 0.6.1 |
| `make check-serving` | pass, 5 model bits, 3 serving bits, fake backend |
| `serve_validation` compile | pass, ESP32-S3 PSRAM FQBN, no new warnings |
| `arduino-lint --library-manager submit --compliance specification` | 0 errors, 1 warning (LP015, spaces in the name) |
| Board run | 51 checks, 0 failures |
| Provenance | `SOURCES.sha256` and `provenance/core-vs-798a075.patch` regenerated for the `llm.c` and `llm.h` change |

## Correctness

The inference arithmetic is unchanged. The frozen reference ids still hold:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model still produces `410,459,423,423,412,300,419,261` for
`"Ben has a blue flower."`.

## Version numbers

| Number | Value |
|---|---|
| Container format | `m8` version 1 |
| Manifest schema | `manifest_version` 1 |
| Runtime API | 0.6.1 |

`src/rt_version.h`, `library.properties` and `library.json` agree, and
`check-version` enforces it.

## Upgrade notes

- Replace v0.6.0 with v0.6.1 for any use of `LlmService` on hardware. v0.6.0
  can accept a serving request and never finish it.
- Code that relied on `queueDepth` meaning waiting jobs only must expect one
  fewer waiting slot. The documented meaning is now every outstanding request,
  including the running one.
- The direct `generate()` path is unchanged. The fix is in the shared attention
  worker and applies to it as well when the caller changes tasks.
- No container, manifest or public API change. No rebuild of models or
  sidecars is needed.

## Known limitations

- No batching and no second context. Multi-request fairness is FIFO only.
- A queued job that is cancelled keeps its slot until it reaches the head.
- The expert cache path was not exercised because no MoE sidecar was bound.
- Energy per token is still not measured. The board has no current-sense
  instrumentation in this setup.
- One board and one model were used. The run does not claim behaviour across
  SD cards, power modes or other ESP32-S3 modules.
- This is a correctness and resource validation, not a throughput benchmark.

## Licensing

The runtime is GPL-3.0-only. The committed model bundle records its own
licences: CC0-1.0 for the weights and manifest metadata, MIT for the embedded
tokenizer. The runtime licence does not grant redistribution rights for weights
or tokenizer assets.
