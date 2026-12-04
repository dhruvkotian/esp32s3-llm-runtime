# Roadmap

Each release establishes a contract that the next release builds on. Features
are not the unit of planning; the contract is. A release is done when its
acceptance criteria are met, not when its feature list is exhausted.

## Version model

Three independent version numbers, each bumped only for its own kind of change:

1. **Container format version** (`m8` wire layout). An integer. Bumped only
   when the bytes on disk change in a way an older reader cannot handle.
2. **Manifest schema version**. An integer. Bumped only when the manifest
   schema changes incompatibly.
3. **Runtime API version**. Semantic versioning in `library.properties`,
   covering the public headers (`LlmRuntime.h`, `rt_core.h`, `rt_errors.h`).

A manifest also declares `runtime_min`, the oldest runtime API version that can
load it. `runtime_min` is a constraint that references the API version; it is
not a fourth version stream.

The three numbers move independently. A new runtime can read an old container.
A new container can require a newer runtime. A manifest can be re-schemaed
without touching the weights.

## Supported architecture boundary

The v0.1.0 baseline, and the boundary every 0.x release must keep or widen
deliberately:

| Item | Validated boundary |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores at 240 MHz |
| Memory | 8 MB OPI PSRAM, 16 MB flash |
| Toolchain | Arduino CLI 1.5.1, ESP32 Arduino core 3.3.12 |
| Reference firmware | ESP-IDF 5.4.4 |
| Quantisation | INT8 weights; INT8 KV cache when `head_size` is 8, otherwise fp32 KV |
| MoE | `MOE1` sidecar, 4 experts, top-1 and top-2, access mode 1 |
| Context | 256 and 512 tokens |
| Sampling | greedy only |
| Storage | SDMMC 1-bit at 40 MHz |
| Dot-product backend | `XTENSA_PIE_ASM` |
| Attention worker | opposite the caller by default |

Layer boundaries are part of the contract:

- Layer 1 (`src/core`) contains all transformer arithmetic and no Arduino
  headers.
- Layer 2 (`LlmRuntime`) contains no transformer arithmetic.
- Layer 3 includes only `LlmRuntime.h`; engine types stay behind the PIMPL.

## Release objectives and acceptance criteria

### v0.2.0: Model contract

**Objective.** Make the model, not the firmware, the thing that changes. A
compatible checkpoint can be loaded without rebuilding the application, and an
incompatible one is rejected before it can damage a working model.

**Contract.** The manifest is the compatibility contract. It describes dense
and MoE layouts, quantisation, context, tokenizer identity, memory
requirements, feature flags, hashes and licensing. The runtime can inspect a
model and answer "can I run this, and why not" without loading it.

**Acceptance criteria.**

- [x] Three version numbers are defined and documented, with a compatibility
      matrix between them.
- [x] A manifest schema exists and is versioned (`docs/MANIFEST.md`).
- [x] `inspect()` validates the manifest, feature compatibility, file layout
      and hashes without allocating the full inference working set.
- [x] Full-file verification is an explicit option, separate from `inspect()`.
- [x] Integrity and authenticity are separate capabilities. Per-tensor
      SHA-256 detects corruption; a signature establishes who produced the
      model. A build may support integrity without supporting signatures.
      v0.2.0 implements integrity and refuses a declared signature.
- [x] Loading is atomic: a failed inspect or load leaves the previous model
      usable.
- [x] A model can be selected by id from a directory, not only by a path.
- [x] A converter wraps the existing `.m8` and `.moe` files into the manifest
      format. Arbitrary checkpoint formats are not added in this release.
- [x] The host build can inspect and load at least two redistributable test
      models with different shapes.
- [x] Error codes distinguish "unsupported feature", "corrupt", "wrong
      runtime", and "does not fit memory".

**Dependencies.** None beyond v0.1.0.

**Out of scope.** Arbitrary Hugging Face support, model conversion from
unrelated frameworks, and weight signing infrastructure.

### v0.3.0: Execution generalisation

**Objective.** Run the documented model envelope, not one model, without
giving up the kernels that make the baseline fast.

**Contract.** The runtime states which shapes, quantisations, layer counts,
head counts, context lengths and MoE layouts it supports, and enforces that
envelope. Specialised kernels remain, behind explicit shape guards.

**Acceptance criteria.**

- [x] A supported envelope is documented and enforced at load time.
      `docs/ENVELOPE.md` records the rules; `rt_core_load()` returns
      `RT_ERR_UNSUPPORTED` before the live model is touched, and
      `llm_init_config()` repeats the check for direct Layer 1 callers.
- [x] Generic dimensions work where practical. The 64-dimensional fast path,
      SIMD kernels and tiled paths are retained with explicit shape guards;
      they are not replaced by generic loops merely to claim generality. The
      INT8 KV head-size guard landed in v0.2.0 and the path was widened to head
      sizes 8, 16 and 32 after v0.6.2. The full envelope is enforced as of this
      release. `synthetic48-q8` exercises a different geometry end to end.
