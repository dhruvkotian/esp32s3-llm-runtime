# Native integration: Arduino and ESP-IDF

Status: P3 evidence. The same Layer 1 engine, model format and tokenizer build
and run under the Arduino core and under a plain ESP-IDF application. The
Arduino adapter still owns Layer 2 and the serving queue; a native application
uses `rt_core.h` directly.

This is not a new model-support claim. Both runs load the published
`stories260k-q8` model at `/sdcard/models/default.m8` with the same board
settings and the same prompt.

## What is shared

The repository root is now also an ESP-IDF component. `CMakeLists.txt` lists
the same `src/core` files, `src/platform/rt_platform_espidf.c`, `rt_core.c`,
`rt_manifest.c`, `rt_envelope.c` and `rt_plan.c` that the Arduino build
compiles. `idf_component.yml` declares the component for the ESP Component
Registry, with `targets: [esp32s3]` and an ESP-IDF 5.4.4 or newer dependency.

```cmake
idf_component_register(
    SRCS
        "src/core/llm.c"
        "src/core/model_lib.c"
        "src/core/moe.c"
        "src/core/kv_cache.c"
        "src/core/tokenizer.c"
        "src/core/dot_s8.S"
        "src/rt_core.c"
        "src/rt_manifest.c"
        "src/rt_envelope.c"
        "src/rt_plan.c"
        "src/platform/rt_platform_espidf.c"
    INCLUDE_DIRS
        "src"
        "src/core"
        "src/platform"
    ...
)
```

A project adds the checkout with `EXTRA_COMPONENT_DIRS` and includes
`rt_core.h`. There is no Arduino header on the include path and no Layer 2
object in the native link map. The int8 dot-product backend is the same
`XTENSA_PIE_ASM` loop on both sides.

## Arduino run

[`examples/minimal_generate`](../examples/minimal_generate/) uses the public
Layer 2 surface: `begin`, `loadModel`, `generate`, `end`. It prints each token
piece and a timing line.

```sh
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"

arduino-cli compile --fqbn "$FQBN" --library . \
  examples/minimal_generate --output-dir /var/tmp/minimal_generate_build
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir /var/tmp/minimal_generate_build examples/minimal_generate
```

Raw capture: [`logs/hw/minimal_generate_2026-12-03.log`](../logs/hw/minimal_generate_2026-12-03.log),
SHA-256 `b381f4df1343c6affd0e4e8f95f2418636022dae9ecd9831ed0c028bc9f7737e`.

```
, there was a little girl named Lily. She loved to play outside in the park. One day, she saw
MINIMAL generated=32 ttft_us=10619 gen_us=93059 tok_s=343.87
MINIMAL_DONE
```

## Native ESP-IDF run

[`examples/idf_minimal`](../examples/idf_minimal/) mounts the card, loads the
same model, tokenizes the same prompt, prefills and generates 32 greedy tokens.
It includes only `rt_core.h` plus ESP-IDF headers.

The example carries `sdkconfig.defaults` for the published board: 16 MB DIO
flash, 8 MB octal PSRAM, 240 MHz, long FAT names, a 16 KB main task stack and
the performance optimisation level. Build output stays under `/var/tmp`.

```sh
source "$IDF_PATH/export.sh"
idf.py -B /var/tmp/idf-minimal -p /dev/ttyACM0 flash
```

The runner repeats the build, flash and capture:

```sh
tools/run_idf_minimal.py --port /dev/ttyACM0
```

Raw capture: [`logs/hw/idf_minimal_2026-12-03.log`](../logs/hw/idf_minimal_2026-12-03.log),
SHA-256 `e72db21af40cb27e46d10f11221b7f8d6746f77a04013965a6348271197e43d9`.

```
IDF_MINIMAL ids:,432 there,383 was,286 a,261 little,376 g,298ir,315l,421 named,395 Lily,317.,426 She,338 lo,401ved,396 to,267 play,337 ,410out,408s,419id,292e,411 in,322 the,265 p,282ar,295k,433.,426 One,385 day,328,,432 she,358 saw,394
IDF_MINIMAL prompt=5 generated=32 ttft_us=8421 gen_us=71606
IDF_MINIMAL_DONE
```

The concatenated pieces are the same 32-token continuation as the Arduino
capture. The build reports `dot_s8 backend: XTENSA_PIE_ASM` and the loader
sanity prompt passes with the frozen top-32 CRC.

The timing lines are not a new compatibility row. The Arduino line reports
`tok_s` from the Layer 2 statistics, while the native line reports the two
raw windows. They were captured in separate power cycles, so the difference
is not a controlled throughput comparison.

## Component Manager install

The native component is also published to the ESP Component Registry as
[`dhruvkotian/esp32s3-llm-runtime`](https://components.espressif.com/components/dhruvkotian/esp32s3-llm-runtime).
A project can install it without a checkout:

```sh
idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"
idf.py build
```

or declare it in `main/idf_component.yml`:

```yaml
dependencies:
  dhruvkotian/esp32s3-llm-runtime: "^0.6.3"
```

[`examples/idf_component_manager`](../examples/idf_component_manager) is the
standalone project. It is the same Layer 1 flow as `examples/idf_minimal`; the
difference is that the Component Manager supplies the include path and the
component archive, not `EXTRA_COMPONENT_DIRS`.

The published archive contains the component sources, `CMakeLists.txt`,
`LICENSE`, `README.md` and that example. It leaves out the Arduino adapter,
the host port, the docs tree, the logs and the research models.

## Limits

- Layer 2 (`LlmRuntime`, `LlmService`, the worker queue and the statistics
  adapter) is Arduino-only. A native application gets Layer 1 and owns its
  own scheduling.
- The component compiles `src/core/dot_s8.S` and is intended for the ESP32-S3.
  It is not a portable native target; the x86-64 host port remains
  `host/`.
- The native example uses the same SD pins and model path as the published
  board. A different carrier board needs its own `sdmmc` slot configuration.
- The Arduino and ESP-IDF builds write different bootloaders and partition
  tables. Flashing the native image replaces the Arduino layout. Flash the
  Arduino core image, or its bootloader and partition table, before an Arduino
  run that depends on the `app3M_fat9M_16MB` layout.
