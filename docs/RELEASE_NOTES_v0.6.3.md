# v0.6.3: attention geometry and native integration

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD or a flash
partition, generates greedy tokens, and reports memory and timing.

**v0.6.3 adds attention-path evidence at three head sizes, extends the INT8 K/V
cache to the head sizes that evidence covers, fixes worker and tokenizer
lifetime defects, and adds a native ESP-IDF build of the same engine.** The
reference model's token ids and the Layer 2 public API are unchanged.

## What changed

### 1. Newly supported INT8 K/V geometries

The INT8 K/V cache now covers head sizes 8, 16 and 32:

| Head size | K record use |
|---:|---|
| 8, one KV head | narrow eight-byte dot in the first half of a 16-byte record |
| 8, even KV heads | two KV heads share one 16-byte record |
| 16 | one full 16-byte record |
| 32 | two 16-byte records |

Odd head sizes and the 8-wide layout with an odd KV-head count above one are
refused before allocation. Other head sizes keep INT8 weights and use the fp32
K/V cache. This is a kernel geometry change, not a widening of the general
model envelope: a model still has to pass every documented shape limit.

The reference model is unchanged and still produces its frozen ids.

### 2. Attention-path evidence

Nine deterministic fixtures cover head size 8, 16 and 32 crossed with 8, 2 and
1 KV heads. Each fixture has a known key token, a target token that never
appears in the prompt, nonzero projection rows, and per-group scaling so a
wrong query-to-KV mapping changes the result.

The host gate compares runtime logits with an independent fp32 numpy reference
at 67 positions per cell. The acceptance criteria are unchanged: top-1
agreement at every position and the runtime id inside the reference top-3. No
new tolerance was introduced. `maxabs` and correlation are supporting
measurements, not pass criteria.

| Cell | Top-1 | Top-3 | Target 258 | max abs | Min correlation | Min margin |
|---|---:|---:|---:|---:|---:|---:|
| hs 8, kv 8 | 67/67 | 67/67 | 67/67 | 0.5722 | 0.999999 | 318.72 |
| hs 8, kv 2 | 67/67 | 67/67 | 67/67 | 0.2257 | 0.999977 | 115.28 |
| hs 8, kv 1 | 67/67 | 67/67 | 67/67 | 0.4160 | 0.999910 | 77.30 |
| hs 16, kv 8 | 67/67 | 67/67 | 67/67 | 1.2672 | 0.999998 | 491.05 |
| hs 16, kv 2 | 67/67 | 67/67 | 67/67 | 0.4558 | 0.999949 | 172.29 |
| hs 16, kv 1 | 67/67 | 67/67 | 67/67 | 0.6304 | 0.999825 | 113.44 |
| hs 32, kv 8 | 67/67 | 67/67 | 67/67 | 1.1633 | 0.999995 | 702.68 |
| hs 32, kv 2 | 67/67 | 67/67 | 67/67 | 0.9974 | 0.999909 | 242.77 |
| hs 32, kv 1 | 67/67 | 67/67 | 67/67 | 1.2617 | 0.999614 | 156.09 |

The board repeats the matrix with the Xtensa SIMD backend and the INT8 K/V
cache: 297 checks, 0 failures, `GEOMETRY pass=1`. The lowest attention weight
on the known key is `0.995715` at head size 16, 8 KV heads. The INT8 cache and
the fp32 cache agree on top-1 at every position, including the four-at-a-time
tail positions.

This evidence covers the stated geometry matrix. It does not by itself make
every model that uses one of these head sizes a supported model. See
[`GEOMETRY-VALIDATION.md`](GEOMETRY-VALIDATION.md).

### 3. Native ESP-IDF integration

The repository root is now an ESP-IDF component. It compiles the same Layer 1
engine, model loader and tokenizer as the Arduino adapter, with no Arduino
header in the native build.

`examples/idf_minimal` mounts the card, loads `/sdcard/models/default.m8`,
tokenizes the reference prompt, prefills and generates 32 greedy tokens through
`rt_core.h`. On the reference board it produced the same continuation as
`examples/minimal_generate`:

