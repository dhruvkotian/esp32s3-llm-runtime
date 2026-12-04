# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.6.3] - 2026-12-03

Attention geometry and native integration release. The reference model's token
ids are unchanged. The Layer 2 public API stays source-compatible, and the
Layer 1 facade gains two additive calls.

### Added

- INT8 K/V cache coverage for head sizes 16 and 32, and the narrow 8-wide
  single-KV case. A 16-byte K record holds one 16-wide head or two halves of a
  32-wide head. An 8-wide model with more than one KV head still requires an
  even KV-head count. Odd head sizes and the 8-wide odd-KV layout are refused
  before allocation. This is a kernel geometry change; it does not widen the
  general model envelope.
- Complete attention-path evidence for head sizes 8, 16 and 32 crossed with
  8, 2 and 1 KV heads. Nine deterministic fixtures are compared with the
  independent fp32 numpy reference at 67 positions per cell on the host, then
  run on the board for 297 checks. This covers the attention geometry matrix;
  it does not make every model that uses one of these head sizes a supported
  model. See `docs/GEOMETRY-VALIDATION.md`.
- Native ESP-IDF integration. The repository root is an ESP-IDF component
  that builds the same Layer 1 engine as the Arduino adapter, with no Arduino
  header in the native build. `examples/idf_minimal` mounts the card, loads
  `default.m8`, tokenizes and generates 32 tokens through `rt_core.h`.
  `tools/run_idf_minimal.py` repeats the build, flash and capture. The same
  prompt produces the same 32-token continuation under both integrations. See
  `docs/NATIVE-INTEGRATION.md`.
- ESP Component Registry packaging. `idf_component.yml` publishes the native
  Layer 1 component as `dhruvkotian/esp32s3-llm-runtime`, and
  `examples/idf_component_manager` installs it with the ESP-IDF Component
  Manager. The registry archive excludes the Arduino adapter, host port, docs,
  logs and research models. See `docs/DISTRIBUTION.md`.
- Layer 1 additions: `rt_core_unbind_moe()` drops a bound sidecar and keeps
  the dense model loaded, and `rt_core_encode_ex()` adds cancellation and a
  distinct capacity result to token encoding.

### Fixed

- Dual-core attention worker lifetime. The caller now waits with a bounded
  deadline, cancels and joins before it recomputes the worker's head rows, and
  refuses to reuse the model when the target's task stop cannot join. A
  retired split is retried by re-applying the worker policy. The
  `RT_TEST_ATTN` delay hooks are compiled only in validation builds.
- Tokenizer cancellation and capacity. `tok_encode_ex()` reports
  `TOK_ERR_CANCELLED` and `TOK_ERR_CAPACITY` instead of truncating a prompt,
  and the runtime propagates those errors. Parsing builds a sorted vocabulary
  index, so encoding uses a binary search rather than a scan per piece.
- Transactional MoE binding. A candidate sidecar is staged while the previous
  one is still live, and the previous state is restored if the bind fails.
  A failed prefill also clears the sequence before the error is reported.
- Provenance records. `SOURCES.sha256` and
  `provenance/core-vs-798a075.patch` now match the hardening and INT8 K/V
  changes, and applying the patch to `798a075` reproduces every core file.

### Changed

- `make check-geometry` now builds nonzero structured fixtures, checks the
  loaded projection shapes, rotary indexing, attention selection and
  query-to-KV ratio, and compares logits with the independent reference. It
  still checks int8 K/V against fp32 K/V across the hot window and every
  four-at-a-time tail.
- CI runs `arduino-lint` in update mode, which is the supported mode once the
  library name is present in the Library Manager index.

## [0.6.2] - 2026-12-03

Documentation and installation release. No inference, container, manifest or
public API change from 0.6.1.

### Added

- Consumer install verification for 0.6.1 from the public Arduino Library
  Manager index, in an isolated `arduino-cli` environment. Both the installed
  library root and a copied consumer sketch compiled, flashed and generated 32
  tokens. Raw captures are
  `logs/hw/minimal_generate_2026-12-02_cold.log` and
  `logs/hw/minimal_generate_2026-12-02_reboot.log`, with the details in
  `docs/REGRESSIONS.md`.
- `docs/ARCHITECTURE.md`, `docs/BUILD.md` and `examples/README.md` as the
  documentation index, with the hardware regression record moved to
  `docs/REGRESSIONS.md`.
- A real reference board photograph at `docs/assets/reference-board.jpg`.

### Changed

- `README.md` is now a product page: what the library does, board and hardware
  requirements, installation, a minimal working example, actual serial output,
  model conversion, benchmark results, limitations and documentation.
- Installation and example builds document the Library Manager consumer path.
  `--library .` is now described only as the checkout path.
- The committed `synthetic48-q8` smoke model is installed as
  `/sdcard/models/default.m8`, which is a path the default `loadModel()` search
  actually checks.

### Fixed

- The README build command passed `--library .`, which cannot work for a
  Library Manager consumer. Consumers now omit the flag and copy the sketch out
  of the installed library.
- The getting-started model copy used `/sdcard/models/synthetic48-q8.m8`, which
  `loadModel()` never searches. The destination is now the default path.
- The serial model installer instructions omitted that `examples/sd_install`
  must be flashed before `tools/sd_install.py` can transfer a file.

