# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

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
- `tools/m8_manifest.py`: derive a manifest from a container and sidecar, or
  `--check` for drift. Hand-edited derived fields cannot pass.
- `host/check_manifest.sh` (30 assertions, synthetic container) and
  `host/check_version.sh`, both wired into CI.
- `.github/workflows/ci.yml`: host build, backend regression, version
  consistency, manifest regression, provenance regeneration and both Arduino
  example builds on every push.
- `docs/ROADMAP.md`: the versioned technical roadmap, release contracts,
  architecture boundary, security and licensing rules.

### Changed

- New error codes distinguish a bad manifest (`RT_ERR_MANIFEST`), corruption
  (`RT_ERR_CORRUPT`), a newer container/schema/runtime requirement
  (`RT_ERR_RUNTIME_TOO_OLD`), a hash mismatch (`RT_ERR_INTEGRITY`) and a
  missing id (`RT_ERR_NOTFOUND`).
- The runtime API version now has one source of truth, `src/rt_version.h`,
  checked against `library.properties` in CI.

### Notes

- v0.2.0 is in progress. Loading is atomic up to commit: inspect and
  validation failures leave the running model in place, but a commit failure
  (allocation or sanity) still empties it. Holding two int8 arenas at once does
  not fit on this board. `docs/MANIFEST.md` states the limit.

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

[0.1.0]: https://github.com/dhruvkotian/esp32s3-llm-runtime/releases/tag/v0.1.0
