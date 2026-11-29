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
| H1 | x86-64 host | n/a | n/a | stories260K `.m8` + `moe.bin` | INT8 weights, INT8 KV | top-1 + top-2 | 512 | file I/O | `HOST_PORTABLE` | not comparable | t1A and t2A MATCH | `host/logs/host_probe_1.log` |

D2 and D3 are kept deliberately: they record the cost of the `__riscv` guard
bug (about 2x) and prove that ids alone cannot detect it. Both were correct.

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
3. Fill every column. If a value was not measured, write "not measured" —
   never copy it from another row.
4. State whether the rate is top-1 or top-2, and note whether correctness is
   against the frozen ids (`MATCH`) or a different reference.

## Not yet covered

- Affinity under an application load (camera, audio, SD reads). D5/D6 are an
  idle loop; the default is opposite-caller, which is tested but not universal.
- Context lengths other than 512.
- Boards other than the ESP32-S3.
- `.m8` models other than stories260K.