## [0.6.1] - 2026-11-29

### Fixed

- Dual-core attention worker lost its completion target when the serving
  worker generated on a different task from the one that loaded the model.
  `dc_start()` recorded the caller of the first forward pass, which is the
  model loader, so a later forward from the serving worker notified the loader
  task and waited forever on its own handle. The first board request therefore
  dequeued and stalled with no token and no `onDone()`. The worker now
  refreshes `attn_main` on every pass and remembers the core it was created
  on. If the caller moves to another core the worker is recreated; a same-core
  caller keeps the existing worker. Fix in `src/core/llm.c` and `src/core/llm.h`.
- `Config::queueDepth` admitted one extra request. `submit()` compared
  `queued_`, which excludes the running job, with `capacity_`, so depth 4
  accepted one running plus four waiting requests. The limit and the reported
  `queueDepth` and `queueHighWater` now count every outstanding request,
  including the one that owns the context. Fix in `src/LlmService.cpp` and
  `docs/SERVING.md`.

### Added

- `examples/serve_validation/`: board acceptance for queue depth and FIFO
  order, queued and running cancel, sink cancel, whole-request timeout,
  streaming, slow consumer, bounded output backpressure, two streams, resource
  watermarks, 100 mixed requests and three init/shutdown cycles. The sketch
  prints one line per check and ends at `SERVE_VALIDATION_DONE`.
- `docs/SERVING-HARDWARE-VALIDATION.md` with the measured results and the raw
  captures under `logs/hw/`. The run completed 51 checks with 0 failures.
- `serve_validation` is part of the Arduino example compile matrix.

### Changed

- `docs/SERVING.md` states the outstanding-request counting rule and links the
  board results.

## [0.6.0] - 2026-11-29

### Added

- v0.6.0 Stage 1 serving contract (`src/LlmBackend.h`): `llm::Backend`,
  `Request`, `TokenSink`, `Result`, `Capabilities` and `ServiceStats`, with no
  Arduino or engine header. `LlmRuntime::capabilities()` reports the model and
  serving feature bits. Additive; no behaviour change. The serving bits
  (cancel, timeout, queue) stay clear until their stages land.
- `host/serving_probe.cpp` and `make check-serving`: a C++ compile of the
  header plus a synchronous fake backend. It proves the feature bits match
  `RT_FEAT_*`, that the interface needs no board headers, and that a token
  sink returning false is reported as a cancel.
- v0.6.0 Stage 2 cancellation and timeouts: `GenerateOptions::cancelFlag` and
  `GenerateOptions::timeoutMs`, polled before each prompt forward and each
  generated token, so the overshoot is at most one forward pass.
  `RT_ERR_CANCELLED` (-117) and `RT_ERR_TIMEOUT` (-118) are new. Either stop
  clears the KV cache and the retained prefix, keeps the model loaded and
  records the partial statistics. The shared predicate is
  `src/rt_serve.h`, tested at its boundaries by `make check-serving`.
- v0.6.0 Stage 3 single-worker queue: `src/LlmService.h` implements
  `llm::Backend` with one pinned FreeRTOS task and a bounded FIFO (default
  depth 4, maximum 8). `submit()` copies the prompt or ids and never blocks;
  a full queue returns 0 and counts as rejected. `cancel()` works for a queued
  or a running id, `wait()` reports `kBusy` on its own budget, and every
  accepted request gets `onDone()` on the worker task. `examples/serve_demo`
  and `docs/SERVING.md` cover the behaviour and the ownership rules.
- v0.6.0 Stage 4 session and context ownership: `LlmService::activeRequest()`
  names the request that owns the one inference context, and `idle()` reports
  when it is reusable. The context returns to the pool when `onDone()` fires;
  a cancel or timeout clears it, a success keeps the prefix. The rules are in
  `docs/SERVING.md`.
- v0.6.0 Stage 5 prefix reuse across requests: the worker does not reset
  between successful requests, so the runtime's verified prefix reuse applies
  to the queue. `llm::ServiceStats::prefixReusedTokens` reports the skipped
  prefill tokens since `begin()`. A model switch, policy change, cancel or
  timeout drops the prefix.

## [0.5.0] - 2026-11-29

### Added

- v0.5.0 Stage 1 public API freeze (`docs/API.md`): the core, advanced and
  diagnostic tiers, the compatibility and deprecation policy, the lifecycle
  guarantees, the error model and the ownership rules. `begin()` and the
  `generate()` and `generateTokens()` families gain default-argument overloads,
  and `examples/minimal_generate/` is the smallest core-API sketch. No
  behavior changes.
- v0.5.0 Stage 2 model tooling (`tools/model_tool.py`): `convert`, `inspect`,
  `verify`, `deploy` and `benchmark` over the existing `.m8` container and v3
  `MOE1` sidecar. `convert` builds a bundle and a manifest from a container or
  a supported checkpoint; `verify` re-derives the manifest facts from the
  bytes and compares the SHA-256 values; `deploy` stages SD files and writes
  the 16-byte-prefixed flash image. No arbitrary framework support is added.
