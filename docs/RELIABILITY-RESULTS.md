# Reliability results (P4.2)

Status: P4.2 is qualified on the reference board for the available artifacts.
The final aggregate record is `logs/reliability/p42-final/run.json`. Groups A,
B, C, D and R passed, as did the host regression group and the host
fault-injection group. The trained 3.87M MoE row is `BLOCKED` and is not part
of this pass.

The status vocabulary is defined in `docs/QUALIFICATION.md`. A missing or
skipped group never counts as a pass.

## Run identity

| Field | Value |
|---|---|
| Run id | `p42-final` |
| Commit | `5c1ea6fb5ea0bf8d46eb7131d7c66ad9371d38f4` |
| Firmware | `0.6.3` |
| Board | ESP32-S3 rev v0.2, MAC `3c:dc:75:6f:09:ac` |
| Memory | 16 MB flash, 8 MB octal PSRAM |
| FQBN | `esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600` |
| Arduino core | 3.3.12 |
| arduino-cli | 1.5.1 |
| ESP-IDF | 5.4.4 for the native path |
| UART | `/dev/ttyACM0`, 115200 baud capture |

The board load used the dense model and the two available MoE sidecars. The
synthetic container is used only for the memory-plan refusal in group B.

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| `host/models/default.m8` | 290816 | `a1ca0be5eae35261cac49c60056ed7fb7201b7328e3c5f4b987e098372c61306` |
| `host/models/moe.bin` | 707456 | `5375deb8000c093c9520146c4733ea8b7b14c5f1a59997f2c93fc16584bacefe` |
| `host/models/moe_v3.bin` | 707456 | `800525d3cb4fa79944ec15ce0736bbafd89a7db06bf85488fa8b04f9a0d18ade` |
| `models/synthetic48-q8.m8` | 147456 | `dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14` |

The aggregate record checks the SHA-256 that the board printed against the
local artifact hash. A mismatch fails validation.

## Result summary

| Group | Workload | Status | Evidence |
|---|---|---|---|
| A | 1,000 mixed requests in one service lifetime | `PASS` | `capture-A.log`, `board-A.json` |
| B | 100 load/unload cycles, MoE bind/rebind, failed replacements | `PASS` | `capture-B.log`, `board-B.json` |
| C | Dual-core, cancellation at four stages, worker timeout and re-arm, queue saturation, shutdown with pending work | `PASS` | `capture-C.log`, `board-C.json` |
| D | Two-hour serving run with a service rebuild every 1,000 requests | `PASS` | `capture-D.log`, `board-D.json` |
| R | Recovery after a reboot that followed the group B failures | `PASS` | `capture-R.log`, `board-R.json` |
| Host | 15 deterministic host gates | `PASS` | `host.txt`, `host.json` |
| Fault injection | 6 malformed-input, MoE and allocation-failure gates | `PASS` | `fault-injection.txt`, `fault-injection.json` |
| Trained 3.87M MoE | Exact trained checkpoint and sidecar | `BLOCKED` | See below |

Overall status for the available artifacts: `PASS`. The trained MoE claim
remains separate and is `BLOCKED`.

## Group A: long-running inference

The service ran 1,000 mixed requests in one lifetime.

| Outcome | Count |
|---|---:|
| Normal completion | 900 |
| Cancelled by the sink | 50 |
| Expected timeout | 50 |
| Error | 0 |
| Generated tokens | 11,334 |
| Prefix-reused tokens | 3,727 |
| Greedy sequence mismatches | 0 |
| `onDone` token-count mismatches | 0 |

Every accepted request called `onDone` exactly once. The direct runtime goldens
for `"Once upon a time"` were `432,383,286,261`. The service path delivers the
request id in `onToken`, so the service parity check compares token pieces
against a reference stream produced by a separate runtime, not numeric ids.

Memory stayed in the loaded operating band:

| Sample | Free heap | Heap low watermark | Largest internal block | Free PSRAM |
|---|---:|---:|---:|---:|
| `A_base` | 44,804 | 44,712 | 31,732 | 6,958,628 |
| `A_end` | 42,688 | 42,420 | 31,732 | 6,958,628 |

The 2,116 B heap movement is below the 16,384 B allowance. The worker stack
high-water mark was 5,192 B.

## Group B: model lifecycle

The run performed 100 load, generate and unload cycles without a failure. It
then exercised the MoE paths on one service lifetime:

- Resident bind of `reliability.moe`, then generate.
- Streamed rebind to `reliability-v3.moe` with top-2 and the published
  two-block hot set (349,120 B), then generate.
- Reopen, resident bind of `reliability.moe`, then generate.
- Refusal of a missing sidecar while the loaded model stays usable.
- Refusal of a corrupt file, a truncated file and a missing model, each while
  the previous model stays usable.
- A memory-plan refusal on a fresh runtime with a 1 GiB internal reserve,
  followed by a clean reopen and a successful generate.
- A recovery marker for group R.

All 23 checks passed. The streamed arm needed the reused encoding workspace to
be created after the rebind: a 2 KiB internal request that exists only after
the first generation. The harness now rebinds before the first generate and
reopens for the resident arm. This is a test-order fix, not a runtime change.

Memory returned to the pre-cycle band:

| Sample | Free heap | Heap low watermark | Largest internal block | Free PSRAM |
|---|---:|---:|---:|---:|
| `B_base` | 57,448 | 57,204 | 31,732 | 6,958,628 |
| `B_end` | 57,232 | 42,384 | 31,732 | 6,958,628 |