- [x] Dimensions, heads, layers, strides, lookup tables, vector tile sizes and
      stack assumptions are audited. `docs/ENVELOPE.md` records each guard. The
      audit found and fixed a one-entry overflow read in the silu/exp
      interpolation and raised the MOE1 layer cap to the envelope's 32.
- [x] Dense and MoE models run through the same public API. A sidecar version 2
      layer mask of 0 is checked for bit-exact dense equivalence.
- [x] MoE can be enabled per layer, not only for the whole model. The sidecar
      declares the initial mask and `setLayerEnabled()` overrides it.
- [x] top-k is supported from 1 to the expert count, including `k = experts`.
- [x] Top-k tie-breaking is deterministic and tested with equal router scores.
      Selection is descending score, then ascending expert id.
- [x] Expert-cache statistics are exposed: hit rate, fetch count, bytes and
      time, evictions and occupancy. The staging policy lands in v0.4.0; the
      counters measure the current one-slot-per-layer baseline.
- [x] Frozen ids are recorded per model and checked on the host and the board.
      `logs/hw/moe_generalisation_2026-11-29.log` checks top-1 and top-2 on the
      board; the host run checks the same ids and the second model.
- [x] At least two synthetic models with different shapes are part of the test
      suite. `synthetic48-q8` landed in v0.2.0.

**Dependencies.** v0.2.0 manifest and inspect API.

**Out of scope.** New quantisation formats, and any kernel rewrite that loses
the baseline throughput.

### v0.4.0: Memory engineering

**Objective.** Make memory predictable before a model is loaded, and make
larger-than-PSRAM models possible without pretending the storage is free.

**Contract.** A memory planner reports what a model needs, including overhead,
before allocation. KV and expert memory have defined lifetimes and ownership.
Storage backends are selected from measurements, not assumptions.

The work is sequenced. A later stage does not start until the earlier one has a
reproducible artifact in the tree.

#### Stage 1: memory and storage characterisation

Measure the current runtime before changing the allocator, the KV cache or the
expert cache. The measurements cover:

- Internal SRAM: free before init, largest free block, peak allocation, stack
  high-water mark and DMA-capable memory.
- PSRAM: capacity, largest block, peak allocation, expert staging occupancy,
  KV occupancy and fragmentation after repeated model loads.
- SD: sequential and random reads at 4, 16 and 64 KiB, aligned and unaligned
  offsets, first pass and repeated pass. Report median, p95 and worst latency,
  not only throughput.
- Flash: partition inventory, mapped read latency and throughput, and the
  mapping capacity available to the application. The mapped benchmark is a
  proxy until a dedicated read-only weight partition exists.

Deliverables: `docs/MEMORY-BENCHMARKS.md`, `examples/mem_bench/`,
`tools/bench_summary.py` and raw captures under `logs/hw/`. The benchmark must
be re-runnable and must print its configuration with every result.

#### Stage 2: memory planner

Add a planner that answers before allocation, not after a failed `malloc`:

```
MemoryRequirements requiredMemory(const ModelInfo &model,
                                  const RuntimeConfig &config);
```

The plan covers internal SRAM (runtime workspace, kernel workspace, stack
reservation, DMA buffers), PSRAM (model staging, KV cache, expert cache,
working buffers), alignment, allocator metadata, fragmentation margin and a
safety reserve. It reports peak internal and PSRAM, available memory, and
`SUPPORTED` or `INSUFFICIENT_MEMORY` with the failing requirement named.

Add `LlmRuntime::requiredMemory()` before load and `LlmRuntime::stats()` for
actual allocations. A model that passes manifest validation but cannot fit must
be refused before the working set is allocated.

#### Stage 3: KV-cache manager

Status: complete. `src/core/kv_cache.c` owns the context-sized buffers and
the valid length, `Config::contextLength` reserves a shorter context than the
model maximum, the generation path starts a fresh sequence and reports
context exhaustion, and a repeated prompt reuses its verified prefix.
`make check-kv` covers the host side and `docs/KV-BENCH.md` records the board
measurements at four context lengths. See also `docs/KV-CACHE.md`.

Make the KV cache an independent subsystem with:

| Feature | Purpose |
|---|---|
| Context limit | runtime-selected maximum context within the model capability |
| Cache reset | cleanly reset the active sequence |
| Prefix reuse | reuse computed attention state for a matching prefix |

Prefix reuse requires the model identity, tokenizer, token ids, attention
configuration, positional encoding and cache precision to match. Matching the
visible text is not sufficient. Tests cover empty, short, maximum and
overflowing contexts, reset and reuse, prefix reuse, model switching and
multiple independent sessions.

#### Stage 4: expert staging and cache management

