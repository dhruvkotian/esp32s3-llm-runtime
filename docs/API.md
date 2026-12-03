# Public API

Status: **v0.5.0 Stage 1, public API review and freeze.** This document is the
contract for application code. It covers the supported surface, the
compatibility policy, the lifecycle guarantees and the memory ownership rules.

The API is source-compatible for the 0.x line. A breaking change needs a minor
version bump, a migration note in `CHANGELOG.md` and a note in the release
notes. After v1.0.0 a breaking change needs a major version bump.

## Scope

Layer 3 application code includes `LlmRuntime.h`. The supported public surface
is:

| Header | Role |
|---|---|
| `src/LlmRuntime.h` | Layer 2 Arduino runtime and every type an application needs |
| `src/LlmBackend.h` | v0.6.0 serving contract; no Arduino or engine headers |
| `src/LlmService.h` | v0.6.0 Arduino single-worker backend; includes `LlmRuntime.h` |
| `src/rt_errors.h` | Stable negative error codes shared by both layers |

The Layer 1 headers `rt_core.h`, `rt_manifest.h`, `rt_plan.h` and
`rt_envelope.h` are advanced and internal. They are available for tests and
for a non-Arduino port, but they are not the application contract and may
change without a runtime minor bump. An application that includes them owns
that risk.

`src/core/` is engine internals. Nothing there is public.

## Three version numbers

They move independently:

| Version | Where | Bumped when |
|---|---|---|
| Container format | `container.version`, `.m8` header | The bytes on disk change incompatibly |
| Manifest schema | `manifest_version` | The manifest schema changes incompatibly |
| Runtime API | `library.properties`, `src/rt_version.h` | The public headers change |

`runtime_min` is a constraint that references the runtime API version, not a
fourth version stream. A runtime older than `runtime_min`, or one that does not
understand a newer container or schema, refuses the model with
`RT_ERR_RUNTIME_TOO_OLD`.

## API tiers

### Core API

This is the simple Arduino API. A first sketch should need nothing else.

| Method | Purpose | Since |
|---|---|---|
| `begin()` | Start with the default configuration | v0.5.0 |
| `begin(const Config &)` | Start with an explicit configuration | v0.1.0 |
| `inspectModel(path, out, verifyHash)` | Check a model without loading it | v0.2.0 |
| `findModel(dir, id, out)` | Discover a model by manifest id | v0.2.0 |
| `loadModelById(dir, id)` | Inspect, load and bind by manifest id | v0.2.0 |
| `loadModel(path)` | Load a container, or the configured default | v0.1.0 |
| `bindMoe(path)` | Bind an `MOE1` sidecar | v0.2.0 |
| `generate(prompt, maxTokens, cb, user)` | Generate text with a token limit | v0.5.0 |
| `generate(prompt, opt, cb, user)` | Generate text with full options | v0.1.0 |
| `generateTokens(ids, count, maxTokens, cb, user)` | Generate from token ids | v0.5.0 |
| `generateTokens(ids, count, opt, cb, user)` | Generate from ids with full options | v0.3.0 |
| `resetContext()` | Clear the sequence without unloading | v0.3.0 |
| `requiredMemory(model, config)` | Plan before allocating | v0.4.0 |
| `stats()` | Read the last call's timing and heap figures | v0.1.0 |
| `lastError()` | Read the last error code | v0.1.0 |
| `lastErrorString()` | Read the last error message | v0.1.0 |
| `state()` | Read the lifecycle state | v0.1.0 |
| `contextLength()` | Read the effective context | v0.4.0 |
| `capabilities()` | Read what the current model and build can do | v0.6.0 |
| `end()` | Release the model and owned resources | v0.1.0 |

### Advanced API

These calls are supported and stable, but a first application does not need
them. They expose the storage backend, the expert cache, the router and the
attention worker.

| Method | Purpose | Since |
|---|---|---|
| `bindMoePartition(label, mapped)` | Bind a sidecar from a flash partition | v0.4.0 |
| `rebindMoe(source, policy, bytes, mask, path)` | Change the expert source without reloading the model | v0.4.0 |
| `setTopK(k)` | Select the router width | v0.2.0 |
| `setAccess(mode)` | Select access mode 1 or 2 | v0.2.0 |
| `expertCount()` | Read the bound expert count | v0.2.0 |
| `setMoeCache(policy, bytes, mask)` | Resize the streamed hot set | v0.4.0 |
| `setLayerEnabled(layer, on)` | Toggle one MoE layer | v0.3.0 |
| `layerEnabled(layer)` | Read one layer's gate | v0.3.0 |
| `moeStats(out)` | Copy the expert-cache counters | v0.2.0 |
| `setWorkerCore(core)` | Override attention-worker affinity | v0.1.0 |
| `workerCore()` | Read the configured affinity policy | v0.1.0 |
| `kvBytes()` | Read the exact KV byte breakdown | v0.4.0 |

