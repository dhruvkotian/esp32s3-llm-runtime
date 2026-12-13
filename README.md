# ESP32-S3 LLM Runtime

[![CI](https://github.com/dhruvkotian/esp32s3-llm-runtime/actions/workflows/ci.yml/badge.svg)](https://github.com/dhruvkotian/esp32s3-llm-runtime/actions/workflows/ci.yml)

An Arduino library that runs int8 transformer language models on the ESP32-S3.
It loads a quantised `.m8` model, and an optional `MOE1` expert sidecar, from an
SD card or a flash partition, generates greedy tokens, and reports memory and
timing. The geometry comes from the container and its manifest, so one firmware
runs any supported model shape instead of one hardcoded network. The same tree
is also an ESP-IDF component that exposes Layer 1 (`rt_core.h`) through the
ESP Component Registry.

![The ESP32-S3 DevKit on the bench](https://raw.githubusercontent.com/dhruvkotian/esp32s3-llm-runtime/master/docs/assets/reference-board.jpg)

*The ESP32-S3 DevKit used for the measurements, USB attached.*

Current release: **v0.6.3**. The reference token ids are unchanged. v0.6.3
adds host and board evidence for the attention path at head sizes 8, 16 and 32,
extends the INT8 K/V cache to head sizes 16 and 32 and the narrow 8-wide
single-KV case, fixes worker teardown and tokenizer cancellation defects, and
adds a native ESP-IDF build of the same engine. It does not widen the general
model envelope: a model still has to fit the documented shape limits. See
[`CHANGELOG.md`](CHANGELOG.md) and
[`docs/RELEASE_NOTES_v0.6.3.md`](docs/RELEASE_NOTES_v0.6.3.md).

## What it does

- Loads int8 `.m8` transformer containers from the SD card or a flash partition.
- Runs greedy token generation with the attention worker on the core opposite
  the caller, and reports TTFT, decode time and tokens per second.
- Accepts an optional `MOE1` sidecar of up to 8 experts, with top-k routing,
  per-layer masks and a bounded streamed expert cache.
- Verifies the container, manifest and sidecar hashes before a model replaces
  the running one, and rolls back to the previous model if a load fails.
- Offers a single-worker serving layer with streaming, cancellation, timeouts
  and capability reporting, for applications that do not want to call the
  engine directly.

It is an inference runtime, not a training framework. Generation is greedy
only, and one model is resident at a time. See
[Limitations and compatibility](#limitations-and-compatibility).

This repository covers M1 to M3 runtime work only: the inference engine,
kernels, KV cache, MoE, model loading, benchmarks and the runtime APIs. M4
onward, including trust, provisioning, OTA security and hardware qualification,
lives in
[`dhruvkotian/esp32s3-security`](https://github.com/dhruvkotian/esp32s3-security).
The provider interface, the security components and the qualification records
are not part of this tree.

## Supported board and hardware requirements

The reference configuration is the board every published throughput figure was
measured on. Another ESP32-S3 board can run the library, but its numbers need
their own row in [`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md).

| Component | Requirement | Reference |
|---|---|---|
| MCU | ESP32-S3, Xtensa LX7, 2 cores | 240 MHz, both cores used |
| PSRAM | 8 MB, OPI (octal) | Required by the default build |
| Flash | 16 MB | `app3M_fat9M_16MB` partition scheme |
| Storage | microSD over SDMMC, 1-bit | CMD 38, CLK 39, D0 40, 40 MHz |
| Serial | USB CDC or UART | 921600 baud for captures |
| Power | Stable 5 V, at least 1 A | SD write current spikes matter |
| Toolchain | `arduino-cli` 1.5.1, ESP32 core 3.3.12 | Pinned for release builds |

The board must expose the SDMMC pins above, or you must override them in
`LlmRuntime::Config`. A no-PSRAM build exists for small models and is described
in [`docs/NO-PSRAM.md`](docs/NO-PSRAM.md). Full details are in
[`docs/HARDWARE.md`](docs/HARDWARE.md).

## Installation

1. Install the pinned ESP32 core:

   ```sh
   arduino-cli config init --overwrite
   arduino-cli config add board_manager.additional_urls \
       https://espressif.github.io/arduino-esp32/package_esp32_index.json
   arduino-cli core update-index
   arduino-cli core install esp32:esp32@3.3.12
   ```

2. Install the library. It is published in the Arduino Library Manager as
   **ESP32-S3 LLM Runtime**. Search for that name in **Tools > Manage
   Libraries**, or install the pinned version from the command line:

   ```sh
   arduino-cli lib install "ESP32-S3 LLM Runtime@0.6.3"
   ```

   To work from a checkout instead, clone it and pass `--library` to the build:

   ```sh
   git clone https://github.com/dhruvkotian/esp32s3-llm-runtime.git \
       ~/Arduino/libraries/esp32s3-llm-runtime
   ```

3. Put a model on the card. The default search is
   `/sdcard/models/default.m8`. The committed smoke model is a good first
   test; copy it there with a card reader, or over serial. The serial route
   needs the installer firmware, so flash `examples/sd_install` first (see
   [`docs/INSTALL.md`](docs/INSTALL.md)):

   ```sh
   tools/sd_install.py --port /dev/ttyACM0 \
       models/synthetic48-q8.m8 /sdcard/models/default.m8
   ```

4. Select the board settings, or use the matching FQBN:

   ```
   esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240
   ```

The full board settings, SD layout and error codes are in
[`docs/INSTALL.md`](docs/INSTALL.md).

### ESP-IDF component

A native ESP-IDF project can install the same engine from the ESP Component
Registry without a checkout:

```sh
idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"
idf.py set-target esp32s3
idf.py build
```

The component exposes `rt_core.h`. The Arduino adapter, the serving queue and
the statistics layer are not part of it. It is published at
[`dhruvkotian/esp32s3-llm-runtime`](https://components.espressif.com/components/dhruvkotian/esp32s3-llm-runtime).
See [`examples/idf_component_manager`](examples/idf_component_manager) and
[`docs/NATIVE-INTEGRATION.md`](docs/NATIVE-INTEGRATION.md).

## Minimal working example

`examples/minimal_generate/minimal_generate.ino` uses only `begin()`,
`loadModel()`, `generate()` and `end()`:

```cpp
#include <LlmRuntime.h>

LlmRuntime rt;

static void report(const char *what) {
  Serial.printf("MINIMAL %s failed: %s (%d)\n", what, rt.lastErrorString(),
                rt.lastError());
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("MINIMAL begin");

  if (!rt.begin()) {
    report("begin");
    Serial.println("MINIMAL_DONE");
    return;
  }
  if (!rt.loadModel()) {
    report("load");
    rt.end();
    Serial.println("MINIMAL_DONE");
    return;
  }

  int n = rt.generate("Once upon a time", 32,
                      [](void *, int, const char *piece) {
                        Serial.print(piece);
                        return true;
                      });
  if (n < 0) {
    report("generate");
  } else {
    const LlmRuntime::Stats &s = rt.stats();
    Serial.printf("\nMINIMAL generated=%d ttft_us=%u gen_us=%u tok_s=%.2f\n", n,
                  (unsigned)s.ttftUs, (unsigned)s.genUs, s.tokensPerSecond);
  }

  rt.end();
  Serial.println("MINIMAL_DONE");
}

void loop() { delay(1000); }
```

Build and upload. With the library installed by Library Manager, copy the
sketch out of the installed library and compile it on its own:

```sh
cp -r ~/Arduino/libraries/ESP32-S3_LLM_Runtime/examples/minimal_generate .

FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"

arduino-cli compile --fqbn "$FQBN" minimal_generate --output-dir build

arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir build minimal_generate
```

From a checkout, add `--library .` so the local source is used:

```sh
arduino-cli compile --fqbn "$FQBN" --library . \
  examples/minimal_generate --output-dir build
```

`begin()` checks PSRAM, mounts the card and prepares the worker. `loadModel()`
inspects the file, runs the memory plan and allocates. `generate()` returns the
token count, or a negative `RT_ERR_*` code, and calls back with each byte piece.

## Actual serial output

This is the complete output of `minimal_generate` on the reference board,
captured after installing **ESP32-S3 LLM Runtime 0.6.1** from the Arduino
Library Manager, compiling the sketch with the consumer command above, and
flashing it. The 0.6.3 build keeps the reference model's ids and build path;
the version string and the added geometry and integration documentation
changed. The model on the card is the default search path,
`/sdcard/models/default.m8`. The capture is
[`logs/hw/minimal_generate_2026-12-02_cold.log`](logs/hw/minimal_generate_2026-12-02_cold.log).

```
MINIMAL begin
[LlmRuntime] SD mounted in 49330 us
Name: SK32G
Type: SDHC
Speed: 40.00 MHz (limit: 40.00 MHz)
Size: 30436MB
CSD: ver=2, sector_size=512, capacity=62333952 read_bl_len=9
SSR: bus_width=1
[LlmRuntime] dot_s8 backend: XTENSA_PIE_ASM
[LlmRuntime] ready: psram=8388608 free=8355008 largest=8257524, internal free=341948 largest=286708
[LlmRuntime] loaded /sdcard/models/default.m8 in 257192 us: dim=64 hidden=172 layers=5 heads=8 kv=4 vocab=512 ctx=512
[LlmRuntime] psram free=6960744 largest=6946804, internal free=60652 largest=31732
, there was a little girl named Lily. She loved to play outside in the park. One day, she saw
MINIMAL generated=32 ttft_us=10584 gen_us=94856 tok_s=337.35
MINIMAL_DONE
```

A second run after a reset produced the same lines with
`tok_s=336.80` and `MINIMAL_DONE`; see
[`logs/hw/minimal_generate_2026-12-02_reboot.log`](logs/hw/minimal_generate_2026-12-02_reboot.log).
Both runs loaded the model in about 257 ms and generated 32 tokens. The
captured model is the 290,816 B stories260K container; the committed
`synthetic48-q8` smoke model loads the same way and prints its own geometry
(dim=48, layers=4).

## Model conversion and loading

A model is a `.m8` container plus an optional `<name>.manifest.json`. The
manifest names the model, states the runtime range, records the exact KV
memory, declares features and separates the runtime, weights and tokenizer
licences. See [`docs/MANIFEST.md`](docs/MANIFEST.md).

Convert a llama2.c v0 fp32 checkpoint and its tokenizer blob:

```sh
python3 tools/model_tool.py convert \
  --checkpoint model.bin \
  --tokenizer tok512.bin \
  --out models/my-model.m8 \
  --id my-model \
  --name "My model" \
  --build-id packer1
```

Inspect and verify before deploying:

```sh
python3 tools/model_tool.py inspect models/my-model.m8 --verify-hash
python3 tools/model_tool.py verify models/my-model.m8
```

Deploy to the card, or build a flash partition image:

```sh
python3 tools/model_tool.py deploy --target sd \
  --model models/my-model.m8 --dest /sdcard/models

python3 tools/model_tool.py deploy --target flash \
  --model models/my-model.m8 --out model.img --partition-size 0x100000
```

Load it by path, by manifest id, or with the default search:

```cpp
rt.loadModel();                                  // /sdcard/models/default.m8
rt.loadModel("/sdcard/models/my-model.m8");
rt.loadModelById("/sdcard/models", "my-model");  // inspect, load, bind
```

`loadModelById()` inspects and hashes before loading, so an incompatible or
corrupt model never replaces a running one. A model without a manifest still
loads; `ModelInfo::manifest` is then false. The committed
`models/synthetic48-q8.m8` is a 147,456 B redistributable smoke model with
SHA-256 `dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14`.

Full conversion, verification and deployment details are in
[`docs/CONVERSION.md`](docs/CONVERSION.md).

## Benchmark results

These are measured on the reference configuration: ESP32-S3 at 240 MHz, 8 MB
OPI PSRAM, 16 MB flash, SDMMC 1-bit at 40 MHz, int8 weights, int8 KV cache, and
the `XTENSA_PIE_ASM` dot-product backend. Each row names its model, its run and
the raw capture.

| Model | Work | Throughput | Conditions |
|---|---|---:|---|
| stories260K + `MOE1`, top-1 | 24 greedy tokens | 211.25 tok/s | ctx 512, worker auto on core 0, `logs/runtime_phase2a_affinity_5.log` |
| stories260K + `MOE1`, top-2 | 24 greedy tokens | 123.02 tok/s | same run, top-2 selects two experts |
| stories260K dense, top-2 | 24 greedy tokens | 117.27 tok/s | ctx 512, worker on core 1, `logs/runtime_phase1.log` |
| stories260K dense, top-1 | 128 prefill + 128 decode | 145.31 tok/s decode | ctx 512, `logs/hw/energy_2026-11-29.log` |
| `synthetic48-q8`, top-1 | 8 tokens after a 15-token prompt | 579.92 tok/s | ctx 256, fp32 KV, short run, not comparable with the rows above |

For the 290,816 B stories260K container the loader placed 227,840 B of int8
weights in internal SRAM and 32,768 B in PSRAM. PSRAM free after the load was
6,960,744 B. Memory after `end()` returned to its starting level, with PSRAM
free at 8,384,788 B.

Three things matter when reading these numbers:

- Top-1 and top-2 are different work. Never quote a top-2 rate as top-1.
- Attention cost grows with position, so a run at position 64 is not
  comparable with one at position 512.
- A short smoke run is not a long decode. The `synthetic48-q8` row is fast
  because it is 8 tokens on a 48-dimensional model.

Every configuration, including the regressions kept for the record, is a row in
[`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md). How to capture and validate a
run is in [`docs/BENCHMARKING.md`](docs/BENCHMARKING.md).

## Limitations and compatibility

- **Greedy only.** Non-greedy sampling returns `RT_ERR_UNSUPPORTED`. The
  temperature, top-p and seed fields are reserved. Greedy is the only mode that
  is bit-exact with the frozen captures.
- **One resident model.** Switching is supported, and a failed load rolls back
  to the previous model. Two models cannot be active at once, and there is no
  cache of several loaded models.
- **Layer 2 is Arduino-only.** Native ESP-IDF applications use Layer 1
  (`rt_core.h`) and the same engine, model loader and tokenizer, but own their
  own scheduling. The serving queue and statistics adapter stay in the Arduino
  adapter. See [`docs/NATIVE-INTEGRATION.md`](docs/NATIVE-INTEGRATION.md).
- **INT8 K/V needs `head_size` 8, 16 or 32.** Other head sizes automatically
  use the fp32 K/V cache. That path is correct and tested, and it is slower.
- **Blocking generation.** `generate()` is serialised by the caller. There is
  no asynchronous API.
- **One board profile.** The SD pins default to the validated S3-CAM wiring
  (CMD 38, CLK 39, D0 40) and are configurable.
- **No tool calling.** The small models are for companion text. Hardware tool
  calling stays on the host side.

Supported shapes are enforced before a load, so an unsupported model is
refused without touching the running one. See
[`docs/ENVELOPE.md`](docs/ENVELOPE.md) and
[`docs/SUPPORTED-MODELS.md`](docs/SUPPORTED-MODELS.md).

## Documentation

The confidential model execution track is design-stage. Its threat model and
package format are separate from the shipped runtime and do not change the
`.m8` container or the Arduino API.

| Start here | What it covers |
|---|---|
| [`docs/INSTALL.md`](docs/INSTALL.md) | Board settings, SD layout, error codes |
| [`docs/TUTORIAL.md`](docs/TUTORIAL.md) | First generation, ids, planning, context, MoE |
| [`docs/API.md`](docs/API.md) | Public API tiers, lifecycle and compatibility policy |
| [`docs/CONVERSION.md`](docs/CONVERSION.md) | Checkpoint to container, verify, deploy |
| [`docs/HARDWARE.md`](docs/HARDWARE.md) | Memory budget, SD, flash and no-PSRAM |
| [`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md) | Every measured configuration |
| [`docs/BUILD.md`](docs/BUILD.md) | Compile, host port, dot-product backend |
| [`docs/NATIVE-INTEGRATION.md`](docs/NATIVE-INTEGRATION.md) | Arduino, native ESP-IDF and Component Manager integration |
| [`docs/BENCHMARKING.md`](docs/BENCHMARKING.md) | Capture, report schema, reproduction |
| [`docs/PERFORMANCE-SUITE.md`](docs/PERFORMANCE-SUITE.md) | P4.1 measurement boundaries and frozen baseline |
| [`docs/QUALIFICATION.md`](docs/QUALIFICATION.md) | P4.2 reliability contract, status vocabulary and run layout |
| [`docs/RELIABILITY-RESULTS.md`](docs/RELIABILITY-RESULTS.md) | P4.2 board results, memory traces and run identity |
| [`docs/HARDWARE-CI.md`](docs/HARDWARE-CI.md) | P4.3 local hardware qualification, suites, record and runtime baseline |
| [`docs/SERVING.md`](docs/SERVING.md) | Single-worker queue, streaming, cancellation |
| [`docs/MOE.md`](docs/MOE.md) | Sidecar format, routing, masks and cache stats |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | Layering, provenance and file layout |
| [`docs/REGRESSIONS.md`](docs/REGRESSIONS.md) | Raw hardware regression captures |
| [`docs/SECURITY-THREAT-MODEL.md`](docs/SECURITY-THREAT-MODEL.md) | Confidential model execution: threat model, claims and exposure metrics (design) |
| [`docs/MODEL-PACKAGE-FORMAT.md`](docs/MODEL-PACKAGE-FORMAT.md) | Authenticated encrypted package format, roots and vectors (design) |
| [`docs/MODEL-ARTIFACT-INVENTORY.md`](docs/MODEL-ARTIFACT-INVENTORY.md) | Real `.m8` and `MOE1` byte mapping, M1b frozen reference |
| [`docs/CONFIDENTIAL-LOADER.md`](docs/CONFIDENTIAL-LOADER.md) | M1c device loader, verification order, host and hardware evidence |
| [`docs/BOUNDED-TILE-EXECUTION.md`](docs/BOUNDED-TILE-EXECUTION.md) | M2 authenticated tile streaming, exposure metrics and the hardware curve |
| [`docs/ENCRYPTED-MOE.md`](docs/ENCRYPTED-MOE.md) | M3 selective encrypted expert streaming: authenticated directory, selectivity, straddle fix and synthetic evidence |

## Licence

The runtime code is GPL-3.0-only; the full text is [`LICENSE`](LICENSE). That
licence matches ParoClaw and the inference firmware.

Model assets are licensed separately. The committed `synthetic48-q8` weights
are CC0-1.0 and its embedded tokenizer is MIT; see
[`models/LICENSE`](models/LICENSE) and [`models/README.md`](models/README.md).
The runtime licence does not grant redistribution rights for weights or
tokenizer assets, and an SPDX identifier in a manifest is metadata rather than
a grant.
