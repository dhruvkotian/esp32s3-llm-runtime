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
| `SOURCES.sha256` | hashes of the current files |
| `provenance/core-vs-798a075.patch` | every change, as a unified diff |

## What changed

Only `llm.c`, `model_lib.c` and `moe.c` differ. The changes are mechanical:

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

Unchanged: `dot_s8.S`, `llm.h`, `model_lib.h`, `moe.h`, `bench_cfg.h`,
`tokenizer.c`, `tokenizer.h`, and every arithmetic expression.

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
```

The Phase 1 hardware capture is `logs/runtime_phase1.log`: both frozen id
sequences still match.