Status: 4A, 4B, 4C, 4D and 4E complete. `docs/EXPERT-CACHE.md` audits the
v0.3.0 mechanism and records the 4B implementation. A STREAMED source reads
the header and router at bind and fetches whole expert blocks from the file or
partition into a bounded PSRAM hot set, with per-block CRC-32 from sidecar
version 3, arena sidecar identity, and DISABLED, LRU, ORDER_AWARE and
STATIC policies. The expert cap rises from 4 to 8 in a separate commit; the
4-expert sidecar and the resident hot path are unchanged. RESIDENT stays the
default, so the published throughput and frozen artifacts are unchanged. 4C
adds the streamed mapping and hot-set terms to the planner and reports the KV,
sidecar, arena, staging and slot breakdown. 4D compares the policies on the
board: four slots hold the whole 4-expert set and reach 121.81 tok/s against
122.18 resident, while two slots thrash at 2.65 to 2.76 tok/s. 4E closes the
failure and lifecycle matrix on the host: every storage fault refuses or
recovers, a failed fetch does not advance KV or emit a token, and the golden
sequences are unchanged.

The sub-stages:

| Stage | Deliverable |
|---|---|
| 4A | audit and design, `docs/EXPERT-CACHE.md` |
| 4B | streamed source and configurable PSRAM hot set, LRU and order-aware first |
| 4C | planner terms for KV, cache, staging and other runtime memory |
| 4D | board comparison of resident, disabled, LRU, order-aware and static (prefetch deferred) |
| 4E | full, short-of-memory, corrupt, missing, switch and rebind cases (host matrix complete) |

Make the expert cache configurable and compare policies against traces:

| Policy | What it tests |
|---|---|
| No cache | baseline external fetch cost |
| LRU | general-purpose replacement |
| Order-aware | uses expert execution order |
| Predictive prefetch | loads likely upcoming experts |
| Static hot set | keeps frequent experts resident |

PSRAM is the default hot set; internal SRAM stays reserved for execution
buffers. Record hit rate, misses, evictions, bytes fetched, fetch latency,
prefetch usefulness, peak occupancy and FFN time. The acceptance test is a
measurable improvement over the uncached baseline with identical model output.

The 4D run meets that test: every streamed arm matches the resident output, and
the four-slot arm reaches 121.81 tok/s against 1.86 tok/s uncached. Predictive
prefetch is deferred because a block read takes about 50 ms while a layer's FFN
takes about 1.6 ms, so overlap alone cannot hide the read; capacity is the
lever that removes it.

#### Stage 5: SD versus flash paging experiment

Status: complete. `docs/STORAGE-BACKEND-COMPARISON.md` compares SD, raw
partition reads and a read-only mapping with the same 707,456 B sidecar and
the same 24-token trace. The loader now has a partition source behind the
existing platform boundary, with a 16-byte prefix that keeps expert blocks
aligned for mode B. With four slots the whole 4-expert set fits and all three
backends reach about 121.6 tok/s decode, though the 24-token call is 487 ms on
SD against 348 ms on the mapped source because the reads land in the first
token. With two slots the set thrashes and mapped mode A reaches 6.14 tok/s
against SD's 2.65.
Mapped mode B cuts the average fetch from 50.2 ms to 15.9 ms but is 14 percent
slower in the steady state, because the kernels read the PSRAM block directly
instead of a layer slice staged in internal SRAM. Mapping costs about 50 us and
104 B of internal heap, uses no PSRAM, and the whole 9.875 MiB `ffat` area
maps. SD remains the default; the partition
backend is an optional card-less path, and flash is not adopted as the primary
paging source. A shipping design carves a 1 MiB (4 experts) or 2 MiB (8
experts) weights partition from the unused FAT area, never from an OTA slot.

#### Stage 6: no-PSRAM profile and energy

Status: complete for the no-PSRAM profile, and complete as a documented
blocker for energy. `docs/NO-PSRAM.md` builds the firmware with
`PSRAM=disabled`, serves external-tier requests from internal memory when the
part is absent, and retiers the planner so a model that fits is supported and
one that does not is refused with the failing allocation named. A 14,280 B
synthetic model loads and generates entirely from internal SRAM; the 290,816 B
model is refused before allocation and the small model stays usable. The board
capture runs 12 of 12 checks.

`docs/ENERGY.md` fixes the clock, card state and radio, and prints timestamped
idle, prefill and decode windows around a 128-token prefill and 128 greedy
tokens. The committed capture records 5.000 s idle, 0.506 s prefill, 0.881 s
decode and 145.31 tok/s. Power and energy per token are not recorded because
this environment has no current-sense instrument; the document states that as
the blocker and gives the arithmetic for a meter trace instead of substituting
a datasheet number.

**Acceptance criteria.**

- [x] `docs/MEMORY-BENCHMARKS.md` records internal SRAM, PSRAM, SD and flash
      measurements with median, p95 and worst latency, and the raw capture is
      committed.
- [x] The planner accounts for allocator alignment and metadata, stack and DMA
      reservations, KV cache growth, expert staging, fragmentation, and a
      safety reserve.
- [x] `requiredMemory()` is available before load and matches observed peak
      within a documented tolerance.
- [x] A model that cannot fit is refused before working-set allocation, with an
      error that names the failing requirement.
- [x] KV management supports reset, context capping and prefix reuse.
- [x] Prefix reuse requires matching token ids, model identity, tokenizer,
      RoPE configuration and cache precision. A mismatch forces a reset.