- v0.5.0 Stage 3 PC-side inspector: `inspect` prints the model id,
  architecture, dense or MoE configuration, quantisation, tokenizer identity,
  context, tensor sizes, checksums, the internal and PSRAM requirement range,
  storage and `SUPPORTED` or the named failure. `host/inspect_json.c` links the
  real `rt_model_inspect()`, and `host/check_model_tool.sh` proves the Python
  verdict matches the firmware on dense, MoE, out-of-envelope, legacy,
  tampered and manifest-contradicting fixtures.
- v0.5.0 Stage 4 machine-readable benchmarks (`tools/bench_report.py`): schema
  v1 with the firmware version, model hash, board, architecture, quantisation,
  context, top-k, results, memory, cache conditions and a required correctness
  verdict. `docs/examples/` holds the reports generated from the committed
  v0.4.0 captures, and `make check-bench-reports` validates them. The raw UART
  logs stay the primary evidence.
- v0.5.0 Stage 5 CI and packaging: `arduino-lint` in Library Manager mode, a
  `model-tool` job for the inspector cross-check and the SD and flash
  deployment tests, and an `archive` job that builds the release twice and
  compares the bytes. `tools/release_archive.py` reproduces the published
  v0.4.0 assets exactly. `library.json` adds the PlatformIO manifest, and
  `src/ESP32-S3_LLM_Runtime.h` is a compatibility header whose name matches
  `library.properties`; `check-version` now also checks `library.json`.
- v0.5.0 Stage 6 developer guides: `docs/INSTALL.md`, `docs/TUTORIAL.md`,
  `docs/CONVERSION.md`, `docs/HARDWARE.md`, `docs/BENCHMARKING.md` and
  `docs/DISTRIBUTION.md`. `docs/SUPPORTED-MODELS.md` is generated by
  `tools/gen_compat_table.py` from `src/core/llm.h`, `docs/COMPATIBILITY.md`
  and the committed manifests, and `make check-compat-table` fails on drift.
  The PlatformIO decision is recorded: source dependency, not a registry
  submission for v0.5.0. The Arduino Library Manager submission is prepared
  and linted; the registry pull request needs the maintainer's account.

## [0.4.0] - 2026-11-29

### Added

- v0.4.0 Stage 3A KV-cache manager (`docs/KV-CACHE.md`): `src/core/kv_cache.c`
  now owns every context-sized allocation (fp32 K/V, int8 copies and scales,
  hot window, rotary table, attention scratch) and tracks the number of valid
  positions. `forward_impl()` appends one position at a time, `pos == 0`
  starts a new sequence, a gap is refused, and `rt_core_reset_cache()` clears
  the sequence. Reset is O(1); every read is bounded by the valid length, so
  stale keys and values are never observable. `make check-kv` pins the byte
  formulas and the reset, truncate and replay paths against the committed
  fixture. The golden top-1 and top-2 sequences are unchanged.
- v0.4.0 Stage 3B configured context length: `LlmRuntime::Config::contextLength`
  reserves a shorter context than the model maximum. `rt_core_load_ctx()` and
  `model_commit_ctx()` size the KV caches and rotary table to it, the effective
  context is restored on a failed switch, and `requiredMemory()` plans the
  smaller requirement. Values outside 16..seq are refused before the live
  model is touched. `host/kv_probe.c` proves a short context reproduces the
  full-context logits bit for bit.
- v0.4.0 Stage 3C cache lifecycle: `generate()` and `generateTokens()` start a
  fresh sequence, invalidating anything that cannot be reused, and
  `resetContext()` clears the sequence without unloading the model. A prompt
  that does not fit returns `RT_ERR_CTX` (`-116`) before anything is written;
  a generation that reaches the context limit sets `stats().contextLimited`.
- v0.4.0 Stage 3D prefix reuse: `rt_core_begin_prompt()` keeps the longest
  common prefix of the new prompt and the retained one, and
  `rt_core_end_prompt()` records the prompt the cache now holds. Reuse needs
  matching token ids and a matching identity fingerprint (weights CRC,
  tokenizer CRC, geometry, configured context and KV format), never just
  matching text. The final prompt token is always forwarded so its logits
  exist, at most 256 leading ids are retained, and `stats().prefixReused`
  reports the saving. A model load, a context reset, a MoE rebind or a router
  change drops the retained prefix.
- v0.4.0 Stage 3E KV benchmark (`docs/KV-BENCH.md`): `examples/kv_bench/`
  measures exact KV bytes, prefill, decode, identical and shared prefix reuse,
  reset cost and heap low-water marks at contexts 64, 128, 256 and 512.
  `LlmRuntime::kvBytes()` exposes the manager's byte breakdown. The capture
  is committed raw at `logs/hw/kv_bench_2026-11-29.log`: 40 checks, 0
  failures. An identical prompt drops TTFT from about 143 ms to 3.7 ms and a
  shared 40-token prefix to about 29 ms, with top-1 agreement at every
  context.
- v0.4.0 Stage 4A expert-cache audit (`docs/EXPERT-CACHE.md`): where the
  sidecar and per-layer arena live, how Mode A and Mode B move weights, what
  the hit, miss and eviction counters mean, how a switch invalidates the
  cache, and how the FFN hook sits next to the attention worker. The audit
  records the gap to the Stage 4 objective (no storage fetch, no bounded hot
  set, no policy, implicit entry identity, four-expert cap) and proposes an
  additive streamed source mode with a version 3 sidecar. No code changes.
