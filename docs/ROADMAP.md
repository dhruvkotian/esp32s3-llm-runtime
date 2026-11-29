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
      INT8 KV `head_size == 8` guard landed in v0.2.0, and the full envelope is
      enforced as of this release. `synthetic48-q8` exercises a different
      geometry end to end.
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

**Acceptance criteria.**

- [ ] The planner accounts for allocator alignment and metadata, stack and DMA
      reservations, camera or audio buffers when enabled, KV cache growth,
      expert staging, fragmentation, and a safety reserve.
- [ ] `requiredMemory()` is available before load and matches observed peak
      within a documented tolerance.
- [ ] KV management supports reset, context capping and prefix reuse.
- [ ] Prefix reuse requires matching token ids, model identity, tokenizer,
      RoPE configuration and cache precision. A mismatch forces a reset.
- [ ] Expert staging uses a hot set with an explicit eviction policy.
- [ ] Storage backends are benchmarked, not assumed:

      | Backend | Role |
      |---|---|
      | PSRAM | hot expert cache |
      | Main flash partition, memory-mapped | read access candidate |
      | SD card | model deployment and cold storage |

- [ ] The storage benchmark measures random-access latency, sustained reads,
      cache misses, mapping overhead and available mapping capacity.
- [ ] Flash is not adopted as the primary paging source until those
      measurements exist. Mapping capacity is shared with the application and
      is read-only.
- [ ] A no-PSRAM profile is tested, or the limitation is stated explicitly.
- [ ] Energy per token is recorded in the compatibility matrix.

**Dependencies.** v0.3.0 envelope, plus the memory fields in the v0.2.0
manifest.

**Out of scope.** Swap files, compression of expert weights, and multi-model
residency beyond the documented cache slots.

### v0.5.0: Developer experience

**Objective.** Make the stable API easy to build, convert, deploy and measure.

**Contract.** The public API is frozen for the 0.x line, with a documented
deprecation policy. Tooling is versioned and tested.

**Acceptance criteria.**

- [ ] CI runs the host build, `check-backend`, `check-affinity`, the host
      regression, provenance verification and the Arduino example build on
      every push.
- [ ] Reproducible builds are documented and checked where the toolchain
      allows.
- [ ] A multi-configuration CI matrix covers the supported envelope.
- [ ] Conversion and deployment tooling supports SD and the flash partition.
- [ ] A benchmark harness emits machine-readable results.
- [ ] Examples cover minimal generation, streaming, cancellation, model
      switching and error handling.
- [ ] The API freeze and semver policy are published.
- [ ] Distribution workflows (Arduino Library Manager and PlatformIO) are
      prepared, if the licensing and fixture questions are settled.

**Dependencies.** v0.4.0 memory API.

**Out of scope.** Hosted model hosting, and any change that breaks the frozen
API without a major-version decision.

### v0.6.0: Serving and integration

**Objective.** Serve requests, not just run one generation.

**Contract.** Serving is separate from inference. A single inference context
can be correct while a concurrent request queue is not, so queueing, session
ownership and cancellation have their own semantics.

**Acceptance criteria.**

- [ ] A backend interface exposes streaming, cancellation, timeouts,
      statistics and capabilities.
- [ ] The one-worker serving architecture is documented, including queue
      behaviour under load.
- [ ] Session ownership is explicit: who may cancel, what happens to a
      cancelled request, and when a context becomes reusable.
- [ ] Cancellation leaves the context in a defined state.
- [ ] The ParoClaw adapter uses only the backend interface.
- [ ] Persistent agent memory and hardware tools remain in ParoClaw (Layer 3),
      not in the runtime.

**Dependencies.** v0.5.0 stable public API.

**Out of scope.** Multi-device inference, training, and agent memory inside the
runtime.

## CI gates

CI starts with v0.1.x and is part of the contract, not a v0.5.0 feature.

| Gate | Runs on | Status |
|---|---|---|
| Host build | every push | wired in `.github/workflows/ci.yml` |
| `check-backend` | every push | wired in `.github/workflows/ci.yml` |
| Provenance verification | every push | wired; clones the public base tree |
| Arduino example compile | every push | wired, four examples |
| `check-version` | every push | wired; compares `rt_version.h` with `library.properties` |
| `check-manifest` | every push | wired; synthetic container, no weights needed |
| `check-envelope` | every push | wired; 41 checks under ASan/UBSan, no weights needed |
| `check-untrusted` | every push | wired; ASan/UBSan, deterministic cases plus model 2 |
| Fuzz smoke | every push | wired; short libFuzzer runs on all three parsers |
| Atomicity failure injection | every push | wired; 11 checks on the host |
| Host regression on the committed second model | every push | wired; inspect, generate and atomic switch |
| `check-affinity` and `make run` | self-hosted runner | need the stories260K research weights |
| Lifecycle, placement and device acceptance | self-hosted runner | need the board |

The committed second model removed the fixture blocker for inspection,
generation and atomic switching. Gates that need the reference weights or the
board still print an explicit notice rather than reporting a false pass.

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

## Explicitly out of scope

- Arbitrary Hugging Face checkpoint support until a later, explicit decision.
- Non-greedy sampling (temperature, top-p, seed) unless a later release adopts
  it.
- Boards outside the ESP32-S3 family during 0.x.
- Distributed inference, and batching multiple requests on one MCU.
- Training or fine-tuning.
- Publishing manuscript, paper or submission assets.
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
