# Performance attribution for encrypted selective execution

Status on 2026-12-06: stage attribution is **PASS** on the synthetic M3
fixture. Real trained-MoE hardware validation has not run yet. Energy per token
remains **BLOCKED** because no current-sense instrument is attached.

This document answers one question: where does the 22x to 23x cost of encrypted
selective execution go? It does not propose a new format, and it does not
change the M3 architecture. The measurements come before any optimisation.

## Method

The app is `examples/moe_ablation`. It runs the same model, prompt, context and
timing boundary through five configurations and records the wall time and, in a
profiled build, one duration per stage. The resident dense MoE path is timed in
the same run as the reference. Package open, signature verification, key unwrap
and root verification are outside every timing window.

| Mode | Read | HMAC | AES | int8 kernel |
|---|---|---|---|---|
| `full` | yes | yes | yes | yes |
| `plain_tiled` | yes | no | no | yes |
| `auth_only` | yes | yes | no | yes |
| `crypto_nocompute` | yes | yes | yes | no |
| `read_only` | yes | no | no | no |

Every mode still reads the tile, releases it and wipes the plaintext buffer.
`read_only` is therefore read plus erasure, not a pure read. The tile
boundaries, buffers and accounting are unchanged between modes.

Only `full` is expected to reproduce the dense greedy tokens. The other modes
consume ciphertext or zeroed output, so their routing is not the model's
routing. They are timing ablations, not correctness cases. The `full` mode
produced the dense tokens in all three runs.

Two builds are used:

- The **profiled** build defines `RT_SEC_PROFILE=1`. It records an aggregate
  count, total, median, p95 and max per stage and never logs per tile.
- The **control** build defines `RT_SEC_PROFILE=0`. It runs identical work with
  no counter updates and no profiler allocation. Its wall times are the
  headline numbers.

The fixture is the synthetic M3 pair: dim 48, hidden 128, 4 layers, 2 experts,
4 layers in the layer mask, prompt "Once upon a time", 16 decoded tokens. The
`.m8` and `MOE1` pair is packed at 8 KiB and 4 KiB. Each configuration was run
three times; the tables report the median. Dense is 249.49 tok/s.

## Uninstrumented result

The control build is the performance evidence. The slowdown is against the
dense reference in the same run.

### 8 KiB tiles

| Mode | tok/s | Slowdown | Wall ms | Added over `read_only` |
|---|---:|---:|---:|---:|
| `full` | 11.27 | 22.1x | 1420 | +987 ms |
| `plain_tiled` | 36.02 | 6.9x | 444 | +11 ms |
| `auth_only` | 15.69 | 15.8x | 1020 | +586 ms |
| `crypto_nocompute` | 11.56 | 21.5x | 1384 | +951 ms |
| `read_only` | 36.93 | 6.7x | 433 | +0 ms |

### 4 KiB tiles

| Mode | tok/s | Slowdown | Wall ms | Added over `read_only` |
|---|---:|---:|---:|---:|
| `full` | 10.85 | 22.9x | 1475 | +1110 ms |
| `plain_tiled` | 42.62 | 5.8x | 375 | +11 ms |
| `auth_only` | 15.03 | 16.5x | 1065 | +700 ms |
| `crypto_nocompute` | 11.12 | 22.4x | 1439 | +1074 ms |
| `read_only` | 43.86 | 5.7x | 365 | +0 ms |

The ablation deltas give a clean split without profiler perturbation. Each
component is the difference between two control modes.

| Component | 8 KiB ms | 8 KiB share | 4 KiB ms | 4 KiB share |
|---|---:|---:|---:|---:|
| Read and wipe | 433 | 30.5% | 365 | 24.7% |
| HMAC | 586 | 41.3% | 700 | 47.4% |
| AES-CTR | 401 | 28.2% | 411 | 27.8% |
| int8 kernel | 11 | 0.8% | 11 | 0.7% |
| Crypto total | 976 | 68.7% | 1100 | 74.5% |

The component sum is within 11 ms of the full wall time. The small residual is
mode interaction, not a hidden stage.

## Stage profile

The profiled build splits the read-and-wipe block. Absolute stage times include
the instrumentation, so read the shares and the ranking here and take wall
times from the control tables.

### 8 KiB full mode

| Stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 2838 | 197 | 42 | 156 | 260 |
| hmac | 2838 | 661 | 201 | 321 | 547 |
| aes | 2838 | 366 | 94 | 233 | 320 |
| wipe | 2838 | 228 | 44 | 176 | 178 |
| matmul | 1320 | 16 | 10 | 27 | 37 |
| tile total | 1320 | 1460 | 1188 | 1467 | 1645 |
| router | 132 | 57 | 434 | 457 | 468 |
| expert | 132 | 777 | 7247 | 7323 | 7333 |
| accum | 132 | 1 | 7 | 8 | 14 |

### 4 KiB full mode

| Stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 3762 | 169 | 37 | 88 | 138 |
| hmac | 3762 | 808 | 198 | 269 | 497 |
| aes | 3762 | 383 | 92 | 156 | 250 |
| wipe | 3762 | 191 | 44 | 86 | 93 |
| matmul | 1782 | 16 | 9 | 17 | 24 |
| tile total | 1782 | 1588 | 907 | 1197 | 1396 |
| router | 132 | 57 | 432 | 452 | 460 |
| expert | 132 | 852 | 6870 | 7539 | 7565 |
| accum | 132 | 1 | 7 | 8 | 14 |

