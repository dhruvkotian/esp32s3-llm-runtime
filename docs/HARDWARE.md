# Hardware requirements

The reference configuration is the one every published throughput figure was
measured on. A different board can run the library, but a number from another
board is not comparable until it has its own row in
[`COMPATIBILITY.md`](COMPATIBILITY.md).

## Reference board

| Component | Requirement | Reference |
|---|---|---|
| MCU | ESP32-S3, Xtensa LX7, 2 cores | 240 MHz, both cores used |
| PSRAM | 8 MB, OPI (octal) | Required by the default build |
| Flash | 16 MB | `app3M_fat9M_16MB` partition scheme |
| Storage | microSD over SDMMC, 1-bit | CMD 38, CLK 39, D0 40, 40 MHz |
| Serial | USB CDC or UART | 921600 baud for captures |
| Power | Stable 5 V, at least 1 A | SD write current spikes matter |

The board must expose the SDMMC pins above, or you must override them in
`LlmRuntime::Config`. The default card mode is 1-bit at 40 MHz
(`SDMMC_FREQ_HIGHSPEED`). 4-bit mode is not enabled by default.

## Memory budget

The runtime needs two heaps: internal SRAM for the working set and the
attention worker, and PSRAM for the model blob, the KV caches and the norms.
The planner in `src/rt_plan.c` computes the exact request from the model
geometry and the live heap, and `requiredMemory()` reports it before anything
is allocated. These measured rows show the shape of the budget:

| Model | Internal load | PSRAM load | Largest internal block | Largest PSRAM block |
|---|---:|---:|---:|---:|
| stories260K, ctx 512 | 289,772 B | 2,717,792 B | 58,480 B | 707,456 B |
| synthetic48-q8, ctx 256 | 169,284 B | 460,480 B | 135,168 B | 147,456 B |

Source: `logs/hw/mem_plan_v040.log`, rows `PLAN stories260k` and
`PLAN synthetic48`. The largest PSRAM block is the retained model blob, so a
fragmented PSRAM heap can refuse a model whose total free bytes look
sufficient. `FRAGMENTATION_RISK` is a distinct status for that reason.

Internal SRAM is the tighter tier on the reference board. The int8 weights
prefer one contiguous internal slab; when that does not fit, the embedding
falls back to PSRAM and the internal request drops by the embedding size. The
planner reports the actual placement, not an idealised one.

A shorter context reduces the KV caches directly. The KV bytes are:

```
fp32 K + V       2 * L * C * kv * 4
int8 K + V       2 * L * C * kv
int8 scales      2 * L * C * Nkv * 4
hot window       bounded by HOT_POS
rotary table     C * (D / 2) * 4, twice
```

where `kv = Nkv * D / Nh` and `C` is the configured context. At `head_size`
other than 8, the KV cache stays fp32 and the int8 copy is not used; the
runtime selects that path automatically.

## SD card

FAT32, one partition, with a `models/` directory. The card is mounted at
`/sdcard`. The default search is listed in [`INSTALL.md`](INSTALL.md).

Read latency is the dominant cost for a streamed expert sidecar. The published
measurements are in [`MEMORY-BENCHMARKS.md`](MEMORY-BENCHMARKS.md) and
[`STORAGE-BACKEND-COMPARISON.md`](STORAGE-BACKEND-COMPARISON.md): a 4 KiB
sequential read is about 3 MB/s, and a whole expert block is about 50 ms. A
slow or counterfeit card changes the result, so record the card model with any
number you publish.

## Flash partition for weights

The shipping design carves a dedicated weights partition from the unused FAT
area, never from an OTA slot. The app slot needs about 3 MB. A 1 MiB partition
holds four experts at the published block size; 2 MiB holds eight.

The image format is the 16-byte prefix from
[`CONVERSION.md`](CONVERSION.md): a little-endian length and 12 zero bytes,
then the sidecar. The prefix keeps the expert blocks aligned for the mapped
backend. Do not put a filesystem on the partition; the loader reads it raw.

`examples/storage_bench` borrows the `ffat` partition for the measurement. That
is a benchmark convenience, not a shipping layout.

## No PSRAM

A `PSRAM=disabled` build runs a small model entirely from internal SRAM. The
platform allocator serves external-tier requests from internal memory when the
part is absent, and the planner retiers the PSRAM items to internal. The
default `Config::requirePsram = true` still refuses a no-PSRAM board unless the
sketch sets it false, because the reference product needs the external part.

The measured limit on the reference board: a 14,280 B synthetic model plans,
loads and generates with zero PSRAM bytes; the 290,816 B model is refused with
`INSUFFICIENT_INTERNAL` and the small model stays usable. See
[`NO-PSRAM.md`](NO-PSRAM.md) and row D13 in
[`COMPATIBILITY.md`](COMPATIBILITY.md).

## Affinity and load

The default places the attention worker on the core the caller is not on. On
an idle loop this measured 211.12 tok/s against 194.94 tok/s with the worker on
the caller's core, about 8 percent. That is measured on this configuration, not
guaranteed optimal. A camera, audio or WiFi load changes the picture, so
benchmark under your own load before overriding `Config::workerCore`.

## Power and energy

The energy harness records idle, prefill and decode windows at a fixed clock,
card state and radio. Energy per token is not measured because no current-sense
instrument is attached; the roadmap permits stating the blocker. The timing
half is in [`ENERGY.md`](ENERGY.md) and row D14 in
[`COMPATIBILITY.md`](COMPATIBILITY.md).