- v0.4.0 Stage 4B expert cap: `MOE_MAX_EXPERTS` rises from 4 to 8, so a
  sidecar may carry up to eight experts and top-k may reach eight. The cap is
  a limit, not a default: a 4-expert sidecar and the resident path are
  unchanged, and the published throughput row still refers to the frozen
  4-expert build. The fixed arrays grow `moe_ctx_t` by 544 bytes of internal
  SRAM and `moe_trace_rec_t` by 36 bytes, so the optional 4,096-record trace
  grows by 147,456 bytes of PSRAM to 475,136. `make check-moe` adds an
  8-expert version 2 fixture and `make check-moe-cache` adds an 8-expert
  version 3 fixture that fills the clamped eight-slot arena.
- v0.4.0 Stage 4B streamed expert source and hot set: sidecar version 3 adds a
  per-expert CRC-32 table at header offset 260, and `moe_bind_ex()` selects
  `RESIDENT` (the default, unchanged) or `STREAMED`. A streamed bind maps only
  the header and router and fetches whole expert blocks from the file or
  partition into a bounded PSRAM arena. `DISABLED`, `LRU`, `ORDER_AWARE` and
  `STATIC` policies are available; a slot is tagged with the sidecar identity
  so a rebind cannot reuse a stale block. Every streamed read is CRC-checked
  before a kernel sees it, and a short read or mismatch fails the forward
  without committing KV. `rt_core_bind_moe_ex()`, `rt_core_set_moe_cache()`,
  `LlmRuntime::Config` and `LlmRuntime::setMoeCache()` expose the controls.
  `make check-moe-cache` adds 200 ASan/UBSan checks over finite synthetic
  weights: resident and streamed logits are bit-identical, LRU and STATIC
  counters are pinned, reset and rebind invalidate the hot set, and a corrupt
  block, an undersized capacity and a streamed version 2 sidecar are refused.
- v0.4.0 Stage 4C planner terms for the streamed hot set: `rt_plan_model_t`
  now carries the sidecar header, router and expert-block sizes, and
  `rt_plan_config_t` carries the source, policy and requested capacity. A
  streamed plan counts `header + router` and `slots * expert_bytes` instead of
  the whole file, using the same clamp as `cache_alloc()`. The plan reports
  `kv_psram`, `kv_internal`, `moe_sidecar_psram`, `moe_cache_psram`,
  `moe_staging_psram` and `moe_cache_slots`, and
  `LlmRuntime::MemoryRequirements` mirrors them. `requiredMemory()` includes a
  declared sidecar, and `bindMoe()` and `setMoeCache()` refresh the active plan
  after the source or arena changes. `make check-plan` covers the resident,
  streamed, disabled, clamped and short-capacity cases, and
  `make check-manifest` pins the geometry the planner reads.
- v0.4.0 Stage 4D board policy comparison: `tools/moe_upgrade_v3.py` upgrades a
  version 1 or 2 sidecar to version 3 by copying the payload byte for byte and
  rewriting only the version, the layer mask and the per-expert CRC table, so
  the published 4-expert sidecar can be measured in streamed mode without
  regenerating experts. `LlmRuntime::rebindMoe()` swaps source, policy,
  capacity and static mask without reloading the model or remounting storage,
  and a failed rebind leaves the model dense and usable.
  `examples/moe_policy_bench/` runs six arms on one model and one sidecar:
  resident, streamed disabled, LRU at two and four slots, order-aware at two,
  and static at three. All six produce the frozen top-2 sequence
  (`checks=6 fails=0`). Four slots hold the whole 4-expert set and reach
  121.81 tok/s against 122.18 resident with four storage reads, while two
  slots thrash at 2.65 to 2.76 tok/s. The raw capture is
  `logs/hw/moe_policy_2026-11-29.log`.
- v0.4.0 Stage 4E failure and lifecycle matrix (`docs/EXPERT-CACHE.md`):
  `host/moe_fault_probe.c` drives the streamed source through a missing
  sidecar, bad magic, bad header CRC, a missing expert block, a short read, a
  per-expert CRC mismatch and an invalid expert index. It then covers zero,
  undersized, one-block, oversized and eight-slot capacities, an injected
  arena allocation failure, all four policies, repeated rebind, model switch,
  failed load, failed bind, cache clear, sidecar switch and free/re-init.
  Every storage fault either refuses or recovers; a failed fetch leaves the
  valid KV length and the emitted-token count unchanged, a partial block never
  becomes a hit, and a retry after repair reproduces the clean logits. The
  top-1 and top-2 golden sequences match the resident baseline under every
  policy and both access modes. `make check-moe-faults` runs 388 checks under
  ASan/UBSan with allocation fault injection. A fragmented PSRAM heap is not
  reproducible on a host, so its observable allocation failure is injected
  instead.