```
, there was a little girl named Lily. She loved to play outside in the park. One day, she saw
```

The native build reports `dot_s8 backend: XTENSA_PIE_ASM`. Layer 2, the serving
queue and the statistics adapter remain Arduino-only. See
[`NATIVE-INTEGRATION.md`](NATIVE-INTEGRATION.md).

### 4. Worker, tokenizer and MoE fixes

- The dual-core attention worker now has an explicit state machine. The caller
  waits with a bounded deadline, cancels and joins before it recomputes the
  worker's head rows, and marks the model unusable when the target's task stop
  cannot join. Re-applying the worker policy retries a retired split.
- `tok_encode_ex()` adds cancellation and a distinct capacity result. The
  runtime propagates `TOK_ERR_CANCELLED` and `TOK_ERR_CAPACITY` instead of
  truncating the prompt. Parsing builds a sorted vocabulary index, so encoding
  uses a binary search.
- MoE binding is transactional. A candidate sidecar is staged while the
  previous one is still live, and the previous state is restored if the bind
  fails. A failed prefill clears the sequence before the error is reported.
- The provenance records now match the core changes. Applying
  `provenance/core-vs-798a075.patch` to `798a075` reproduces every core file.

### 5. Additive Layer 1 calls

- `rt_core_unbind_moe()` drops a bound sidecar and keeps the dense model loaded.
- `rt_core_encode_ex()` is the cancellable, capacity-aware tokenizer wrapper.

The Layer 2 header stays source-compatible. The validation-only worker delay
hooks compile only when `RT_TEST_ATTN` is defined.

## Verification

| Item | Value |
|---|---|
| Board | ESP32-S3, 16 MB flash, 8 MB octal PSRAM |
| ESP-IDF | 5.4.4 |
| Arduino core | 3.3.12 |
| arduino-cli | 1.5.1 |
| Dot-product backend | `XTENSA_PIE_ASM` |
| Model | `/sdcard/models/default.m8`, 290,816 B stories260K container |

Attention capture:

- `logs/hw/geometry_2026-12-03.log`, SHA-256
  `b4098bccc2e62066474dbcfda853ec8acb41b41ae4c1ba6a03c82332643eb6b3`

Arduino integration capture:

- `logs/hw/minimal_generate_2026-12-03.log`, SHA-256
  `b381f4df1343c6affd0e4e8f95f2418636022dae9ecd9831ed0c028bc9f7737e`
- 32 tokens, TTFT 10,619 us, generation 93,059 us, 343.87 tok/s

Native integration capture:

- `logs/hw/idf_minimal_2026-12-03.log`, SHA-256
  `e72db21af40cb27e46d10f11221b7f8d6746f77a04013965a6348271197e43d9`
- 32 tokens, TTFT 8,421 us, generation 71,606 us

The two timing lines are not a controlled throughput comparison. The Arduino
line reports Layer 2 statistics and the native line reports two raw windows;
they were captured in separate power cycles.

The host gates, `make check-geometry`, `make atomicity`, the Arduino example
build and the native ESP-IDF build all pass. The provenance job passes
`sha256sum -c SOURCES.sha256` and the patch replay check.

## Version numbers

| Number | Value | Change |
|---|---|---|
| Runtime API | 0.6.3 | patch release, additive calls |
| Container format | unchanged | no `.m8` layout change |
| Manifest schema | unchanged | no manifest change |
| Model files | unchanged | existing models load as before |

## Limits

- The attention evidence covers the nine head-size and KV-head cells above. It
  is not a blanket claim for every architecture that uses those head sizes.
- Layer 2, the serving queue and the statistics adapter remain Arduino-only.
- Native ESP-IDF applications own their own scheduling and do not get the
  Layer 2 serving layer.
- The native and Arduino builds write different bootloaders and partition
  tables. A sketch that depends on the `app3M_fat9M_16MB` layout needs the
  Arduino core image or its bootloader and partition table flashed first.
- Generation remains greedy only.
