# ESP-IDF Component Manager example

This is the smallest native ESP-IDF project that consumes the runtime from the
ESP Component Registry. It is the same Layer 1 flow as
[`examples/idf_minimal`](https://github.com/dhruvkotian/esp32s3-llm-runtime/tree/master/examples/idf_minimal),
but the component is not added with `EXTRA_COMPONENT_DIRS`. The only
declaration is in [`main/idf_component.yml`](main/idf_component.yml):

```yaml
dependencies:
  dhruvkotian/esp32s3-llm-runtime: "^0.6.3"
```

## Build from the registry

```sh
source "$IDF_PATH/export.sh"
cd examples/idf_component_manager
idf.py set-target esp32s3
idf.py -B /var/tmp/idf-component-manager build
```

The first build resolves the dependency and writes `dependencies.lock` and
`managed_components/`. The component manager puts `rt_core.h` on the include
path; `main/CMakeLists.txt` does not list the runtime in `REQUIRES`.

To add the dependency to an existing project instead of using this example:

```sh
idf.py add-dependency "dhruvkotian/esp32s3-llm-runtime^0.6.3"
idf.py build
```

## Build against a local checkout

For development, keep the registry dependency in the manifest and point it at
a checkout with `override_path`:

```yaml
dependencies:
  dhruvkotian/esp32s3-llm-runtime:
    version: "^0.6.3"
    override_path: "../../.."
```

`override_path` is relative to the component that declares it, so
`examples/idf_component_manager/main` reaches the repository root with
`../../..`. Remove the override before testing the published archive.

## Run

The example expects the same card layout as the Arduino examples:
`/sdcard/models/default.m8`, with the SDMMC pins CMD 38, CLK 39 and D0 40.
The successful tail is:

```
IDF_COMPONENT_MANAGER prompt=5 generated=32 ttft_us=... gen_us=...
IDF_COMPONENT_MANAGER_DONE
```

The registry component is Layer 1 only. `LlmRuntime`, `LlmService`, the worker
queue and the Arduino statistics adapter are not part of the ESP-IDF
component; a native application owns its scheduling.
