# Hardware qualification (P4.3)

Status: `PASS` for the local qualification tooling. The archived `release` run
is 7 `PASS` and 1 `BLOCKED` for the absent trained 3.87M MoE artifact.
Self-hosted runner registration and scheduled GitHub execution are
intentionally out of scope and are reported as `SKIPPED`, never as a pass.

The board suite is separate from host CI and runs on the reference ESP32-S3
over a local serial port. Host CI keeps its gates and does not depend on a
board.

## Tested identity

Every run record names the revision, board, firmware and artifacts it used.

| Field | Qualified value |
|---|---|
| Runtime revision | `21e0b9b1bcea536344a05c02fa617cc30e93d7b3`, tag `p4.3-runtime-baseline` |
| Run revision | `9ac1a864d78041615523f9f3fcf8c2dab2d5026f`, the tooling commit that produced the archived release run |
| Firmware | `0.6.3` (`src/rt_version.h`) |
| Board | ESP32-S3 (QFN56) revision v0.2, MAC `3c:dc:75:6f:09:ac` |
| Flash / PSRAM | 16 MB flash, 8 MB octal PSRAM (`PSRAM=opi`) |
| FQBN | `esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600` |
| Toolchain | Arduino core 3.3.12, arduino-cli 1.5.1, ESP-IDF 5.4.4 for the native path |
| Dense model | `host/models/default.m8`, SHA-256 `a1ca0be5eae35261cac49c60056ed7fb7201b7328e3c5f4b987e098372c61306` |
| MoE sidecar | `host/models/moe.bin`, SHA-256 `5375deb8000c093c9520146c4733ea8b7b14c5f1a59997f2c93fc16584bacefe` |
| Geometry fixtures | nine generated `geometry-hs{8,16,32}-kv{8,2,1}.m8` files under `/var/tmp/hw-ci` |
| Research weights | optional, outside this repository (`../esp32s3-int8-transformer`) |
| Trained 3.87M MoE | absent, so that claim stays `BLOCKED` |

The dense model and MoE sidecar are local research artifacts and are not
committed. The record stores their SHA-256 values, so a run that used different
bytes is visible even when the paths are the same.

## Suites

| Suite | Tests | Typical use |
|---|---|---|
| `smoke` | device, lifecycle | Quick check after a board or tool change |
| `release` | device, lifecycle, serving, placement, affinity, research run, baseline, trained MoE | Local check before a release |
| `qualification` | release plus the full P4.2 reliability suite | Local, before a qualification claim |
| `all` | every test, including optional rows | Diagnostics |

The tests and their expected results:

| Test | Kind | Artifact | Expected result |
|---|---|---|---|
| `device` | board | dense model | `MINIMAL_DONE` and `MINIMAL generated=32` |
| `lifecycle` | board | dense model, MoE sidecar | `LIFECYCLE pass=1 fails=0` and `LIFECYCLE_DONE` |
| `serving` | board | dense model | `SERVE_VALIDATION pass=1 fails=0` and `SERVE_VALIDATION_DONE` |
| `placement` | board | nine geometry fixtures | `GEOMETRY pass=1` and `GEOMETRY_DONE` |
| `affinity` | host | dense model, MoE sidecar | `all affinity checks passed` |
| `research_run` | host | research weights (optional) | `t1A_vs_frozen=MATCH` |
| `baseline` | host | `runtime.lock.json` | `PASS runtime baseline 0.6.3` |
| `reliability` | host | dense model, MoE sidecar | `overall: PASS` from the P4.2 aggregate |
| `trained_moe` | artifact | trained 3.87M checkpoint and MOE1 sidecar (optional) | exact hashes and manifest |

The `reliability` row invokes `tools/reliability_suite.py all`, which includes
the two-hour group D run. It is in `qualification` only; the local `release`
suite does not run it.

The two board sketches that need a capture to attach after the upload resets
the board use a test-only compile flag (`MINIMAL_WAIT_FOR_GO`,
`LIFECYCLE_WAIT_FOR_GO`). Normal example builds are unchanged and start
immediately.

