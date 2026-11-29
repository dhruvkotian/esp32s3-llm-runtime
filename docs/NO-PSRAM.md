# No-PSRAM profile

v0.4.0 Stage 6. The runtime is built for a board with 8 MB of OPI PSRAM, but
the core must not assume that the part exists. This profile builds the same
firmware with `PSRAM=disabled`, so the external heap is absent even though the
part is fitted, and checks the software path end to end.

The capture is `logs/hw/no_psram_2026-11-29.log`, 36 lines, SHA-256
`8f0aba1afe6912d54ccd150319a6a3a69f50780b3da1b2544af0617ed6968eec`.
The sketch is `examples/no_psram_bench/no_psram_bench.ino`. It runs 12 checks
and all pass.

## Two changes make the profile work

**The allocator falls back when the tier is absent.** `rt_alloc()`,
`rt_alloc_aligned()` and `rt_calloc()` translate `RT_MEM_SPIRAM` to
`MALLOC_CAP_SPIRAM` on the ESP-IDF. A build with PSRAM disabled has no such
heap, so `caps_for_alloc()` in `src/platform/rt_platform_espidf.c` removes the
external cap and adds `MALLOC_CAP_INTERNAL` when
`heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0`. The fallback applies only
when the part is absent. A board with PSRAM keeps the placement rules, and a
PSRAM allocation that fails because the heap is full still fails instead of
silently moving to internal memory.

**The planner retiers the external items.** `rt_plan.c` used to plan the model
blob, the rotary table, the norms and the KV caches in the PSRAM tier and then
report `INSUFFICIENT_PSRAM` whenever `has_psram` was false. Now `add()` maps
every `RT_TIER_PSRAM` item to `RT_TIER_INTERNAL` when the snapshot says there
is no PSRAM, and the KV breakdown follows the tier that was used. The verdict
therefore compares the whole set against the internal heap, which is where the
allocator will actually place it. A model that fits is `SUPPORTED`; a model
that does not is `INSUFFICIENT_INTERNAL` with the failing allocation named.

`begin()` still refuses a no-PSRAM board by default. `Config::requirePsram`
defaults to true, and `begin()` returns `RT_ERR_NO_PSRAM` before any model is
touched. The no-PSRAM profile sets it to false explicitly. That keeps the
default product contract honest: the reference build needs the external part,
and a build that does not have it says so.

## Board capture

The build is `PSRAM=disabled`, 16 MB flash, `app3M_fat9M_16MB`, 240 MHz. The
part is physically present but the firmware does not initialize it, so
`has_psram` is false and the PSRAM heap total is zero.

| Phase | Internal free | Internal largest | PSRAM total |
|---|---:|---:|---:|
| Boot | 347,776 B | 286,708 B | 0 B |
| After `begin()` | 312,992 B | not printed | 0 B |
| After loading the small model | 277,240 B | 233,460 B | 0 B |

The small model is `tiny.m8`, the 14,280 B synthetic container from
`host/make_test_model.py`: dim 8, hidden 16, one layer, 259-token byte
tokenizer, ctx 64. Its plan asks for 38,576 B of internal memory, 0 B of PSRAM,
and its largest single allocation is the 14,280 B blob. It loads, generates 8
tokens, and keeps generating after a refused load.

The real model is `default.m8`, 290,816 B, ctx 512. Without PSRAM its plan
needs 3,007,564 B of internal memory, and the largest single allocation is the
707,456 B sidecar blob. The plan is refused with `INSUFFICIENT_INTERNAL` and
names the sidecar. `loadModel()` refuses earlier, at the fp32 KV cache, because
`loadModel()` does not bind the manifest's sidecar: it needs 1,646,116 B and
the free internal heap is 272,640 B. Both are clean refusals before the
working set is allocated.

| Check | Result |
|---|---|
| The platform reports no PSRAM | pass |
| `begin()` works without PSRAM when `requirePsram=false` | pass |
| The small model is supported | pass |
| The small plan asks for no PSRAM | pass |
| The real model is refused | pass |
| The refusal is an internal-memory failure | pass |
| The refusal names the failing allocation | pass |
| The small model loads from internal memory | pass |
| No PSRAM was used for the load | pass |
| The small model generates | pass |
| The real model is refused at load | pass |
| The small model still generates after the refusal | pass |

The last row is the v0.2.0 atomicity contract again: a failed switch leaves the
previously active model usable.

## What this does and does not prove

It proves the allocator, the planner and the load path handle an absent
external tier without crashing, and that a small model runs entirely from
internal SRAM. It does not prove a board without the part behaves the same at
the electrical level. The part is still on the die and the board still has its
power rails; only the firmware's use of it is disabled. A true no-PSRAM board
would also have a smaller BOM and different power, which this profile does not
measure.

It also does not make the 290 KB model fit without PSRAM. That model needs
about 3 MB of working memory at ctx 512, which is far beyond the 384 KB internal
heap. The profile's contract is a clean refusal, not a compressed execution
mode.

## Reproduction

```bash
FQBN="esp32:esp32:esp32s3:PSRAM=disabled,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
arduino-cli compile --fqbn "$FQBN" --library . --warnings all \
  --output-dir /tmp/nopsram-out examples/no_psram_bench
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir /tmp/nopsram-out examples/no_psram_bench
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
  logs/hw/no_psram_$(date +%F).log NO_PSRAM_DONE 300
```

The sketch expects `/sdcard/models/tiny.m8` and `/sdcard/models/default.m8`.
Install the tiny model with `tools/sd_install.py`; the default model is the
published one.
