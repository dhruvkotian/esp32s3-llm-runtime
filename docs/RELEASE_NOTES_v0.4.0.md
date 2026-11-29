# v0.4.0: memory engineering

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

**v0.4.0 is the memory engineering release.** The runtime now answers what a
model needs before it allocates, keeps KV and expert memory under a defined
owner and lifetime, and chooses a storage backend from measurements instead of
assumptions. A streamed expert source keeps a bounded PSRAM hot set, a
`PSRAM=disabled` build can run a small model entirely from internal SRAM, and
the storage comparison keeps SD as the default while documenting the card-less
alternatives.

The engine, the v0.1.0 reference ids and the published top-1 and top-2
throughput are unchanged. RESIDENT remains the default expert source and SD
remains the default storage backend; every new path is opt-in.

## What is new

| Area | Change |
|---|---|
| Memory baseline | Internal SRAM, PSRAM, SD and mapped flash measured before any allocator change; median, p95 and worst latency in `docs/MEMORY-BENCHMARKS.md` |
| Planner | `requiredMemory()` reports five phases before load, with the failing allocation named; `loadModel()` refuses before working-set allocation |
| KV cache | One owner for every context-sized buffer, configured context length, O(1) reset, capping and identity-checked prefix reuse |
| KV benchmark | Exact bytes, prefill, decode, reuse and reset at contexts 64 to 512 in `docs/KV-BENCH.md` |
| Expert cache | Audited cache, streamed source, bounded PSRAM hot set, explicit policies, eight-expert cap |
| Sidecar v3 | Per-expert CRC, so an entry becomes valid only after the whole block is read and verified |
| Planner and policy | Streamed and resident terms in the plan; LRU, ORDER_AWARE and STATIC compared on the board |
| Failure matrix | Short reads, bad CRCs, allocation failure, rebind and model change under ASan/UBSan |
| Storage backends | SD file, raw flash partition reads and a read-only mapping behind one loader, compared with identical payloads and traces |
| No-PSRAM profile | External-tier requests fall back to internal memory, the planner retiers to internal, and an incompatible model is refused cleanly |
| Energy harness | Timestamped idle, prefill and decode windows at a fixed clock, card state and radio |
| Versioning | Container format, manifest schema and runtime API remain three independent numbers |

The full list is in `CHANGELOG.md`. The memory work is documented in
`docs/MEMORY-BENCHMARKS.md`, `docs/MEMORY-PLANNER.md`, `docs/KV-CACHE.md`,
`docs/KV-BENCH.md`, `docs/EXPERT-CACHE.md`,
`docs/STORAGE-BACKEND-COMPARISON.md`, `docs/NO-PSRAM.md` and
`docs/ENERGY.md`.

## Measured results

All board figures are for the ESP32-S3, 8 MB OPI PSRAM, 16 MB flash, Arduino
core 3.3.12, `XTENSA_PIE_ASM`, context 512 unless the row says otherwise. The
exact traces are in the cited captures.

| Measurement | Result |
|---|---|
| Resident expert source, top-2 | 122.18 tok/s |
| Streamed, DISABLED policy, 1 slot | 1.86 tok/s |
| Streamed, LRU, 2 slots | 2.65 tok/s |
| Streamed, LRU, 4 slots | 121.81 tok/s |
| Streamed, ORDER_AWARE, 2 slots | 2.76 tok/s |
| Streamed, STATIC, 3 slots | 4.39 tok/s |
| Storage, 2 slots | SD 2.65, partition 4.83, mapped A 6.14, mapped B 6.25 tok/s |
| Storage, 4 slots | SD 121.61, partition 121.63, mapped A 121.72, mapped B 104.52 tok/s |
| Mapping cost | about 50 us setup, 104 B internal heap, no PSRAM; whole 9.875 MiB `ffat` area maps |
| No-PSRAM small model | 14,280 B model plans, loads and generates with zero PSRAM bytes |
| No-PSRAM refusal | 290,816 B model refused with `INSUFFICIENT_INTERNAL`, small model stays usable |
| Energy timing | 5.000 s idle, 0.506 s prefill, 0.881 s decode, 145.31 tok/s |
| Energy per token | not measured; no current-sense instrument, documented as the blocker |

The streamed path is opt-in and does not replace the published resident
throughput. With four slots the whole four-expert set fits, so streamed LRU
lands within noise of resident. With two slots the set thrashes and the SD read
dominates. The storage comparison found that partition reads are the best
simple card-less backend, that mapped mode A removes most of the miss latency,
and that mapped mode B lowers average fetch time but costs about 14 percent of
steady-state throughput because the kernels read the PSRAM block directly.