### Diagnostic API

| Method | Purpose |
|---|---|
| `dotS8Backend()` | Name the selected int8 dot-product backend |

`dotS8Backend()` is a compile-time constant. It is useful in a bug report and
in a capture header, not in application logic.

### Serving backend interface

`src/LlmBackend.h` is the v0.6.0 contract for an application that submits work
rather than calling `generate()` directly. It defines `llm::Backend`,
`llm::Request`, `llm::TokenSink`, `llm::Result`, `llm::Capabilities` and
`llm::ServiceStats` in namespace `llm`, and includes no Arduino, FreeRTOS or
engine header. An adapter implements `Backend`; a consumer such as ParoClaw
includes only this header.

`LlmRuntime::capabilities()` reports the feature bits for the loaded model, so
a caller can feature-detect before it submits. The first five match `RT_FEAT_*`
in `src/rt_manifest.h`. The serving bits (`kFeatureCancel`, `kFeatureTimeout`,
`kFeatureQueue`) are added by `LlmService`, not by the direct runtime, so the
direct path does not claim them. Do not infer a capability from the header's
presence.

`LlmService` is the Arduino implementation of the contract: one pinned worker
task, a bounded FIFO and one active context. See `docs/SERVING.md` for the
queue, cancellation, timeout and ownership rules.

The interface is source-compatible for the 0.x line. It may gain methods in a
minor release; a pure-virtual addition that breaks an existing implementation
is treated as a breaking change and gets a migration note.

## Configuration tiers

`Config` has a small core and an advanced tail. The defaults are the published
configuration.

### Core fields

| Field | Default | Meaning |
|---|---|---|
| `modelPath` | `nullptr` | Default container, or the search under `/sdcard/models` |
| `moePath` | `nullptr` | Default sidecar for `bindMoe()` |
| `topK` | `1` | Router width, 1 to the expert count |
| `contextLength` | `0` | `0` uses the model's own context |
| `mountSd` | `true` | Mount the card during `begin()` |
| `requirePsram` | `true` | Refuse to start without PSRAM |
| `verbose` | `true` | Print lifecycle lines to `Serial` |

### Advanced fields

| Field | Default | Meaning |
|---|---|---|
| `accessMode` | `1` | 1 arena copy, 2 direct PSRAM |
| `moeSource` | `0` | 0 resident, 1 streamed |
| `moePolicy` | `0` | 0 disabled, 1 LRU, 2 order-aware, 3 static |
| `moeCacheBytes` | `0` | Streamed hot set, 0 means two blocks |
| `moeStaticMask` | `0` | Policy 3: bit `e` pins expert `e` |
| `workerCore` | `-1` | `-1` opposite caller, `-2` caller, 0 or 1 pinned |
| `sdCmd`, `sdClk`, `sdD0` | 38, 39, 40 | SDMMC pins |
| `sdFreqKhz` | `40000` | SDMMC clock |
| `stackFloor` | `2236` | Minimum free stack, from the Stage 1 measurement |
| `reserveInternal` | `0` | Optional internal headroom after the load |
| `reservePsram` | `0` | Optional PSRAM headroom after the load |

`begin()` validates the configuration. `topK` below 1, an unknown access mode,
source or policy, a policy on the resident source, and a missing required PSRAM
all return `false` with a named error.

## Data types

| Type | Returned by | Notes |
|---|---|---|
| `Config` | caller | Copied by value at `begin()`, strings are borrowed |
| `GenerateOptions` | caller | `maxTokens` is required; `greedy` must be true |
| `ModelInfo` | `inspectModel`, `findModel` | Fixed buffers, truncated on overflow |
| `MemoryRequirements` | `requiredMemory` | Returned by value |
| `Stats` | `stats()` | Reference, valid until the next mutating call |
| `MoeStats` | `moeStats()` | Copied into the caller's struct |
| `KvBytes` | `kvBytes()` | Returned by value |
| `State` | `state()` | `UNINIT`, `READY`, `MODEL` or `MOE` |
| `TokenCallback` | caller | Called synchronously, `piece` is temporary |

