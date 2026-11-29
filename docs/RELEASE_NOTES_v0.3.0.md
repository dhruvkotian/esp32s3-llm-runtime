# v0.3.0: execution generalisation

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

**v0.3.0 is the execution generalisation release.** The runtime now states the
model envelope it supports and enforces it at load time, instead of assuming
one shape. The 64-dimensional fast path and the SIMD kernels stay, behind
explicit shape guards. MoE routing supports top-k from 1 to the expert count,
a per-layer mask and deterministic tie-breaking, and the cache counters are
public.

The v0.1.0 reference ids and the published top-1 and top-2 throughput are
unchanged.

## What is new

| Area | Change |
|---|---|
| Envelope | Documented bounds for dimensions, layers, heads, vocabulary, sequence and context; enforced before the live model is touched |
| Inspection | `shape_supported` and `shape_reason` on `inspect()`; `ModelInfo::supported` and `unsupportedReason` |
| Kernels | Strides, tiles, RoPE, lookup tables and the INT8 KV guard audited and recorded in `docs/ENVELOPE.md` |
| MoE format | Sidecar version 2 adds a per-layer mask at header offset 256; version 1 still means every layer |
| MoE routing | top-k from 1 to the expert count, deterministic ties, selected-logit softmax |
| MoE scope | `setLayerEnabled()` turns one layer on or off; a dense layer reads the `.m8` FFN |
| MoE statistics | hits, misses, hit rate, evictions, occupancy, peak occupancy, fetch count, bytes and time |
| Evidence | 41 envelope checks, 340 MoE checks, and a board regression for top-k 1..4 and the layer mask |
| CI | `check-envelope` and `check-moe` on every push; the new example is in the Arduino matrix |

The full list is in `CHANGELOG.md`. The envelope is in `docs/ENVELOPE.md`; the
sidecar and routing contract is in `docs/MOE.md`.

## Fixes

- The silu and exp interpolation tables were `LUT_N + 1` entries while the
  clamped index can be `LUT_N` and the interpolation reads `i + 1`, so
  `silu(16.0f)` and `exp(-16.0f)` read one float past the end. The tables now
  have a zero sentinel; the clamp arithmetic is unchanged and the value is the
  same.
- A layer disabled after it routed now reads the `.m8` FFN again. Mode A stages
  experts over the backbone int8 arena, so the v0.2.0 build left that layer
  holding expert weights. `moe_bind()` now keeps a PSRAM copy of the backbone
  FFN and restores a layer's rows when it is turned off. A separate PSRAM arena
  was measured at about half the top-1 rate and was rejected.
- The MOE1 layer maximum is 32, not 16, so a sidecar can cover any layer count
  the envelope accepts.
- `moe_set_top_k()` returns a status and rejects `k` above the expert count
  instead of silently ignoring it.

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
| MoE | `MOE1` version 1 and version 2, 4 experts, top-k 1..4, access modes 1 and 2 |
| Storage | SDMMC 1-bit, 40 MHz |
| Dot-product backend | `XTENSA_PIE_ASM` on the board, `HOST_PORTABLE` on x86-64 |
| Worker affinity | automatic (the core opposite the caller) |

## Correctness

The board and the x86-64 host port still reproduce the frozen reference ids:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model still produces `410,459,423,423,412,300,419,261` for
`"Ben has a blue flower."` on the host and on the board.

On the board, top-3 and top-4 produce
`432,383,286,261,376,298,315,421,395,317,263,377,267,337,335,311,352,414,430,430,285,426,338,394`.
A mask of 0 produces the same 24 tokens as a fresh load of the same model
without a sidecar.

## Evidence

| Check | Result |
|---|---|
| Shape envelope | `envelope checks=41 fails=0` |
| MoE generalisation, four fixtures | `moe checks=340 fails=0` under ASan/UBSan |
| Untrusted input | `untrusted checks=56 fails=0` |
| Host atomicity | `atomicity checks=11 fails=0` |
| Reference regression | t1A and t2A still `MATCH` |
| Board MoE regression | `MOE_GEN checks=4 fails=0` |
| Board throughput, k=1..4 | 210.78, 121.83, 85.40, 67.84 tok/s |