- v0.4.0 Stage 5 storage backend comparison
  (`docs/STORAGE-BACKEND-COMPARISON.md`): the expert loader can now stream the
  same sidecar from a file, from a raw flash partition, or from a read-only
  mapping of that partition. `rt_partition_map()` and
  `rt_partition_unmap()` extend the platform boundary, and
  `rt_core_bind_moe_partition_ex()` and `LlmRuntime::bindMoePartition()` bind
  the new sources. Partition images use a 16-byte prefix so the image stays
  aligned; the loader stages every block into the PSRAM hot set, so a skewed
  mapping still works in both access modes. The board comparison runs the same
  707,456 B sidecar and the same 24-token trace three ways. With four slots the whole
  4-expert set fits and SD, partition reads and mapped mode A all reach about
  121.6 tok/s decode, though the 24-token call is 487 ms on SD against 348 ms
  on the mapped source because the reads land in the first token. With two
  slots the set thrashes and mapped mode A reaches 6.14 tok/s against SD's
  2.65. Mapped mode B lowers the average fetch from 50.2 ms on SD to 15.9 ms,
  but it is 14 percent slower in the steady state (104.52 against 121.72
  tok/s) because the kernels read the PSRAM block directly instead of a layer
  slice staged in internal SRAM. Mapping setup is about 50 us, uses 104 B of
  internal heap and no PSRAM, and the whole 9.875 MiB `ffat` area maps
  successfully. The raw capture is `logs/hw/storage_2026-11-29.log`.
  `make check-storage` adds 108 host checks for all three backends, alignment
  and backend switching.
- v0.4.0 Stage 6 no-PSRAM profile (`docs/NO-PSRAM.md`): a `PSRAM=disabled`
  build now serves `RT_MEM_SPIRAM` requests from internal memory when the
  external heap is absent, and the planner retiers every external item to
  internal so a model that fits is `SUPPORTED` and one that does not is
  `INSUFFICIENT_INTERNAL` with the failing allocation named. `begin()` still
  refuses an absent part by default through `Config::requirePsram`; the profile
  opts in explicitly. On the board a 14,280 B synthetic model loads and
  generates entirely from internal SRAM, and the 290,816 B model is refused
  before allocation while the small model stays usable. The capture is
  `logs/hw/no_psram_2026-11-29.log` with 12 of 12 checks passing.
- v0.4.0 Stage 6 energy harness (`docs/ENERGY.md`): `examples/energy_bench`
  fixes the clock, the card state and the radio, prints timestamped idle,
  prefill and decode windows, and runs 128 greedy tokens after a 128-token
  prefill. The committed capture records a 5.000 s idle window, 0.506 s of
  prefill, 0.881 s of decode and 145.31 tok/s. Power and energy per token are
  not recorded: this environment has no current-sense instrument, and the
  document states that as the blocker instead of substituting a datasheet
  number.
- v0.4.0 Stage 1 memory and storage baseline (`docs/MEMORY-BENCHMARKS.md`).
  `examples/mem_bench/` measures internal SRAM, PSRAM, stack and DMA headroom
  across load, MoE bind, three model-switch round trips and teardown, plus SD
  and memory-mapped flash at 4, 16 and 64 KiB. `tools/bench_summary.py`
  reports median, p95 and worst latency from the raw capture, and
  `tools/capture_gate.py` starts the sketch only after the host attaches.
- `make check-tools` and a CI step for the summariser self-test.
- The Stage 1 capture records that the KV footprint is the fp32 caches plus
  the int8 copies, scales, rotary table and internal hot window, not the int8
  part alone. On stories260k that is 1,052,672 B, about 4x the int8-only
  estimate.