### `GenerateOptions`

```cpp
struct GenerateOptions {
  int maxTokens = 0;         // required, clamped to ctx - prompt
  bool greedy = true;        // the only supported mode
  float temperature = 1.0f;  // reserved, ignored
  int topP = 0;              // reserved, ignored
  uint32_t seed = 1;         // reserved, ignored
};
```

Greedy decoding is the only reproducible mode. `greedy = false` returns
`RT_ERR_UNSUPPORTED` before the prompt is forwarded. The sampling fields are
reserved so a later release can add sampling without changing the struct
layout. They are not silently used.

### `ModelInfo` buffers

| Field | Bytes | Overflow |
|---|---:|---|
| `id` | 33 | Truncated |
| `name` | 49 | Truncated |
| `path` | 128 | Truncated |
| `moePath` | 128 | Truncated |
| `licenseWeights` | 49 | Truncated |
| `unsupportedReason` | 96 | Truncated |

`ModelInfo::supported` is an envelope verdict, not a corruption verdict. A
structurally valid model outside this build's envelope has `supported = false`
and a reason. `ModelInfo::verified` is true only when the caller asked for the
whole-file hash and it matched.

Integrity and authenticity are separate. A SHA-256 answers "is this the file I
expect". It does not answer "who produced it". The runtime has no signature
check and does not claim one.

## Lifecycle

```
UNINIT --begin()--> READY --loadModel()--> MODEL --bindMoe()--> MOE
   ^                  |                    |                    |
   |                  |                    +--bindMoe()-------> MOE
   |                  +--end()------------> UNINIT
   +--end() (no-op)
```

`end()` from `MODEL` or `MOE` also returns to `UNINIT`. A `loadModel()` from
`MOE` returns to `MODEL`, because the sidecar belongs to the previous model.

### Guarantees

1. `begin()` is idempotent. Calling it again while initialized returns `true`
   and does not apply the new configuration. Call `end()` first to reconfigure.
2. A first `begin()` failure leaves the state `UNINIT`.
3. `loadModel()` is atomic. It inspects, plans and stages the candidate before
   it frees the running model. A failure leaves the previous model usable.
4. The only load failure that loses the running model is `RT_ERR_ROLLBACK`. The
   context is then empty and the caller must reload.
5. A `bindMoe()` failure leaves the dense model usable. Binding is
   all-or-nothing: if the sidecar cannot be staged, the requested `topK` or
   access mode is rejected, or the combined resident set fails the memory plan,
   the new sidecar is dropped rather than left half configured. A previously
   bound sidecar is not restored; the model is dense after a failed rebind.
6. `inspectModel()`, `findModel()` and `requiredMemory()` do not change the
   loaded model or the lifecycle state.
7. A failed `generate()` or `generateTokens()` leaves the model loaded. After
   `RT_ERR_CANCELLED` or `RT_ERR_TIMEOUT` the runtime has already cleared the
   KV cache and the retained prefix. A failed prefill or decode forward also
   clears them, because a partially written position is never published. For
   an argument error before the first forward, the context is unchanged. When
   in doubt, call `resetContext()` before the next sequence.
8. `resetContext()` clears the KV cache, the expert hot set and the retained
   prefix. It does not unload the model.
9. `end()` is idempotent. It frees the model and unmounts the card only if this
   runtime mounted it.
10. `state()` is the only lifecycle authority. Do not infer it from a boolean
    return alone.

### Threading

The public API is not thread-safe and not reentrant. Call every method from one
task, normally the Arduino `loopTask`. `generate()` blocks until it returns.
The token callback runs on the calling task. The internal attention worker is
created and joined inside the core and is not exposed.

The one exception is `GenerateOptions::cancelFlag`. The caller may set it from
another task or an ISR; the runtime only reads it, at the checkpoints described
below. Do not call any other method while a generation runs.

## Error model

A call that can fail returns `false` or a negative `int`. `lastError()` returns
the matching `RT_ERR_*` code and `lastErrorString()` returns a printable
message. A successful call clears the previous error.

