# ESP32-S3 LLM Runtime

[![CI](https://github.com/dhruvkotian/esp32s3-llm-runtime/actions/workflows/ci.yml/badge.svg)](https://github.com/dhruvkotian/esp32s3-llm-runtime/actions/workflows/ci.yml)

A model-driven int8 transformer runtime for the ESP32-S3, packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

Status: **v0.6.1: serving layer and ParoClaw integration.** An application can
still call the runtime directly, or submit requests through a backend contract
with streaming, cancellation, timeouts, capabilities and a single-worker
queue. The engine, the v0.1.0 reference ids and the published throughput are
unchanged. v0.6.1 fixes the dual-core attention worker and the queue depth
found by the board validation. See [`CHANGELOG.md`](CHANGELOG.md),
[`docs/RELEASE_NOTES_v0.6.1.md`](docs/RELEASE_NOTES_v0.6.1.md),
[`docs/SERVING.md`](docs/SERVING.md) and [`docs/API.md`](docs/API.md).

Start at [`docs/INSTALL.md`](docs/INSTALL.md) and
[`docs/TUTORIAL.md`](docs/TUTORIAL.md).

Every measured configuration is recorded in
[`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md).

## Layering

```
Layer 3  ParoClaw / companion        chat, tools, memory, WiFi
              |  LlmBackend.h or LlmService.h
Layer 2  LlmRuntime / LlmService      board, SD, generation loop, queue, stats
              |  rt_core.h
Layer 1  rt_core + src/core          validated engine, no Arduino.h
              |  rt_platform.h
Platform  ESP-IDF (now) / host (later)
```

Rules:

- Layer 1 has no `Arduino.h`, `WiFi.h`, `HTTPClient.h`, `LittleFS.h` or
  `ParoClaw.h`, and contains all transformer arithmetic. Platform services go
  through `rt_platform.h`.
- Layer 2 contains no matrix multiply, attention, RoPE, KV-cache or router
  code. It calls the facade.
- Layer 3 includes `LlmRuntime.h` for direct calls, or `LlmService.h` for the
  queue. The serving contract `LlmBackend.h` has no Arduino header, so a
  non-device backend can implement it. The engine types stay behind a PIMPL.

## Lineage

The arrows are provenance and development lineage, not runtime dependencies:

```
esp32s3-int8-transformer   experiments, paper, frozen runs and golden logits
        |  published as
esp32s3-inference          firmware, tags, DOI; the core is taken from 798a075
        |  extracted behind rt_platform, arithmetic unchanged
esp32s3-llm-runtime        this repository
        +--> Arduino applications
        +--> ParoClaw
        +--> AI companion
```

At runtime the library depends on the Arduino/ESP-IDF core and nothing else.
It does not link, include or call `esp32s3-inference`; the base commit is a
provenance record (`provenance/`), not a dependency.

## Layout

| Path | Role |
|---|---|
| `src/core/` | engine based on `798a075`, adapted to the platform boundary |
| `src/platform/` | `rt_platform.h` and the ESP-IDF backend |
| `src/rt_core.h`, `src/rt_core.c` | Layer 1 facade and lifecycle |
| `src/rt_manifest.h`, `src/rt_manifest.c` | manifest parser, inspect and id lookup |
| `src/rt_envelope.h`, `src/rt_envelope.c` | the documented shape envelope |
| `src/rt_version.h` | the runtime API version, checked against `library.properties` |
| `src/LlmRuntime.h`, `src/LlmRuntime.cpp` | Layer 2 Arduino adapter |
| `models/` | the committed second model and its manifest |
| `tools/m8_manifest.py` | generate or check a manifest from a container |
| `tools/gen_corpus.py`, `tools/train_tiny.py`, `tools/pack_m8.py` | corpus, training and packing for the second model |
| `tools/sd_install.py`, `examples/sd_install/` | serial-to-SD installer |
| `docs/MANIFEST.md` | the manifest contract |
| `docs/ENVELOPE.md` | the supported shape envelope and kernel guards |
| `docs/MOE.md` | the MoE sidecar, routing, masks and cache statistics |
| `docs/MEMORY-BENCHMARKS.md` | v0.4.0 Stage 1: internal SRAM, PSRAM, SD and mapped flash measurements |
| `docs/MEMORY-PLANNER.md` | v0.4.0 Stage 2: the pre-allocation memory plan and its board checks |
| `docs/KV-CACHE.md` | v0.4.0 Stage 3: the KV-cache manager, its buffers and lifecycle |
| `docs/KV-BENCH.md` | v0.4.0 Stage 3E: KV memory, prefill, decode and prefix reuse on the board |
| `docs/EXPERT-CACHE.md` | v0.4.0 Stage 4: expert-cache audit and the streamed hot set |
| `docs/STORAGE-BACKEND-COMPARISON.md` | v0.4.0 Stage 5: SD, partition reads and mapped flash for the expert loader |
| `docs/NO-PSRAM.md` | v0.4.0 Stage 6: the no-PSRAM build, allocator fallback and planner retier |
| `docs/ENERGY.md` | v0.4.0 Stage 6: the energy harness, timing capture and the missing-instrument blocker |
| `docs/API.md` | v0.5.0 Stage 1: public API tiers, compatibility policy and lifecycle contract |
| `docs/SERVING.md` | v0.6.0: backend contract, one-worker queue, cancellation and ownership |
| `docs/SERVING-HARDWARE-VALIDATION.md` | v0.6.1: board acceptance for queue, cancel, timeout, streaming and resources |
| `docs/INSTALL.md` | v0.5.0 Stage 6: install, board settings, SD layout and the error codes |
| `docs/TUTORIAL.md` | v0.5.0 Stage 6: first generation, ids, planning, context, MoE and benchmarking |
| `docs/CONVERSION.md` | v0.5.0 Stage 6: checkpoint and container conversion, verify, deploy |
| `docs/SUPPORTED-MODELS.md` | v0.5.0 Stage 6: generated envelope and tested-model table |
| `docs/HARDWARE.md` | v0.5.0 Stage 6: board, memory budget, SD, flash partition and no-PSRAM |
| `docs/BENCHMARKING.md` | v0.5.0 Stage 6: capture, report schema, validation and reproduction |
| `docs/DISTRIBUTION.md` | v0.5.0 Stage 6: archive, Library Manager, PlatformIO and licences |
| `docs/ALLOCATIONS.md` | every runtime allocation, with its expression, tier and lifetime |
| `docs/MODEL2.md` | the second model: corpus, training, hashes, evidence |
| `docs/FUZZING.md` | parser fuzzing targets and campaigns |
| `examples/companion_probe/` | hardware regression: load, top-1, top-2, ids |
| `examples/moe_generalisation/` | hardware regression: top-k, per-layer mask, MoE stats |
| `examples/mem_bench/` | hardware benchmark: memory phases, SD and mapped flash |
| `examples/mem_plan/` | hardware acceptance: requiredMemory, refusals, switch peak, no leak |
| `examples/kv_bench/` | hardware benchmark: KV bytes, prefill, decode and prefix reuse |
| `examples/storage_bench/` | hardware comparison: SD, partition reads and mapped flash |
| `examples/no_psram_bench/` | hardware acceptance: no-PSRAM build, small model, named refusal |
| `examples/energy_bench/` | hardware harness: timestamped idle, prefill and decode windows |
| `examples/minimal_generate/` | smallest core-API sketch: begin, load, generate, end |
| `examples/model_switch_test/` | hardware acceptance: discovery, integrity, switching, rollback |
| `tools/bench_summary.py` | summarise a `mem_bench` capture (median, p95, worst) |
| `tools/model_tool.py` | v0.5.0: convert, inspect, verify, deploy and benchmark |
| `tools/bench_report.py` | v0.5.0: raw capture to validated schema v1 JSON report |
| `tools/gen_compat_table.py` | v0.5.0: generate `docs/SUPPORTED-MODELS.md` from its sources |
| `tools/release_archive.py` | v0.5.0: reproducible release archive and checksum check |
| `tools/capture_gate.py` | start a gated benchmark and capture the raw UART log |
| `host/` | x86-64 build of the same core with a POSIX platform backend |
| `host/atomicity_test.c` | failure-injection harness for the load/rollback contract |
| `host/untrusted_probe.c` | deterministic malformed-input suite under ASan/UBSan |
| `fuzz/` | libFuzzer targets for the manifest, `.m8` and tokenizer parsers |
| `SOURCES.base.sha256` | hashes of the original `798a075` copies |
| `SOURCES.sha256` | hashes of the current core files |
| `provenance/` | the core diff and provenance notes |

The engine is based on the published-config sources at `esp32s3-inference`
commit `798a07570498ab69adb54d3755ef13ebd32dfbba`: `BENCH_MODE 0`,
`MOE_ACCESS_MODE 1`, `EXPERT_ACCESS_BENCH 0`, `HOT_POS 16`, `KV_INT8 1`,
`DUAL_CORE 1`, `DMA_PREFETCH 0`. Phase 1 replaced direct ESP-IDF calls with
`rt_platform`; the arithmetic is unchanged. `provenance/core-vs-798a075.patch`
records every change, `SOURCES.base.sha256` records the originals, and applying
the patch to the base reproduces the current files exactly.

## API

```cpp
#include <LlmRuntime.h>

LlmRuntime rt;

LlmRuntime::Config cfg;
cfg.moePath = "/sdcard/models/moe.bin";
cfg.topK = 1;
cfg.accessMode = 1;
cfg.workerCore = -1;     // auto: the core the loop task is not on

rt.begin(cfg);
rt.loadModel();          // default search under /sdcard/models
rt.bindMoe();

LlmRuntime::GenerateOptions opt;
opt.maxTokens = 24;
opt.greedy = true;

rt.generate("Once upon a time", opt, [](void *, int, const char *) {
  return true;           // false stops early
}, nullptr);

const LlmRuntime::Stats &s = rt.stats();
rt.end();
```

`generateTokens()` feeds prompt ids directly and is the regression hook.
`generate()` encodes text, runs the prompt, then generates greedily.

### Model manifest

A model is a `.m8` container plus an optional `<base>.manifest.json`. The
manifest is the compatibility contract: it names the model, states which
runtime can load it, describes the config and sidecar, records exact KV memory,
declares features, and separates the runtime, weights and tokenizer licences.
See [`docs/MANIFEST.md`](docs/MANIFEST.md).

```cpp
LlmRuntime::ModelInfo info;
rt.inspectModel("/sdcard/models/stories260k-q8.m8", &info);  // no load
// info.id, info.dim, info.hasMoe, info.verified, info.licenseWeights, ...

rt.loadModelById("/sdcard/models", "stories260k-q8");        // inspect, load, bind
```

`inspectModel()` reads the 4 KiB header, the embedded tokenizer and the
manifest, never the inference working set. `verifyHash=true` additionally
hashes the whole container and sidecar. `loadModelById()` inspects before
loading, so an incompatible or corrupt model never replaces a running one.

A model without a manifest still loads and inspects; `ModelInfo::manifest` is
then false.

### Shape envelope

A container can be valid and still be a shape this build does not run. The
runtime documents and enforces that envelope, so an unsupported model is
refused before the live one is touched. See
[`docs/ENVELOPE.md`](docs/ENVELOPE.md).

```cpp
LlmRuntime::ModelInfo info;
rt.inspectModel(path, &info);
if (!info.supported) {
  // info.unsupportedReason, for example "layers outside 1..32"
}

char why[96];
if (rt_shape_check(dim, hidden, layers, heads, kv_heads, vocab, seq, ctx,
                   why, sizeof(why)) != RT_OK) {
  // why names the violated rule
}
```

The envelope covers `dim`, `hidden`, `layers`, `heads`, `kv_heads`, `vocab`,
`seq` and `ctx`. It does not replace the manifest checks for `runtime_min`,
features or licences, and it does not promise that a supported shape fits in
memory on a particular board.

### Mixture of experts

A `MOE1` sidecar supplies alternative FFN weights and can carry up to 8
experts. Version 2 adds a per-layer mask, so a model can mix MoE and dense
layers, and the router can select any `k` from 1 to the expert count. Version 3
adds a per-expert CRC-32 and enables a streamed source: only the header and
router stay mapped, and whole expert blocks are fetched into a bounded PSRAM
hot set on demand. The default is the fully resident sidecar from v0.3.0. Ties
are broken by expert id, so the same inputs always route the same way. See
[`docs/MOE.md`](docs/MOE.md).

```cpp
// Streamed source with an LRU hot set of two expert blocks.
LlmRuntime::Config cfg;
cfg.moeSource = 1;                // 0 resident (default), 1 streamed
cfg.moePolicy = 1;                // 0 disabled, 1 LRU, 2 order-aware, 3 static
cfg.moeCacheBytes = 0;            // 0 = two blocks
rt.begin(cfg);
rt.loadModel();

rt.setTopK(2);                    // 1..rt.expertCount()
rt.setLayerEnabled(0, false);     // layer 0 keeps the dense FFN
bool on = rt.layerEnabled(0);

LlmRuntime::MoeStats ms;
if (rt.moeStats(&ms)) {
  // ms.hitRate, ms.cacheHits, ms.cacheMisses, ms.cacheEvictions,
  // ms.cacheBytesRead, ms.expertFetches
}
```

`MoeStats` reports requests, hits, misses, evictions and occupancy, and in
streamed mode the PSRAM hot-set counters and storage-read time. Prefetching is
deliberately not implemented. On stories260k with a 4-expert sidecar, four
slots hold the whole set and reach 121.81 tok/s against 122.18 resident, while
two slots thrash at 2.65 to 2.76 tok/s because each 174,560 B block costs about
50 ms to read from SD. `rebindMoe()` swaps the source, policy and capacity
without reloading the model. See
[`docs/EXPERT-CACHE.md`](docs/EXPERT-CACHE.md).

`setWorkerCore(0 | 1 | -1 | -2)` moves the attention worker between cores
between calls; `workerCore()` reports the policy. `dotS8Backend()` reports the
compiled dot-product backend.

State machine: `UNINIT -> READY -> MODEL -> MOE`. `loadModel()` may be called
from `READY` or `MODEL`; `bindMoe()` requires `MODEL`; `end()` is safe in any
state. A failed `bindMoe()` leaves the model usable.

## Build

```bash
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"

arduino-cli compile --fqbn "$FQBN" \
  --library . examples/companion_probe --output-dir build

arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir build examples/companion_probe
```

Capture:

```bash
python3 ../esp32s3-inference/tools/capture_until.py \
  /dev/ttyACM0 180 logs/runtime_probe.log RUNTIME_DONE
```

### Host build

`host/` compiles the same `src/core` files for x86-64 with
`rt_platform_posix.c`. It is the portability proof: no ESP-IDF header is
reachable from the core, and the same two arms pass.

```bash
cd host
make run     # regenerate models, build, run the two arms
```

See `host/README.md` for the model hashes, the result and why the loader's
bit-exact logit CRC is skipped on the host.

## Dot-product backend

The int8 MAC loop is chosen by target architecture, and every build states its
choice at compile time and at runtime:

```
DOT_S8_BACKEND=XTENSA_PIE_ASM     # ESP32-S3, dot_s8.S plus the inlined copy
DOT_S8_BACKEND=HOST_PORTABLE      # x86-64 host, host/dot_s8_host.c
DOT_S8_BACKEND=SCALAR_FALLBACK    # portable C on a target, opt-in only
```

A target build that is not Xtensa **fails to compile** unless
`RT_ALLOW_SCALAR_DOT` is defined. `host/dot_s8_host.c` refuses to compile for
Xtensa. This exists because the inline guard was once `#if defined(__riscv)`:
the S3 is Xtensa, the scalar loop compiled, and top-2 throughput fell from 117
to 64 tok/s with identical ids and no diagnostic.

`make check-backend` asserts all six cases: host, missing backend, opt-in
scalar, host kernels on a target, the linked runtime string, and the real
Xtensa toolchain (skipped if it is not installed). `make check-affinity`
asserts that `auto`, `0`, `1` and `same` produce identical ids.

Measured numbers and their exact configurations live in
[`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md). Do not quote a tok/s figure
without its row.

## Hardware regression (2026-11-28)

Three raw captures, all unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| first build | `logs/runtime_probe_1.log` | 1,538 | `aca9f042d0b098130fa00f1330fbca18d4e4fa38edc3ed91a69905a58b44776b` |
| final skeleton | `logs/runtime_probe_2.log` | 1,538 | `65e8408f56f540d1c2a43f8cd7eabfdb2ca44d76e14cb227f9c40d30770643bb` |
| platform shim (Phase 1) | `logs/runtime_phase1.log` | 1,538 | `acc90f4758fc5b2a3751e747ea06505d33890c828c3c43293323fcc39f31619d` |

All three reproduce the frozen ids. Results from the Phase 1 capture:

| Step | Result |
|---|---|
| SD mount | 48,964 µs, `SK32G`, 40 MHz, 30,436 MB |
| `loadModel` | 244,186 µs; dim 64, hidden 172, layers 5, heads 8, kv 4, vocab 512, ctx 512 |
| top-1 ids | `378,432,383,286,…`: `t1A_vs_frozen=MATCH` |
| top-2 ids | `432,383,261,378,…`: `t2A_vs_frozen=MATCH` |
| top-2 timing | TTFT 38,652 µs, generation 204,651 µs, 117.27 tok/s |
| after `end()` | PSRAM free 8,384,788, internal free 344,244 (no leak) |

The ESP-IDF reference values are 243,246 µs load and 38,604 / 203,688 µs with
117.83 tok/s. The ids are exact, and the timing difference is noise.

Build artifacts for the Phase 1 capture:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `companion_probe.ino.bin` | 399,088 | `d246c279a19111e4caa814e2da1206faa403e859c256a89618660be881f1d8e1` |
| `companion_probe.ino.elf` | 7,481,108 | `a93c78ccfc440db396d83750712b49a7820d81aabafa79f4f8e18a5e6e35b770` |

The skeleton artifacts were `6f40885d…` / `1eaef29f…`; the first build was
`03781414…` / `ffe7876b…`. Arduino/ESP-IDF builds embed time and path, so a
rebuild is not byte-identical.

The boot log also contains `esp_core_dump_flash: Incorrect size of core dump
image`, the same benign partition-scheme warning as the feasibility probe; it
does not affect the run.

After each test the board was restored from a full 16 MB read-back taken before
the upload, which contains the final published app (`e6f1e4fd…`, ELF
`3c86335b…`). The backup stays outside this repository.

## Hardware regression (2026-11-29): host port

The host port forced two small portability edits into the core. Both were
inert on paper, but one was not, and the board caught it.

Every figure in this table is **top-2**, because the probe's trailing `stats:`
line describes its last generation, which was the `t2A` arm. The top-1 rate is
higher and is measured separately in the next section.

| Build | Worker core | `dot_s8_i` | top-2 tok/s |
|---|---|---:|---:|
| Phase 1 (`logs/runtime_phase1.log`) | 1 | PIE asm | 117.27 |
| after the host edits (`logs/runtime_phase1e.log`) | 0 | scalar fallback | 64.77 |
| same, `DUAL_CORE=0` (`logs/runtime_single.log`) | n/a | scalar fallback | 63.67 |
| old core `a8f5125`, new sketch (worktree, capture not kept) | 1 | PIE asm | 117.38 |
| **fixed** (`logs/runtime_phase1f.log`) | 0 | PIE asm | **123.01** |

The guard around the inline `dot_s8_i` assembly was written as
`#if defined(__riscv)`. The ESP32-S3 is Xtensa, so the condition was false on
the device and every build silently took the portable scalar sum: the ids stay
correct because the integer sum is exact, but the 16-lane PIE MAC was lost,
which is the 2x. `dot_s8.S` is Xtensa assembly, which is the clue that should
have been checked first. The guard is now `__XTENSA__`.

With the asm restored, pinning the attention worker to the core opposite the
caller also pays off: the Arduino `loopTask` runs on core 1, so the worker on
core 0 is genuinely parallel (top-2 123 tok/s vs 63.67 single-core). Under
ESP-IDF `app_main` is on core 0 and the worker still lands on core 1, so the
same rule keeps the published behaviour.

## Hardware regression (2026-11-29): worker affinity

`logs/runtime_phase2a_affinity_5.log` measures top-1 and top-2 in the same
boot and then sweeps the affinity policy. `loopTask` is on core 1, so `auto`
resolves to core 0. The definitive figures are:

| Configuration | tok/s |
|---|---:|
| INT8 top-1, automatic affinity | 211.12 |
| INT8 top-1, measured best (`t1A`) | 211.25 |
| INT8 top-2 | 123.02 |
| INT8 top-1, pinned to the caller's core | 194.94 |

Raw arms: `t1A` (top-1, 211.25), `t2A` (top-2, 123.02), `auto` (211.12),
pinned 0 (211.01), pinned 1 (194.94). `211.12` and `211.25` are the same
placement; the difference is run-to-run noise. `123.02` is top-2, never
top-1.

The default (opposite the caller) is the fastest of the three; pinning the
worker onto the caller's core costs about 8% because the two halves
time-slice. That is why the default stays opposite-caller and why
`LLM_WORKER_SAME` is a testing tool, not a tuning knob. This is measured on
the current configuration only; it is not guaranteed optimal for every
ESP32-S3 application, and placement under a real application load (camera,
audio, SD reads) is still unmeasured.

`logs/runtime_phase2c_lifecycle.log` exercises the Layer 2 lifecycle: repeated
`begin`, a missing and a corrupt model, a failed `bindMoe`, top-1 and top-2,
cancellation, model switching, repeated `end` and re-`begin`. All 38 checks
pass and PSRAM returns to its starting level.

Final captures, all unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| 1 | `logs/runtime_phase1f.log` | 2,477 | `0a10e23deaabd5c7f9b8c25378c2db0ea5b77687c2f73dd1d41574945eb32a0c` |
| 2 | `logs/runtime_phase1f_2.log` | 2,478 | `03874bbd77b803503902b80b84af127ef830b2cb3748e1feb23cb62a8ae34df4` |
| 3 | `logs/runtime_phase2a_affinity_5.log` | 2,968 | `2df7a36192834aaacdad7f3b871baf2b040032c1a5c79112879698461818a7e2` |
| 4 | `logs/runtime_phase2c_lifecycle.log` | 5,705 | `f4893d128a9cb6c9c366f5ba899aa391d682129fa44994f6c00b25173455bce2` |

| Step | Result |
|---|---|
| SD mount | 48–60 ms, `SK32G` |
| `loadModel` | 259,421 / 259,246 µs (phase 1f), 263,989 µs (phase 2a) |
| weights | 227,840 B internal, 32,768 B PSRAM (`slab no`) |
| attention worker | core 0 (caller core 1) |
| top-1 / top-2 ids | `MATCH` / `MATCH` |
| top-1 timing | 144,291 µs total, 211.25 tok/s |
| top-2 timing | TTFT 38,071 / 38,070 µs, generation 195,099 / 195,093 µs |
| after `end()` | PSRAM free 8,384,788, internal free 344,160 (no leak) |

The 227,840 / 32,768 split is the one the research firmware documents as
deliberate (`llm_int8_alloc`): the whole 260,608 B fits internal only if the
4 KB attention-worker stack is starved. It is unchanged from the published
build, not a side effect of the port.

Artifacts for these captures:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `companion_probe.ino.bin` | 399,200 | `c9cf7652ccf8550c536ef8e1a14d437bd7434f80ee988fb19d05a28a3cb1778a` |
| `companion_probe.ino.elf` | 7,482,632 | `51ba2794f1886cdfda6cf3474929d5e4d631786f3e9625ab400a1338841afdc8` |

## Hardware regression (2026-11-29): v0.2.0 model contract

`examples/model_switch_test` is the acceptance test for the release. It uses
only the public API and names no dimensions. The raw capture is
`logs/hw/model_switch_2026-11-29.log` (2,337 B, SHA-256
`ff7963b496b4aa5a43386401e85849716d04f03349309656a8d22f1c2c899e72`), taken
from the reset pulse through `SWITCH_DONE`.

Result: `SWITCH checks=23 fails=0 pass=1`.

| Check group | Result |
|---|---|
| find both models by manifest id | PASS, paths never hardcoded |
| inspect and hash both containers and the MoE sidecar | PASS |
| dimensions read from the containers | 64/5 for A, 48/4 for B |
| load A, generate, compare published ids | `378,432,383,286,261,376,298,315` |
| load B, generate, compare host ids | `410,459,423,423,412,300,419,261` |
| switch back to A, generate | ids reproduce exactly |
| truncated candidate | rejected, A still generates |
| missing candidate | rejected, A still generates |
| memory before, between and after | reported, no leak |

The second model ran at 579.92 tok/s for 8 tokens on the fp32 K/V fallback
(load 80,837 us, TTFT 20,712 us). It is a 48-dimensional model with
`head_size = 12`; see [`docs/MODEL2.md`](docs/MODEL2.md) for why that selects
the fp32 cache and for the heap-corruption bug the board run found. The
reference model's v0.1.0 figures are unchanged.

Build artifacts:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `model_switch_test.ino.bin` | 413,440 | `63c5a4ee3ac1a6aa84e9c5a3d8b353d6b291cfc60aefb3c3b185ed13e7813a86` |
| `model_switch_test.ino.elf` | 7,576,328 | `155365bc2ba68cf8bc9ad688be8d63259b4c1ac2f3863b1f5594490673841ef5` |

The host side of the same contract is `host/atomicity_test.c`: 11 checks that
inject a truncated header, bad magic, corrupt payload, bad header CRC, an
unknown manifest id, an allocation failure, a post-commit failure, a failed
rollback and a reload after a failed rollback. Every case must leave the
previous model generating its expected tokens. All 11 pass.

Parser hardening is covered by `fuzz/fuzz_manifest.c`, `fuzz/fuzz_m8.c` and
`fuzz/fuzz_tokenizer.c`, and by the deterministic 56-case
`host/untrusted_probe.c` suite under ASan/UBSan. The campaigns found three
real defects in the tokenizer and model loader; all three are fixed and the
fixes are recorded in `provenance/`. See [`docs/FUZZING.md`](docs/FUZZING.md).

## Scope and limitations

- **Greedy only.** Non-greedy sampling returns `RT_ERR_UNSUPPORTED`; the
  temperature/top-p/seed fields are reserved. Greedy is the only mode that is
  bit-exact with the frozen captures.
- **One resident model.** Switching between models is supported, and a failed
  model load rolls back to the previous model from a retained blob. Two models
  cannot be active at once, and there is no cache of several loaded models.
  The blob is freed on `end()`.
- **Kernel shape guard.** INT8 weights are general, but the INT8 K/V cache
  requires `head_size == 8`. Other head sizes automatically use the fp32 K/V
  cache. That path is correct and tested, and it is slower than the INT8 KV
  fast path.
- **Blocking generation.** The attention worker runs on the core opposite the
  caller (core 0 under Arduino, core 1 under ESP-IDF); `generate()` is
  serialised by the caller. No async API yet.
- **One board profile.** The SD pins default to the validated S3-CAM wiring
  (CMD 38, CLK 39, D0 40) and are configurable.
- **No tool calling.** The 260K model is for companion text. Hardware tool
  calling stays on ParoClaw's Ollama backend.

## Licence

The runtime code is GPL-3.0-only; the full text is [`LICENSE`](LICENSE). That
licence matches ParoClaw and the inference firmware.

Model assets are licensed separately. The committed `synthetic48-q8` weights
are CC0-1.0 and its embedded tokenizer is MIT; see
[`models/LICENSE`](models/LICENSE) and [`models/README.md`](models/README.md).
The runtime licence does not grant redistribution rights for weights or
tokenizer assets, and an SPDX identifier in a manifest is metadata rather than
a grant.
