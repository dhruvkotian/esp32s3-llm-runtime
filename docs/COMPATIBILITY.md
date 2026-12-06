# Runtime compatibility matrix

Every performance number in this repository belongs to exactly one row here.
A tok/s figure without its board, model, backend and configuration is not
comparable to anything, so do not lift one out of this table.

## Definitive figures (v0.1.0)

Quote these four numbers. All come from `logs/runtime_phase2a_affinity_5.log`
on the board in D5.

| Configuration | Throughput |
|---|---:|
| INT8 top-1, automatic affinity (`LLM_WORKER_AUTO`) | 211.12 tok/s |
| INT8 top-1, measured best (the `t1A` arm) | 211.25 tok/s |
| INT8 top-2 | 123.02 tok/s |
| INT8 top-1, worker pinned to the caller's core | 194.94 tok/s |

`211.12` and `211.25` are the same placement (worker on core 0, caller on
core 1); the difference is run-to-run noise, not a configuration change.
`123.02` is **top-2** and must never be quoted as top-1. The opposite-core
policy is measured on this exact configuration; it is not guaranteed optimal
for every ESP32-S3 application, so benchmark under your own load before
assuming it.

## Tested configurations

| # | Board | PSRAM | Flash | Model | Quant | MoE | Context | SD | Dot-product backend | Throughput | Correctness | Evidence |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| D1 | ESP32-S3 (Xtensa, 2 cores @ 240 MHz) | 8 MB OPI | 16 MB | stories260K, dim 64 / hidden 172 / 5 layers | INT8 weights, INT8 KV | top-2, worker on core 1 | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 117.27 tok/s | frozen ids MATCH | `logs/runtime_phase1.log` |
| D2 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-2, worker core 1 then 0 (scalar bug) | 512 | SDMMC 1-bit | `SCALAR_FALLBACK` (regression) | 63.15–64.77 tok/s | frozen ids MATCH | `logs/runtime_phase1b*.log` … `runtime_phase1e.log` |
| D3 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-2, `DUAL_CORE 0` | 512 | SDMMC 1-bit | `SCALAR_FALLBACK` (regression) | 63.67 tok/s | frozen ids MATCH | `logs/runtime_single.log` |
| D4 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-2, worker on core 0 | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 123.01 / 123.02 tok/s | t1A and t2A MATCH | `logs/runtime_phase1f*.log` |
| D5 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-1 + top-2, worker on core 0 (`auto`) | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 211.25 tok/s (top-1) / 123.02 tok/s (top-2) | t1A and t2A MATCH | `logs/runtime_phase2a_affinity_5.log` |
| D6 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-1, worker pinned to core 1 (caller's core) | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 194.94 tok/s | t1A MATCH | `logs/runtime_phase2a_affinity_5.log` |
| D7 | ESP32-S3 | 8 MB OPI | 16 MB | synthetic48-q8, dim 48 / hidden 128 / 4 layers / head_size 12 | INT8 weights, fp32 KV (head-size fallback) | none | 256 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 579.92 tok/s | host ids MATCH, 23/23 device checks | `logs/hw/model_switch_2026-11-29.log` |
| D8 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-k 1..4, per-layer mask, mode A | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 210.78 / 121.83 / 85.40 / 67.84 tok/s for k=1..4 | k=1 and k=2 frozen ids MATCH, mask-0 equals a dense load, 4/4 checks | `logs/hw/moe_generalisation_2026-11-29.log` |
| D9 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar, then synthetic48-q8 | INT8 weights, INT8 KV | top-1 | 512 / 256 | SDMMC 1-bit, 40 MHz | `XTENSA_PIE_ASM` | not a throughput row: 8-token smoke, dense 425.76 and MoE 242.25 tok/s | memory and storage characterisation, no correctness claim | `logs/hw/mem_bench_2026-11-29.log` |
| D10 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K | INT8 weights, INT8 KV | none | 64 / 128 / 256 / 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | not a throughput row: 249 to 257 tok/s at positions 48 to 64 | cold and reused top-1 agree at every context, 40/40 checks | `logs/hw/kv_bench_2026-11-29.log` |
| D11 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + version 3 MOE1 sidecar, 4 experts at 174,560 B | INT8 weights, INT8 KV | top-2, resident and streamed, DISABLED/LRU/ORDER_AWARE/STATIC | 512 | SDMMC 1-bit, 40 MHz | `XTENSA_PIE_ASM` | 122.18 resident; streamed 1.86 disabled, 2.65 LRU-2, 121.81 LRU-4, 2.76 order-2, 4.39 static-3 tok/s | every arm reproduces the frozen top-2 ids, 6/6 checks | `logs/hw/moe_policy_2026-11-29.log` |
| D12 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + version 3 MOE1 sidecar, 4 experts at 174,560 B | INT8 weights, INT8 KV | top-2, LRU 2 and 4 slots, SD file, raw `ffat` partition reads and a read-only mapping, modes A and B | 512 | SDMMC 1-bit, 40 MHz, plus a 707,472 B partition image | `XTENSA_PIE_ASM` | 2 slots: SD 2.65, partition 4.83, mapped A 6.14, mapped B 6.25 tok/s. 4 slots: SD 121.61, partition 121.63, mapped A 121.72, mapped B 104.52 tok/s | every arm reproduces the frozen top-2 ids, 26/26 checks | `logs/hw/storage_2026-11-29.log` |
| D13 | ESP32-S3 | absent (`PSRAM=disabled` build, part fitted) | 16 MB | tiny synthetic `.m8`, 14,280 B, dim 8 / hidden 16 / 1 layer / ctx 64; then the 290,816 B model as a refusal case | INT8 weights, INT8 KV | none | 64 | SDMMC 1-bit, 40 MHz | `XTENSA_PIE_ASM` | not a throughput row: 8-token smoke from internal SRAM | 12/12 checks: the small model plans, loads and generates with zero PSRAM bytes; the large model is refused by name and the small model stays usable | `logs/hw/no_psram_2026-11-29.log` |
| D14 | ESP32-S3 | 8 MB OPI | 16 MB | `default.m8`, 290,816 B, 5 layers | INT8 weights, INT8 KV | none | 512 | SDMMC 1-bit, 40 MHz, card mounted and idle | `XTENSA_PIE_ASM` | 128-token prefill in 0.506 s, 128 greedy tokens in 0.881 s, 145.31 tok/s decode | timing only; energy per token not measured because no current-sense instrument is attached | `logs/hw/energy_2026-11-29.log` |
| D15 | ESP32-S3 | 8 MB OPI | 16 MB | synthetic48 fixture + `MOE1`, dim 48 / hidden 128 / 4 layers / 2 experts | INT8 weights, fp32 KV | top-1, tile 8 KiB and 4 KiB | 256 | SDMMC 1-bit, 40 MHz | `XTENSA_PIE_ASM` | full secure 11.27 (8 KiB) / 10.85 (4 KiB) tok/s, dense 249.49; HMAC 41-47%, AES 28%, read and wipe 25-31%, int8 kernel under 1% | `full` tokens MATCH in all runs, the other ablations are timing-only | `logs/perf/20261206T062630Z/` |
| D16 | ESP32-S3 | 8 MB OPI | 16 MB | trained 3.87M `MOE1`, dim 64 / hidden 736 / 3 layers / 8 experts | INT8 weights, fp32 KV | top-1 and top-2, tile 8 KiB and 4 KiB | 512 | SDMMC 1-bit, 40 MHz | `XTENSA_PIE_ASM` | acceptance 4.91 (8 KiB) / 4.10 (4 KiB) tok/s top-1 and 2.73 / 2.22 top-2, dense 23.69 / 12.16; ablation control 5.25 / 4.50, 4.5x to 5.3x; HMAC 37-46%, AES 26-27%, read and wipe 28-36%, int8 kernel about 1.5% | `full` 16-token tokens MATCH in all 3 runs at both tiles and both top-k, zero unselected reads, five negatives fail closed | `logs/m3-real/20261206T065210Z/`, `logs/perf/20261206T070254Z/` |
| H1 | x86-64 host | n/a | n/a | stories260K `.m8` + `moe.bin` | INT8 weights, INT8 KV | top-1 + top-2 | 512 | file I/O | `HOST_PORTABLE` | not comparable | t1A and t2A MATCH | `host/logs/host_probe_1.log` |
| H2 | x86-64 host | n/a | n/a | synthetic48-q8 | INT8 weights, fp32 KV (head-size fallback) | none | 256 | file I/O | `HOST_PORTABLE` | not comparable | 16/16 top-1 vs independent fp32 reference | `host/`, `tools/ref_check.py` |
| H3 | x86-64 host | n/a | n/a | synthetic fixtures, dim 8 / hidden 16 / 3 and 32 layers + version 2 sidecar, including 8 experts | INT8 weights, fp32 KV | top-k 1..8, per-layer mask, modes A and B | 64 | file I/O | `HOST_PORTABLE` | not comparable | 516 checks under ASan/UBSan, including the LUT edges, the 8-expert expert cap and the dense-after-experts control | `host/moe_probe.c`, `host/check_moe.sh` |
| H4 | x86-64 host | n/a | n/a | synthetic fixtures, dim 8 / hidden 16 / 3 layers + version 3 sidecar | INT8 weights, fp32 KV | top-1 and top-2, streamed and resident, modes A and B, DISABLED/LRU/ORDER_AWARE/STATIC | 64 | file I/O | `HOST_PORTABLE` | not comparable | 200 checks under ASan/UBSan: bit-identical streamed and resident logits, LRU and STATIC counters, reset and rebind invalidation, the eight-slot arena, corrupt-block and refusal cases | `host/moe_cache_probe.c`, `host/check_moe_cache.sh` |
| H5 | x86-64 host | n/a | n/a | synthetic fixtures, dim 8 / hidden 16 / 3 layers + version 3 sidecar, 4 and 8 experts | INT8 weights, fp32 KV | top-1 and top-2, streamed and resident, all four policies, modes A and B | 64 | file I/O, injected short reads, bad CRCs and allocation failures | `HOST_PORTABLE` | not comparable | 388 checks under ASan/UBSan: every storage fault refuses or recovers, a failed fetch never advances KV or emits a token, a partial block never hits, retries match the clean logits, and the golden sequences are unchanged | `host/moe_fault_probe.c`, `host/check_moe_faults.sh` |
| H6 | x86-64 host | n/a | n/a | synthetic fixture, dim 8 / hidden 16 / 3 layers + version 3 sidecar, 4 experts | INT8 weights, fp32 KV | top-1, streamed from a file, a registered partition and a read-only mapping, modes A and B | 64 | file I/O and an in-memory partition registry | `HOST_PORTABLE` | not comparable | 108 checks under ASan/UBSan: all three backends reproduce the resident logits for every expert, aligned and skewed mappings work in both modes, and backend switches do not reuse a block | `host/storage_probe.c`, `host/check_storage.sh` |

D2 and D3 are kept deliberately: they record the cost of the `__riscv` guard
bug (about 2x) and prove that ids alone cannot detect it. Both were correct.

D7 is an 8-token generation after a 15-token prompt, so its rate is a short
run on a small model, not a like-for-like comparison with D5. It is included
because it is the only board row for the second model and the fp32 KV path.

H3 covers the v0.3.0 routing work. D8 is the matching board row: top-k from 1
to the expert count, a single disabled layer, and a mask of 0 compared with a
fresh dense load. The k=3 and k=4 rates are quoted from the same 24-token run
and are not comparable with the v0.2.0 top-1 and top-2 figures, which used the
published build. The host row proves the routing, gate math, mask and counters
at shapes the board row does not cover, including both access modes.

H4 covers the v0.4.0 Stage 4B streamed source and hot set. D11 is the matching
device row: one model, one version 3 sidecar and one 24-token top-2 run across
the resident, disabled, LRU, order-aware and static arms, with the SD read
latency and the PSRAM arena in the same capture. The published throughput
remains the resident D5 row, because RESIDENT is still the default and the
streamed path is opt-in. H4's equality checks use finite synthetic weights, so
a stale or partial block cannot pass by comparing zeros.

H3 and H4 both cover the 8-expert cap. It is a limit, not a default: the
4-expert rows and the published build use the same sidecar and the same
resident path. The fixed arrays grow `moe_ctx_t` by 544 bytes of internal SRAM
and the optional trace by 147,456 bytes of PSRAM; `docs/MOE.md` records the
exact figures.

D9 is the v0.4.0 Stage 1 row. It measures internal SRAM, PSRAM, SD and mapped
flash before the memory planner exists. Its two tok/s values are 8-token smoke
checks that the memory path still generates, not throughput claims, and its
storage latencies are analysed in `docs/MEMORY-BENCHMARKS.md`. The row exists
so those numbers have a home in this table rather than floating without a
configuration.

D10 is the v0.4.0 Stage 3E row. It loads the same model at four configured
contexts and measures KV bytes, prefill, decode, prefix reuse and reset. Its
decode rate is higher than D5 because it runs at positions 48 to 64, where
attention is cheap; it is not a replacement for the definitive 211.12 tok/s.
The exact bytes and latencies are tabulated in `docs/KV-BENCH.md`.

D11 is the v0.4.0 Stage 4D row. It compares RESIDENT with the four streamed
policies on one sidecar and one 24-token trace. The resident and LRU-4 rates
are within noise, which is the expected ceiling when the whole four-expert set
fits; the small-cache arms show the cost of a miss. RESIDENT remains the
default, so the published D5 throughput is unchanged.

D12 is the v0.4.0 Stage 5 row. It streams the same 707,456 B sidecar and the
same 24-token trace from a file, a raw flash partition and a read-only
mapping, with two and four cache slots. SD remains the default. Partition
reads are the best simple card-less backend, mapped mode A removes most of the
miss latency, and mapped mode B lowers average fetch time but loses about 14
percent of steady-state throughput. The full analysis and the shipping
partition recommendation are in `docs/STORAGE-BACKEND-COMPARISON.md`.

D13 is the v0.4.0 Stage 6 no-PSRAM row. It is a `PSRAM=disabled` build on a
board that still has the part fitted, so it proves the allocator fallback and
the planner retier, not the behaviour of a board without the part. A 14,280 B
synthetic model plans, loads and generates with zero PSRAM bytes; the 290,816 B
model is refused with `INSUFFICIENT_INTERNAL` and the small model stays usable.
See `docs/NO-PSRAM.md`.

D14 is the v0.4.0 Stage 6 energy row. It records the timing half only: a
5.000 s idle window, 0.506 s of prefill and 0.881 s of decode at 145.31 tok/s.
Energy per token is not measured because no current-sense instrument is
attached. The roadmap permits this, and `docs/ENERGY.md` records the blocker
and the arithmetic for a meter trace.

D16 is the real trained-MoE row. Two boundaries are reported and must not be
mixed. The acceptance rate includes tokenizer encode and matches the dense
baseline in the same run. The ablation rate excludes encode, like every
ablation mode, so its slowdown ratio is the attribution figure. The 22x
synthetic ratio in D15 is not comparable: the real model does far more compute
per token, so the same crypto block is a smaller share of a larger run. Both
synthetic and real figures come from a new consistent benchmark and must not be
compared with older M2 numbers.

## Kernel shape constraints

The INT8 K cache addresses 16-byte records. An 8-wide head uses one half of a
record: with more than one KV head, two KV heads share it and one 16-lane dot
scores both; with a single KV head, the narrow eight-byte dot reads only its
own half. A 16-wide head fills one record and a 32-wide head fills two. The
runtime enables this path for `head_size` 8, 16 and 32.

Models with any other head size keep INT8 weights and use the fp32 K/V cache.
The runtime selects this automatically; the model and manifest do not need a
special case. The fp32 fallback was added in v0.2.0 after a board run found
that `quant_query()` wrote past `qpad` for `head_size = 12`. The geometry
audit then found the corresponding read past the last K record for a single KV
head, which the narrow eight-byte dot fixes. The ASan/UBSan regression in
`host/check_untrusted.sh` still generates 32 tokens with `synthetic48-q8`.

`host/check_geometry.sh` runs the nine-cell matrix: head size 8, 16 and 32
crossed with 8, 2 and 1 KV heads. Each cell builds a nonzero structured
fixture, checks the loaded geometry and projection shapes, the rotary table,
the query-to-KV mapping and the last query head's attention, then compares the
runtime logits with the independent fp32 numpy reference. The same weights are
also run with the int8 K/V cache and the fp32 K/V cache across the hot window
and every four-at-a-time tail.

All nine cells pass top-1 and top-3 at all 67 prompt positions. The board run
repeats the checks with the Xtensa SIMD backend: 297 checks, 0 failures. See
`docs/GEOMETRY-VALIDATION.md` for the fixtures, results and scope. This
demonstrates the attention path for these geometries; it does not by itself
make every model that uses one of these head sizes a supported model.

This is a kernel constraint, not a model-format constraint. v0.3.0 documents
and enforces the full supported envelope.

## Native integration

The same Layer 1 engine also builds as an ESP-IDF component. The native
example uses `rt_core.h` with no Arduino header and produces the same 32-token
continuation as `examples/minimal_generate` for the same model and prompt on
the reference board. Layer 2 remains Arduino-only. The build commands,
captures and scope are in `docs/NATIVE-INTEGRATION.md`.

## Reading the throughput column

D1–D4 are **top-2** figures. The probe's trailing `stats:` line describes its
last generation, which was the `t2A` arm, so the historical "123 tok/s" is the
top-2 rate, not top-1. D5 fixed this by timing each arm explicitly and by
measuring top-1 and top-2 in the same boot.

Top-1 is about 1.7x top-2 because top-2 runs a second expert. On D5's board
the Arduino `loopTask` is on core 1:

| Policy | Resolved worker core | top-1 tok/s |
|---|---:|---:|
| `auto` (default) | 0 | 211.12 |
| pinned 0 | 0 | 211.01 |
| pinned 1 | 1 | 194.94 |

`auto` and pinned 0 are the same placement and the same rate; pinning the
worker onto the caller's core costs about 8% because the two halves time-slice.
The default therefore stays opposite-caller. This is one board running an idle
loop: it is measured on the current configuration, not guaranteed optimal for
every ESP32-S3 application, and should be re-benchmarked under a real load.

## How to add a row

1. Build with the configuration you intend to publish and record the
   `DOT_S8_BACKEND=` line from the compile output and the
   `dot_s8 backend:` line from the serial log.
2. Capture the run to `logs/` and hash it in `logs/README.md`.
3. Fill every column. If a value was not measured, write "not measured";
   never copy it from another row.
4. State whether the rate is top-1 or top-2, and note whether correctness is
   against the frozen ids (`MATCH`) or a different reference.

## Not yet covered

- Affinity under an application load (camera, audio, SD reads). D5/D6 are an
  idle loop; the default is opposite-caller, which is tested but not universal.
- Context lengths other than 64, 128, 256 and 512 on stories260K (D10), and
  256 on synthetic48-q8 (D7). The runtime accepts 16..`seq`; the untested part
  is the latency and memory curve outside the measured points.
- Head sizes other than 8, 16 and 32: these run, but on the fp32 KV fallback.
  There is no INT8 KV throughput row for those sizes. Head sizes 8, 16 and 32
  now have complete attention-path evidence, but no throughput row for 16 or
  32.
- Boards other than the ESP32-S3.