- [x] Expert staging uses a hot set with an explicit eviction policy, and the
      policy is chosen from traces rather than assumed.
- [x] Storage backends are benchmarked, not assumed:

      | Backend | Role |
      |---|---|
      | PSRAM | hot expert cache |
      | Main flash partition, memory-mapped | read access candidate |
      | SD card | model deployment and cold storage |

- [x] The storage benchmark measures random-access latency, sustained reads,
      cache misses, mapping overhead and available mapping capacity.
- [x] Flash is not adopted as the primary paging source until those
      measurements exist.
- [x] A no-PSRAM profile is tested, or the limitation is stated explicitly.
- [x] Energy per token is recorded in the compatibility matrix, or the missing
      instrumentation is stated as the blocker.

**Dependencies.** v0.3.0 envelope, plus the memory fields in the v0.2.0
manifest.

**Out of scope.** Camera and human detection, audio interaction, persistent
agent memory, ParoClaw integration, arbitrary model architectures, a universal
flash paging system before benchmarking, large-scale asynchronous expert
loading, swap files, compression of expert weights, and multi-model residency
beyond the documented cache slots.

**Release review.** v0.4.0 is prepared on 2026-11-29. The full host gate, the
board regression captures and provenance regeneration pass, and the release
notes are in `docs/RELEASE_NOTES_v0.4.0.md`. The release commit stays local
until explicit approval, and this review does not publish or create a tag.

### v0.5.0: Developer experience and deployment

**Objective.** Make the runtime straightforward for a developer who has not
seen the research repositories: install the library, obtain or convert a
compatible model, inspect it, deploy it to SD or a flash partition, load it
from an Arduino sketch, generate text and benchmark the result.

**Contract.** The public API is frozen for the 0.x line, with a documented
deprecation policy. Tooling is versioned and tested.

The work is sequenced. A later stage does not start until the earlier one has a
reproducible artifact in the tree.

#### Stage 1: public API review and freeze

Status: complete. `docs/API.md` records the core, advanced and diagnostic
tiers, the compatibility policy, the lifecycle guarantees and the ownership
rules. `begin()` and `generate()` gained default-argument overloads, and
`examples/minimal_generate/` is compiled in CI.

- [x] Document the supported public API and its tiers.
- [x] Publish the API compatibility and deprecation policy.
- [x] Document the lifecycle guarantees and the error model.
- [x] Compile-test a minimal example that uses only the core API.

#### Stage 2: model conversion and deployment tooling

Status: complete. `tools/model_tool.py` provides `convert`, `inspect`,
`verify`, `deploy` and `benchmark`. It reads the existing `.m8` container and
v3 `MOE1` sidecar, builds a manifest from a container or a supported
checkpoint, and refuses shapes outside the runtime envelope. `host/
check_model_tool.sh` proves the output on host fixtures.

Grow `tools/m8_manifest.py` into `tools/model_tool.py` with `convert`,
`inspect`, `verify`, `deploy` and `benchmark` subcommands. Support the existing
`.m8` container, the version 3 `MOE1` sidecar, the committed synthetic models
and checkpoints within the documented architecture. Do not add arbitrary
Hugging Face support.

- [x] `convert` produces a valid `.m8` and manifest from a supported checkpoint.
- [x] `inspect` prints geometry, quantisation, tokenizer identity and memory
      requirements.
- [x] `verify` checks the manifest, container and sidecar hashes.
- [x] `deploy` writes to SD and to a flash partition.
- [x] Host fixtures prove the tool output matches the firmware parser.

#### Stage 3: PC-side model inspector

Status: complete. `tools/model_tool.py inspect` prints the model id,
architecture, dense or MoE configuration, quantisation, tokenizer identity,
context, tensor sizes, checksums, required SRAM and PSRAM as a documented
range, storage requirements and `SUPPORTED` or the named failure. The verdict
is cross-checked against `host/inspect_json.c`, which links the real
`rt_model_inspect()`.

Add a PC-side inspector that prints model id, architecture, dense or MoE
configuration, quantisation, tokenizer identity, context, tensor sizes and
checksums, required SRAM and PSRAM, storage requirements and compatibility
status. It must use the same manifest rules as the firmware, through shared
parser logic or cross-checked fixtures.

- [x] Inspect a model without a board or an SD card.
- [x] Report `SUPPORTED` or the named envelope or memory failure.
- [x] Cross-check every verdict against the firmware parser on host fixtures.

#### Stage 4: machine-readable benchmarking

Status: complete. `tools/bench_report.py` defines schema v1 and
`tools/model_tool.py benchmark` emits it from a raw capture.
`docs/examples/` holds the reports generated from the committed v0.4.0
captures, and `make check-bench-reports` validates them.

Standardise the benchmark output as a complete JSON report with the firmware
version, model hash, architecture, quantisation, board, context, top-k, tokens
per second, memory, cache conditions and correctness. Keep the existing raw
UART captures as the primary evidence.

- [x] One JSON schema covers dense, MoE and storage benchmarks.
- [x] Every report names the firmware version and the model hash.
- [x] A correctness field is required, not optional.
- [x] The tool validates a report before it is committed.

