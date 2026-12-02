# v0.6.2: verified consumer installation

ESP32-S3 LLM Runtime is a model-driven int8 transformer runtime packaged as an
Arduino library. It loads `.m8` models and `MOE1` sidecars from SD or a flash
partition, generates greedy tokens, and reports memory and timing.

**v0.6.2 is a documentation and installation release.** The inference engine,
container, manifest and public API are unchanged from v0.6.1. The version
string moves so the corrected installation path ships as a distinct release.

## What changed

### 1. The documented build now works for a Library Manager consumer

The README build command passed `--library .`. That resolves the source from
the current directory, so it only works inside a checkout. A user who installed
**ESP32-S3 LLM Runtime** from the Library Manager has no such directory.

The consumer path is now the primary one:

```sh
cp -r ~/Arduino/libraries/ESP32-S3_LLM_Runtime/examples/minimal_generate .

arduino-cli compile --fqbn "$FQBN" minimal_generate --output-dir build
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir build minimal_generate
```

`--library .` is documented only for a checkout. `docs/INSTALL.md` and
`examples/README.md` show both paths.

### 2. The smoke model goes where `loadModel()` searches

The getting-started flow copied `models/synthetic48-q8.m8` to
`/sdcard/models/synthetic48-q8.m8`, but the default search is:

```
/sdcard/models/default.m8
/sdcard/models/stories260k-q8.m8
/sdcard/stories260k-q8.m8
```

A reader who followed the old step would then fail with `RT_ERR_NO_MODEL`. The
destination is now `/sdcard/models/default.m8`.

### 3. The serial installer says to flash its receiver first

`tools/sd_install.py` talks to the `examples/sd_install` firmware. The install
page now says to build and flash that sketch, send the model, and then flash the
application again.

## Verification

The `0.6.1` package was installed from the public Arduino Library Manager index
in a separate consumer environment. The `arduino-cli` data, download and user
directories were isolated; the library came from the index, not the
development checkout. The sketch came from the installed library.

| Item | Value |
|---|---|
| Board | ESP32-S3, rev v0.2, MAC `3c:dc:75:6f:09:ac`, 16 MB flash, 8 MB octal PSRAM |
| ESP-IDF | 5.4.4, pinned by Arduino Core 3.3.12 |
| arduino-cli | 1.5.1 |
| Library | `ESP32-S3 LLM Runtime` 0.6.1, `780.71 KiB` installed |
| Model | `/sdcard/models/default.m8`, 290,816 B stories260K container |

Two builds were checked:

| Build | Command | Result |
|---|---|---|
| installed library root | `arduino-cli compile --fqbn "$FQBN" --library . examples/minimal_generate` | pass, 426,179 B |
| pure consumer | `arduino-cli compile --fqbn "$FQBN" minimal_generate` | pass, resolved 0.6.1 from the user library directory |

The consumer binary flashed and ran twice, once cold and once after a reset:

| Metric | Cold | Reboot |
|---|---:|---:|
| SD mount | 49,330 us | 49,099 us |
| `loadModel` | 257,192 us | 257,220 us |
| TTFT | 10,584 us | 10,571 us |
| generation, 32 tokens | 94,856 us | 95,011 us |
| throughput | 337.35 tok/s | 336.80 tok/s |
| end marker | `MINIMAL_DONE` | `MINIMAL_DONE` |

Both runs generated the same text. Raw captures:

- `logs/hw/minimal_generate_2026-12-02_cold.log`, 722 B, SHA-256
  `f66678bdee5f3969a7fa68563c9e5cb6207b68f6af2876812549ebdf339dd260`
- `logs/hw/minimal_generate_2026-12-02_reboot.log`, 722 B, SHA-256
  `897a07efe7e4a1a64e8480554a05d0654874fa393355d96cde9897ce51a2ba82`

The installed sketch SHA-256 was
`623c4d080ed6c60a6e4dc1e840e2db9dc60d4334d1b732533e4682a106a46b7e`,
matching the repository copy.

Caveat: the isolated `esp32:esp32@3.3.12` install could not finish because the
GitHub toolchain mirror served the 318.78 MiB `esp-x32` package at roughly 1.5
percent over more than an hour. The build reused the already-installed pinned
3.3.12 core from the system data directory while keeping the library isolated
in the consumer user directory. This is a network limitation of the test
environment, not a documentation or library defect.

## Documentation

The README is now a product page with:

- what the library does;
- the reference board and hardware requirements;
- installation from the Library Manager and from a checkout;
- a minimal working example and the exact consumer build;
- verbatim serial output from the board;
- model conversion and loading;
- measured benchmark results and their caveats;
- limitations and compatibility;
- a documentation index.

`docs/ARCHITECTURE.md`, `docs/BUILD.md` and `docs/REGRESSIONS.md` hold the
material that no longer belongs on the first page. `examples/README.md` indexes
the examples. A real photograph of the reference board is at
`docs/assets/reference-board.jpg`.

## Gates

| Gate | Result |
|---|---|
| `host/check_version.sh` | pass at 0.6.2 |
| `minimal_generate` consumer compile | pass, no repo path required |
| `minimal_generate` installed-library compile | pass |
| Board cold run | 32 tokens, `MINIMAL_DONE` |
| Board reboot run | 32 tokens, `MINIMAL_DONE` |
| Relative Markdown links | no broken links |

The host and Arduino CI gates from v0.6.1 still apply. This release does not
change the code they exercise.

## Version numbers

| Number | Value |
|---|---|
| Container format | `m8` version 1 |
| Manifest schema | `manifest_version` 1 |
| Runtime API | 0.6.2 |

`src/rt_version.h`, `library.properties` and `library.json` agree.

## Upgrade notes

- No model rebuild and no sidecar rebuild are needed.
- No source change is required. Applications compiled against 0.6.1 continue to
  work; only `RT_VERSION_STRING` and the library metadata report 0.6.2.
- If you followed the old getting-started step, move the smoke model to
  `/sdcard/models/default.m8`, or pass its path explicitly to `loadModel()`.

## Known limitations

- Generation remains greedy only.
- One model is resident at a time.
- INT8 K/V still requires `head_size == 8`; other head sizes use the fp32 cache.
- The installation check used one board, one SD card and one consumer host.
- The benchmark rows in the README are speed, memory and routing measurements,
  not an answer-quality claim.

## Licensing

The runtime is GPL-3.0-only. The committed model bundle records its own
licences: CC0-1.0 for the weights and manifest metadata, MIT for the embedded
tokenizer. The runtime licence does not grant redistribution rights for weights
or tokenizer assets.
