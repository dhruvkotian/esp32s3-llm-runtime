# Memory and storage benchmarks

v0.4.0 Stage 1. This document records how the runtime uses internal SRAM,
PSRAM, the SD card and memory-mapped flash on the reference board, before any
allocator, KV-cache or expert-cache change. Every number below comes from one
capture:

- `logs/hw/mem_bench_2026-11-29.log`, 932 lines, 864 storage samples
- SHA-256 `a1d0947ae36b13b7246cca41d29778b9a4d16548da30aa56d8fe0317d3e9814f`
- Sketch: `examples/mem_bench/mem_bench.ino`
- Summariser: `tools/bench_summary.py`

The raw capture is committed byte-for-byte and is not edited. The summary
tables here are generated from it, so a change to the capture must regenerate
them.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores at 240 MHz, 8 MB OPI PSRAM, 16 MB flash |
| Arduino core | 3.3.12 |
| Flash mode | DIO, `app3M_fat9M_16MB` partition table |
| Internal heap at boot | 384,008 B total |
| PSRAM at boot | 8,388,608 B total |
| SD interface | SDMMC 1-bit, 40 MHz (`SDMMC_FREQ_HIGHSPEED`), FAT |
| SD test file | `/sdcard/mem_bench.bin`, 4,194,304 B, created by the sketch |
| Transfer buffer | 64 KiB in PSRAM, 16-byte aligned |
| Samples | 32 per cell, 864 in total |
| Model 1 | `stories260k-q8`, 290,816 B, 5 layers, ctx 512 |
| Model 2 | `synthetic48-q8`, 147,456 B, 4 layers, ctx 256 |
| Sidecar | `moe.bin`, 707,456 B, 4 experts, top-k 1 |
| Serial | 921,600 baud |

The sketch prints `MEM_BENCH ready` and waits for a serial byte before it
starts. Upload resets the board, so without that gate the first seconds of a
capture are lost. `tools/capture_gate.py` opens the port, sends the start byte
for a few seconds, and writes every received byte unedited.

## Method

### Memory

`mem_line()` calls `rt_mem_snapshot()`, the platform hook added in Stage 2. On
ESP-IDF it reports the same fields as before: `heap_caps_get_info()` for
`MALLOC_CAP_INTERNAL` and `MALLOC_CAP_SPIRAM`, the since-boot low-water marks,
`heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)` for
DMA-capable memory, and `uxTaskGetStackHighWaterMark(NULL)` for the loop task.
On ESP-IDF the stack figure is in bytes. The same commit adds
`rt_alloc_size()`, which reports the bytes the allocator reserved for one
pointer; the sketch's `ALLOC` lines record requested versus actual for a range
of sizes in both tiers.

Phases: `pre` before any benchmark allocation, `post_storage` after the SD and
flash tests, `begin` after `LlmRuntime::begin()`, `model1` after the dense model
load, `moe` after the sidecar bind, `switch2_*` and `switch1_*` around three
round trips between the two models, `end` after `LlmRuntime::end()`, and
`final` after the 64 KiB buffer is freed.

### SD

Each cell issues 32 `pread()` calls into the 64 KiB PSRAM buffer. Sequential
offsets advance by the transfer size, modulo the usable span. Random aligned
offsets are multiples of 4 KiB. Random unaligned offsets are multiples of 16 B,
which is the weakest alignment the FAT path can be expected to handle without
an extra bounce buffer; they are not byte-unaligned. Each size is measured on a
`first` pass and a `repeat` pass. The file is created immediately before the
first pass, so `first` is not a power-cycle cold read and the card may already
hold the data.

### Flash

The sketch maps the first 1 MiB of the `ffat` partition read-only with
`esp_partition_mmap()` and copies from the mapping into the PSRAM buffer. It
also reads the same offsets through `esp_partition_read()` for a driver-path
comparison. The `ffat` partition holds a FAT filesystem, not model weights.
This measures the mapping and cache path, not an expert-weight layout. No
dedicated read-only weight partition exists yet.

## Memory results

### Phases

