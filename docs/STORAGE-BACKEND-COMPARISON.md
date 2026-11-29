# Storage backend comparison

v0.4.0 Stage 5. This document compares the three ways the expert loader can
reach the same sidecar payload on the reference board: a streamed file on the
SD card, streamed reads from a raw flash partition, and streamed reads copied
from a read-only mapping of that partition. It answers whether flash should
replace SD as the primary weight source, and under which conditions.

Every number comes from two raw captures:

- `logs/hw/mem_bench_2026-11-29.log`, 932 lines, SHA-256
  `a1d0947ae36b13b7246cca41d29778b9a4d16548da30aa56d8fe0317d3e9814f`
- `logs/hw/storage_2026-11-29.log`, 97 lines, SHA-256
  `cc97251fedc12eeccfe521cde178f70bd7b05345c0543fe46ac35d8b04df64fb`

The captures are committed byte for byte and are not edited. The tables below
are derived from them.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores at 240 MHz, 8 MB OPI PSRAM, 16 MB flash |
| Arduino core | 3.3.12 |
| Flash mode | DIO, `app3M_fat9M_16MB` partition table |
| SD interface | SDMMC 1-bit, 40 MHz, FAT |
| Model | `stories260k-q8`, 290,816 B, 5 layers, ctx 512 |
| Sidecar | `moe_v3.bin`, 707,456 B, 4 experts, 174,560 B per expert |
| Sidecar SHA-256 | `800525d3cb4fa79944ec15ce0736bbafd89a7db06bf85488fa8b04f9a0d18ade` |
| Cache | LRU, 2 or 4 expert blocks, top-k 2 |
| Trace | 24 greedy tokens, prompt "Once upon a time" |
| Flash area | `ffat`, 10,354,688 B, unused by the runtime |
| Serial | 921,600 baud |

The sidecar is the published 4-expert file upgraded to version 3 by
`tools/moe_upgrade_v3.py`. The payload is byte-identical to the resident
baseline, so a difference in output is a loader bug, not a different model.
All arms reproduce the published 24-token trace exactly.

## Method

`examples/mem_bench` measures raw reads with a 64 KiB PSRAM buffer and 32
samples per cell. `examples/storage_bench` installs the sidecar into the unused
`ffat` data partition once, then runs the expert loader over the same payload
with the same policy and trace. The cache counters and the read timer come from
the runtime, so the latency covers the whole fetch path: bounds check, storage
read, per-expert CRC, and slot publication.

The partition image is the sidecar file behind a 16-byte prefix: a
little-endian length, 12 reserved bytes, then the file bytes. The prefix keeps
the image aligned. The loader stages every block into the PSRAM hot set before
the kernels see it, so the prefix is padding, not a correctness requirement; a
4-byte prefix would work too.

`ffat` is borrowed for the measurement because nothing mounts it. The firmware
and both OTA application slots are untouched. A shipping design must carve a
dedicated weights partition instead of borrowing a filesystem partition; the
reservation arithmetic is in the last section.

## Raw read path

Medians from `mem_bench`, 32 samples per cell. The expert block is 174,560 B,
so the 64 KiB row is the closest size and the 4 KiB row shows the per-read
floor.

| Backend | Pattern | 4 KiB | 16 KiB | 64 KiB |
|---|---|---:|---:|---:|
| SD, sequential | aligned | 2.98 MB/s | 3.80 MB/s | 3.27 MB/s |
| SD, random | aligned | 2.02 MB/s | 3.19 MB/s | 3.23 MB/s |
| SD, random | unaligned | 1.45 MB/s | 2.71 MB/s | 3.12 MB/s |
| Flash, `esp_partition_read` | random | 8.02 MB/s | 9.10 MB/s | 7.48 MB/s |
| Flash, mapping copy | random | 15.40 MB/s | 12.91 MB/s | 10.85 MB/s |