## Correctness

The board and the x86-64 host port still reproduce the frozen reference ids:

- top-1: `378,432,383,286,261,376,298,315,421,395,...`
- top-2: `432,383,261,378,432,383,261,376,298,315,...`

The second model still produces `410,459,423,423,412,300,419,261` for
`"Ben has a blue flower."` on the host and on the board.

The streamed arms reproduce the resident logits and the frozen ids for every
expert. The storage arms reproduce the frozen top-2 ids on all three backends.
A partial expert block never hits, a backend switch never reuses a block, and
the golden sequences are unchanged by the fault matrix.

## Evidence

Host gates, all with zero failures:

| Gate | Result |
|---|---|
| Shape envelope | `envelope checks=41` |
| MoE generalisation, four fixtures | `moe checks=516` (112, 39, 84, 113, 168) |
| Streamed expert cache | `moe_cache checks=200` |
| Streamed faults and lifecycle | `moe_fault checks=388` |
| Storage backends | `storage checks=108` |
| KV cache | `kv checks=49` |
| Untrusted input | `untrusted checks=56` |
| Atomic model switch | `atomicity checks=11` |
| Fuzz smoke | 30,000 runs each on the manifest, `.m8` and tokenizer targets |
| Allocation hooks | all allocation checks passed |
| Memory planner | all planner checks passed |
| Version consistency | `library.properties` and `RT_VERSION_STRING` agree on `0.4.0` |

Board regression captures, all raw UART and unedited:

| Capture | Lines | Checks | SHA-256 |
|---|---:|---:|---|
| `logs/hw/companion_v040.log` | 60 | reference ids | `93f962960c67cf21c44c4b4cafc64fa40bed78c5a97714aedd115c3f1219874c` |
| `logs/hw/lifecycle_v040.log` | 132 | pass=1 fails=0 | `9b4b72149751d39bd2322375e85426a783622b1baf4f4b03be50e1776b4b1297` |
| `logs/hw/model_switch_v040.log` | 38 | 23 | `55117075c69ad04b256a4e2cb841b4fa486ef43f61bea38e68fa20b36b7efc43` |
| `logs/hw/mem_plan_v040.log` | 50 | 19 | `e1a6cce14864e7faa368ed563cd304dfe21e2a0c894ca87e58e118f84647897c` |
| `logs/hw/moe_generalisation_v040.log` | 53 | 4 | `b75050e7763492f3d81681e43a484836ff7f0a39b4d1de87b2ca388f55a2aea4` |
| `logs/hw/kv_bench_v040.log` | 81 | 40 | `ab8100ab95b1dfa5a52bc38c9ce001c6e970430c3126a5e00f8d2c58b1464f6e` |
| `logs/hw/storage_v040.log` | 97 | 26 | `69df87e50c0702723f39b893aa56dad247a8698e3f1dbea14044404821264cb4` |
| `logs/hw/no_psram_2026-11-29.log` | 36 | 12 | `8f0aba1afe6912d54ccd150319a6a3a69f50780b3da1b2544af0617ed6968eec` |
| `logs/hw/energy_2026-11-29.log` | 12 | timing only | `43a8c00920fae43c50343548824405bc151842b78e43c323ea9a4e9da7d6d388` |

The Stage 5 comparison capture is `logs/hw/storage_2026-11-29.log` (97 lines,
SHA-256 `cc97251fedc12eeccfe521cde178f70bd7b05345c0543fe46ac35d8b04df64fb`,
26 of 26 checks). The `storage_v040.log` capture is the release regression run
of the same sketch; it differs only in run-to-run timing.

Provenance is regenerated: `SOURCES.sha256` verifies, and
`provenance/core-vs-798a075.patch` reproduces the core from the base commit
with 134 hunks.

## Validated architecture and hardware