- v0.4.0 Stage 2 allocation inventory (`docs/ALLOCATIONS.md`): every model,
  sidecar, tokenizer and decode allocation with its expression, tier,
  alignment, phase and lifetime. `rt_mem_snapshot()` and `rt_alloc_size()`
  expose the measured heaps and the allocator's reservation, and `make
  check-alloc` gates them.
- Host memory planner (`docs/MEMORY-PLANNER.md`): `rt_plan_compute()` rebuilds
  the allocation list for a model and configuration, reports five phases, and
  answers whether the internal and PSRAM tiers can supply the load, including
  the largest contiguous block and a rollback-safe switch. `make check-plan`
  covers the stories260k and synthetic48 plans, fragmentation, no-PSRAM,
  insufficient switch memory and invalid input.
- Planner validation on the board (`docs/MEMORY-BENCHMARKS.md`): the
  stories260k load is planned within 2.4% of the measured heap delta, KV is
  exact, and the switch peak is a documented upper bound 12 to 14% above the
  low-water mark. The capture is `logs/hw/mem_bench_plan_2026-11-29.log`.
- `LlmRuntime::requiredMemory()` (`docs/MEMORY-PLANNER.md`) returns the plan
  before anything is allocated: per-phase internal and PSRAM totals, the
  largest contiguous request, the switch peak and the stack headroom. It uses
  the live heap snapshot and the active model, so the same call answers both a
  first load and a switch. `loadModel()` runs the same check after inspection
  and before `rt_core_load()`, and refuses with `RT_ERR_PLAN_INTERNAL`,
  `RT_ERR_PLAN_PSRAM`, `RT_ERR_PLAN_FRAGMENTED` or `RT_ERR_PLAN_SWITCH` while
  the running model stays usable. `examples/mem_plan/` is the board acceptance
  test: 19 checks, 0 failures, `logs/hw/mem_plan_2026-11-29.log`.

### Fixed

- A streamed expert entry becomes valid only after the complete block has been
  read and its CRC verified. A short read or a bad CRC leaves the previous
  entry in place, so a partial block never hits and a failed fetch never
  advances the KV cache or emits a token.
- The streamed loader no longer requires a 16-byte-aligned mapping. Every fetch
  stages the whole block into the aligned PSRAM hot set, so aligned and skewed
  mappings work in both access modes. `moe_direct_aligned()` was removed and
  `setAccess(2)` no longer refuses a skewed mapping.
- A model identity change invalidates every expert-cache entry, including the
  entries that a rebind to the same file would otherwise reuse.

### Known limitations

- Energy per token is not measured. There is no current-sense instrument in
  this environment; the timing half is committed and the missing power
  measurement is stated as the blocker in `docs/ENERGY.md`.
- The no-PSRAM profile is tested with a 14,280 B synthetic model on a
  `PSRAM=disabled` build. The board still has the part fitted, and the profile
  disables only the firmware's use of it.
- The storage comparison is one board, one card, one sidecar geometry and one
  24-token trace. Its absolute rates are not portable.
- The Stage 2 preflight is a prediction, not a guarantee against a later
  allocation failure. The runtime still checks every allocation.
- The 2,236-byte Stage 1 stack floor is retained until repeated stress testing
  establishes a safer minimum.

## [0.3.0] - 2026-11-29

### Added

- Shape envelope (`docs/ENVELOPE.md`): the runtime states the dimensions,
  layer counts, head counts, vocabulary, sequence and context it runs, and
  enforces them at load time. `rt_envelope_get()` returns the bounds,
  `rt_shape_check()` answers for a candidate shape, and `rt_kv_kernel()` names
  the K/V path a shape selects.
- `inspect()` reports `shape_supported` and `shape_reason`; the Arduino
  `ModelInfo` exposes `supported` and `unsupportedReason`.
- `host/check_envelope.sh` and `make check-envelope`: 41 checks under
  ASan/UBSan, including a structurally valid 33-layer container that is
  refused without disturbing the live model.
- `host/make_test_model.py` accepts shape overrides, so the envelope test can
  build a valid container outside the envelope.
- MoE sidecar version 2: a per-layer `layer_mask` at header offset 256. Version
  1 keeps its exact meaning (every layer), so existing sidecars still load.
- Per-layer MoE enablement. `moe_set_layer_enabled()`,
  `rt_core_set_layer_enabled()` and `LlmRuntime::setLayerEnabled()` turn one
  layer's MoE hook on or off; a disabled layer runs the dense int8 FFN from the
  backbone model and records no MoE statistics.
- top-k routing from 1 to the expert count. The gate stays a softmax over the
  selected logits, so `k = 2` reproduces the v0.2.0 top-2 arithmetic.
- Deterministic top-k tie-breaking: descending score, then ascending expert id.
  The host probe checks equal-score ties directly.
- Expert-cache statistics: per-request hits and misses, hit rate, evictions,
  occupancy and peak occupancy, plus mode-independent fetch count, bytes and
  time. `LlmRuntime::MoeStats` exposes them, and `moe_trace_rec_t` carries the
  full selection in `ek`/`gk`.
- `host/check_moe.sh` and `make check-moe`: 340 checks under ASan/UBSan across
  a version 2 sidecar with every layer enabled, a version 2 sidecar with mask
  0 (bit-exact dense equivalence), a version 1 sidecar, and a 32-layer version
  2 sidecar at the envelope maximum. The dense control is repeated after the
  k arms have staged experts, so it covers the case a device run found.
- `examples/moe_generalisation/`: board regression for top-k 1..experts, a
  single disabled layer, a mask of 0 against a fresh dense load, and the cache
  statistics. Raw captures are in `logs/hw/`.

### Changed

- `moe_set_top_k()` returns a status and accepts `1..experts`;
  `rt_core_set_top_k()` and `LlmRuntime::setTopK()` return `RT_ERR_ARG` above
  the expert count instead of silently ignoring the call.
- The manifest `moe.top_k` range is `[1, experts]`.
- `docs/MOE.md` documents the version 2 mask, top-k selection and the cache
  counters, and drops the stale claim that eviction and occupancy are not
  measured.
- `host/make_test_model.py` can emit version 2 sidecars with a chosen expert
  count and layer mask.

### Fixed

- The silu and exp interpolation tables had `LUT_N + 1` entries while the
  clamped index can be `LUT_N` and the interpolation reads `i + 1`, so
  `silu(16.0f)` and `exp(-16.0f)` read one float past the end. The tables now
  have a zero sentinel and the clamp arithmetic is unchanged. The host probe
  exercises both edges under ASan.
- The MOE1 layer maximum is 32, not 16, so a sidecar can cover any layer count
  the envelope accepts. The limit was a fixed array size, not a format rule.
- A layer disabled after it routed now reads the `.m8` FFN again. Mode A stages
  experts over the backbone arena, so the v0.2.0 build left that layer holding
  expert weights. The bind now keeps a PSRAM copy of the backbone FFN and
  restores a layer's rows when it is turned off, which keeps the hot arena in
  internal SRAM. A device run of the mask-0 control found it; the host probe
  now stages experts first and then compares the dense logits with the pre-bind
  reference.
- `rt_core_load()` returns `RT_ERR_UNSUPPORTED` for a valid container whose
  shape is outside the envelope, before the live model is touched.
  `llm_init_config()` repeats the check and reports a shape error to direct
  Layer 1 callers.
- `LlmRuntime::ModelInfo` geometry and byte count now come from the container
  header, so legacy models without a manifest report real dimensions.

## [0.2.0] - 2026-11-29

The model contract release. A compatible checkpoint can be selected, inspected
and loaded without rebuilding the firmware, and a failed model load leaves the
previous model usable.

### Added

- Model manifest schema v1 (`docs/MANIFEST.md`): a strict, allocation-light
  JSON parser that rejects unknown keys, duplicate keys, trailing commas and
  non-ASCII escapes. The manifest names the model, records the container and
  schema versions, describes the config and optional MOE1 sidecar, declares
  features, records exact KV memory, and separates runtime, weights and
  tokenizer licences.
- `rt_model_inspect()` and `rt_model_find()`: validate a model from its 4 KiB
  header, embedded tokenizer and manifest without allocating the inference
  working set. `RT_INSPECT_HASH` makes whole-file verification an explicit
  option rather than a side effect.
- `rt_core_load_id()` and the Layer 2 `inspectModel()`, `findModel()` and
  `loadModelById()`: select a checkpoint by manifest id, inspect it first, then
  load and bind the sidecar it declares.
- Atomic loading with rollback. The validated blob is retained as the rollback
  source; a candidate is staged and validated, the old arena is freed, and a
  failed commit re-commits the previous model. The retained blob costs one
  model file of PSRAM and avoids a second int8 arena.
- `host/atomicity_test.c` and `host/rt_faults.c`: 11 failure-injection checks
  covering truncated headers, bad magic, corrupt payload, bad header CRC, an
  unknown manifest id, an allocation sweep, a post-commit failure, a failed
  rollback, reload after a failed rollback and switch-back reproducibility.
- `models/synthetic48-q8.m8` and its manifest: a second, genuinely trained
  checkpoint with a different geometry (dim 48, hidden 128, 4 layers, 4 heads,
  2 KV heads, vocab 512, ctx 256). The corpus is self-authored CC0; the
  tokenizer is MIT; the weights are CC0-1.0. See `docs/MODEL2.md`.
- `tools/gen_corpus.py`, `tools/train_tiny.py`, `tools/pack_m8.py`,
  `host/tok_encode.c` and `tools/ref_check.py`: the corpus, training, packing
  and independent fp32 reference pipeline for the second model.
- `fuzz/fuzz_manifest.c`, `fuzz/fuzz_m8.c`, `fuzz/fuzz_tokenizer.c` and the
  `fuzz/Makefile` targets. The campaigns ran 3.7M manifest, 227K `.m8` and
  2.16M tokenizer executions after the fixes.
- `host/untrusted_probe.c` and `host/check_untrusted.sh`: 56 deterministic
  malformed-input cases under ASan/UBSan, plus a 32-token generation with the
  second model to exercise the fp32 KV fallback.
- `examples/sd_install/` and `tools/sd_install.py`: a serial-to-SD installer
  with 4 KiB chunks, per-chunk acknowledgement and a device-computed SHA-256.
- `examples/model_switch_test/`: 23-check hardware acceptance for discovery by
  id, integrity, loading, switching, failed-switch rollback and memory.
- `docs/FUZZING.md`, `docs/MODEL2.md`, and a v0.2.0 section in
  `docs/COMPATIBILITY.md`.
- CI: an untrusted-input job, second-model and atomicity steps, and a four-
  example Arduino matrix.

### Changed

- Runtime API version and `library.properties` are now `0.2.0`.
- `tools/m8_manifest.py --check` no longer requires `--license-weights` and
  `--license-tokenizer`; they are required only when writing a manifest.
- `rt_model_find()` scans a directory in one pass with constant stack and
  keeps only the lexicographically first matching manifest. The previous
  version put a 32 by 97 byte name array on the stack.
- `model_probe_file()` heap-allocates the 4 KiB header instead of placing it
  on the stack. Both changes keep the device inspect path inside the 8 KiB
  Arduino loop stack.
- `tools/sd_install.py` compares the device read-back hash against the correct
  field.
- `host/make_test_model.py` now emits a real 259-token byte-fallback tokenizer
  and a context large enough for the test prompt. The fixture can be loaded and
  committed, not only inspected.

### Fixed

- `tok_parse()` could overflow the heap when the vocabulary was smaller than
  259 tokens.
- `max_token_length` was trusted for an unbounded allocation.
- `dim * kv_heads` could overflow a signed intermediate in the model geometry
  check.
- `llm_forward_int8()` did not reject a position outside the context. A caller
  that forwarded past `ctx` wrote beyond the KV cache. The runtime now returns
  an error, and the short-context synthetic fixture exercises the guard under
  ASan.
- The INT8 K/V fast path assumed `head_size == 8`. With `head_size = 12` the
  query packing wrote four bytes past `qpad` and corrupted the heap on unload.
  The runtime now uses INT8 weights with the fp32 K/V cache for other head
  sizes. This also removed the accuracy drift the broken path introduced:
  the independent fp32 reference agrees on 16 of 16 tokens.
- `rt_model_find()` overflowed the 8 KiB Arduino loop stack with a 3 KB local
  array on the first on-device call.
- `model_probe_file()` overflowed the same stack with a 4 KiB header buffer.

### Notes

- The atomicity contract is now: **a failed model load must leave the
  previously active model usable.** It is proven by failure injection at each
  stage on the host and by truncated and missing candidates on the board. A
  failed rollback is the only case that empties the context, and it reports
  `RT_ERR_ROLLBACK`. A sidecar that fails to bind after the new model has
  committed is not a model-load failure: the new dense model stays usable and
  the call reports the sidecar error.
- Integrity and authenticity remain separate. The manifest records a SHA-256
  and accepts only `"signature": "none"`; a declared signature is
  `RT_ERR_UNSUPPORTED`.
- The second model has no sanity fingerprint. Loading warns and proceeds;
  the host ids and the independent fp32 reference are the correctness evidence.
- The second model has `head_size = 12`, so it runs on the fp32 K/V fallback.
  It is correct and tested, but its throughput is not comparable with the
  INT8 KV reference rows.

### Measurements

| Check | Result |
|---|---|
| Device acceptance | `SWITCH checks=23 fails=0 pass=1` |
| Host atomicity | `atomicity checks=11 fails=0` |
| Untrusted input | `untrusted checks=56 fails=0` |
| Reference model | t1A and t2A still `MATCH`; 211.25 / 123.02 tok/s unchanged |
| Second model on device | 579.92 tok/s for 8 tokens, fp32 KV, ctx 256 |

The device capture is `logs/hw/model_switch_2026-11-29.log` (2,337 B,
SHA-256 `ff7963b496b4aa5a43386401e85849716d04f03349309656a8d22f1c2c899e72`).

## [0.1.0] - 2026-11-29

First runtime release: the validated int8 engine behind a stable facade, with
the same arithmetic and the same frozen ids as the research firmware.

### Added

- Layer 1 engine under `src/core`, extracted from `esp32s3-inference` at
  `798a075` behind `rt_platform.h`. The transformer arithmetic is unchanged;
  `provenance/` records the diff and lets anyone reproduce it.
- Layer 2 Arduino adapter (`LlmRuntime`): PSRAM checks, SD mount, model
  discovery, the generation loop and statistics. It contains no transformer
  arithmetic, and its header hides the engine types behind a PIMPL.
- `rt_core`, a small C facade over load, bind, forward, encode, decode and
  argmax, used by the adapter and the host port.
- A host build (`host/`) that compiles the exact core for x86-64 and reproduces
  the frozen top-1 and top-2 ids.
- A build-time dot-product backend diagnostic. Every build prints
  `DOT_S8_BACKEND=<name>` and every model load logs it, so a capture records
  which loop produced its ids. A target that is neither Xtensa nor the host
  fails to compile unless `RT_ALLOW_SCALAR_DOT` is set on purpose.
- Configurable attention-worker affinity: `LLM_WORKER_AUTO` (default, the core
  the caller is not on), `LLM_WORKER_SAME`, or a pinned core.
- `docs/COMPATIBILITY.md`, a permanent matrix that ties every throughput figure
  to its board, model, backend, MoE mode and context.
- `examples/lifecycle_test`, which exercises the public API including failure
  and cancellation paths.
- `host/check_backend.sh` and `host/check_affinity.sh` regression tests.

### Fixed

- The inline dot-product guard was `#if defined(__riscv)`. The ESP32-S3 is
  Xtensa, so the scalar loop compiled and throughput halved with identical ids
  and no diagnostic. Selection now lives in `src/core/dot_s8_backend.h`.