The board capture is `logs/hw/moe_generalisation_2026-11-29.log` (3,666 B, raw
UART, SHA-256
`f4793be3e8cfb6b652dee763735915fe32d6827eeca8309bcc9abf30fa2349e0`).
It runs from the reset pulse through `MOE_GEN_DONE` and is unedited. Two
earlier captures are kept as evidence: `_pre_fix` shows the mask-0 mismatch and
`_psram_arena` shows the rejected separate arena at about half the rate.

The k=1..4 rates come from the same 24-token run. They are not comparable with
the v0.1.0 top-1 and top-2 figures, which used the published build.

## Artifacts

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `models/synthetic48-q8.m8` | 147,456 | `dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14` |
| `models/synthetic48-q8.manifest.json` | 816 | `b755aadff73ce946776c2b9d782ac52713535405d1567301054305e1b64105c2` |
| `companion_probe.ino.bin` | 404,272 | `7a573ba4dda1e5e973d9762400ecd98e2609cfb03b1921355ab68eea1a217bb9` |
| `companion_probe.ino.elf` | 7,525,292 | `c0781bf3d2ad883ab5cc5745710aa5b191f71904aff7a971bdcbce687a50f2c5` |
| `moe_generalisation.ino.bin` | 405,168 | `c66493273a2179ef8bb946cc377c17657438b1daa55a40a2d61358faed446f4b` |
| `moe_generalisation.ino.elf` | 7,529,740 | `7ac6fe4ed975b2bb43515f62a39c9f7f9bb69b72469ac11f9125f317c350075d` |

The source archive is generated from tag `v0.3.0`; its hash is recorded on the
release page.

## Upgrade notes

- `library.properties` and `src/rt_version.h` are now `0.3.0`.
- A valid container whose shape is outside the envelope is refused with
  `RT_ERR_UNSUPPORTED` before the live model is touched. `llm_init_config()`
  repeats the check for direct Layer 1 callers.
- `MOE1` version 2 is accepted. Version 1 is unchanged. A mask bit at or above
  the layer count is `MOE_ERR_SHAPE`.
- `moe_set_top_k()` now returns a status; `LlmRuntime::setTopK()` returns
  `false` above the expert count.
- Binding a sidecar now allocates one model FFN of PSRAM for the backbone
  backup, in addition to the sidecar. `LlmRuntime::moeStats()` exposes the new
  counters.
- `MOE_MAX_LAYERS` is 32.

## Contract and limitations

- **Envelope.** The runtime supports dim 8..4096 even, hidden 16..16384,
  layers 1..32, heads 1..64, KV heads 1..64, head size 1..256, vocabulary
  259..65535, sequence 1..8192, and a context clamped to the sequence. DMA
  prefetch needs a context that is a multiple of 64. Shapes outside these
  bounds are refused, not approximated.
- **Kernels.** The 64-dimensional fast path and the SIMD kernels are retained
  with guards. The INT8 K/V cache still requires `head_size == 8`; other head
  sizes keep INT8 weights and use the fp32 K/V cache.
- **MoE layers.** The sidecar declares the initial mask and
  `setLayerEnabled()` overrides it. A disabled layer never routes, never copies
  an expert and records no MoE statistics.
- **One resident model.** Switching is supported, but two models cannot be
  active at once. The v0.2.0 atomicity contract still holds: a failed model
  switch leaves the previously active model usable.
- **Greedy only.** Non-greedy sampling returns `RT_ERR_UNSUPPORTED`.

## Licence

Runtime code is GPL-3.0-only; see `LICENSE`. The committed model weights are
CC0-1.0 and the embedded tokenizer is MIT; see `models/LICENSE` and
`models/README.md`. The runtime licence does not grant rights to the model
assets.
