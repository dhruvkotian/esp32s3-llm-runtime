# ESP32-S3 LLM Runtime

A model-driven int8 transformer runtime for the ESP32-S3, packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD, generates
greedy tokens, and reports memory and timing.

Status: **Layer 1/2 skeleton, hardware regression passing.** The library
compiles with Arduino CLI 1.5.1 and ESP32 core 3.3.12, and the example
reproduces the frozen ESP-IDF ids for top-1 and top-2. It is not a release and
it does not change the published firmware or the research baseline.

## Layering

```
Layer 3  ParoClaw / companion        chat, tools, memory, WiFi
              |  LlmRuntime.h (only)
Layer 2  LlmRuntime                  board, SD, generation loop, stats
              |  rt_core.h
Layer 1  rt_core + src/core          validated engine, no Arduino.h
              |  ESP-IDF
```

Rules:

- Layer 1 has no `Arduino.h`, `WiFi.h`, `HTTPClient.h`, `LittleFS.h` or
  `ParoClaw.h`, and contains all transformer arithmetic.
- Layer 2 contains no matrix multiply, attention, RoPE, KV-cache or router
  code. It calls the facade.
- Layer 3 includes only `LlmRuntime.h`; the engine types are behind a PIMPL.

## Layout

| Path | Role |
|---|---|
| `src/core/` | engine sources copied byte-for-byte from `esp32s3-inference` |
| `SOURCES.sha256` | hashes of those copies; `sha256sum -c` must pass |
| `src/rt_core.h`, `src/rt_core.c` | Layer 1 facade and lifecycle |
| `src/LlmRuntime.h`, `src/LlmRuntime.cpp` | Layer 2 Arduino adapter |
| `examples/companion_probe/` | hardware regression: load, top-1, top-2, ids |

The engine copies are the published-config sources at
`esp32s3-inference` commit `798a07570498ab69adb54d3755ef13ebd32dfbba`:
`BENCH_MODE 0`, `MOE_ACCESS_MODE 1`, `EXPERT_ACCESS_BENCH 0`, `HOT_POS 16`,
`KV_INT8 1`, `DUAL_CORE 1`, `DMA_PREFETCH 0`. The Arduino probe in
`/home/dhruvk/esp/arduino-feasibility` proved this set builds and reproduces
the frozen ids.

## API

```cpp
#include <LlmRuntime.h>

LlmRuntime rt;

LlmRuntime::Config cfg;
cfg.moePath = "/sdcard/models/moe.bin";
cfg.topK = 1;
cfg.accessMode = 1;

rt.begin(cfg);
rt.loadModel();          // default search under /sdcard/models
rt.bindMoe();

LlmRuntime::GenerateOptions opt;
opt.maxTokens = 24;
opt.greedy = true;

rt.generate("Once upon a time", opt, [](void *, int, const char *) {
  return true;           // false stops early
}, nullptr);

const LlmRuntime::Stats &s = rt.stats();
rt.end();
```

`generateTokens()` feeds prompt ids directly and is the regression hook.
`generate()` encodes text, runs the prompt, then generates greedily.

State machine: `UNINIT -> READY -> MODEL -> MOE`. `loadModel()` may be called
from `READY` or `MODEL`; `bindMoe()` requires `MODEL`; `end()` is safe in any
state. A failed `bindMoe()` leaves the model usable.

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

## Hardware regression (2026-11-28)

Two raw captures, both unedited:

| Run | Capture | Bytes | SHA-256 |
|---|---|---:|---|
| first build | `logs/runtime_probe_1.log` | 1,538 | `aca9f042d0b098130fa00f1330fbca18d4e4fa38edc3ed91a69905a58b44776b` |
| final source | `logs/runtime_probe_2.log` | 1,538 | `65e8408f56f540d1c2a43f8cd7eabfdb2ca44d76e14cb227f9c40d30770643bb` |

`runtime_probe_2.log` is the committed source. `runtime_probe_1.log` is the
first build, before three small error-path edits; both reproduce the frozen
ids. Results from the final capture:

| Step | Result |
|---|---|
| SD mount | 60,316 µs, `SK32G`, 40 MHz, 30,436 MB |
| `loadModel` | 243,284 µs; dim 64, hidden 172, layers 5, heads 8, kv 4, vocab 512, ctx 512 |
| top-1 ids | `378,432,383,286,…` — `t1A_vs_frozen=MATCH` |
| top-2 ids | `432,383,261,378,…` — `t2A_vs_frozen=MATCH` |
| top-2 timing | TTFT 38,543 µs, generation 203,853 µs, 117.73 tok/s |
| after `end()` | PSRAM free 8,384,788, internal free 344,244 (no leak) |

The ESP-IDF reference values are 243,246 µs load and 38,604 / 203,688 µs with
117.83 tok/s. The ids are exact, and the timing difference is noise.

Build artifacts for the final capture:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `companion_probe.ino.bin` | 398,944 | `6f40885d9809e64f75e312bab5506388f5ef984b6eda6dddad05e74ec716084c` |
| `companion_probe.ino.elf` | 7,479,392 | `1eaef29faa82f93948ff4208f9cdbda49a4d595bf83bebd9021820408e941289` |

The first-build artifacts were `03781414…` (398,880 B) and `ffe7876b…`
(7,479,192 B). Arduino/ESP-IDF builds embed time and path, so a rebuild is not
byte-identical.

The boot log also contains `esp_core_dump_flash: Incorrect size of core dump
image`, the same benign partition-scheme warning as the feasibility probe; it
does not affect the run.

After each test the board was restored from a full 16 MB read-back taken before
the upload, which contains the final published app (`e6f1e4fd…`, ELF
`3c86335b…`). The backup stays outside this repository.

## Scope and limitations

- **Greedy only.** Non-greedy sampling returns `RT_ERR_UNSUPPORTED`; the
  temperature/top-p/seed fields are reserved. Greedy is the only mode that is
  bit-exact with the frozen captures.
- **No model cache yet.** `MODEL_CACHE_SLOTS` and multi-model switching are a
  later phase. The model blob is freed on `end()`.
- **Blocking generation.** The engine's attention worker still runs on core 1;
  `generate()` is serialised by the caller. No async API yet.
- **One board profile.** The SD pins default to the validated S3-CAM wiring
  (CMD 38, CLK 39, D0 40) and are configurable.
- **No tool calling.** The 260K model is for companion text. Hardware tool
  calling stays on ParoClaw's Ollama backend.

## Licence

GPL-3.0-only, matching ParoClaw and the inference firmware.
