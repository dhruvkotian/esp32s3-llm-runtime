# Core provenance after the platform extraction

The engine under `src/core/` started as byte-for-byte copies of
`esp32s3-inference` at commit
`798a07570498ab69adb54d3755ef13ebd32dfbba`, published config
(`BENCH_MODE 0`, `MOE_ACCESS_MODE 1`, `EXPERT_ACCESS_BENCH 0`, `HOT_POS 16`,
`KV_INT8 1`, `DUAL_CORE 1`, `DMA_PREFETCH 0`).

Phase 1 replaced direct ESP-IDF calls with the `rt_platform` boundary. The
copies are therefore no longer byte-identical to the base. The arithmetic is
unchanged.

| File | Role |
|---|---|
| `SOURCES.base.sha256` | hashes of the original copies at `798a075` |
| `SOURCES.sha256` | hashes of the current files, including runtime-only additions |
| `provenance/core-vs-798a075.patch` | every change, as a unified diff |
| `provenance/regen.sh` | regenerates the two files above from `SOURCES.base.sha256` |

## What changed

Every file under `src/core/` starts with an SPDX identifier, so the patch
touches all of them. The sections below record the changes beyond that
header. `dot_s8.S` and the arithmetic of the 8-wide INT8 path are otherwise
unchanged. Most changes are mechanical:

- `ESP_LOG{E,W,I}` → `RT_LOG{E,W,I}` (the macro still takes `TAG` and a format).
- `esp_timer_get_time()` → `rt_now_us()`.
- `esp_cpu_get_cycle_count()` → `rt_cycle_count()`.
- `heap_caps_malloc/aligned_alloc/calloc` → `rt_alloc/rt_alloc_aligned/rt_calloc`
  with `MALLOC_CAP_*` → `RT_MEM_*` flags.
- `heap_caps_get_largest_free_block` → `rt_largest_free`.
- `esp_ptr_internal` → `rt_ptr_internal`.
- `esp_rom_crc32_le` → `rt_crc32`.
- `mbedtls_sha256_*` → one `rt_sha256` call.
- `esp_partition_find_first` / `esp_partition_read` → `rt_partition_size` /
  `rt_partition_read`.
- FreeRTOS task/notification calls → `rt_task_*`.

Host-portability changes, all inert on the target:

- `bench_cfg.h`: `DUAL_CORE` and `DMA_PREFETCH` defaults are wrapped in
  `#ifndef`, so a host build can override them. The published defaults are
  still 1 and 0.
- `llm.c`: adds `<stdlib.h>`. The inline `dot_s8_i` guard is now
  `RT_DOT_S8_BACKEND_IS_ASM` from `dot_s8_backend.h`; on Xtensa that is the
  unchanged PIE loop, on the host it is the exact scalar sum. A target that is
  neither Xtensa nor `RT_HOST_BUILD` fails to compile unless
  `RT_ALLOW_SCALAR_DOT` is set on purpose. This replaces a `__riscv` guard that
  silently compiled the scalar loop on the Xtensa S3.
- `llm.c`, `llm.h`: `worker_core` and `llm_set_worker_core()` make the
  attention worker's core configurable (auto, same, 0 or 1). The published
  default is unchanged: the core the caller is not on.
- `llm.c`: logs `dot_s8 backend: <name>` once per model load, so every serial
  capture records which loop produced its ids.
- `model_lib.c`: `RT_SKIP_SANITY` (default 0) lets a host build skip the
  loader's bit-exact logit fingerprint. The target keeps the check.

Security fix:

- `llm.c`, `llm.h`: `llm_check_shape()` defines the supported shape envelope
  (dim, hidden, layers, heads, kv_heads, head_size, vocab, seq, ctx) and
  `llm_init_config()` enforces it before allocating the run state. The runtime
  layer calls the same function through `rt_shape_check()` and reports
  `RT_ERR_UNSUPPORTED` before a candidate can disturb the live model. This is
  a validation addition: no arithmetic changed, and both shipped models are
  inside the envelope.
- `model_lib.c`: `model_commit()` maps the envelope failure and a bad head
  geometry to `MODEL_ERR_SHAPE` instead of reporting `MODEL_ERR_NOMEM`. A
  direct Layer 1 caller now sees the right error class.
- `tokenizer.c`: `tok_parse()` rejects a vocabulary smaller than 259. The
  encoder emits a raw byte as id `(byte + 3)`, so the vocabulary must contain
  the 256 byte tokens at ids 3..258. Without the bound, a malformed container
  with `vocab < 259` made `tok_encode()` read past `vocab[]`. The fuzz target
  in `fuzz/fuzz_tokenizer.c` found it; the fix is a bounds check, not an
  arithmetic change. `tok_encode()` refuses such a tokenizer as well, so a
  hand-built `tokenizer_t` cannot reach the fallback either.