#### Stage 5: CI and installation experience

Status: complete. CI gained `arduino-lint`, a `model-tool` job that runs the
inspector cross-check and the SD and flash deployment tests, and an `archive`
job that builds the release twice and compares the bytes. `library.json` adds
a PlatformIO manifest, and `src/ESP32-S3_LLM_Runtime.h` gives the library a
header whose name matches `library.properties`.

Extend the existing CI rather than rebuilding it. Add `arduino-lint`, a
reproducible source archive, deployment and packaging tests, and a
multi-configuration matrix where the toolchain allows. Keep the Arduino IDE as
the primary route and consider PlatformIO as a second route.

- [x] `arduino-lint` runs on the library.
- [x] The release archive is reproducible and its checksum is verified.
- [x] Deployment tests cover SD and the flash partition.
- [x] The host, sanitizer, fuzz, provenance, backend, lifecycle, planner and
      Arduino gates keep running on every push.
- [x] `check-affinity` runs where the research weights are available, and the
      gap is stated explicitly where they are not.

#### Stage 6: documentation and public release

Status: complete except the Library Manager submission, which needs the
maintainer's GitHub account. `docs/INSTALL.md`, `docs/TUTORIAL.md`,
`docs/CONVERSION.md`, `docs/HARDWARE.md`, `docs/BENCHMARKING.md`,
`docs/DISTRIBUTION.md` and the generated `docs/SUPPORTED-MODELS.md` cover the
install, first generation, conversion, hardware, reproduction and distribution
paths. The dense, MoE and memory examples the guides reference are compiled in
CI. `tools/gen_compat_table.py` generates the support table from the firmware
envelope, `docs/COMPATIBILITY.md` and the committed manifests, and
`make check-compat-table` fails on drift. The PlatformIO decision is recorded
in `docs/DISTRIBUTION.md`: source dependency, not a registry submission for
v0.5.0.

Prepare the installation guide, first inference tutorial, model conversion
guide, supported model compatibility table, hardware requirements, dense
inference example, MoE inference example, memory configuration example and
benchmark reproduction instructions. Submit to Arduino Library Manager and
consider the PlatformIO Registry.

- [x] A new developer can go from install to generated text with the published
      guides.
- [x] Every example in the guides is compile-tested.
- [x] The compatibility table is generated from the same data as
      `docs/COMPATIBILITY.md`.
- [x] The library is submitted to Arduino Library Manager. Published through
      0.6.2 at the time of writing; later tags propagate from the tag push.
      The pull request against `arduino/library-registry` is merged.
- [x] PlatformIO distribution is decided, not assumed.

**Dependencies.** v0.4.0 memory API.

**Out of scope.** Hosted model hosting, arbitrary Hugging Face support, and any
change that breaks the frozen API without a major-version decision.

### v0.6.0: Serving and integration

**Objective.** Serve requests, not just run one generation.

**Contract.** Serving is separate from inference. A single inference context
can be correct while a concurrent request queue is not, so queueing, session
ownership and cancellation have their own semantics.

**Acceptance criteria.**

- [x] A backend interface exposes streaming, cancellation, timeouts,
      statistics and capabilities.
- [x] The one-worker serving architecture is documented, including queue
      behaviour under load.
- [x] Session ownership is explicit: who may cancel, what happens to a
      cancelled request, and when a context becomes reusable.
- [x] Cancellation leaves the context in a defined state.
- [x] The ParoClaw adapter uses only the backend interface.
- [x] Persistent agent memory and hardware tools remain in ParoClaw (Layer 3),
      not in the runtime.

**Dependencies.** v0.5.0 stable public API.

**Out of scope.** Multi-device inference, training, and agent memory inside the
runtime.

### v0.6.1: Serving board acceptance

**Objective.** Prove the v0.6.0 serving contract on the physical ESP32-S3, or
fix what the board exposes.

**Result.** The first board run hung and the queue accepted one extra request.
Both were fixed: the dual-core attention worker now refreshes its completion
target per pass and follows the caller's core, and `queueDepth` counts every
outstanding request including the running one. The validation sketch then
completed 51 checks with 0 failures, including 100 mixed requests and three
init/shutdown cycles. Results are in
`docs/SERVING-HARDWARE-VALIDATION.md`; the raw captures are in `logs/hw/`.

**Acceptance criteria.**

- [x] Queue depth, rejection and FIFO start order hold on hardware.
- [x] Queued cancel, running cancel, sink cancel and whole-request timeout
      leave the documented state.
- [x] Streaming, slow consumer, bounded output backpressure and id isolation
      hold on hardware.
- [x] Resource watermarks and repeated-request leaks are recorded.
- [x] 100 mixed requests and three init/shutdown cycles complete.
- [x] The raw capture and the validation document are committed.

**Out of scope.** Throughput claims, energy per token, and MoE expert-cache
retention, which needs a MoE model and current-sense instrumentation.

### v0.6.2: Verified consumer installation

**Objective.** Make the documented installation path work for a developer who
installed the library from the Arduino Library Manager, not from a checkout.

