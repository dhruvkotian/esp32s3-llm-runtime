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

Only `bench_cfg.h`, `llm.c`, `llm.h`, `model_lib.c` and `moe.c` differ from the
base. `dot_s8_backend.h` is new and has no base counterpart. Most changes are
mechanical:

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

Unchanged: `dot_s8.S`, `model_lib.h`, `moe.h`, `tokenizer.c`,
`tokenizer.h`, and every arithmetic expression.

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