| Phase | int free | int largest | int min free | psram free | psram largest | psram min free | dma largest | stack free |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| pre | 346820 | 286708 | 341672 | 8384788 | 8257524 | 8384788 | 286708 | 6272 |
| post_storage | 344692 | 286708 | 319716 | 8319236 | 8257524 | 8287528 | 286708 | 5436 |
| runtime_start | 344692 | 286708 | 319716 | 8319236 | 8257524 | 8287528 | 286708 | 5436 |
| begin | 343160 | 286708 | 319716 | 8289456 | 8257524 | 8287528 | 286708 | 4716 |
| model1 | 61972 | 31732 | 61832 | 6895192 | 6815732 | 6662208 | 31732 | 3564 |
| moe | 58416 | 31732 | 53248 | 5677268 | 5636084 | 5677268 | 31732 | 2236 |
| switch2_0 | 183312 | 139252 | 49908 | 7812364 | 5505012 | 5525712 | 139252 | 2236 |
| switch1_0 | 61972 | 31732 | 49908 | 6895192 | 6815732 | 5525712 | 31732 | 2236 |
| switch2_1 | 183312 | 139252 | 49908 | 7812364 | 6684660 | 5525712 | 139252 | 2236 |
| switch1_1 | 61972 | 31732 | 49908 | 6895192 | 6815732 | 5525712 | 31732 | 2236 |
| switch2_2 | 183312 | 139252 | 49908 | 7812364 | 6684660 | 5525712 | 139252 | 2236 |
| switch1_2 | 61972 | 31732 | 49908 | 6895192 | 6815732 | 5525712 | 31732 | 2236 |
| end | 343868 | 286708 | 49908 | 8319236 | 8257524 | 5525712 | 286708 | 2236 |
| final | 343868 | 286708 | 49908 | 8384788 | 8257524 | 5525712 | 286708 | 2236 |

Derived values:

| Quantity | Bytes |
|---|---:|
| Internal consumed by `begin()` | 1,532 |
| Internal consumed by the model load | 281,188 |
| PSRAM consumed by the model load | 1,394,264 |
| Internal consumed by the sidecar bind | 3,556 |
| PSRAM consumed by the sidecar bind | 1,217,924 |
| Internal still free after model plus sidecar | 58,416 |
| Largest internal block after model plus sidecar | 31,732 |
| Largest DMA-capable block after model plus sidecar | 31,732 |
| PSRAM low-water mark during switching | 5,525,712 |
| Internal low-water mark during switching | 49,908 |
| Internal not returned after `end()` | 2,952 |
| PSRAM not returned after `end()` | 0 |

The internal figure is the binding constraint. A 290,816 B model leaves
31,732 B in the largest internal block, and that is also the largest
DMA-capable block. The attention worker needs a 4,096 B contiguous internal
stack, so the margin is about 27 KiB, not 31 KiB. The int8 weight arena already
splits at 227,840 B internal and 32,768 B PSRAM for this reason; the comment in
`llm_alloc_state()` records that a separate 260,608 B internal slab prevents the
worker from starting.

The loop task had 2,236 B free at its deepest point during MoE generation,
4,036 B below the pre-benchmark value. The worker's 4,096 B stack is separate.
A planner must reserve both, plus a safety margin, rather than treating the
remaining heap as available.

Repeated switching is stable. Three round trips between the two models return
to exactly the same free counts each time, and the largest PSRAM block recovers
to 6,815,732 B after the first switch. The v0.2.0 atomicity contract retains a
rollback source, so a switch does not return PSRAM to the idle value; the
result that matters here is the absence of downward drift across round trips.
PSRAM returns exactly to its pre-benchmark value after `end()` and the buffer
free. Internal retains 2,952 B, which is mount and VFS state, not a model
allocation.

### KV footprint

The allocator builds both the fp32 K/V caches and, when `KV_INT8` is on, the
int8 copies with their scales. The fp32 caches are not replaced. The rotary
table is PSRAM. The hot window is internal. Reporting only the int8 part
understates the cost by about 4x on stories260k.