- `rt_core_load` stages and validates a new model before freeing the old one,
  so a missing or corrupt blob leaves a working model in place.
- `generateTokens` propagates prompt-forward failures instead of ignoring them.
- `begin` and `end` reset statistics and error state, so a reused runtime does
  not report the previous model's numbers.

### Measurements

ESP32-S3, stories260K + MOE1 sidecar, INT8 weights and KV, context 512. These
are the definitive figures:

| Configuration | Throughput |
|---|---:|
| INT8 top-1, automatic affinity (`LLM_WORKER_AUTO`) | 211.12 tok/s |
| INT8 top-1, measured best (the `t1A` arm) | 211.25 tok/s |
| INT8 top-2 | 123.02 tok/s |
| INT8 top-1, worker pinned to the caller's core | 194.94 tok/s |

`211.12` and `211.25` are the same placement (worker on core 0, caller on
core 1); the difference is run-to-run noise. `123.02` is **top-2**, never
top-1. Earlier notes quoted 123 tok/s as top-1 because the probe's trailing
`stats:` line described its last generation, which was the top-2 arm.

The opposite-core default is measured on this configuration. It is not
guaranteed optimal for every ESP32-S3 application, so benchmark under your own
load before assuming it.

### Known limitations

- Greedy sampling only; non-greedy returns `RT_ERR_UNSUPPORTED`.
- One board profile (ESP32-S3, 8 MB OPI PSRAM, 16 MB flash), context 512.
- No model cache or multi-model switching yet.
- Affinity is measured on an idle loop, not under an application load.

[0.6.3]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.6.3
[0.6.2]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.6.2
[0.6.1]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.6.1
[0.6.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.6.0
[0.5.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.5.0
[0.4.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.4.0
[0.3.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.3.0
[0.2.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.2.0
[0.1.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.1.0
