# Benchmarking

The raw UART capture is the primary evidence. A JSON report is a derived view
that names its source, so a reader can check the numbers against the bytes. Do
not publish a summary without the capture it came from.

## Rules for a number

A throughput figure is meaningless without its configuration. Every published
number in this repository belongs to one row in
[`COMPATIBILITY.md`](COMPATIBILITY.md), and that row names the board, PSRAM,
flash, model, quantisation, MoE setting, context, SD mode, dot-product backend
and evidence file. If you add a number, add a row.

State whether a rate is top-1 or top-2. They are different work. Do not compare
a short smoke run with a long decode. Do not compare a run at position 64 with
a run at position 512, because attention cost grows with position.

## Capture a run

Flash the example, then record the serial output byte for byte. Do not rewrite
line endings; the `.gitattributes` file exempts `logs/**/*.log` from the
whitespace check for this reason.

```sh
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
    logs/hw/my_run.log MY_MARKER_DONE 300
```

`capture_gate.py` writes every received byte unedited and stops at the marker.
The sketches that do timed work print a `ready` line and wait for one byte, so
the host can attach before the run starts.

The published examples and their end markers:

| Example | What it measures | Marker |
|---|---|---|
| `companion_probe` | load, top-1, top-2, ids | `RUNTIME_DONE` |
| `moe_generalisation` | top-k, per-layer mask, MoE stats | `MOE_GEN_DONE` |
| `moe_policy_bench` | resident versus streamed policies | `MOE_POLICY_DONE` |
| `storage_bench` | SD, partition and mapped flash | `STORAGE_DONE` |
| `kv_bench` | KV bytes, prefill, decode, reuse, reset | `KV_BENCH_DONE` |
| `mem_bench` | memory phases, SD and mapped flash | `MEM_BENCH_DONE` |
| `mem_plan` | planner verdicts and refusals | `MEM_PLAN_DONE` |
| `lifecycle_test` | load, switch, reset and failure steps | `LIFECYCLE_DONE` |
| `energy_bench` | idle, prefill and decode windows | `ENERGY_DONE` |
| `no_psram_bench` | no-PSRAM plan, load and refusal | `NO_PSRAM_DONE` |
| `moe_ablation` | M2/M3 stage attribution and section ablations | `ABLATION_DONE` |

`moe_ablation` starts on boot and does not wait for a byte. Capture it with
`capture_gate.py ... --reset` and summarise the raw logs with
`tools/ablation_report.py`. See
[`PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md).

## Turn a capture into a report

```sh
tools/model_tool.py benchmark \
    --capture logs/hw/kv_bench_v040.log \
    --model host/models/default.m8 \
    --model-name stories260k-q8 \
    --firmware 0.4.0 \
    --json docs/examples/kv_bench_report.json
```

The model path is used only to compute the hash. Pass the same file the board
loaded. `--firmware` records the build that produced the capture; when it is
omitted the tool reads `library.properties`, which is only correct when the
capture is from the current tree.

`--json -` writes to stdout. The tool validates before it writes and refuses a
report that cannot name the firmware version or the model hash, unless
`--allow-incomplete` is explicit. An incomplete report is a draft, not
evidence.

## Report schema (version 1)

| Field | Meaning |
|---|---|
| `schema_version` | `1` |
| `report_type` | `benchmark` |
| `complete` | true only when both the firmware version and the model hash are known |
| `generated_by` | tool name and version |
| `capture` | path, SHA-256 of the raw bytes, detected kind, line count |
| `firmware` | version, Arduino core, dot-product backend |
| `hardware` | board, CPU MHz, PSRAM bytes |
| `model` | name, SHA-256, hash source, build id, architecture, quantisation, context, top-k |
| `results` | the parsed rows for the capture kind |
| `memory` | internal and PSRAM free after install, when the capture has it |
| `cache` | expert-cache counters, when the capture has them |
| `correctness` | `PASS`, `FAIL` or `SKIPPED`, with the individual checks |
| `tokens_per_second` | the primary rate, or null |

`correctness` is required. `SKIPPED` means the capture has no pass or fail
lines, for example a pure timing run; it is not a pass. `PASS` requires at
least one check and no failures.

The same schema covers dense, MoE and storage captures. The `results` rows
differ by kind: KV geometry and decode rows, expert-cache arms, storage
backends, planner verdicts, lifecycle steps and energy windows.

## Validate the committed reports

```sh
for f in docs/examples/*_report.json; do
    tools/bench_report.py --validate "$f"
done
```

`make -C host check-bench-reports` runs the parser self-test and validates every
committed report. CI runs the same target.

## Reproduce the published numbers

1. Build with the pinned toolchain: `arduino-cli` 1.5.1 and ESP32 core 3.3.12.
2. Select the FQBN from [`INSTALL.md`](INSTALL.md). Record the
   `DOT_S8_BACKEND=` line from the compile output and the `dot_s8 backend:`
   line from the serial log.
3. Put the same model and sidecar on the card. Confirm the SHA-256 matches the
   row's manifest.
4. Flash the example and capture with `capture_gate.py`.
5. Convert the capture with `tools/model_tool.py benchmark`, passing the same
   model file and the firmware version.
6. Compare the correctness lines first. A rate without matching ids is not a
   reproduction.

The board, card and load all matter. A different SD card, a busy radio or a
background task changes the result. Record them with the capture.

## Energy

`examples/energy_bench` records a timestamped idle window, a prefill and a
decode window at a fixed clock, card state and radio. Energy per token is not
measured because no current-sense instrument is attached. The report marks
`energy.measured = false` and keeps the timing. The arithmetic for a meter
trace is in [`ENERGY.md`](ENERGY.md). Do not infer joules from the timing.

## What is not benchmarked

- Affinity under an application load. The default is measured on an idle loop.
- Context lengths outside the measured points.
- INT8 KV throughput at a head size other than 8.
- Boards other than the ESP32-S3.

These gaps are recorded in [`COMPATIBILITY.md`](COMPATIBILITY.md) rather than
filled with a guess.
