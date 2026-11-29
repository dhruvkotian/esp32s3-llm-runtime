# Install

This guide takes a board with a fresh Arduino install to a library that
compiles and runs `examples/minimal_generate`. If you only want to read a
model on a PC first, see [`TUTORIAL.md`](TUTORIAL.md) and
[`CONVERSION.md`](CONVERSION.md).

## What you need

| Item | Requirement |
|---|---|
| Board | ESP32-S3, 2 cores at 240 MHz. The reference board is an ESP32-S3 DevKit with 8 MB OPI PSRAM and 16 MB flash. |
| PSRAM | 8 MB OPI for the reference build. A no-PSRAM build exists and runs a small model from internal SRAM; see [`NO-PSRAM.md`](NO-PSRAM.md). |
| Flash | 16 MB, with the `app3M_fat9M_16MB` partition scheme. The app needs about 3 MB and the rest can hold a weights partition. |
| Storage | A microSD card on the SDMMC pins below, formatted FAT32, with a `/sdcard/models/` directory. SD is the default model source. |
| Toolchain | Arduino IDE 2.x, or `arduino-cli` 1.5.1 with ESP32 core 3.3.12. These are the pinned versions; do not upgrade them for a release build. |

The library does not ship a model. You need one of:

- the committed `models/synthetic48-q8.m8`, a redistributable smoke-test model;
- a `.m8` you converted from a supported checkpoint, see
  [`CONVERSION.md`](CONVERSION.md);
- a `.m8` and optional `MOE1` sidecar supplied with your own weights.

## Install the ESP32 core

Arduino IDE:

1. Open **Preferences** and add
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json` to
   **Additional boards manager URLs**.
2. Open **Boards Manager**, search for `esp32`, and install **esp32 by
   Espressif Systems 3.3.12**. Do not accept a newer version for a release
   build.

`arduino-cli`:

```sh
arduino-cli config init --overwrite
arduino-cli config add board_manager.additional_urls \
    https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32@3.3.12
```

## Install the library

The library was accepted into the Arduino Library Manager registry; it appears
in the index after the next indexer run. In **Tools > Manage Libraries**, search
for **ESP32-S3 LLM Runtime** and install it. If it is not listed yet, or you are
pinned to an older version, use one of these routes.

From a release archive:

```sh
mkdir -p ~/Arduino/libraries
tar xzf esp32s3-llm-runtime-0.6.1.tar.gz -C /tmp
cp -r /tmp/esp32s3-llm-runtime-0.6.1 ~/Arduino/libraries/
```

From a checkout:

```sh
git clone https://github.com/dhruvkotian/esp32s3-llm-runtime.git \
    ~/Arduino/libraries/esp32s3-llm-runtime
```

The folder name under `libraries/` must contain only letters, digits,
underscores, dots and hyphens. `esp32s3-llm-runtime` is valid.

## Board settings

In the Arduino IDE, select **ESP32S3 Dev Module** and set:

| Setting | Value |
|---|---|
| PSRAM | **OPI PSRAM** |
| Flash Size | **16MB (128Mb)** |
| Flash Mode | **DIO 80MHz** |
| Partition Scheme | **16M Flash (3MB APP/9.9MB FATFS)** |
| CPU Frequency | **240MHz (WiFi)** |
| Upload Speed | 921600 or the rate your board tolerates |

The matching `arduino-cli` FQBN is:

```
esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240
```

The 3 MB app slot is what the runtime plus the Arduino core needs. The 9.9 MB
FAT area is free space that a shipping design can carve into a dedicated
weights partition; see [`HARDWARE.md`](HARDWARE.md).

## SD card layout

The default search is:

```
/sdcard/models/default.m8
/sdcard/models/stories260k-q8.m8
/sdcard/stories260k-q8.m8
```

Put the container at one of those paths, or pass an explicit path to
`loadModel()`. A manifest is optional. When present it must be the sibling
`<name>.manifest.json`, and a sidecar it names must sit next to it.

The default SDMMC pins are CMD 38, CLK 39 and D0 40 at 40 MHz in 1-bit mode.
Override them in `LlmRuntime::Config` if your board wires the card elsewhere.

Copy a model to the card with a card reader, or with the serial installer:

```sh
tools/sd_install.py --port /dev/ttyACM0 \
    models/synthetic48-q8.m8 /sdcard/models/synthetic48-q8.m8
```

## Verify the install

Open `examples/minimal_generate`, build it with the settings above, and watch
the serial monitor at 921600 baud. A successful run ends with:

```
MINIMAL generated=32 ttft_us=... gen_us=... tok_s=...
MINIMAL_DONE
```

`arduino-cli` equivalent:

```sh
arduino-cli compile \
  --fqbn "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240" \
  --library . examples/minimal_generate
```

## When it fails

`begin()` and `loadModel()` return false and set `lastError()`. The common
codes are:

| Code | Value | Meaning |
|---|---:|---|
| `RT_ERR_NO_PSRAM` | -103 | PSRAM was required but not found. Check the PSRAM board setting. |
| `RT_ERR_NO_MODEL` | -104 | No model at the default paths. Check the card and the path. |
| `RT_ERR_MANIFEST` | -108 | The manifest is missing where one is required, or contradicts the container. |
| `RT_ERR_INTEGRITY` | -109 | A declared SHA-256 does not match the bytes. Re-copy the file. |
| `RT_ERR_PLAN_INTERNAL` | -112 | Internal SRAM cannot hold the model. Try a smaller model or a shorter context. |
| `RT_ERR_PLAN_PSRAM` | -113 | PSRAM cannot hold the model. |
| `RT_ERR_PLAN_FRAGMENTED` | -114 | The total is enough but no single block is large. Reboot before loading. |
| `RT_ERR_PLAN_SWITCH` | -115 | A model switch would not fit next to the running model. Unload first. |
| `RT_ERR_CTX` | -116 | The prompt does not fit the configured context. |

`lastErrorString()` returns the same text. The full list is in
`src/rt_errors.h`.

Next: [`TUTORIAL.md`](TUTORIAL.md) for the first generation,
[`SUPPORTED-MODELS.md`](SUPPORTED-MODELS.md) for what the runtime accepts, and
[`HARDWARE.md`](HARDWARE.md) for the board and memory budget.