The mapping copy is the fastest raw path, about 3.4 times SD at 64 KiB. The
partition read is about 2.3 times SD. Unaligned SD reads lose 10 to 28 percent
at small sizes and about 3 percent at 64 KiB. The expert loader always reads a
whole 16-byte-aligned block, so it uses the aligned row.

## Expert loader path

One 24-token generation per arm. `mean_read` is the runtime's own timer divided
by the number of storage reads, so it is the average cold fetch, not a raw loop.
The 2-slot arms thrash: 182 reads for 4 experts. The 4-slot arms hold the whole
set: 4 reads, then every request hits.

| Backend | Access | mean read | read throughput | 2 slots | 4 slots | 2 slots total | 4 slots total |
|---|---|---:|---:|---:|---:|---:|---:|
| SD file | A | 50.2 ms | 3.48 MB/s | 2.65 tok/s | 121.61 tok/s | 11.05 s | 0.487 s |
| Partition reads | A | 22.9 ms | 7.61 MB/s | 4.83 tok/s | 121.63 tok/s | 6.08 s | 0.376 s |
| Mapped partition | A | 15.9 ms | 10.99 MB/s | 6.14 tok/s | 121.72 tok/s | 4.78 s | 0.348 s |
| Mapped partition | B | 15.9 ms | 10.99 MB/s | 6.25 tok/s | 104.52 tok/s | 4.69 s | 0.386 s |

The tok/s column is the runtime's decode rate, which excludes time to first
token. The total column is the wall time for the whole 24-token call, so it
includes the prompt prefill and every cold fetch. Both are needed: the reads
land in the first token, not in the decode loop.

The 4D SD run measured 121.81 tok/s with four slots. This run measures 121.61,
which is within run-to-run noise on the same board and trace.

Three results matter.

First, when the hot set holds the working set, the backend barely changes the
decode rate. SD, partition reads and mapped mode A all land at 121.6 to 121.7
tok/s. The four reads cost 202 ms on SD and 64 ms on the mapping. Because they
happen before the first token, the decode rate hides a 139 ms difference in
time to first token: the whole 24-token call takes 487 ms on SD and 348 ms on
the mapped source. Capacity removes the fetch from the decode loop, but not
from first-token latency.

Second, when the hot set thrashes, the backend matters a lot. Mapped mode A is
2.3 times the SD throughput, and partition reads are 1.8 times. A 4-expert set
in 2 slots is the worst case for this model, and it is exactly where flash
wins.

Third, direct access in mode B is a latency optimization, not a throughput
optimization. With four slots it is 14 percent slower than mode A (104.52
against 121.72 tok/s) even though both read the same bytes at the same
latency. Mode A copies each layer slice into the internal-SRAM arena, so the
kernels read internal SRAM. Mode B points the kernels at the whole expert block
in the PSRAM hot set, so every layer reads PSRAM directly. The 14 percent is
the PSRAM-versus-internal-SRAM kernel read, not a second flash read. With
thrashing the fetch latency dominates and the difference is hidden, so the two
modes converge (6.25 against 6.14 tok/s).

## Mapping cost and capacity

| Measurement | Result |
|---|---|
| Map the 707,456 B sidecar | 115 us |
| Map 256 KiB | 51 us |
| Map 1 MiB | 48 us |
| Map 4 MiB | 50 us |
| Map 8 MiB | 54 us |
| Map 9.875 MiB (whole `ffat`) | 56 us |
| Internal heap during a mapping | 104 B |
| PSRAM during a mapping | 0 B |

Mapping setup is flat at roughly 50 us and independent of size in this range.
It is paid once per bind, not per fetch. The mapping consumes 104 B of internal
heap for bookkeeping and no PSRAM. Every tested window succeeded, including the
whole 9.875 MiB partition, so the useful window is bounded by the partition
size rather than by the data address space. The sidecar is 0.7 MiB, well inside
that bound.