## Local runner

Run the suite on a workstation attached to the reference board. No GitHub
runner registration is required.

Prerequisites:

- `arduino-cli` 1.5.1 and `esp32:esp32` core 3.3.12.
- `pyserial` in the Python environment that runs the tools.
- The board on `/dev/ttyACM0`, or pass `--port`.
- A mounted SD card. The runner flashes `examples/sd_install` and writes the
  dense model, MoE sidecar and geometry fixtures before the board tests.
- The optional research tree at `../esp32s3-int8-transformer` for
  `research_run`. Without it the row is `SKIPPED`, not failed.

## Record and archive

`tools/hardware_ci.py run` writes:

- `logs/hw-ci/<run-id>/preflight.json`: board, toolchain and baseline state.
- `logs/hw-ci/<run-id>/run.json`: machine-readable record.
- `logs/hw-ci/<run-id>/summary.md`: the status table.
- `logs/hw-ci/<run-id>/capture-<test>.log`: the raw UART or command capture.
- `logs/hw-ci/<run-id>/reliability/`: the P4.2 aggregate record and captures
  when the `qualification` suite runs.

The operator commits or archives the run directory with the release record.
There is no automatic GitHub artifact upload.

Run it locally:

```sh
python3 tools/hardware_ci.py self-test
python3 tools/hardware_ci.py preflight --port /dev/ttyACM0
python3 tools/hardware_ci.py run --suite smoke --port /dev/ttyACM0
python3 tools/hardware_ci.py run --suite release --port /dev/ttyACM0
python3 tools/hardware_ci.py validate --record logs/hw-ci/<run-id>/run.json
```

## Runtime baseline

`runtime.lock.json` freezes the qualified runtime sources, `library.properties`
and `library.json`. The tag `p4.3-runtime-baseline` marks the original P4.3
freeze. M1c added `src/secure/` and extended the in-memory load path, so the
lock was re-frozen at the M1c revision and the tag
`p4.3-runtime-baseline-m1c` marks that revision.

```sh
python3 tools/runtime_baseline.py check --lock runtime.lock.json
python3 tools/runtime_baseline.py check --lock runtime.lock.json --require-tag
```

The check compares content, not the current commit id. A later commit that
does not touch a locked file still matches. A change to a locked file fails the
check, which means a new baseline revision and a new qualification run, not a
silent edit. Examples, tools, docs and the optional research weights are not
locked.

The M1c re-freeze is qualified by the host gate set, the secure loader
acceptance run in [`docs/CONFIDENTIAL-LOADER.md`](CONFIDENTIAL-LOADER.md), and
the release suite in `logs/hw-ci/20261205T022134Z` (7 PASS, 1 optional
BLOCKED for the absent trained MoE artifact, on the reference board).

## Status rules

- `PASS`: the test ran and every expected line is present.
- `FAIL`: the test ran and a check failed, or a board capture contains a panic,
  watchdog reset or abort.
- `BLOCKED`: a required artifact, board or tool is absent, or a required test
  did not reach `PASS`.
- `SKIPPED`: the test was deliberately not run, with a reason.

The overall result is `FAIL` if any row failed. It is `BLOCKED` if no row
failed but a required row is not `PASS`. Optional rows stay visible in the
table and in the counts, but they do not turn a blocked claim into a pass.

## Limits

- The suite does not measure energy per token; that needs a current-sense
  instrument and remains out of scope.
- The suite does not claim that Arduino or ESP-IDF is blanket faster. The P4.1
  head-32 placement explanation is frozen in `docs/PERFORMANCE-SUITE.md`.
- The trained 3.87M MoE row remains `BLOCKED` until the checkpoint and MOE1
  sidecar are available.
- Board throughput numbers are not a substitute for the P4.1 records; this
  suite checks behaviour and repeatability.
- Self-hosted runner registration and scheduled GitHub hardware execution are
  intentionally out of scope. The supported path is a local `release` run
  before a release, with the capture archived in the repository.