`expert` wraps the tiled expert FFN and is nested inside `tile total`. It is
not a separate additive stage. The read/wipe split is 46/54 at 8 KiB and 47/53
at 4 KiB.

The router and the output accumulation are small: about 57 ms and 1 ms over 132
route calls at either tile size.

## Findings

### 1. Authentication and decryption dominate

HMAC and AES account for 69% of the 8 KiB wall time and 75% of the 4 KiB wall
time. HMAC alone is 41% to 47%. This is the largest single stage and the first
place to look for a defensible improvement.

### 2. The int8 kernel is not the problem

The kernel is 0.7% to 0.8% of the run, and 3.5% to 4.2% of the plaintext tiled
tile time. Rewriting the SIMD or dot-product path cannot move the encrypted
case. That work stays deferred.

### 3. Plaintext tiling already costs about 6x

`plain_tiled` is 5.8x to 6.9x dense with no cryptography at all. Read and wipe
are 89% to 94% of its tile time. The wipe is not optional bookkeeping: it is
the erasure step of the confidentiality contract. Any change here has to keep
that guarantee.

### 4. Crypto cost tracks tile count, not tile bytes

The per-call medians barely move when the tile halves:

| Stage | 8 KiB median | 4 KiB median | Bytes per call |
|---|---:|---:|---:|
| HMAC | 201 us | 198 us | halved |
| AES | 94 us | 92 us | halved |

Halving the bytes per tile leaves the HMAC median within 1.5% and the AES
median within 2%. The totals then follow the number of calls: 2838 calls at
8 KiB against 3762 at 4 KiB. The 4 KiB HMAC total is 22% higher and the AES
total is 5% higher for the same plaintext bytes. This points at per-call setup,
not at the cryptographic throughput of the block.

### 5. Larger tiles amortise the fixed cost

The 8 KiB package is 3.7% faster end to end than the 4 KiB package (11.27
against 10.85 tok/s). HMAC falls 16% and AES falls 2.4%, while read and wipe
rise 19% because each tile is larger. The net is positive at 8 KiB.

This suggests a tile-size sweep as the next measurement. It does not justify
adopting 16 or 32 KiB now. Peak plaintext residency grows with the tile, and
the real trained model has different expert sizes and routing. Measure the
sweep on the real artifact before changing a default.

## Instrumentation overhead

The profiler adds one timestamp pair per event. The control build measures the
same work without it.

| Mode | 8 KiB profiled | 8 KiB control | Overhead | 4 KiB profiled | 4 KiB control | Overhead |
|---|---:|---:|---:|---:|---:|---:|
| `full` | 9.82 | 11.27 | +14.7% | 9.14 | 10.85 | +18.7% |
| `plain_tiled` | 33.95 | 36.02 | +6.1% | 39.12 | 42.62 | +8.9% |
| `auth_only` | 14.59 | 15.69 | +7.6% | 13.86 | 15.03 | +8.4% |
| `crypto_nocompute` | 9.99 | 11.56 | +15.7% | 9.29 | 11.12 | +19.7% |
| `read_only` | 34.97 | 36.93 | +5.6% | 40.45 | 43.86 | +8.4% |

The overhead is larger in modes that touch the tile more often, which is
consistent with the profiler's sample writes disturbing the tile in cache. This
is why the control build, not the profiled build, supplies the performance
numbers.

## Evidence limits

- The fixture is synthetic. It proves where time goes for this geometry, not
  for the trained 3.87M MoE model.
- A host timing is not an S3 measurement. The host probe validates the
  ablation plumbing and the profiler, not performance.
- The non-`full` modes route differently because they consume ciphertext or
  zeroed output. Their expert sizes are equal in this fixture, so the crypto
  delta is still meaningful, but their tokens are not.
- Stage totals include the instrumentation. The uninstrumented component split
  comes from the control-build deltas.
- Energy per token remains **BLOCKED**.
- These numbers are a new consistent benchmark. Do not compare them directly
  with the old M2 `550.40 tok/s` figure.

## Reproduce

Build and flash the profiled app:

```sh
bash -lc 'source /home/dhruvk/esp/esp-idf-v5.4.4/export.sh >/dev/null 2>&1 &&
  idf.py -C examples/moe_ablation -B /var/tmp/m3-ablation-build \
    -DABLATION_PROFILE=1 -p /dev/ttyACM0 flash'
```

Capture three runs with `--reset` so each capture starts at the boot log.
Build the control app with `-DABLATION_PROFILE=0` into a second build
directory and capture three more runs with the same command. For example:

```sh
tools/capture_gate.py /dev/ttyACM0 115200 \
    logs/perf/<stamp>/profiled/serial_r1.log ABLATION_DONE 180 --reset
```

Then:

```sh
tools/ablation_report.py --control logs/perf/<stamp>/noprofile \
    --json logs/perf/<stamp>/summary.json \
    --md logs/perf/<stamp>/summary.md \
    logs/perf/<stamp>/profiled
```

The capture used here is `logs/perf/20261206T062630Z/`. The raw
`serial_r*.log` files are the primary evidence. `summary.md` and `summary.json`
are derived views that name the source files.

## Next

1. Package the trained 3.87M MoE artifact under revision 2 and run it through
   this app and the M3 acceptance path. Real geometry and routing come before
   any tuning.
2. If the real run reproduces the ranking, measure a tile-size sweep on that
   artifact.
3. M4 key provisioning and device trust stay deferred. They are a different
   problem from the M1 to M3 confidentiality cost.