Mapping alignment does not affect the result. A deliberately skewed image,
where the image starts at 8 modulo 16, still reproduces the resident logits in
both access modes, because `cache_fetch()` copies the block into the aligned
PSRAM slot before any kernel sees it. The host gate covers the aligned and
skewed mappings, the backend switch, and a missing partition.

## Memory

| Phase | Internal free | PSRAM free |
|---|---:|---:|
| After model load | 60,624 B | 6,960,744 B |
| After install (image held) | 60,624 B | 6,253,256 B |
| After mapping tests | 60,624 B | 6,253,256 B |

The install buffer is the only PSRAM cost, and it is released before the arms
run. The 4-slot arms then hold 698,240 B of expert blocks in PSRAM. Mapping
adds no PSRAM. The end phase drops to 5,595,348 B with the live sidecar and
hot set, which is the expected resident set, not a leak.

## Flash reservation

The current table gives `ffat` 10,354,688 B and the runtime never mounts it. A
4-expert image is 707,472 B including the prefix, so it uses 6.8 percent of the
area. An 8-expert image at the same block size is 1,400,592 B. A 2 MiB weights
partition covers 8 experts with room for a second geometry or a future header
revision.

The safe options, in order:

1. If the product deploys from SD and does not need a flash filesystem, carve
   the unused FAT area into a dedicated `weights` data partition. OTA slots and
   the SD filesystem are untouched.
2. If a flash filesystem is needed, shrink it by 2 MiB and give that to
   `weights`. The current FAT area is 9.875 MiB; 7.875 MiB remains.
3. Do not borrow an application slot. `app0` and `app1` are the OTA pair, and
   writing weights into either one removes rollback and breaks the next OTA
   update.

The measurement borrowed `ffat` because it is already unused on this board.
That is a benchmark convenience, not the recommended layout.

## Recommendation

Keep SD as the default backend for v0.4.0.

- With the hot set sized to the working set, SD matches partition and mapped
  flash at about 121.6 tok/s, and it needs no partition provisioning.
- SD keeps model and sidecar deployment in one place and supports sidecars
  larger than the flash reserve.
- The published throughput and frozen artifacts stay unchanged.

Add the partition backend as an optional path for card-less builds and card
failure, not as the primary source.

- Use partition reads with access mode A as the default flash path. It is
  simple, needs no mapping, and matches SD once the hot set fits.
- Offer mapped mode A when flash space is available and bind time can absorb a
  50 us mapping. It has the lowest miss latency without the mode B steady-state
  penalty.
- Reserve mapped mode B for a workload that thrashes and values miss latency
  over sustained decode throughput. Document the 14 percent steady-state cost.
- Size the weights partition at 1 MiB for 4 experts and 2 MiB for 8 experts,
  carved from the unused FAT area, never from an OTA slot.

Flash is not adopted as the primary paging source in v0.4.0. The measurements
show it is a good cold-storage alternative and a poor replacement for a
correctly sized PSRAM hot set.

## Limitations

- One board, one card, one sidecar geometry and one 24-token trace. The
  absolute tok/s values are not portable.
- Reads are warm in the sense that the card and flash cache have been used.
  No power-cycle cold measurement was taken.
- Card removal and reinsertion during generation are not measured on hardware.
  The host fault matrix covers the loader contract, not the electrical event.
- Mode B depends on the flash cache and the DIO mode. QIO or a different cache
  configuration may change the 14 percent penalty.
- The mapping window was measured on `ffat`. A dedicated partition of the same
  size behaves the same; a smaller partition caps the window at its size.

## Reproduction

```bash
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
arduino-cli compile --fqbn "$FQBN" --library . --warnings all \
  --output-dir /tmp/storage-out examples/storage_bench
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir /tmp/storage-out examples/storage_bench
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
  logs/hw/storage_$(date +%F).log STORAGE_DONE 300
```

The sketch expects `/sdcard/models/moe_v3.bin` and the default model. It
installs the sidecar into `ffat` on every run, so the partition contents are
reproducible from the card image.