| Code | Value | Meaning |
|---|---:|---|
| `RT_OK` | 0 | Success |
| `RT_ERR_NOT_READY` | -100 | No model, or `begin()` not called |
| `RT_ERR_ARG` | -101 | Invalid argument |
| `RT_ERR_UNSUPPORTED` | -102 | Valid request this build does not support |
| `RT_ERR_NO_PSRAM` | -103 | PSRAM is required and absent |
| `RT_ERR_NO_MODEL` | -104 | No model is loaded |
| `RT_ERR_NO_MEMORY` | -105 | Allocation failed |
| `RT_ERR_CORRUPT` | -106 | Structurally invalid model |
| `RT_ERR_RUNTIME_TOO_OLD` | -107 | Model needs a newer runtime |
| `RT_ERR_MANIFEST` | -108 | Missing or malformed manifest |
| `RT_ERR_INTEGRITY` | -109 | SHA-256 mismatch |
| `RT_ERR_NOTFOUND` | -110 | No model with that id |
| `RT_ERR_ROLLBACK` | -111 | Failed switch could not restore the old model |
| `RT_ERR_PLAN_INTERNAL` | -112 | Internal SRAM cannot hold the model |
| `RT_ERR_PLAN_PSRAM` | -113 | PSRAM cannot hold the model |
| `RT_ERR_PLAN_FRAGMENTED` | -114 | Total free is enough, no block is large enough |
| `RT_ERR_PLAN_SWITCH` | -115 | The switch peak does not fit |
| `RT_ERR_CTX` | -116 | Prompt or generation does not fit the context |
| `RT_ERR_CANCELLED` | -117 | `cancelFlag` was set; context cleared, model kept |
| `RT_ERR_TIMEOUT` | -118 | `timeoutMs` expired; context cleared, model kept |

`generate()` and `generateTokens()` return the number of tokens produced, which
is zero or positive, or a negative code. A callback that returns `false` stops
generation and the token that triggered the stop is counted.

### Cancellation and timeouts

`GenerateOptions` carries two v0.6.0 fields:

| Field | Meaning |
|---|---|
| `const volatile bool *cancelFlag` | Non-null and true stops the call with `RT_ERR_CANCELLED` |
| `uint32_t timeoutMs` | Whole-call budget, prefill included; 0 means none |

Both are polled at three points: inside tokenization (between characters and
during each merge round), before each prompt forward, and before each generated
token. The worst-case latency after the flag is set or the budget expires is
therefore one forward pass, not one token, and a long prompt no longer delays
cancellation until encoding finishes. A single forward is still not
interruptible. That is the prefill granularity the serving layer documents to
its callers.

When either stops a call, the runtime clears the KV cache and the retained
prefix, leaves the model loaded, records the partial statistics, and returns
the negative code. The next call starts a clean sequence. If both conditions
are true, cancellation wins.

A token callback returning `false` is a normal stop, not `RT_ERR_CANCELLED`:
the call returns the number produced. The serving layer maps a sink cancel to
`llm::Result::kCancelled` on its own.

The predicate is `rt_serve_stop()` in `src/rt_serve.h`, a pure function shared
by the direct path and the serving worker and covered by
`make check-serving`.

## Memory ownership

- `Config` is copied by value, but its `const char *` fields are borrowed, not
  deep-copied. Keep `modelPath` alive until the `loadModel()` call that reads
  it, and `moePath` until the `bindMoe()` call that reads it.
- `ModelInfo` owns its fixed buffers. The strings are valid until the struct is
  reused or destroyed.
- `stats()` returns a reference into the runtime. It is valid until the next
  mutating call or `end()`. Copy the values you need to keep.
- `requiredMemory()` allocates nothing. It uses the live heap snapshot and the
  model metadata.
- `inspectModel()` allocates scratch for the header, tokenizer and manifest,
  then frees it. It never allocates the inference working set.
- The `piece` pointer passed to a token callback is valid only for that call.
  Copy it if you need to keep it.
- The API does not throw. Allocation failure returns `false` or a negative
  `RT_ERR_*` code.

## Model and storage contract

- Container: `.m8` format version 1.
- Manifest: schema version 1, strict parser, SHA-256 optional but explicit.
- Sidecar: `MOE1` version 1 or 2 for resident mode, version 3 for streamed
  mode with per-expert CRC.
- Geometry: the documented envelope in `docs/ENVELOPE.md`. A model outside it
  is refused before allocation.