| Component | stories260k-q8 | synthetic48-q8 |
|---|---:|---:|
| fp32 K/V caches (PSRAM) | 655,360 | 196,608 |
| int8 K/V copies (PSRAM) | 163,840 | 49,152 |
| int8 scales (PSRAM) | 81,920 | 16,384 |
| rotary table (PSRAM) | 131,072 | 49,152 |
| PSRAM subtotal | 1,032,192 | 311,296 |
| 16-position hot window (internal) | 20,480 | 12,288 |
| Total | 1,052,672 | 323,584 |

Geometry: stories260k is 5 layers, ctx 512, kv_dim 32, head size 8.
synthetic48 is 4 layers, ctx 256, kv_dim 24, head size 12. The int8 fast path
only runs when head size is 8, but the int8 buffers are still allocated for the
second model because `KV_INT8` is a compile-time choice. That is wasted memory
on the fp32-KV fallback and must be counted until the allocation is made
conditional.

The measured model-load cost of 1,394,264 B is 38,488 B (2.8%) above the sum
of the file (290,816 B), the PSRAM-resident int8 embedding (32,768 B) and the
KV subtotal (1,032,192 B). That gap is allocator alignment and metadata. A
planner that only adds tensor sizes will be wrong by a few percent on this
board, which is why the Stage 2 tolerance is stated rather than assumed.

## Storage results

Throughput is derived from the median latency, not the mean, so one slow
sample does not move the headline. p95 and max are the tail.

| Backend | Pattern | Bytes | Align | Pass | n | median us | p95 us | max us | median MB/s |
|---|---|---:|---|---|---:|---:|---:|---:|---:|
| flashmap | rand | 4096 | aligned | first | 32 | 266 | 368 | 368 | 15.40 |
| flashmap | rand | 16384 | aligned | first | 32 | 1269 | 1366 | 1388 | 12.91 |
| flashmap | rand | 65536 | aligned | first | 32 | 6038 | 6040 | 6042 | 10.85 |
| flashmap | seq | 4096 | aligned | first | 32 | 265 | 379 | 437 | 15.46 |
| flashmap | seq | 16384 | aligned | first | 32 | 1238 | 1356 | 1357 | 13.23 |
| flashmap | seq | 65536 | aligned | first | 32 | 6037 | 6039 | 6040 | 10.86 |
| flashread | rand | 4096 | aligned | first | 32 | 511 | 516 | 713 | 8.02 |
| flashread | rand | 16384 | aligned | first | 32 | 1800 | 1801 | 2021 | 9.10 |
| flashread | rand | 65536 | aligned | first | 32 | 8760 | 8765 | 8766 | 7.48 |
| sd | rand | 4096 | aligned | first | 32 | 2024 | 3143 | 3157 | 2.02 |
| sd | rand | 4096 | aligned | repeat | 32 | 2023 | 2905 | 3034 | 2.02 |
| sd | rand | 4096 | unaligned | first | 32 | 2828 | 4513 | 4527 | 1.45 |
| sd | rand | 4096 | unaligned | repeat | 32 | 2642 | 3657 | 4001 | 1.55 |
| sd | rand | 16384 | aligned | first | 32 | 5157 | 6966 | 7026 | 3.18 |
| sd | rand | 16384 | aligned | repeat | 32 | 5138 | 7654 | 8026 | 3.19 |
| sd | rand | 16384 | unaligned | first | 32 | 6044 | 7864 | 8083 | 2.71 |
| sd | rand | 16384 | unaligned | repeat | 32 | 5872 | 7998 | 8177 | 2.79 |
| sd | rand | 65536 | aligned | first | 32 | 20307 | 21535 | 21943 | 3.23 |
| sd | rand | 65536 | aligned | repeat | 32 | 20302 | 21463 | 21668 | 3.23 |
| sd | rand | 65536 | unaligned | first | 32 | 21008 | 21966 | 23110 | 3.12 |
| sd | rand | 65536 | unaligned | repeat | 32 | 21109 | 21920 | 22451 | 3.10 |
| sd | seq | 4096 | aligned | first | 32 | 1373 | 2668 | 2676 | 2.98 |
| sd | seq | 4096 | aligned | repeat | 32 | 1366 | 2679 | 2681 | 3.00 |
| sd | seq | 16384 | aligned | first | 32 | 4311 | 5517 | 5522 | 3.80 |
| sd | seq | 16384 | aligned | repeat | 32 | 4318 | 5536 | 5540 | 3.79 |
| sd | seq | 65536 | aligned | first | 32 | 20043 | 20454 | 20550 | 3.27 |
| sd | seq | 65536 | aligned | repeat | 32 | 20101 | 20455 | 20519 | 3.26 |