- `tokenizer.c`: `tok_parse()` bounds `max_token_length` to 1..1024.
  `tok_encode()` sizes its scratch buffer from that field, so a negative or
  absurd value became a huge allocation attempt. The same fuzz target found
  it. `tok_encode()` repeats the check defensively.
- `model_lib.c`: the geometry check derives `kv_dim` from
  `dim * kv_heads / heads`. Both fields are `uint16`, so the product is now
  computed in 64 bits and range-checked before the division. A header with
  `dim = kv_heads = 65535` passed the divisibility checks and overflowed a
  signed `int`. `host/untrusted_probe.c` pins the case.
- `llm.c`: `forward_impl()` rejects `pos < 0 || pos >= ctx`. The KV cache has
  exactly `ctx` slots, so a caller that forwarded past the context wrote beyond
  the cache. The short-context synthetic fixture found it under ASan once its
  tokenizer became loadable.

Memory-safety fix found on the board:

- `llm.c`: the INT8 K cache packs two 8-wide heads into one 16-byte record,
  so the fast path is only valid when `head_size == 8`. With
  `head_size = 12` the query packing wrote four bytes past `qpad` and the
  device reported `CORRUPT HEAP` when the model was unloaded. The runtime now
  computes `kv8 = q8 && head_size == 8`, uses the fp32 K/V cache otherwise,
  and writes K/V directly into that cache instead of the int8 staging
  buffers. The 8-wide arithmetic is unchanged; the reference model's ids and
  throughput are unchanged. `host/check_untrusted.sh` runs 32 tokens with the
  12-wide second model under ASan/UBSan to pin the fallback.
- `model_lib.c`: `model_probe_file()` heap-allocates the 4 KiB header instead
  of placing it on the stack. Together with the constant-stack
  `rt_model_find()` in `src/rt_manifest.c`, this keeps the device inspect path
  inside the 8 KiB Arduino loop stack. The first on-device `findModel()` call
  overflowed it and triggered a stack canary panic.

MoE generalisation (v0.3.0), `llm.c`, `llm.h`, `moe.c` and `moe.h`:

- Sidecar version 2 adds a `layer_mask` at header offset 256. Version 1 is
  unchanged and still means every layer. Bits at or above the layer count are
  rejected with `MOE_ERR_SHAPE`, and the layer cap is now 32 to match the
  envelope and the `uint32` mask.
- `llm.h` gains `moe_layer_mask`, `dense_w1..w3` and `dense_saved`; `llm.c`
  tests bit `l` before calling the MoE hook, so a disabled layer runs the dense
  int8 FFN and records no MoE statistics. With no sidecar bound the mask is 0,
  so the published path is unchanged.
- `moe.c` keeps a PSRAM copy of the backbone FFN taken at bind, and restores a
  layer's rows when it is disabled. Mode A stages experts over the backbone
  arena, so without the restore a layer disabled after a transfer read expert
  weights. The backup keeps the hot arena in internal SRAM; a separate PSRAM
  arena cost about half the top-1 throughput. The backbone views are also
  restored on unbind, so a later bind starts from the `.m8` weights.
- `moe.c` replaces the top-2 special case with a deterministic insertion
  selection for any `k` from 1 to the expert count: descending score, then
  ascending expert id. The gate stays a softmax over the selected logits, so
  `k = 2` computes the same two terms as v0.2.0.
- `moe.c` counts requests, hits, misses, evictions and occupancy, and derives
  hit rate and mode-independent fetch totals. These are counters around the
  existing one-slot-per-layer access; no arithmetic changed.

KV cache manager (v0.4.0 Stage 3A), `kv_cache.c`, `kv_cache.h`, `llm.c` and
`llm.h`:

- The context-sized state moved out of `llm_t` into `kv_cache_t` and one
  owner, `src/core/kv_cache.c`. The buffers, their expressions, their tiers
  and the arithmetic that reads them are unchanged. `llm.c` now calls
  `kv_cache_alloc()`, `kv_cache_free()` and `kv_cache_commit()`.
- The manager tracks the number of valid positions. A forward pass appends
  exactly one position, `pos == 0` starts a new sequence, a gap is refused,
  and `rt_core_reset_cache()` clears the sequence. Reset does not zero the
  buffers; every read is bounded by the valid length, so stale bytes are not
  observable.
