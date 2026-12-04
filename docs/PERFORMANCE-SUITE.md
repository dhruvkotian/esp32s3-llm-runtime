# Performance suite (P4.1)

Status: the suite, the configuration manifest and the first baseline records
are committed. Eight configurations are measured on the board. The trained
3.87M MoE row is blocked because the checkpoint and sidecar are not in this
repository.

This document defines the measurement boundaries. A number is only comparable
with a number taken from the same field. In particular, a short early-position
rate is never substituted for a sustained rate.

## Files

| Path | Role |
|---|---|
| `benchmarks/performance/manifest.json` | Configurations, models, metric directions and the regression rule |
| `benchmarks/performance/baseline.lock.json` | SHA-256 lock over the frozen manifest and the eight measured records |
| `benchmarks/performance/records/*.json` | Aggregated records with median, minimum, maximum and spread |
| `logs/perf/*.log` | Raw UART captures, the primary evidence |
| `tools/perf_suite.py` | Parse, aggregate, validate and compare |
| `tools/run_perf_suite.py` | Build, flash, install models and capture |
| `examples/perf_suite/` | Arduino capture program |
| `examples/idf_perf/` | Native ESP-IDF capture program |

Every record hashes the raw captures it came from, so a record cannot be
decoupled from its evidence. A missing run or a missing metric fails
aggregation instead of publishing a partial record.

## What each field measures

| Field | Boundary |
|---|---|
| `load_us` | Model stage, validate and commit. Excludes SD mount and `begin()`. |
| `cold_ttft_us` | First run, no retained prefix. From `begin_prompt()` through the last prompt forward. |
| `cold_prefill_us` | Same window as `cold_ttft_us`. Prompt processing only. |
| `cold_prefill_tok_s` | Prompt tokens forwarded divided by `cold_prefill_us`. This is prefill throughput, not generation throughput. |
| `cold_tok_s` | Decode window from the first emitted token to the last, divided by the forward steps in that window. Includes sampling and detokenisation. Excludes prefill and the first free token. |
| `warm_ttft_us` | The same prompt immediately after the cold run. The retained prefix is reused, so only the final prompt token is forwarded. |
| `warm_tok_s` | The short warm decode window. This is a prefix-reuse measurement, not a sustained rate. |
| `sustained_tok_s` | The full cold decode window over 256 tokens for the dense rows. This is the sustained figure. |
| `pos_N_tok_s` | End-to-end token step that runs the forward pass at absolute KV position N. Includes sampling and detokenisation. |
| `pos_N_us_per_token` | The same step in microseconds. |
| `internal_peak_bytes` | Internal heap total minus the minimum free watermark since boot. |
| `psram_peak_bytes` | PSRAM total minus the minimum free watermark since boot. |
| `environment` | Board, CPU frequency, firmware, Arduino core, ESP-IDF, effective context and model SHA-256. |

A position is recorded only when a decode forward actually runs there. The
first decode forward sits at the prompt length, and the final emitted token
does not run one. The geometry fixtures tokenise the shared prompt to 17
tokens, so they sample position 32 and not position 16. The dense rows sample
16, 32, 64, 128 and 192.

## Early position versus sustained

These fields answer different questions and must not be interchanged:

- `warm_tok_s` is a short prefix-reuse run.
- `pos_16_tok_s` is one early decode step with a short KV cache.
- `sustained_tok_s` is the full decode window with a growing KV cache.

The dense Arduino baseline makes the difference visible: `warm_tok_s` is 335,
`pos_16_tok_s` is 324, `pos_192_tok_s` is 144 and `sustained_tok_s` is 178.
Quoting 335 as "decode throughput" would overstate the sustained rate by about
88 percent. The record keeps all four fields separate for exactly this reason.

## Baseline

Board: ESP32-S3 rev v0.2, 16 MB flash, 8 MB octal PSRAM, 240 MHz.
Arduino Core 3.3.12, ESP-IDF 5.4.4, firmware 0.6.3. Five runs per
configuration, medians shown.

| Configuration | Runs | Load ms | Cold TTFT ms | Prefill tok/s | Sustained tok/s | Warm tok/s | Pos 16 | Pos 32 | Pos 64 | Pos 128 | Pos 192 | PSRAM peak KiB | SRAM peak KiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `stories260k-dense-arduino` | 5 | 273 | 10.6 | 472 | 178 | 335 | 324 | 297 | 245 | 179 | 144 | 1910 | 325 |
| `stories260k-dense-idf` | 5 | 411 | 8.5 | 591 | 227 | 444 | 421 | 389 | 318 | 233 | 182 | 1598 | 343 |
| `geometry-hs8-kv2-arduino` | 5 | 52 | 9.5 | 1791 | 1140 | 1212 | - | 1156 | - | - | - | 228 | 114 |
| `geometry-hs8-kv2-idf` | 5 | 80 | 10.9 | 1562 | 1639 | 1752 | - | 1669 | - | - | - | 167 | 127 |
| `geometry-hs16-kv2-arduino` | 5 | 104 | 18.7 | 911 | 638 | 663 | - | 653 | - | - | - | 478 | 203 |
| `geometry-hs16-kv2-idf` | 5 | 167 | 17.8 | 952 | 895 | 933 | - | 919 | - | - | - | 324 | 216 |
| `geometry-hs32-kv2-arduino` | 5 | 184 | 22.1 | 770 | 590 | 602 | - | 601 | - | - | - | 766 | 318 |
| `geometry-hs32-kv2-idf` | 5 | 303 | 38.8 | 438 | 418 | 425 | - | 427 | - | - | - | 738 | 265 |