### Reading the table

- SD 4 KiB random aligned: 2.02 MB/s, 2.02 ms median, 3.14 ms p95, 3.16 ms
  worst. This is the pattern an expert fetch would use if each expert were
  fetched as an independent small read.
- SD 4 KiB random unaligned: 1.45 to 1.55 MB/s, up to 4.53 ms p95. A 16-byte
  offset costs about 1.4x at this size. The card and FAT layer prefer 4 KiB
  boundaries.
- SD 4 KiB sequential: 2.98 MB/s, faster than random because consecutive
  offsets follow the file layout.
- SD 64 KiB sequential: 3.27 MB/s, 20.0 ms median, 20.5 ms p95. Larger reads
  amortise per-request overhead but do not exceed the card's sustained rate.
- Mapped flash 4 KiB: 15.4 MB/s, 0.265 ms median, 0.38 ms p95. This is 7.6x
  the aligned SD random read at the same size.
- Mapped flash 64 KiB: 10.85 MB/s, 6.04 ms median, 6.04 ms p95. This is 3.3x
  the SD sequential read and 3.4x the SD random read at the same size.
- Mapped flash is deterministic at 64 KiB: p95 and max are within 4 us of the
  median. The cost is the cache-line refill, and it does not vary with offset
  because every sampled offset misses the cache.
- `esp_partition_read()` is 1.45x slower than the mapping at 64 KiB and 1.9x
  slower at 4 KiB. The driver copies through its own buffer; the mapping lets
  the CPU read the cache directly.

The mapped path is fast enough to matter, but capacity is unresolved. This
test capped the mapping at 1 MiB deliberately. The `ffat` partition is
10,354,688 B, and each application partition is 3,145,728 B. The maximum
usable mapping window was not measured, so the capacity claim in this document
is limited to "1 MiB mapped, 10.3 MiB partition". A dedicated read-only weight
partition would have to fit inside the application partition budget, and the
mapping is read-only. That makes flash a candidate for a small hot set or a
small model, not a proven universal paging source. Stage 5 must measure the
real mapping window and the expert access pattern before anything is adopted.

## Implications for Stage 2

The planner must start from these measured facts, not from tensor sums:

1. Internal SRAM is the scarce tier. After a 290,816 B model and a 707,456 B
   sidecar, 58,416 B remains free and the largest block is 31,732 B. The
   planner must reserve the 4,096 B worker stack, the loop-task stack
   high-water mark (4,036 B used here), DMA buffers and a safety margin before
   it reports `SUPPORTED`.
2. PSRAM is plentiful on this board (8 MB), but the rollback blob makes a model
   switch cost the previous model's bytes. The planner must model both the
   active working set and the retained blob, or `requiredMemory()` will pass a
   configuration that fails at switch time.
3. KV memory is the fp32 caches plus the int8 copies plus scales plus the
   rotary table plus the internal hot window. On stories260k that is 1,052,672 B
   total, of which 1,032,192 B is PSRAM. The current estimate that counts only
   the int8 part is 4x too low and must not be carried into the planner.
4. The measured load cost is about 2.8% above the tensor sum on the dense
   model. The planner should include alignment and allocator metadata
   explicitly and document the residual tolerance against `stats()`.
5. A 4 KiB random SD fetch costs about 2 ms, and a 64 KiB fetch about 20 ms.
   An expert cache that turns 30 misses per 8-token run into hits saves real
   time, but the cache must be sized against PSRAM, not internal SRAM. This is
   the Stage 4 baseline.
