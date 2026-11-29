# Runtime compatibility matrix

Every performance number in this repository belongs to exactly one row here.
A tok/s figure without its board, model, backend and configuration is not
comparable to anything, so do not lift one out of this table.

## Tested configurations

| # | Board | PSRAM | Flash | Model | Quant | MoE | Context | SD | Dot-product backend | Throughput | Correctness | Evidence |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| D1 | ESP32-S3 (Xtensa, 2 cores @ 240 MHz) | 8 MB OPI | 16 MB | stories260K, dim 64 / hidden 172 / 5 layers | INT8 weights, INT8 KV | top-1 (Mode A) | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 117.27 tok/s | frozen ids MATCH | Phase 1 capture |
| D2 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-1, worker on core 1 (scalar bug) | 512 | SDMMC 1-bit | `SCALAR_FALLBACK` (regression) | 63.15–64.77 tok/s | frozen ids MATCH | Phase 1b regression table |
| D3 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-1, `DUAL_CORE 0` | 512 | SDMMC 1-bit | `SCALAR_FALLBACK` (regression) | 63.67 tok/s | frozen ids MATCH | Phase 1b regression table |
| D4 | ESP32-S3 | 8 MB OPI | 16 MB | stories260K + MOE1 sidecar | INT8 weights, INT8 KV | top-1 + top-2, worker opposite caller | 512 | SDMMC 1-bit | `XTENSA_PIE_ASM` | 123.01 / 123.02 tok/s | t1A and t2A MATCH | `logs/runtime_phase1f.log`, `logs/runtime_phase1f_2.log` |
| H1 | x86-64 host | n/a | n/a | stories260K `.m8` + `moe.bin` | INT8 weights, INT8 KV | top-1 + top-2 | 512 | file I/O | `HOST_PORTABLE` | not comparable | t1A and t2A MATCH | `host/logs/host_probe_1.log` |

D2 and D3 are kept deliberately: they record the cost of the `__riscv` guard
bug (about 2x) and prove that ids alone cannot detect it. Both were correct.

## How to add a row

1. Build with the configuration you intend to publish and record the
   `DOT_S8_BACKEND=` line from the compile output and the
   `dot_s8 backend:` line from the serial log.
2. Capture the run to `logs/` and hash it in `logs/README.md`.
3. Fill every column. If a value was not measured, write "not measured" —
   never copy it from another row.
4. Note whether correctness is against the frozen ids (`MATCH`) or a
   different reference.

## Not yet covered

- Affinity pinned to core 0 versus core 1 under an application load (camera,
  audio, SD reads). The default is opposite-caller; treat that as tested, not
  universal.
- Context lengths other than 512.
- Boards other than the ESP32-S3.
- `.m8` models other than stories260K.