**Result.** The README build command passed `--library .`, which only resolves
inside a checkout. The consumer command now copies the example out of the
installed library and builds without `--library`, and the model path matches
what the sketch actually opens. The engine, container, manifest and public API
are unchanged from v0.6.1. The version string moves so the corrected
installation path ships as a distinct release.

**Acceptance criteria.**

- [x] The consumer build and upload commands work from an installed library.
- [x] The documented model path matches the example's default search path.
- [x] Fresh captures from the consumer installation are committed.
- [x] `check-version`, `arduino-lint` and the reproducible archive pass.
- [x] No inference, container or API change is claimed.

**Out of scope.** Engine fixes, new features and performance claims. This
release is an installation correction only.

### v0.6.3: Attention geometry and native integration

**Objective.** Widen the validated attention geometry, make the INT8 K/V
cache match the geometries the attention path can run, close the lifetime
defects found after v0.6.1, and prove the same Layer 1 engine builds and runs
under native ESP-IDF.

**Contract.** A supported configuration is one that has an evidence record in
this repository. Kernel geometry support is not the same thing as a general
model-support claim, and the release notes distinguish newly supported
configurations from fixes.

**Result.** The INT8 K/V cache covers head sizes 8, 16 and 32, including the
narrow 8-wide single-KV case. Nine deterministic fixtures cover head sizes 8,
16 and 32 crossed with 8, 2 and 1 KV heads. The host gate compares every cell
with an independent fp32 numpy reference at 67 positions, and the board repeats
the matrix for 297 checks with 0 failures. The dual-core attention worker,
tokenizer cancellation and transactional MoE binding are fixed. The repository
root is an ESP-IDF component, and `examples/idf_minimal` generates the same
32-token continuation as the Arduino example.

**Acceptance criteria.**

- [x] INT8 K/V cache supports head sizes 8, 16 and 32 under the documented
      layout rules, and refuses unsupported layouts before allocation.
- [x] The attention matrix passes top-1 and top-3 at every host position and on
      the board, using the existing quantisation criteria.
- [x] A negative control shows the query-to-KV mapping test detects a wrong
      mapping.
- [x] Worker teardown has a bounded wait, cancel and join, and a retired split
      is retried only by re-applying the worker policy.
- [x] Tokenizer cancellation and capacity are reported, not silently truncated.
- [x] MoE binding is transactional and a failed bind restores the previous
      sidecar state.
- [x] The native ESP-IDF build uses no Arduino header and runs on the board.
- [x] The native component is published to the ESP Component Registry and
      installs through the Component Manager.
- [x] Provenance records match the core changes and replay from the base tree.
- [x] The release notes separate fixes from newly supported configurations and
      state the scope limits of the geometry evidence.

**Out of scope.** New inference features, another quantisation format, a
general model-support claim from the geometry matrix alone, and Layer 2
serving in the native build.

### P4: Hardware qualification and regression

**Objective.** Turn the performance, reliability and hardware evidence into a
repeatable qualification process, so a release is compared with its
predecessors instead of with unrelated experiments.

**Contract.** P4 adds no inference feature. Its deliverables are measurement,
reliability evidence and qualification automation. Numbers are comparable only
when the model, configuration, measurement boundary, board and build are
recorded together.

#### P4.1 Performance regression suite

The repository holds many performance measurements, but they come from
different models, configurations and measurement boundaries. Establish one
repeatable suite with a committed configuration manifest.

| Configuration | Purpose |
|---|---|
| stories260K dense INT8, Arduino and ESP-IDF | Canonical dense baseline on both backends |
| Trained 3.87M MoE, ESP-IDF | Blocked: the checkpoint and sidecar are not in this repository |
| Head dimensions 8, 16 and 32, Arduino and ESP-IDF | Geometry regression across both backends |

For each supported configuration record:

- Cold and warm time to first token.
- Prefill throughput.
- Decode throughput at several sequence positions.
- Decode throughput over a sustained generation.
- Peak PSRAM and peak internal SRAM.
- Model load time.
- Context length.
- Hardware, compiler and firmware versions.

Run repeated measurements and report median, range and variability. Early
position and sustained decode are separate fields; a short early-position
measurement is never substituted for a sustained rate.

**Acceptance criteria.**

- [x] A committed manifest lists the configurations, the model artifacts and
      the measurement boundaries.
- [x] Every release publishes a record for each configuration it claims to
      support.
- [x] Each record reports median, range and variability from repeated runs.
- [x] A regression outside the recorded variability is investigated before
      publication, or the change is explained in the release notes.
- [x] Reports identify hardware, compiler, firmware, backend and context.