6. Mapped flash at 10.85 MB/s is 3.3x SD, but the test mapped only 1 MiB and
   the mapping is read-only. The maximum usable window is not measured. Do not
   adopt flash as the primary paging source until Stage 5 has a dedicated
   partition, the real mapping capacity and a trace of the expert access
   pattern.

## Stage 2 planner check

`logs/hw/mem_bench_plan_2026-11-29.log` is a second run of the same sketch with
the Stage 2 planner wired in. The sketch now inspects first, snapshots the
heap, computes the plan, then loads. Each plan is printed as `PLAN`, the
planned load is compared with the measured heap delta as `PLANCHECK`, and the
conservative switch peak is compared with the low-water mark as `SWITCHCHECK`.
The capture is 50,930 bytes, SHA-256
`c3d513ed934ed09ec014a362f8a82901465198f8fbf0a26063b41080e8ffc294`.

| Quantity | Measured | Planned | Delta |
|---|---:|---:|---:|
| stories260k internal load | 281,188 | 285,476 | +4,288 (+1.5%) |
| stories260k PSRAM load | 1,394,264 | 1,360,640 | -33,624 (-2.4%) |
| stories260k KV internal | 20,480 | 20,480 | exact |
| stories260k KV PSRAM | 1,032,192 | 1,032,192 | exact |
| switch internal peak | 293,252 | 328,064 | +34,812 (+11.9%) |
| switch PSRAM peak | 2,763,744 | 3,160,992 | +397,248 (+14.4%) |

The load agrees to within 2.4 percent. The switch peak is deliberately higher
than the measurement because the planner adds both working sets and both blobs,
while the runtime frees the old working set before it commits the candidate.
That overestimate is what makes the refusal safe without modelling allocator
coalescing. `docs/MEMORY-PLANNER.md` explains the accounting.

The run also shows the calling task's high-water mark at 1,036 B, below the
2,236 B Stage 1 floor. This sketch now calls `inspectModel()` before the load
and holds two `ModelInfo` values, so its deepest point is earlier and deeper
than the Stage 1 sequence. The planner reports the headroom separately from
the heap verdict. Stage 6 should re-measure the floor with the inspect-first
order.

## Limitations

- One board, one SD card, one run per cell, 32 samples per cell. The p95 is a
  sample percentile, not a model of the tail.
- The card was not power-cycled between the `first` and `repeat` passes. Both
  may be cache-warm. The numbers are not cold-read guarantees.
- The flash mapping covers the FAT data partition, not weights, and was capped
  at 1 MiB. The mmap numbers measure the path, not an expert layout or the
  maximum usable mapping window.
- SD "unaligned" means 16-byte aligned. Byte-unaligned reads were not tested.
- Throughput is bytes divided by median latency. It is not a sustained
  end-to-end file throughput.
- The dense and MoE tok/s values printed in the capture (425.76 and 242.25) are
  from an 8-token run after a short prompt. They are a smoke check that the
  memory path still generates, not throughput claims. The definitive figures
  are in `docs/COMPATIBILITY.md`.
- No-PSRAM behaviour is not covered here. Every measurement above assumes the
  8 MB OPI part. Stage 6 adds the no-PSRAM profile.

## Reproduce

```sh
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
arduino-cli compile --fqbn "$FQBN" --library . --warnings all \
  --output-dir /tmp/arduino-out examples/mem_bench
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir /tmp/arduino-out examples/mem_bench
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
  logs/hw/mem_bench_$(date +%F).log MEM_BENCH_DONE 300
python3 tools/bench_summary.py logs/hw/mem_bench_$(date +%F).log
```

The sketch needs `/sdcard/models/default.m8` (or another candidate it can
find), `/sdcard/models/synthetic48-q8.m8` and `/sdcard/models/moe.bin`. It
prints the paths it selected. Missing optional models skip the corresponding
phase and say so; missing PSRAM ends the run with `MEM_BENCH_DONE`.
