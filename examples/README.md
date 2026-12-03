# Examples

Each folder except `idf_minimal` is a complete Arduino sketch. The first group
is the regression and benchmark harnesses that produced the captures in
[`../docs/REGRESSIONS.md`](../docs/REGRESSIONS.md) and
[`../docs/COMPATIBILITY.md`](../docs/COMPATIBILITY.md). The rest show the API.
`idf_minimal` is a native ESP-IDF project for the same Layer 1 engine.

| Example | What it does | End marker |
|---|---|---|
| [`minimal_generate`](minimal_generate/) | Smallest core-API sketch: begin, load, generate, end | `MINIMAL_DONE` |
| [`companion_probe`](companion_probe/) | Load the reference model and sidecar, run the frozen top-1 and top-2 prompts | `RUNTIME_DONE` |
| [`lifecycle_test`](lifecycle_test/) | Every public lifecycle path, including missing, corrupt and failed loads | `LIFECYCLE_DONE` |
| [`model_switch_test`](model_switch_test/) | Discover two models by id, inspect, switch and roll back | `SWITCH_DONE` |
| [`moe_generalisation`](moe_generalisation/) | Top-k from 1 to the expert count, per-layer mask, dense control | `MOE_GEN_DONE` |
| [`moe_policy_bench`](moe_policy_bench/) | Resident and streamed expert-cache policies | `MOE_POLICY_DONE` |
| [`mem_bench`](mem_bench/) | Internal SRAM, PSRAM, SD and mapped flash phases | `MEM_BENCH_DONE` |
| [`mem_plan`](mem_plan/) | Memory planner verdicts, refusals and switch peak | `MEM_PLAN_DONE` |
| [`kv_bench`](kv_bench/) | KV bytes, prefill, decode and prefix reuse | `KV_BENCH_DONE` |
| [`storage_bench`](storage_bench/) | SD, partition reads and mapped flash for expert blocks | `STORAGE_DONE` |
| [`no_psram_bench`](no_psram_bench/) | No-PSRAM profile: small model loads, large model refused | `NO_PSRAM_DONE` |
| [`energy_bench`](energy_bench/) | Timestamped idle, prefill and decode windows | `ENERGY_DONE` |
| [`serve_demo`](serve_demo/) | Single-worker serving with `LlmService` | `SERVE_DONE` |
| [`serve_validation`](serve_validation/) | Board acceptance for queue, cancel, timeout, streaming and resources | `SERVE_VALIDATION_DONE` |
| [`hardening_validation`](hardening_validation/) | Worker timeout, recovery cycles, failed MoE replacement, cancellation and leak checks | `HARDENING_DONE` |
| [`geometry_validation`](geometry_validation/) | Attention geometry matrix on nine deterministic fixtures | `GEOMETRY_DONE` |
| [`idf_minimal`](idf_minimal/) | Native ESP-IDF application using the same Layer 1 engine | `IDF_MINIMAL_DONE` |
| [`sd_install`](sd_install/) | Receive a file over USB serial and write it to the card | none |

## Build and run

Use the pinned toolchain and the reference FQBN from
[`../docs/INSTALL.md`](../docs/INSTALL.md):

```sh
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"

arduino-cli compile --fqbn "$FQBN" --library . \
  examples/minimal_generate --output-dir build

arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir build examples/minimal_generate
```

`hardening_validation` needs the validation-only worker delay hooks, so add
the define to both the C and C++ compiler flags. It also needs
`/sdcard/models/default.m8` and `/sdcard/models/moe.bin`:

```sh
arduino-cli compile --fqbn "$FQBN" --library . \
  --build-property 'compiler.cpp.extra_flags=-DRT_TEST_ATTN' \
  --build-property 'compiler.c.extra_flags=-DRT_TEST_ATTN' \
  examples/hardening_validation --output-dir build
```

The production build does not define `RT_TEST_ATTN`; the hooks compile out.

`geometry_validation` needs the nine fixtures under `/sdcard/models`. The host
runner builds, installs and flashes them, then checks the `GEOMETRY_DONE` log:

```sh
python3 tools/run_geometry_board.py --port /dev/ttyACM0
```

`idf_minimal` is not an Arduino sketch. It is a native ESP-IDF project that
uses the repository root as a component and the same `default.m8` on the card:

```sh
source "$IDF_PATH/export.sh"
python3 tools/run_idf_minimal.py --port /dev/ttyACM0
```

The full native build instructions are in
[`../docs/NATIVE-INTEGRATION.md`](../docs/NATIVE-INTEGRATION.md).

`--library .` is only for a checkout. With the Library Manager install, copy
the sketch out of the installed library and drop the flag:

```sh
cp -r ~/Arduino/libraries/ESP32-S3_LLM_Runtime/examples/minimal_generate .

arduino-cli compile --fqbn "$FQBN" minimal_generate --output-dir build
```

## Capture the output

Most harnesses print a `ready` line and wait for one byte, so the host can
attach before timing starts. `capture_gate.py` sends that byte and stops at the
marker:

```sh
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
  logs/hw/my_run.log RUNTIME_DONE 300
```

Timed harnesses expect the reference model at `/sdcard/models/default.m8` and,
where a row in the compatibility table says so, an `MOE1` sidecar beside it.
The per-run numbers only mean something with that model, the board settings
and the capture recorded together; see
[`../docs/BENCHMARKING.md`](../docs/BENCHMARKING.md).
