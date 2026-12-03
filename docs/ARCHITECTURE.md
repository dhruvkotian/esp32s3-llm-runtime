# Architecture and layout

The layering, provenance and file layout that used to sit on the main page. For the quick path, start at the [README](../README.md).

## Layering

```
Layer 3  ParoClaw / companion        chat, tools, memory, WiFi
              |  LlmBackend.h or LlmService.h
Layer 2  LlmRuntime / LlmService      board, SD, generation loop, queue, stats
              |  rt_core.h
Layer 1  rt_core + src/core          validated engine, no Arduino.h
              |  rt_platform.h
Platform  ESP-IDF                    Arduino core or a native IDF project
                                     plus the x86-64 host port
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
| `CMakeLists.txt` | repository-root ESP-IDF component wrapping the Layer 1 sources |
| `examples/idf_minimal/` | native ESP-IDF application: mount, load, tokenize, generate |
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
| `docs/HARDENING-VALIDATION.md` | board evidence for worker timeout, recovery, failed MoE replacement, cancellation and leaks |
| `docs/GEOMETRY-VALIDATION.md` | host and board evidence for the attention path at head sizes 8, 16 and 32 |
| `docs/NATIVE-INTEGRATION.md` | Arduino and native ESP-IDF evidence for the shared Layer 1 engine |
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
