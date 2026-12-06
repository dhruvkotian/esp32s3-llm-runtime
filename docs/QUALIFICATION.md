# Reliability qualification (P4.2)

Status: `PASS` for the available artifacts on the reference board. The
aggregate record is `logs/reliability/p42-final/run.json`; groups A, B, C, D
and R, the host regression group and the host fault-injection group all
passed. The trained 3.87M MoE row is `BLOCKED` because its checkpoint and
sidecar are not in this repository. The results are in
`docs/RELIABILITY-RESULTS.md`.

P4.2 defines four hardware test groups, a host regression group and a
fault-injection group. A result is only a qualification when every required
group has a terminal status and the record names the exact artifacts that were
run.

This document defines what is tested, what counts as a pass, and what is
reported when an artifact or a board is missing. It does not replace
`docs/PERFORMANCE-SUITE.md`: throughput and latency belong to P4.1, repeated
use and failure behaviour belong here.

## Status vocabulary

Every test, group and run uses one of four statuses.

| Status | Meaning |
|---|---|
| `PASS` | The test ran on the named artifacts and every check passed. |
| `FAIL` | The test ran and at least one check failed. The record carries the failing check and its capture. |
| `BLOCKED` | The test could not run because a required artifact, board, tool or model is absent. The reason is recorded. |
| `SKIPPED` | The test was deliberately not run. The reason is recorded. |

A skipped or blocked test never counts as a pass. The overall status is `PASS`
only when every required group is `PASS`. If any required group is `FAIL`, the
overall status is `FAIL`. If no group failed but a required group is `BLOCKED`
or `SKIPPED`, the overall status is `BLOCKED`.

The trained 3.87M MoE qualification is a separate claim. If the checkpoint and
sidecar are not available to the hardware runner, that claim is `BLOCKED` even
when groups A to D pass. Synthetic MoE fixtures are reported under their own
name and never stand in for the trained artifact.

Real-artifact M3 hardware validation and the 4/8/16 KiB tile sweep are
complete; the evidence is in
[`docs/PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md). The M3
synthetic result and its frozen baseline are recorded in
[`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md). The format remains revision 2
under the freeze.

The next design milestone is M4 production provisioning, in
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md). It is design only. No
provisioning, eFuse or device-trust qualification is claimed.

## Artifact identity

Every run record carries:

- The git commit and the firmware version from `src/rt_version.h`.
- The board, CPU frequency, flash and PSRAM configuration, and reset reason.
- The SHA-256 of every model, sidecar and manifest used.
- The toolchain versions: Arduino core 3.3.12, arduino-cli 1.5.1, ESP-IDF
  5.4.4 when the native path is built.
- The run id, start time and duration.

A record without those fields is invalid. A record that names a different
artifact from the one actually loaded is a failure, not a warning.

## P4.2-A Long-running inference

Workload:

- 1,000 mixed generation requests in one service lifetime.
- Prompt lengths and generation lengths vary across the run.
- Repeated prefix reuse is part of the mix.
- Normal completion, cancellation and expected timeout cases are mixed.
- Every request outcome is recorded.

Acceptance: no deadlock, unexplained failure, corrupted output or resource
exhaustion. Normal requests must return the requested token count unless the
context limit ends them. A cancelled request must return `kCancelled`, a timed
out request must return `kTimeout`, and every accepted request must call
`onDone` exactly once. Greedy token sequences for the same prompt must match
across repeats.

## P4.2-B Model lifecycle

Workload:

- 100 load and unload cycles.
- Repeated MoE bind and rebind operations with the available sidecars.
- A failed model replacement with a valid model still loaded.
- Corrupt, truncated and missing model files.
- Allocation failures at different stages, through the host fault-injection
  group when the target has no allocator hook.
- A recovery run after the failed operations.

Acceptance: a failed operation preserves the previous valid model, and a
successful operation leaves the runtime usable. The recovery run loads the
model and produces the expected greedy sequence after the failed operations.

## P4.2-C Concurrency and cancellation

Workload:

- Normal dual-core execution.
- A forced attention-worker timeout and recovery using the validation build.
- Cancellation during queueing, tokenisation, prefill and decode.
- Repeated worker re-arm cycles.
- Queue saturation and shutdown while requests are pending.

Acceptance: no indefinite wait, stale notification, unsafe buffer reuse or
permanently blocked worker. `end()` must return after draining pending requests
as cancelled, and a following `begin()` must serve a request normally.

## P4.2-D Memory and endurance

Workload:

- At least one extended multi-hour serving run.
- Repeated inference and model lifecycle operations in the same run: the
  service is drained, unloaded and rebuilt at least every 1,000 requests.
- Free heap, free PSRAM and largest free allocation sampled throughout.
- Task stack high-water marks.
- Watchdog resets and unexpected reboots.

Acceptance: free memory reaches a stable operating range instead of showing
progressive depletion. The final free heap and PSRAM must stay within the
recorded operating band of the early samples. A reset ends the capture without
the final marker and is a failure.

## Host regression and fault injection

The host groups run on every push and need no board.

`tests/host/run.sh` composes the existing deterministic gates: model
inspection, generation, atomic switch, KV, geometry, worker protocol,
tokenizer, serving contract, planner and the committed second model.

`tests/fault-injection/run.sh` runs the malformed-input, MoE transaction,
MoE cache and allocation-failure probes under ASan and UBSan where available.
These cover corrupt, truncated, short-read and allocation-failure paths at
several stages. A target-side family that has no injection hook is recorded as
`SKIPPED` with the host probe named as its coverage.

## Record layout

Each run writes a directory under `logs/reliability/<run-id>/`:

```
run.json                  aggregate record
capture-A.log             raw UART capture, group A
capture-B.log             raw UART capture, group B
capture-C.log             raw UART capture, group C
capture-D.log             raw UART capture, group D
capture-R.log             raw UART capture, recovery run
host.txt                  host regression output
fault-injection.txt       fault-injection output
```

The aggregate record has the statuses, the artifact hashes, the per-request
counts and the memory trace. Raw captures are never edited. The host tool
computes every aggregate from the capture; a missing capture is a failure.

## Running

Host groups only:

```sh
tools/reliability_suite.py host --run-id local
```

One board group:

```sh
tools/reliability_suite.py board --scenario A --run-id local
tools/reliability_suite.py board --scenario B --run-id local
tools/reliability_suite.py board --scenario C --run-id local
tools/reliability_suite.py board --scenario R --run-id local
tools/reliability_suite.py board --scenario D --duration-hours 2 --run-id local
```

All groups and the aggregate:

```sh
tools/reliability_suite.py all --run-id "$(date -u +%Y%m%dT%H%M%SZ)"
```

The board runner builds with arduino-cli, flashes the selected sketch, waits
for the ready gate, sends `go` and captures until the end marker. Builds go
under `/var/tmp/reliability`. The SD card is prepared with the dense model and
the two available sidecars before group B.

The trained 3.87M MoE row is not run here unless its checkpoint and sidecar are
present. The runner checks for the exact files and records `BLOCKED` with the
missing artifact when they are absent.

## Related documents

- `docs/RELIABILITY-RESULTS.md`: the P4.2 board record, memory traces and run
  identity.
- `docs/PERFORMANCE-SUITE.md`: P4.1 measurement boundaries and the frozen
  baseline.
- `docs/SERVING.md`: the serving contract and cancellation semantics.
- `docs/MOE.md`: sidecar versions, sources and policies.
- `docs/ROADMAP.md`: P4.2 acceptance criteria and the P4.3 local hardware
  qualification split.
