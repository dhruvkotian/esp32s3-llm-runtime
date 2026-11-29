# v0.1.0 — experimental developer release

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

**This is an experimental developer release.** The engine, the host port and the
frozen ids are validated on the configuration below, but the API may change
before 1.0. It does not change the published research firmware or its baseline.

## Validated architecture and hardware

| Item | Validated configuration |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores @ 240 MHz |
| Memory | 8 MB OPI PSRAM, 16 MB flash |
| Build | Arduino CLI 1.5.1, ESP32 Arduino core 3.3.12 |
| Reference firmware | ESP-IDF 5.4.4 |
| Model | stories260K: dim 64, hidden 172, 5 layers, 8 heads, 4 KV heads, vocab 512, ctx 512 |
| Quantisation | INT8 weights, INT8 KV cache |
| MoE | `MOE1` sidecar, 4 experts, top-1 and top-2, access mode 1 (arena) |
| Storage | SDMMC 1-bit, 40 MHz |
| Dot-product backend | `XTENSA_PIE_ASM` |
| Worker affinity | automatic (the core opposite the caller) |

The int8 weights are placed 227,840 B in internal SRAM and 32,768 B in PSRAM;
that split is deliberate and unchanged from the research firmware.

## Throughput (definitive)

| Configuration | Throughput |
|---|---:|
| INT8 top-1, automatic affinity (`LLM_WORKER_AUTO`) | 211.12 tok/s |
| INT8 top-1, measured best (the `t1A` arm) | 211.25 tok/s |
| INT8 top-2 | 123.02 tok/s |
| INT8 top-1, worker pinned to the caller's core | 194.94 tok/s |

`211.12` and `211.25` are the same placement (worker on core 0, caller on
core 1); the difference is run-to-run noise. **`123.02` is top-2, never
top-1.** Earlier notes quoted 123 tok/s as top-1 because the probe's trailing
`stats:` line described its last generation, which was the top-2 arm.

The opposite-core default is measured on this configuration. It is not
guaranteed optimal for every ESP32-S3 application; benchmark under your own
load before assuming it.

## Correctness

The board and the x86-64 host port reproduce the frozen ids for both arms:

- top-1: `378,432,383,286,261,376,298,315,421,395,…`
- top-2: `432,383,261,378,432,383,261,376,298,315,…`

## What is included

The Layer 1 engine (arithmetic unchanged from `esp32s3-inference` at
`798a075`), the Layer 2 Arduino adapter, the `rt_core` C facade, the host port,
the build-time `DOT_S8_BACKEND=` diagnostic, configurable worker affinity, the
compatibility matrix and the lifecycle test. See `CHANGELOG.md` for the full
list and the two bugs fixed on the way.

## Artifact

- `esp32s3-llm-runtime-0.1.0.tar.gz`
- SHA-256: `ef0ac9e3df818b6ca6220668febed5459b86e7ed7e721fa343854da13cf59754`

The archive is the source tree at tag `v0.1.0`. It builds with
`arduino-cli compile --library <archive> examples/lifecycle_test`.

## Known limitations

- Greedy sampling only; non-greedy returns `RT_ERR_UNSUPPORTED`.
- One board profile and context 512; no model cache or multi-model switching.
- Affinity is measured on an idle loop, not under an application load.