| Item | Validated configuration |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores at 240 MHz |
| Memory | 8 MB OPI PSRAM, 16 MB flash; also a `PSRAM=disabled` build on the same board |
| Build | Arduino CLI 1.5.1, ESP32 Arduino core 3.3.12 |
| Reference firmware | ESP-IDF 5.4.4 |
| Reference model | stories260K: dim 64, hidden 172, 5 layers, 8 heads, 4 KV heads, vocab 512, ctx 512 |
| Second model | synthetic48-q8: dim 48, hidden 128, 4 layers, 4 heads, 2 KV heads, vocab 512, ctx 256 |
| No-PSRAM model | synthetic tiny: dim 8, hidden 16, 1 layer, vocab 259, ctx 64, 14,280 B |
| Quantisation | INT8 weights; INT8 KV when `head_size` is 8, otherwise fp32 KV |
| MoE | `MOE1` version 1, 2 and 3; up to 8 experts; top-k 1 to the expert count; access modes 1 and 2 |
| Expert source | `RESIDENT` (default) and `STREAMED`; policies DISABLED, LRU, ORDER_AWARE and STATIC |
| Storage | SDMMC 1-bit, 40 MHz (default); raw flash partition reads; read-only mapping of the partition |
| Dot-product backend | `XTENSA_PIE_ASM` on the board, `HOST_PORTABLE` on x86-64 |
| Worker affinity | automatic, the core opposite the caller |

The opposite-caller affinity default is measured on this configuration. It is
not guaranteed optimal for every ESP32-S3 application, so benchmark under your
own load before assuming it.

## Version numbers

The three version numbers remain independent:

| Version | v0.4.0 value | Bumped when |
|---|---|---|
| Container format | 1 | The `.m8` bytes on disk change incompatibly |
| Manifest schema | 1 | The manifest schema changes incompatibly |
| Runtime API | 0.4.0 | The public headers change |

The `MOE1` sidecar has its own format version, now 3, which is separate from
the three above. A runtime that is older than a model's `runtime_min`, or that
does not understand a newer container or schema, refuses it with
`RT_ERR_RUNTIME_TOO_OLD`.

## Upgrade notes

- `library.properties` and `src/rt_version.h` are now `0.4.0`.
- The default expert source is still `RESIDENT` with `MOE_POLICY_DISABLED`.
  Streamed mode is opt-in through `bindMoeStreamed()` and its options.
- The default storage backend is still SD. Partition reads and mapped access
  are opt-in through `bindMoePartition()` and `rt_partition_map()`.
- `begin()` still refuses a board with no PSRAM by default. A no-PSRAM profile
  sets `Config::requirePsram = false`; the allocator then serves external-tier
  requests from internal memory and the planner judges the model against the
  internal heap alone.
- A sidecar may now carry up to eight experts. The cap is a limit, not a
  default, so an existing four-expert sidecar and the resident path are
  unchanged.
- `MOE_MAX_CACHE_SLOTS` is 8. The fixed arrays grow `moe_ctx_t` by 544 bytes of
  internal SRAM, and the optional trace by 147,456 bytes of PSRAM.
- A version 3 sidecar adds a per-expert CRC. Version 1 and version 2 sidecars
  still load.

## Known limitations

- Energy per token is not recorded. This environment has no INA219, shunt
  resistor, USB power meter or programmable supply, so only the timing half of
  the measurement is committed. The roadmap allows stating the missing
  instrumentation as the blocker, and `docs/ENERGY.md` gives the arithmetic
  for a meter trace.
- The no-PSRAM profile is tested with a synthetic 14,280 B model. It shows the
  allocator and planner behaviour, not a real workload. A real model of that
  size was not available, and the 290,816 B reference model is correctly
  refused.
- The no-PSRAM run uses a `PSRAM=disabled` build on a board that still has the
  part fitted. Only the firmware's use of it is disabled.
- Card removal and reinsertion during generation are not measured on hardware.
  The host fault matrix covers the loader contract, not the electrical event.
- The storage comparison is one board, one card, one sidecar geometry and one
  24-token trace. The absolute rates are not portable.
- The Stage 2 preflight is a prediction, not a guarantee against a later
  allocation failure. It is validated within the documented tolerance, and the
  runtime still checks every allocation.
- The 2,236-byte Stage 1 stack floor is retained until repeated stress testing
  establishes a safer minimum.
- The storage benchmark borrows the unused `ffat` data partition for raw
  weights. A shipping design must carve a dedicated weights partition instead
  of borrowing a filesystem partition.
- Greedy sampling only; non-greedy returns `RT_ERR_UNSUPPORTED`.
- One board profile (ESP32-S3, 8 MB OPI PSRAM, 16 MB flash), context 512.
- No model cache or multi-model switching yet.

## Licensing

The runtime is GPL-3.0-only. The committed model bundle records its own
licences: CC0-1.0 for the weights and manifest metadata, MIT for the embedded
tokenizer. The runtime licence does not grant redistribution rights for weights
or tokenizer assets, and an SPDX identifier in a manifest is metadata rather
than a redistribution grant.