The 216 B heap movement is below the 16,384 B allowance. The lowest PSRAM
watermark during the streamed arm was 5,579,904 B, which is the sidecar and
cache working set, and it is released before `B_end`.

## Group C: concurrency, cancellation and recovery

| Case | Result |
|---|---|
| Queue saturation | 4 accepted, 1 rejected at depth 4 |
| Cancellation while queued | `kCancelled`, 0 tokens |
| Cancellation during tokenisation | `kCancelled`, 0 tokens, request active |
| Cancellation during prefill | `kCancelled`, 0 tokens, request active |
| Cancellation during decode | `kCancelled`, 1 token |
| Forced attention worker timeout | 5 cycles, 5 re-arms, generation after every re-arm |
| Shutdown with pending work | 4 accepted, 1 drained as cancelled, 51 ms |
| Re-begin after shutdown | request served normally |

All 15 checks passed. The shutdown case found a real service defect: `end()`
set `stopping_` and `runningCancel_`, but the worker cleared `runningCancel_`
when it dequeued the first pending job, so that job ran to completion after
shutdown was requested. The worker now preserves the shutdown cancel. The
change is in `src/LlmService.cpp`.

Memory after the run was 42,384 B free internal, above the 38,244 B start
sample, and PSRAM was unchanged at 6,958,628 B.

## Group D: endurance

Group D ran for two hours (7,200,069 ms) with 71,554 requests. The service was
drained, unloaded and rebuilt every 1,000 requests, so the same run covers
sustained inference and repeated lifecycle operations.

| Outcome | Count |
|---|---:|
| Normal completion | 68,691 |
| Cancelled by the sink | 1,431 |
| Expected timeout | 1,432 |
| Error | 0 |
| Generated tokens | 1,408,137 |
| Service rebuilds | 71 |

Memory samples were taken at the start, every 60 seconds, at every rebuild,
and at the end:

| Sample | Free heap | Heap low watermark | Largest internal block | Free PSRAM | Worker stack |
|---|---:|---:|---:|---:|---:|
| `D_base` | 47,900 | 47,900 | 31,732 | 6,958,628 | 7,336 |
| `D_end` | 45,784 | 45,508 | 31,732 | 6,958,628 | 5,192 |

Free heap settled 2,116 B below the start sample and stayed flat for the
whole run, with a 45,508 B low watermark. Free PSRAM was unchanged at
6,958,628 B and the worker stack high-water mark was 5,192 B. The 71 rebuilds
did not move the steady-state band.

No watchdog reset or unexpected reboot occurred. A reset would have ended the
capture before `RELIABILITY_END` and failed the group. `REL_FINAL` reports the
boot watermarks and the worker stack high-water mark for the whole run.

## Group R: restart recovery

Group B wrote `/sdcard/reliability_recovery.marker` and then flashed a new
image for group R, which is a real reboot. Group R mounted the card, found the
marker, loaded the dense model and produced the expected four greedy tokens.
All 3 checks passed. The marker and the corrupt and truncated scratch files
were removed before the run ended.

This proves recovery after the group B failed operations, not recovery from an
unexpected watchdog reset. A reset during A to D ends the capture without the
final marker and fails the group.

## Host regression and fault injection

`tests/host/run.sh` passed 15 gates: backend, manifest, version, planner, KV,
geometry, dual-core, task, tokenizer, serving, storage, model tool, benchmark
reports, performance suite and compatibility table.

`tests/fault-injection/run.sh` passed 6 gates: untrusted input under
ASan/UBSan, the shape envelope, MoE generality, the streamed expert cache,
streamed cache failures, and the transactional MoE replacement. This is the
allocation-failure coverage for the target build, which has no allocator
injection hook. It is recorded as host coverage, not as a target-side
allocation-failure test.

## Trained 3.87M MoE

Status: `BLOCKED`.

The trained 3.87M checkpoint and its `MOE1` sidecar are not in this
repository, so the hardware runner cannot name their exact SHA-256, container,
sidecar, manifest and runtime revision. The runner records `BLOCKED` with that
reason. The synthetic and dense MoE fixtures above are separate artifacts and
do not stand in for the trained model.

## Known limits

- Allocation failures are injected on the host. The target record cites that
  coverage rather than pretending a target-side fault hook exists.
- This is one board. Group D is one two-hour run, not a multi-day soak.
- The recovery group proves restart after the controlled group B failures. It
  does not inject an unexpected watchdog reset.
- P4.3 hardware qualification runs locally through `tools/hardware_ci.py`.
  These runs are reproducible commands. Self-hosted runner registration and
  scheduled GitHub execution are intentionally out of scope.
- Energy per token still needs a current-sense instrument and is out of scope
  for P4.2.

## Reproduction

```sh
tools/reliability_suite.py self-test
tools/reliability_suite.py host --run-id local
tools/reliability_suite.py board --scenario A --run-id local
tools/reliability_suite.py board --scenario B --run-id local
tools/reliability_suite.py board --scenario C --run-id local
tools/reliability_suite.py board --scenario R --run-id local
tools/reliability_suite.py board --scenario D --duration-hours 2 --run-id local
```

The full run that produced this record:

```sh
tools/reliability_suite.py all --run-id p42-final --duration-hours 2
```

The runner builds with arduino-cli, flashes one scenario per image, waits for
`RELIABILITY_READY`, sends `go`, and captures raw UART until
`RELIABILITY_END`. A panic, watchdog line or second `RELIABILITY_START` aborts
the capture early and fails the group. Raw captures are never edited.
