# v0.2.0: model contract

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

**v0.2.0 is the model contract release.** A compatible checkpoint can now be
selected, inspected and loaded without rebuilding the firmware, and a failed
model load leaves the previous model usable. The release also ships a second,
genuinely trained redistributable checkpoint with a different geometry.

The engine, the reference ids and the published throughput are unchanged from
v0.1.0. This release does not change the published research firmware or its
baseline.

## What is new

| Area | Change |
|---|---|
| Manifest | Schema v1 sidecar, strict parser, separate runtime/weights/tokenizer licences |
| Inspection | `rt_model_inspect()`, `rt_model_find()`, `inspectModel()`, `findModel()` |
| Loading | `rt_core_load_id()`, `loadModelById()`, atomic switch with rollback |
| Second model | `synthetic48-q8`, trained from scratch, different dimensions |
| Hardening | Manifest, `.m8` and tokenizer fuzzing under ASan/UBSan |
| Tooling | Serial-to-SD installer, 23-check device acceptance test |
| CI | Untrusted-input job, second-model and atomicity gates, four-example matrix |

The full list is in `CHANGELOG.md`. The manifest contract is in
`docs/MANIFEST.md`; the second model is documented in `docs/MODEL2.md`; the
fuzz targets are in `docs/FUZZING.md`.

## Fixes

- The INT8 K/V fast path is guarded to `head_size == 8`. Other head sizes keep
  INT8 weights and use the fp32 K/V cache.
- `tok_parse()` rejects a vocabulary below 259 tokens and bounds
  `max_token_length` before it is used for an allocation.
- The model geometry check computes `dim * kv_heads` in 64 bits.
- `forward_impl()` rejects a position outside the context instead of writing
  past the KV cache.
- `rt_model_find()` and `model_probe_file()` no longer place multi-kilobyte
  buffers on the 8 KiB Arduino loop stack.

## Validated architecture and hardware

| Item | Validated configuration |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores @ 240 MHz |
| Memory | 8 MB OPI PSRAM, 16 MB flash |
| Build | Arduino CLI 1.5.1, ESP32 Arduino core 3.3.12 |
| Reference firmware | ESP-IDF 5.4.4 |
| Reference model | stories260K: dim 64, hidden 172, 5 layers, 8 heads, 4 KV heads, vocab 512, ctx 512 |
| Second model | synthetic48-q8: dim 48, hidden 128, 4 layers, 4 heads, 2 KV heads, vocab 512, ctx 256 |
| Quantisation | INT8 weights; INT8 KV when `head_size` is 8, otherwise fp32 KV |
| MoE | `MOE1` sidecar, 4 experts, top-1 and top-2, access mode 1 |
| Storage | SDMMC 1-bit, 40 MHz |
| Dot-product backend | `XTENSA_PIE_ASM` on the board, `HOST_PORTABLE` on x86-64 |
| Worker affinity | automatic (the core opposite the caller) |

## Correctness

The board and the x86-64 host port still reproduce the frozen reference ids:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model produces
`410,459,423,423,412,300,419,261` for `"Ben has a blue flower."` on the host
and on the board. An independent fp32 numpy reference agrees with the runtime
on 16 of 16 tokens for that sequence.

## Evidence

| Check | Result |
|---|---|
| Device acceptance, `model_switch_test` | `SWITCH checks=23 fails=0 pass=1` |
| Host atomicity, `atomicity_test` | `atomicity checks=11 fails=0` |
| Untrusted input, `untrusted_probe` | `untrusted checks=56 fails=0` |
| Fuzz campaigns after fixes | 3.7M manifest, 227K `.m8`, 2.16M tokenizer |
| Reference regression | t1A and t2A still `MATCH` |
| Second model on device | 579.92 tok/s for 8 tokens, fp32 KV, ctx 256 |

The device capture is `logs/hw/model_switch_2026-11-29.log` (2,337 B, raw
UART, SHA-256
`ff7963b496b4aa5a43386401e85849716d04f03349309656a8d22f1c2c899e72`). It runs
from the reset pulse through `SWITCH_DONE` and is unedited.

## Artifacts

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `models/synthetic48-q8.m8` | 147,456 | `dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14` |
| `models/synthetic48-q8.manifest.json` | 816 | `b755aadff73ce946776c2b9d782ac52713535405d1567301054305e1b64105c2` |
| `model_switch_test.ino.bin` | 413,440 | `63c5a4ee3ac1a6aa84e9c5a3d8b353d6b291cfc60aefb3c3b185ed13e7813a86` |
| `model_switch_test.ino.elf` | 7,576,328 | `155365bc2ba68cf8bc9ad688be8d63259b4c1ac2f3863b1f5594490673841ef5` |

The source archive is generated from tag `v0.2.0`; its hash is recorded on the
release page.

## Upgrade notes

- `library.properties` and `src/rt_version.h` are now `0.2.0`.
- The manifest is optional. A legacy `.m8` without a sidecar still loads and
  reports `manifest_present = false`. `loadModelById()` needs a manifest.
- `LlmRuntime::ModelInfo::path` and `moePath` are now 128 bytes. Recompile
  anything that depends on the old struct layout.
- New error codes: `RT_ERR_CORRUPT`, `RT_ERR_RUNTIME_TOO_OLD`,
  `RT_ERR_MANIFEST`, `RT_ERR_INTEGRITY`, `RT_ERR_NOTFOUND`,
  `RT_ERR_ROLLBACK`.
- `tools/m8_manifest.py --check` no longer needs the licence arguments; they are
  required only when writing a manifest.

## Contract and limitations

- **Atomic model load.** A candidate that fails inspection, validation or
  commit leaves the previous model loaded and generating its expected tokens.
  The previous blob is retained in PSRAM as the rollback source. Only a failed
  rollback empties the context and reports `RT_ERR_ROLLBACK`.
- **Sidecar attachment is separate.** If the new model loads but its declared
  `MOE1` sidecar cannot be bound, the new dense model stays loaded and usable,
  and the call reports the sidecar error. The previous model is not restored.
  A failed `bindMoe()` never leaves a half-bound sidecar.
- **Kernel shape guard.** The INT8 K/V cache requires `head_size == 8`. Other
  head sizes keep INT8 weights and use the fp32 K/V cache. `synthetic48-q8` has
  `head_size = 12`, so it runs on that fallback.
- **No sanity fingerprint on the second model.** Loading warns and proceeds.
  The host ids and the independent fp32 reference are its correctness evidence.
- **Greedy only.** Non-greedy sampling returns `RT_ERR_UNSUPPORTED`.
- **One resident model.** Switching is supported, but two models cannot be
  active at once.

## Licence

Runtime code is GPL-3.0-only; see `LICENSE`. The committed model weights are
CC0-1.0 and the embedded tokenizer is MIT; see `models/LICENSE` and
`models/README.md`. The runtime licence does not grant rights to the model
assets.