- Quantisation: INT8 weights. INT8 KV for `head_size` 8, 16 or 32, otherwise fp32 KV.
- Storage: SD is the default. Raw flash partition reads and a read-only mapping
  are the card-less backends.
- There is no arbitrary Hugging Face support. Conversion targets the existing
  `.m8` and `MOE1` contract.

## Compatibility policy

- The runtime API follows semantic versioning. During 0.x a breaking change is
  allowed, but it gets a minor bump and a migration note.
- Additive changes are minor. A new method, a new field at the end of a struct,
  or a new default that preserves existing behavior is additive.
- A breaking change removes or renames a core method, changes a default that
  existing code relies on, or changes the meaning of an error code. It gets a
  minor bump during 0.x and a major bump after v1.0.0.
- Deprecation: mark the declaration `[[deprecated("use X")]]`, keep it for at
  least one minor release, and document the replacement in `CHANGELOG.md`.
- Source compatibility is the promise. Binary compatibility across builds is
  not, because Arduino rebuilds the library from source.
- The container format and the manifest schema have their own versions. A
  runtime refuses a newer one with `RT_ERR_RUNTIME_TOO_OLD`.
- Every core method has a compile-tested example or a CI build.

## Stage 1 review decisions

1. Layer 2 `LlmRuntime` is the public API. Layer 1 `rt_core` stays advanced.
2. The core tier is the simple Arduino API. Storage backends, expert cache,
   router and affinity are advanced.
3. Greedy decoding stays the only supported mode. The sampling fields remain
   reserved and ignored; `greedy = false` is an explicit error, not a silent
   fallback.
4. The error model stays `bool` or negative `int` plus `lastError()`. No
   exceptions and no RTTI.
5. `begin()` and `generate()` gain default-argument overloads so a first sketch
   does not construct `Config` or `GenerateOptions` by hand.
6. `Config` strings stay borrowed. The lifetime rule is documented instead of
   adding hidden allocation to `begin()`.
7. The direct API is single-task. Concurrency lives in the v0.6.0 serving layer
   (`LlmService`), which owns one worker and one context.
8. Conversion and deployment tooling will target this frozen surface. No
   arbitrary architecture support is implied.
9. The model contract is `.m8` version 1, manifest schema 1 and `MOE1` version
   1 to 3. Those versions are independent of the runtime version.
10. The freeze applies to the 0.x line. A future breaking change still gets a
    migration path.

## Compile-tested examples

| Example | Surface | CI |
|---|---|---|
| `examples/minimal_generate/` | Core only: `begin()`, `loadModel()`, `generate()`, `end()` | Arduino matrix |
| `examples/companion_probe/` | Core plus affinity and statistics | Arduino matrix |
| `examples/model_switch_test/` | Inspection, integrity, atomic switch | Arduino matrix |
| `examples/mem_plan/` | `requiredMemory()`, refusal, switch peak | Arduino matrix |
| `examples/moe_generalisation/` | Advanced router and layer controls | Arduino matrix |
| `examples/storage_bench/` | Advanced storage backends | Arduino matrix |
| `examples/no_psram_bench/` | Core with `requirePsram = false` | Arduino no-PSRAM job |
| `examples/kv_bench/` | `kvBytes()`, context and prefix reuse | Arduino matrix |
| `examples/energy_bench/` | Timing windows | Arduino matrix |
| `examples/serve_demo/` | `LlmService`: queue, cancel, timeout, stats | Arduino matrix |

## Not frozen

- The Stage 2 `model_tool.py` command line and file layout.
- The Stage 4 benchmark JSON schema.
- The internal Layer 1 headers.
- Any feature marked experimental in its header comment.
- The exact set of serving bits and counters. `llm::Backend` may gain methods
  in a minor release; a pure-virtual addition that breaks an implementation is
  treated as a breaking change.

## Migration from v0.5.0

There are no breaking changes. `capabilities()`, `cancelFlag` and `timeoutMs`
are additive, and the direct `generate()` path keeps its v0.5.0 behaviour.
`RT_ERR_CANCELLED` and `RT_ERR_TIMEOUT` are appended after `RT_ERR_CTX`, so
existing codes keep their values. A new application can include `LlmService.h`
for the queue or `LlmBackend.h` for the contract alone.

## Migration from v0.4.0

There are no breaking changes. `begin()` and the `generate()` overloads are
additive. Existing code that constructs `Config` and `GenerateOptions`
explicitly keeps working unchanged.