**Status.** P4.1 is complete for the available artifacts. The manifest is
`benchmarks/performance/manifest.json`, the eight measured records are under
`benchmarks/performance/records/`, and the raw captures are under `logs/perf/`.
`docs/PERFORMANCE-SUITE.md` defines every measurement boundary and records the
first baseline. The baseline is frozen in
`benchmarks/performance/baseline.lock.json`, which hashes the manifest and all
eight records; `check-freeze` fails on any later edit. The trained MoE row stays
blocked until the checkpoint and sidecar exist, so no release claims it. The
dense baseline shows why the boundaries matter: on the Arduino backend the
short warm run reports 335 tok/s while the sustained decode reports 178 tok/s,
and position 16 reports 324 tok/s while position 192 reports 144 tok/s. The
record keeps those fields separate. Backend direction is per configuration, not
blanket: ESP-IDF is faster for dense and head sizes 8 and 16, and slower for
head size 32 because its build cannot fit the 247,180 B arena in one internal
block and places the 66,304 B tied embedding in PSRAM. The evidence and the
per-token cost are in `docs/PERFORMANCE-SUITE.md`; this is a placement effect,
not a different attention kernel.

#### P4.2 Long-running reliability

The runtime has already exposed worker timeout, allocation and transactional
MoE replacement defects. Qualify it under repeated use rather than stopping
after a handful of successful requests.

| Test | Workload |
|---|---|
| Repeated inference | 1,000 mixed requests |
| Model lifecycle | 100 load, bind and end cycles |
| Cancellation | During encoding, prefill and decode |
| Worker recovery | Repeated forced timeout and re-arm |
| MoE replacement | Valid and invalid sidecars |
| Memory pressure | Allocation failures at multiple stages |
| Storage failures | Corrupt, truncated and unreadable model files |
| Restart recovery | Reboot after failed operations |

Measure heap and PSRAM throughout the run, not only at the start and end.

Status: `PASS` on 2026-12-04 for commit `5c1ea6f`, run `p42-final`. Groups A,
B, C, D and R passed, together with 15 host gates and 6 fault-injection gates.
The aggregate record is `logs/reliability/p42-final/run.json` and the results
are in `docs/RELIABILITY-RESULTS.md`. The trained 3.87M MoE row remains
`BLOCKED` because its checkpoint and sidecar are not in the repository.

**Acceptance criteria.**

- [x] A passing run shows no deadlock, invalid model state, unbounded memory
      growth or unexplained inference corruption.
- [x] Heap and PSRAM traces are recorded for the whole run.
- [x] Cancellation during each stage leaves the context in its documented
      reusable state.
- [x] Failed loads, binds and storage operations leave the previous model
      usable or the runtime in a defined failed state.
- [x] Restart after a failed operation recovers to a working model.
- [x] Raw captures and a summary are committed.

#### P4.3 Hardware qualification tooling

Status: `PASS` for the local tooling. The archived `release` run is 7 `PASS`
and 1 `BLOCKED` for the absent trained 3.87M MoE artifact. Self-hosted runner
registration and scheduled GitHub execution are intentionally out of scope and
are reported as `SKIPPED`, never as a pass.

Host CI is green, but several hardware tests still need a board and a serial
port. The local tool automates:

- `check-affinity`
- `make run`
- Serving demo acceptance
- Lifecycle and placement tests
- Device acceptance tests
- The P4.2 reliability suite, in the manual `qualification` suite

These are not ordinary host CI tests. They need real hardware and model
artifacts, and they are reported separately. Run the `release` suite locally
before a release; not every lengthy hardware benchmark belongs on every pull
request.

**Acceptance criteria.**

- [x] The local hardware qualification is separate from host CI and says what
      it needs.
- [x] A release run can be executed locally, and its capture is archived.
- [x] Each automated test names the board, firmware, model artifact and
      expected result in `docs/HARDWARE-CI.md` and in the run record.
- [x] A skipped or blocked test is reported as skipped or blocked, never as a
      pass.
- [x] Host CI keeps its current gates and does not gain board dependencies.
- [x] Self-hosted runner integration is intentionally out of scope.

**Dependencies.** v0.6.3 engine and its committed captures, the reference
board, a trained 3.87M MoE model, and a local serial connection.

**Out of scope.** New inference features, new sampling modes, new model
architectures, kernel changes made only to improve a benchmark number, running
every hardware benchmark on every pull request, self-hosted runner
registration, and scheduled GitHub hardware execution.

## CI gates

CI starts with v0.1.x and is part of the contract, not a v0.5.0 feature.

