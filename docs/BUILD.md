# Build and host port

Compile and upload commands, the x86-64 host port, and the dot-product backend selection. Board settings and the pinned toolchain are in [INSTALL.md](INSTALL.md).

## Build

```bash
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"

arduino-cli compile --fqbn "$FQBN" \
  --library . examples/companion_probe --output-dir build

arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir build examples/companion_probe
```

Capture:

```bash
python3 ../esp32s3-inference/tools/capture_until.py \
  /dev/ttyACM0 180 logs/runtime_probe.log RUNTIME_DONE
```

### Native ESP-IDF build

The repository root is also an ESP-IDF component, so a native application can
use Layer 1 without the Arduino adapter. The example project adds the checkout
with `EXTRA_COMPONENT_DIRS` and includes `rt_core.h`:

```bash
source "$IDF_PATH/export.sh"
cd examples/idf_minimal
idf.py -B /var/tmp/idf-minimal -p /dev/ttyACM0 flash
```

The example's `sdkconfig.defaults` matches the published board: 16 MB DIO
flash, 8 MB octal PSRAM, 240 MHz and long FAT names. Its console runs at
115200; the Arduino sketches call `Serial.begin(921600)` themselves.

```bash
tools/run_idf_minimal.py --port /dev/ttyACM0
```

The Layer 2 adapter, the serving queue and the statistics remain Arduino-only.
A native application gets the engine, the model loader and the tokenizer
wrappers, and owns its own scheduling. Evidence for both integrations is in
[`NATIVE-INTEGRATION.md`](NATIVE-INTEGRATION.md).

### Component Manager build

The registry route needs no checkout path. From a project:

```sh
idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"
idf.py set-target esp32s3
idf.py -B /var/tmp/idf-component-manager build
```

`examples/idf_component_manager` is the same flow as a standalone project. It
declares the dependency in `main/idf_component.yml` and does not set
`EXTRA_COMPONENT_DIRS`. The first build writes `dependencies.lock` and
`managed_components/`; both are local build state and are ignored by git.

For a local checkout, keep the registry dependency and add `override_path` to
the manifest:

```yaml
dependencies:
  dhruvkotian/esp32s3-llm-runtime:
    version: "^0.6.3"
    override_path: "../../.."
```

### Host build

`host/` compiles the same `src/core` files for x86-64 with
`rt_platform_posix.c`. It is the portability proof: no ESP-IDF header is
reachable from the core, and the same two arms pass.

```bash
cd host
make run     # regenerate models, build, run the two arms
```

See `host/README.md` for the model hashes, the result and why the loader's
bit-exact logit CRC is skipped on the host.

## Dot-product backend

The int8 MAC loop is chosen by target architecture, and every build states its
choice at compile time and at runtime:

```
DOT_S8_BACKEND=XTENSA_PIE_ASM     # ESP32-S3, dot_s8.S plus the inlined copy
DOT_S8_BACKEND=HOST_PORTABLE      # x86-64 host, host/dot_s8_host.c
DOT_S8_BACKEND=SCALAR_FALLBACK    # portable C on a target, opt-in only
```

A target build that is not Xtensa **fails to compile** unless
`RT_ALLOW_SCALAR_DOT` is defined. `host/dot_s8_host.c` refuses to compile for
Xtensa. This exists because the inline guard was once `#if defined(__riscv)`:
the S3 is Xtensa, the scalar loop compiled, and top-2 throughput fell from 117
to 64 tok/s with identical ids and no diagnostic.

`make check-backend` asserts all six cases: host, missing backend, opt-in
scalar, host kernels on a target, the linked runtime string, and the real
Xtensa toolchain (skipped if it is not installed). `make check-affinity`
asserts that `auto`, `0`, `1` and `same` produce identical ids.

Measured numbers and their exact configurations live in
[`docs/COMPATIBILITY.md`](COMPATIBILITY.md). Do not quote a tok/s figure
without its row.
