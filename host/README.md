# Host build

This directory compiles the Layer 1 core for x86-64 Linux against a POSIX
backend. It is the proof that the `rt_platform` boundary is real: the engine
sources are the same ones the firmware uses, with no ESP-IDF headers outside
`src/platform/rt_platform_espidf.c`.

The host uses the published engine configuration, including `DUAL_CORE 1`;
`rt_platform_posix.c` maps the attention-worker notifications to pthreads. It
is not a timing or memory model of the board, and it does not exercise the
ESP-IDF partition or SD services.

## Build and run

```bash
cd host
make models   # regenerate the canonical .m8 and copy the corrected sidecar
make          # build build/host_probe
make run      # regenerate models and manifests, run the two arms, load by id
```

Requirements: a C11 compiler, libm and pthreads. `make models` needs the local
research tree at `../../esp32s3-int8-transformer` (override with
`make TRANSFORMER=/path/to/esp32s3-int8-transformer models`).

The build prints `DOT_S8_BACKEND=HOST_PORTABLE` and the probe prints it again,
so a run records which backend produced the ids. Two further checks:

```bash
make check-backend    # host, missing backend, opt-in scalar, Xtensa toolchain
make check-affinity   # auto | 0 | 1 | same produce identical ids
make check-manifest   # inspect, manifest schema, hashes, sidecar, id lookup
make check-version    # rt_version.h agrees with library.properties
```

`check-manifest` uses a synthetic container from `make_test_model.py`, so it
needs neither the research weights nor a board and runs in CI. It asserts a
specific error code per case: corrupt, unsupported, too-new, bad manifest,
integrity failure and missing id are not interchangeable.

`check-backend` also cross-compiles `src/core/llm.c` with
`xtensa-esp32s3-elf-gcc` when it is installed, which is the same compiler the
ESP-IDF and Arduino builds use; it asserts `XTENSA_PIE_ASM`. The host has one
core, so `check-affinity` proves determinism only; placement and throughput
are measured on the board.

The model is derived, not committed. `make models` runs the documented packer
command and must produce:

| File | Bytes | SHA-256 |
|---|---:|---|
| `models/default.m8` | 290,816 | `a1ca0be5eae35261cac49c60056ed7fb7201b7328e3c5f4b987e098372c61306` |
| `models/moe.bin` | 707,456 | `5375deb8000c093c9520146c4733ea8b7b14c5f1a59997f2c93fc16584bacefe` |

`models/moe.bin` is `esp32s3-int8-transformer/runs/moe4-stageB-crc.moe`, the
corrected sidecar whose `model_crc` matches the model (`0xb2f5d2bd`).

## Result

Raw run: `logs/host_probe_1.log`.

| Arm | Result |
|---|---|
| t1A top-1 | `t1A_vs_frozen=MATCH` |
| t2A top-2 | `t2A_vs_frozen=MATCH` |

Both 24-token id sequences and both decoded texts match the ESP-IDF and Arduino
captures exactly.

## The sanity fingerprint

The loader's sanity check is a CRC over the float bits of the top-32 logits.
That is a bit-exact fingerprint of the target's arithmetic, so it is not a
portable test: glibc and newlib `expf` differ in the last ulp, which changes the
CRC even when every id is identical.

The host build therefore compiles with `RT_SKIP_SANITY=1`. The device build
keeps the check. To show the difference is only rounding, `logs/dense-logits.log`
dumps the dense logits for the sanity prompt and can be compared with the
golden capture:

```bash
python3 ../../esp32s3-int8-transformer/tools/logit_dump.py compare \
  ../../esp32s3-int8-transformer/logs/golden-logits-2026-11-25.log \
  logs/dense-logits.log --label int8 --step 0
```

Reported result: `0/512 equal, max|d|=3.8147e-06`, same top-8 order, same
top-1 (`432`). Building the same host probe with `DUAL_CORE=0` produces a
byte-identical dense dump, so the threaded attention split does not change the
arithmetic.

## Files

| Path | Role |
|---|---|
| `rt_platform_posix.c` | memory, time, log, CRC/SHA, partitions, pthread tasks |
| `dot_s8_host.c` | portable versions of the `dot_s8.S` exports |
| `host_probe.c` | the two-arm regression |
| `check_backend.sh` | backend-selection regression (six cases) |
| `check_affinity.sh` | worker-affinity determinism |
| `Makefile` | build and model regeneration |

The only `#if` in the core that exists for this build is the one around the
inline `dot_s8_i` assembly in `llm.c`. The selection now lives in
`src/core/dot_s8_backend.h`: `__XTENSA__` selects the PIE loop, `RT_HOST_BUILD`
selects these portable kernels, and anything else fails the build unless
`RT_ALLOW_SCALAR_DOT` is set on purpose. The S3 is Xtensa, not RISC-V; guarding
on the wrong macro still gives correct ids but halves device throughput, so it
is worth checking `riscv32`-versus-`xtensa` assumptions against `dot_s8.S`
before trusting a performance number.