| Gate | Runs on | Status |
|---|---|---|
| Host build | every push | wired in `.github/workflows/ci.yml` |
| `check-backend` | every push | wired in `.github/workflows/ci.yml` |
| Provenance verification | every push | wired; clones the public base tree |
| Arduino example compile | every push | wired, the matrix in `ci.yml` |
| `check-alloc` | every push | wired; requested versus actual allocator reservation |
| `check-plan` | every push | wired; five-phase memory plan, no weights needed |
| `check-kv` | every push | wired; KV bytes, length, reset, context and prefix reuse |
| `check-serving` | every push | wired; backend contract, feature bits and the stop predicate |
| `check-version` | every push | wired; compares `rt_version.h` with `library.properties` |
| `check-manifest` | every push | wired; synthetic container, no weights needed |
| `check-envelope` | every push | wired; 41 checks under ASan/UBSan, no weights needed |
| `check-untrusted` | every push | wired; ASan/UBSan, deterministic cases plus model 2 |
| Fuzz smoke | every push | wired; short libFuzzer runs on all three parsers |
| Atomicity failure injection | every push | wired; 11 checks on the host |
| Host regression on the committed second model | every push | wired; inspect, generate and atomic switch |
| `check-model-tool` | every push | wired; Python and firmware inspectors agree, SD and flash deploy |
| `check-bench-reports` | every push | wired; schema and evidence checks on the committed reports |
| `check-perf-suite` | every push | wired; performance manifest, parser, aggregate rule, committed records and baseline freeze |
| Board performance capture | manual, local board | P4.1 records; not host CI, needs the board and models |
| `arduino-lint` | every push | wired; Library Manager compliance, 0 errors |
| Reproducible release archive | every push | wired; builds twice, compares, verifies `SHA256SUMS` |
| `check-affinity` and `make run` | local hardware run | wired in `tools/hardware_ci.py`; `make run` stays `SKIPPED` when the research weights are absent |
| `serve_demo` acceptance | local hardware run | wired; needs the board and a model on SD |
| Lifecycle, placement and device acceptance | local hardware run | wired; needs the board |
| Local hardware qualification | before each release | wired; separate from host CI, needs the board and model artifacts |
| Scheduled GitHub hardware execution | not run | `SKIPPED`, intentionally out of scope |
| Runtime baseline lock | every push | wired; `make check-runtime-baseline` verifies `runtime.lock.json` |
| Hardware qualification parser | every push | wired; `tools/hardware_ci.py self-test` runs on the host |

The committed second model removed the fixture blocker for inspection,
generation and atomic switching. Gates that need the reference weights or the
board still print an explicit notice rather than reporting a false pass. P4.3
moves them to a local hardware qualification run without folding them into
host CI. Self-hosted runner registration and scheduled GitHub execution are
intentionally out of scope; the local run and its archived capture are the
evidence. See `docs/HARDWARE-CI.md`.

## Security, integrity and determinism

- Model files and manifests are untrusted input. Parsers get bounds checks,
  integer-overflow checks, size limits and fuzzing.
- Integrity and authenticity are separate. SHA-256 answers "is this the file I
  expect"; a signature answers "who produced it".
- Loading is atomic and rollback-safe.
- Greedy ids are deterministic within a build. Cross-toolchain bit-exactness is
  not promised; the integer kernels are exact, but logit CRCs are not portable.
- A cancelled request must leave the context in a defined, reusable state.

## Licensing

- Runtime code: GPL-3.0-only, with SPDX identifiers in source files.
- Model weights: a separate licence, recorded per model. The runtime licence
  does not grant redistribution rights for weights.
- Tokenizer assets: a separate licence, recorded per asset.
- An SPDX identifier in the manifest is useful metadata. It does not by itself
  establish redistribution rights.
- A model bundle ships its own `LICENSE` and provenance record.

## Release dependencies

```
v0.2.0 model contract
   |
   v
v0.3.0 execution generalisation
   |
   v
v0.4.0 memory engineering
   |
   v
v0.5.0 developer experience
   |
   v
v0.6.0 serving and integration
   |
   v
v0.6.1 serving board acceptance
   |
   v
v0.6.2 verified consumer installation
   |
   v
v0.6.3 attention geometry and native integration
   |
   v
P4 hardware qualification and regression
```

CI and provenance verification are continuous from v0.1.x and are not tied to a
release boundary.

Hard dependencies:

- v0.3.0 needs the v0.2.0 manifest, inspect API and at least two
  redistributable test models.
- v0.4.0 needs the v0.3.0 envelope, the manifest memory fields, and the storage
  benchmark.
- v0.5.0 needs the v0.4.0 memory API.
- v0.6.0 needs the v0.5.0 frozen public API and a streaming backend.
- v0.6.1 needs the v0.6.0 serving layer and board access.
- v0.6.2 needs the published library and a working consumer installation.
- v0.6.3 needs the v0.6.1 serving layer, the v0.5.0 public API, an ESP-IDF
  toolchain and the reference board.
- P4 needs the v0.6.3 engine and captures, the reference board, a trained
  3.87M MoE model, and a local serial connection for the hardware suites.

## Explicitly out of scope

- Arbitrary Hugging Face checkpoint support until a later, explicit decision.
- Non-greedy sampling (temperature, top-p, seed) unless a later release adopts
  it.
- Boards outside the ESP32-S3 family during 0.x.
- Distributed inference, and batching multiple requests on one MCU.
- Training or fine-tuning.
- Publishing manuscript, paper or submission assets.
- New inference features during P4; P4 is qualification and regression only.
- Rewriting the frozen `v1.2.0`, `v1.3.0` or `v1.3.1` tags in
  `esp32s3-inference`.

## Change control

- The runtime API follows semver. During 0.x a breaking change is allowed, but
  it is documented and gets a minor bump.
- Container and schema versions are monotonic and independent.
- A release tag is immutable. Fixes go into a new tag; the existing tag and its
  archive are never replaced.
- Provenance is regenerated whenever a core file changes, and the regenerated
  records are committed with the change.