- `kv_cache.h` and `kv_cache.c` are new files with no base counterpart.
- `model_lib.c`, `model_lib.h`, `rt_core.c` and `rt_core.h` gain `_ctx`
  variants: `model_commit_ctx()`, `rt_core_load_ctx()` and
  `rt_core_load_id_ctx()`. They pass the requested context to the unchanged
  `llm_init_config()`. The no-argument forms keep the old behaviour, and
  `rt_core_t.ctx` records the effective value so a rollback restores it.
- `rt_core.c` and `rt_core.h` add `rt_core_begin_prompt()` and
  `rt_core_end_prompt()`, which retain the leading token ids of a prompt and
  reuse their KV state when the token ids and the model, tokenizer, geometry,
  context and cache format all match. The engine arithmetic is unchanged; the
  prefix is only a bookkeeping layer over `kv_cache_truncate()`.

Lookup-table fix, `llm.c`:

- The silu/exp interpolation tables are `LUT_N + 2` entries. The clamped index
  can equal `LUT_N` and the interpolation reads `i + 1`, so the previous
  `LUT_N + 1` tables read one float past the end for `silu(x >= 16)` and
  `exp(x <= -16)`. The extra entry is static zero and is multiplied by
  `f == 0`, so the returned value is unchanged. `host/check_moe.sh` pins both
  edges under ASan.

Runtime hardening and worker lifetime, `llm.c`, `llm.h`, `tokenizer.c` and
`tokenizer.h`:

- The dual-core attention worker has an explicit state machine. The caller
  publishes a request and reads the completion state with release/acquire
  atomics, waits with a bounded deadline, cancels and joins before it
  recomputes the worker's head rows, and marks a model unusable when the
  target's task stop cannot join. Re-applying the worker policy is the
  documented way to retry a retired split. The `RT_TEST_ATTN` delay hooks are
  compiled only when that define is present.
- `tok_parse()` builds a sorted vocabulary index and `tok_encode()` uses a
  binary search instead of scanning every token for every piece. The index and
  the merge-sort scratch are one `V * 4` allocation each; the tokenizer memory
  probe records both. `tok_encode_ex()` adds cancellation and a distinct
  capacity result, and the runtime reports those errors instead of truncating
  the prompt.

INT8 K/V geometry for head sizes 8, 16 and 32, `llm.c`, `kv_cache.c` and
`kv_cache.h`:

- `kv_cache_alloc()` enables the int8 cache for head sizes 8, 16 and 32. A
  16-byte K record holds two 8-wide heads, one 16-wide head, or two halves of
  a 32-wide head. An 8-wide model with one KV head uses the scalar eight-byte
  dot; with more than one KV head the count must be even. Other head sizes
  keep int8 weights and the fp32 K/V cache.
- `kv_cache_t` carries `q_stride`, the packed query stride through allocation,
  attention and the planner. `quant_query()` zero-pads each query to that
  stride, and `attn_heads()` selects the matching half, one full vector or two
  vectors.
- `llm_check_shape()` rejects odd head sizes and the 8-wide odd-KV layout
  before allocation.

Unchanged apart from the SPDX header: `dot_s8.S` and the 8-wide INT8
arithmetic. The head-size 16 and 32 paths reuse the same 16-lane dot, and the
single-KV 8-wide path uses the existing scalar eight-byte tail.

## Host portability

`host/` compiles the same core for x86-64 with `rt_platform_posix.c` and
`dot_s8_host.c`. It runs the published config, including `DUAL_CORE 1` through
pthreads, and reproduces both frozen 24-token sequences. The dense logits match
the golden device dump to `max|d|=3.8e-6` with the same top-8 order; the
bit-exact CRC differs only because glibc and newlib `expf` differ in the last
ulp. See `host/README.md` and `host/logs/`.

## What did not move

- POSIX file I/O (`open`, `read`, `stat`, `dirent`) stays in the core. It is
  available on the ESP-IDF and on a host.
- The `DMA_PREFETCH` path still calls `esp_async_memcpy` and is compiled out in
  the published config. Reviving it is a separate change with its own
  `rt_async_copy_*` boundary.

## Verify

```bash
# Current files match the recorded hashes.
sha256sum -c SOURCES.sha256

# The patch, applied to the base, reproduces the current files.
mkdir -p /tmp/corecheck/src/core
cp <base>/firmware/main/* /tmp/corecheck/src/core/
cd /tmp/corecheck && patch -p1 < <repo>/provenance/core-vs-798a075.patch
sha256sum -c <repo>/SOURCES.sha256

# After editing a core file, regenerate both records.
cd <repo> && ./provenance/regen.sh
```

The Phase 1 hardware capture is `logs/runtime_phase1.log`: both frozen id
sequences still match.