The dense model is `stories260k-q8`, SHA-256
`a1ca0be5eae35261cac49c60056ed7fb7201b7328e3c5f4b987e098372c61306`.
The geometry fixtures are generated deterministically by
`host/make_geometry_model.py`. The Arduino and ESP-IDF records for the same
head size share the fixture hash.

## Backend comparison is per configuration

The baseline does not support a blanket claim that one backend is faster. The
same firmware revision and the same fixture produce different directions:

| Head size | Arduino tok/s | ESP-IDF tok/s | ESP-IDF / Arduino |
|---|---:|---:|---:|
| 8 | 1140 | 1639 | 1.44 |
| 16 | 638 | 895 | 1.40 |
| 32 | 590 | 418 | 0.71 |

The dense row is also faster on ESP-IDF, 227 against 178 tok/s. The head-32
geometry row is the exception, and it is a memory-placement effect rather than
a different attention kernel.

The ESP-IDF captures record the arena split:

- head 8: `43200 B internal SRAM, 0 B PSRAM (slab yes)`
- head 16: `127360 B internal SRAM, 0 B PSRAM (slab yes)`
- head 32: `no contiguous internal slab for 247180 B (largest block 188416 B)`
  and `176128 B internal SRAM, 66304 B PSRAM (slab no)`

The 66,304 B in PSRAM is exactly `259 x 256`, the tied token embedding and
output matrix. When the single internal slab does not fit, `src/core/llm.c`
deliberately places that matrix in PSRAM and keeps the rest internal so the
4 KB attention-worker stack can still start. The Arduino row fits the whole
247,180 B arena in internal SRAM; its post-load internal free is 63,128 of
379,920 bytes, against 149,107 of 420,603 on ESP-IDF, which is consistent with
the larger internal placement.

The cost is visible per token. Head 16 to head 32 adds 128 us on Arduino but
1,274 us on ESP-IDF; the direct head-32 difference is 698 us. Both bounds are
consistent with reading a 66,304 B matrix from PSRAM once per token, an
effective 58 to 95 MB/s after cache effects. The captures alone cannot separate
that read from cache pressure, so this is recorded as the cause, not as a
measured PSRAM bandwidth.

Because the baseline is frozen, this note does not change a record. A runtime
change that keeps the embedding internal when headroom exists would be a new
baseline revision, measured on both backends before it is claimed as an
improvement.

## Frozen baseline

The P4.1 baseline is frozen at 2026-12-04. `baseline.lock.json` records the
SHA-256 of the manifest and of every measured record. `check-freeze` fails on
any byte change to those files. A new measurement does not edit a frozen
record; it creates a new baseline revision with a new lock.

The lock is deliberately brittle so a record cannot be adjusted after the
fact. The raw captures are already hashed inside each record, so the chain is:

```
baseline.lock.json -> record -> raw capture
```

Regenerating a record for the same configuration and capture set produces the
same metrics but a new `generated_at` value, so it will not match the lock.
That is intended: a published baseline is evidence, not a mutable table.

```sh
python3 tools/perf_suite.py check-freeze \
    --manifest benchmarks/performance/manifest.json
```

## Regression rule

The manifest sets a 10 percent allowance. A throughput regression is reported
only when the candidate median is more than 10 percent below the baseline
median **and** every candidate run is worse than every baseline run. Latency
and memory use the same test in the opposite direction. A change outside the
recorded spread is reported as an investigation item even when it does not
meet the stricter regression test.

This rule is deliberately conservative. It does not hide a small but real
change; it reports it without failing the release on ordinary run-to-run
noise. The raw captures and the spread stay in the record, so a reviewer can
see the distribution rather than one number.

## Running the suite

One configuration:

```sh
tools/run_perf_suite.py --config stories260k-dense-idf --skip-install
```

Every non-blocked configuration:

```sh
tools/run_perf_suite.py --all
```

The runner installs `host/models/default.m8` and the generated geometry
fixtures over the SD installer sketch, then builds and flashes the selected
backend. `--skip-install` reuses the models already on the card. `--skip-flash`
captures an image that is already running. Builds go under `/var/tmp`.

The board is left with whichever backend ran last. Switching between the
Arduino and ESP-IDF images is handled by the build and upload commands.

Host-only checks:

```sh
python3 tools/perf_suite.py self-test
python3 tools/perf_suite.py validate \
    --manifest benchmarks/performance/manifest.json
python3 tools/perf_suite.py check-freeze \
    --manifest benchmarks/performance/manifest.json
```

The `make check-perf-suite` target runs all three in host CI. Board runs are
not part of host CI.

## Limits

1. The trained 3.87M MoE row is blocked on a missing artifact. It is marked
   `blocked` in the manifest with the reason, not silently omitted.
2. The baseline is one board and one model family. It does not claim general
   model support.
3. Power per token is not measured. There is no current-sense instrument.
4. Long-running reliability and fault injection are P4.2, not this suite.
5. Local hardware qualification is P4.3. This suite is driven by hand; the
   local runner is `tools/hardware_ci.py`. Self-hosted runner integration is
   intentionally out of scope.
6. The warm run is short by design. It measures prefix reuse, not sustained
   decode.
