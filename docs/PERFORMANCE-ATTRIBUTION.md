# Performance attribution for encrypted selective execution

Status on 2026-12-06: stage attribution is **PASS** on the synthetic M3
fixture and on the real trained 3.87M MoE artifact. Real-artifact hardware
validation is **PASS**. Energy per token remains **BLOCKED** because no
current-sense instrument is attached.

This document answers one question: where does the cost of encrypted selective
execution go? It does not propose a new format, and it does not change the M3
architecture. The measurements came before any optimisation.

## Method

The ablation app is `examples/moe_ablation`. It runs the same model, prompt,
context and timing boundary through five configurations and records the wall
time and, in a profiled build, one duration per stage. The resident dense MoE
path is timed in the same run as the reference. Package open, signature
verification, key unwrap and root verification are outside every timing window.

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
produced the dense tokens in every run.

Two builds are used:

- The **profiled** build defines `RT_SEC_PROFILE=1`. It records an aggregate
  count, total, median, p95 and max per stage and never logs per tile. The
  sample array is 32,768 entries per stage, so the real artifact does not
  overflow it.
- The **control** build defines `RT_SEC_PROFILE=0`. It runs identical work with
  no counter updates and no profiler allocation. Its wall times are the
  headline numbers.

Two fixtures are used:

- The synthetic M3 pair: dim 48, hidden 128, 4 layers, 2 experts, layer mask
  `0x0f`, prompt "Once upon a time", 16 decoded tokens, packed at 8 KiB and
  4 KiB.
- The trained 3.87M MoE pair: dim 64, hidden 736, 3 layers, 8 experts, layer
  mask `0x00000007`, the same prompt and token count, packed at 8 KiB and
  4 KiB. The hashes are in
  [`ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md).

Each configuration was run three times; the tables report the median.

### Two timing boundaries

There are two apps and they answer two different questions. Do not mix their
throughputs.

- `examples/moe_ablation` excludes tokenizer encode from its window. All five
  modes share that boundary, so its slowdown ratio and stage shares are the
  attribution result.
- `examples/moe_stream_exec` includes tokenizer encode in its window, matching
  the dense baseline it validates against. Its throughput is the acceptance
  result.

Both report the dense reference from the same run. The synthetic and real
attribution numbers are a new consistent benchmark. Do not compare them with
the old M2 `550.40 tok/s` figure.

## Real trained artifact

### Acceptance

`examples/moe_stream_exec` loaded the real `.m8` and `MOE1` pair through the
resident dense path, then through revision 2 packages at 8 KiB and 4 KiB. It
required the same 16 greedy tokens at top-1 and top-2, observed every read, and
repeated the five negative cases. All three captures passed.

| Package | top | Dense tok/s | Secure tok/s | Slowdown | Peak expert B | Unselected hits |
|---|---:|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 23.69 | 4.91 | 4.82x | 16,384 | 0 |
| 8 KiB | 2 | 12.16 | 2.73 | 4.45x | 16,384 | 0 |
| 4 KiB | 1 | 23.69 | 4.10 | 5.78x | 8,192 | 0 |
| 4 KiB | 2 | 12.16 | 2.22 | 5.48x | 8,192 | 0 |

Every run reported 99 route calls. Top-1 selected 99 experts and left 693
unselected; top-2 selected 198 and left 594. The read observer saw zero hits
inside an unselected expert range: 152 reads at 8 KiB and 262 at 4 KiB.

The 16-token sequence selected all 8 experts at least once, so
`distinct_expert_bytes` reached 3,538,944 B, the full expert set. That is a
property of this prompt length, not a loss of selectivity. Peak expert
plaintext stayed at one tile and no unselected range was read.

The five negatives failed closed on the real package: selected-expert
tampering, expert-ID substitution, directory modification, truncated payload
and invalid routing. Qualification is **PASS**. Energy is **BLOCKED**.

### Ablation and stage shares

The control build excludes tokenizer encode, like every ablation mode.

| Mode | 8 KiB tok/s | 8 KiB slowdown | 8 KiB wall ms | 4 KiB tok/s | 4 KiB slowdown | 4 KiB wall ms |
|---|---:|---:|---:|---:|---:|---:|
| `full` | 5.25 | 4.5x | 3050 | 4.50 | 5.3x | 3553 |
| `plain_tiled` | 13.98 | 1.7x | 1144 | 15.33 | 1.5x | 1044 |
| `auth_only` | 7.19 | 3.3x | 2224 | 6.12 | 3.9x | 2616 |
| `crypto_nocompute` | 5.35 | 4.4x | 2991 | 4.58 | 5.2x | 3495 |
| `read_only` | 14.56 | 1.6x | 1099 | 16.02 | 1.5x | 999 |

The component split is the difference between two control modes. It is not
perturbed by the profiler.

| Component | 8 KiB ms | 8 KiB share | 4 KiB ms | 4 KiB share |
|---|---:|---:|---:|---:|
| Read and wipe | 1099 | 36.0% | 999 | 28.1% |
| HMAC | 1125 | 36.9% | 1617 | 45.5% |
| AES-CTR | 826 | 27.1% | 937 | 26.4% |
| int8 kernel | 45 | 1.5% | 45 | 1.3% |
| Crypto total | 1906 | 62.5% | 2509 | 70.6% |

The sum is within one kernel slice of the full wall time because mode
differences are not perfectly additive. The ranking is stable: crypto is 63%
to 71% of the real full-mode run, HMAC is the largest single component, and the
int8 kernel is about 1.5%.

### Real stage profile

The profiled build splits the read-and-wipe block. Absolute stage times include
the instrumentation, so read the shares and the ranking here and take wall
times from the control tables.

#### 8 KiB full mode

| Stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 444 | 114 | 149 | 245 |
| hmac | 5115 | 1218 | 248 | 294 | 545 |
| aes | 5115 | 835 | 198 | 218 | 321 |
| wipe | 5115 | 639 | 171 | 177 | 179 |
| matmul | 2475 | 52 | 19 | 30 | 35 |
| tile total | 2475 | 3212 | 1430 | 1630 | 1748 |
| router | 99 | 71 | 715 | 737 | 750 |
| expert | 99 | 2706 | 26901 | 29624 | 29660 |
| accum | 99 | 1 | 7 | 8 | 12 |

#### 4 KiB full mode

| Stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 420 | 67 | 83 | 145 |
| hmac | 8745 | 1812 | 208 | 232 | 502 |
| aes | 8745 | 986 | 126 | 142 | 250 |
| wipe | 8745 | 585 | 86 | 88 | 93 |
| matmul | 4290 | 54 | 15 | 16 | 29 |
| tile total | 4290 | 3983 | 1013 | 1099 | 1389 |
| router | 99 | 54 | 580 | 611 | 623 |
| expert | 99 | 3511 | 35492 | 36345 | 36402 |
| accum | 99 | 1 | 7 | 8 | 12 |

`expert` wraps the tiled expert FFN and is nested inside `tile total`. It is
not a separate additive stage. Time outside tile fetch, router and
accumulation is 116 ms at 8 KiB and 112 ms at 4 KiB.

## Synthetic fixture

### Uninstrumented result

The synthetic control build is the comparison for the smaller geometry.

| Mode | 8 KiB tok/s | 8 KiB slowdown | 8 KiB wall ms | 4 KiB tok/s | 4 KiB slowdown | 4 KiB wall ms |
|---|---:|---:|---:|---:|---:|---:|
| `full` | 11.27 | 22.1x | 1420 | 10.85 | 22.9x | 1475 |
| `plain_tiled` | 36.02 | 6.9x | 444 | 42.62 | 5.8x | 375 |
| `auth_only` | 15.69 | 15.8x | 1020 | 15.03 | 16.5x | 1065 |
| `crypto_nocompute` | 11.56 | 21.5x | 1384 | 11.12 | 22.4x | 1439 |
| `read_only` | 36.93 | 6.7x | 433 | 43.86 | 5.7x | 365 |

| Component | 8 KiB ms | 8 KiB share | 4 KiB ms | 4 KiB share |
|---|---:|---:|---:|---:|
| Read and wipe | 433 | 30.5% | 365 | 24.7% |
| HMAC | 586 | 41.3% | 700 | 47.4% |
| AES-CTR | 401 | 28.2% | 411 | 27.8% |
| int8 kernel | 11 | 0.8% | 11 | 0.7% |
| Crypto total | 976 | 68.7% | 1100 | 74.5% |

### Synthetic stage profile

| Stage | 8 KiB count | 8 KiB total ms | 8 KiB median us | 4 KiB count | 4 KiB total ms | 4 KiB median us |
|---|---:|---:|---:|---:|---:|---:|
| read | 2838 | 197 | 42 | 3762 | 169 | 37 |
| hmac | 2838 | 661 | 201 | 3762 | 808 | 198 |
| aes | 2838 | 366 | 94 | 3762 | 383 | 92 |
| wipe | 2838 | 228 | 44 | 3762 | 191 | 44 |
| matmul | 1320 | 16 | 10 | 1782 | 16 | 9 |
| tile total | 1320 | 1460 | 1188 | 1782 | 1588 | 907 |
| router | 132 | 57 | 434 | 132 | 57 | 432 |
| expert | 132 | 777 | 7247 | 132 | 852 | 6870 |
| accum | 132 | 1 | 7 | 132 | 1 | 7 |

## Findings

### 1. Authentication and decryption dominate both geometries

HMAC and AES account for 63% to 71% of the real full-mode wall time and 69% to
75% of the synthetic run. HMAC alone is 37% to 46% on the real artifact and
41% to 47% on the synthetic fixture. It is the largest single stage and the
first place to look for a defensible improvement.

### 2. The int8 kernel is not the problem

The kernel is 1.3% to 1.6% of the real run and 0.7% to 0.8% of the synthetic
run. Rewriting the SIMD or dot-product path cannot move the encrypted case.
That work stays deferred.

### 3. The multiplier depends on the model's compute

The synthetic fixture is 22x dense. The real artifact is 4.5x to 5.8x. The
crypto share is similar in both, so the difference is the non-crypto baseline:
dim 64 and hidden 736 give the real model far more work per token than the
synthetic fixture. The synthetic 22x is not a product slowdown and must not be
quoted as one. This is the main reason the real artifact had to be measured.

### 4. Crypto cost is a call-count and per-call-bytes trade

On the synthetic fixture the per-call medians barely moved when the tile
halved: HMAC 201 to 198 us, AES 94 to 92 us. That fixture is not tile-limited;
its small entries fit in either tile, so the call count rose only 1.33x.

The real artifact behaves differently. Halving the tile lowers the HMAC median
from 248 to 208 us and the AES median from 198 to 126 us, but the call count
rises from 5115 to 8745. The totals therefore rise: HMAC 1218 to 1812 ms and
AES 835 to 986 ms. The earlier synthetic claim that cost tracks calls and not
bytes does not generalise. On real expert sizes both the number of calls and
the bytes per call matter.

### 5. Larger tiles help more on the real model

The real 8 KiB package is 17% faster end to end than the 4 KiB package in the
control build (5.25 against 4.50 tok/s). The synthetic advantage was 3.7%.
The larger tile amortises setup and reduces the call count on the larger real
entries. This supports a tile-size sweep on the real artifact before changing a
default. It does not justify 16 or 32 KiB now: peak plaintext residency grows
with the tile.

### 6. Plaintext tiling is already close to dense on the real model

`plain_tiled` is 1.5x to 1.7x dense on the real artifact, against 5.8x to 6.9x
on the synthetic fixture. Read and wipe are 83% to 90% of the real plaintext
tile time. The wipe is the erasure step of the confidentiality contract, not
optional bookkeeping. Any change here has to keep that guarantee.

## Instrumentation overhead

The profiler adds one timestamp pair per event. The control build measures the
same work without it. The real numbers show the same direction as the synthetic
ones, but the absolute overhead is larger because the real run has more events.

| Fixture | Mode | 8 KiB profiled | 8 KiB control | Overhead | 4 KiB profiled | 4 KiB control | Overhead |
|---|---|---:|---:|---:|---:|---:|---:|
| real | `full` | 4.71 | 5.25 | +11.5% | 3.86 | 4.50 | +16.8% |
| real | `plain_tiled` | 13.41 | 13.98 | +4.3% | 14.16 | 15.33 | +8.2% |
| real | `auth_only` | 6.77 | 7.19 | +6.3% | 5.69 | 6.12 | +7.6% |
| synthetic | `full` | 9.82 | 11.27 | +14.7% | 9.14 | 10.85 | +18.7% |
| synthetic | `plain_tiled` | 33.95 | 36.02 | +6.1% | 39.12 | 42.62 | +8.9% |
| synthetic | `auth_only` | 14.59 | 15.69 | +7.6% | 13.86 | 15.03 | +8.4% |

The control build, not the profiled build, supplies the performance numbers.

## Evidence limits

- The acceptance run validates token equivalence, selectivity and fail-closed
  behaviour. It does not establish model quality. The tokens matching the dense
  path means the secure path executes the same model, not that the model is
  good.
- The 16-token sequence happens to select all 8 experts. The defensible
  selectivity claim is per decision: no unselected expert range was read in any
  forward pass, and peak plaintext stayed at one expert tile. It is not a claim
  that no expert is ever exposed over a longer sequence.
- A host timing is not an S3 measurement. The host probe validates the
  ablation plumbing and the profiler only.
- The non-`full` modes route differently because they consume ciphertext or
  zeroed output. Their timings are ablations, not model behaviour.
- Stage totals include the instrumentation. The uninstrumented component split
  comes from the control-build deltas.
- The trained pair is not committed to this repository. The acceptance log
  records its hashes.
- Energy per token remains **BLOCKED**.
- RSA-3072 here validates package plumbing and device execution. It does not
  provide production key provisioning or eFuse-backed trust. M4 stays
  deferred.

## Reproduce

### Synthetic

Build and flash the profiled app:

```sh
bash -lc 'source /home/dhruvk/esp/esp-idf-v5.4.4/export.sh >/dev/null 2>&1 &&
  idf.py -C examples/moe_ablation -B /var/tmp/m3-ablation-build \
    -DABLATION_PROFILE=1 -p /dev/ttyACM0 flash'
```

Capture three runs with `--reset` so each capture starts at the boot log. Build
the control app with `-DABLATION_PROFILE=0` into a second build directory and
capture three more runs with the same command:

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

The synthetic capture is `logs/perf/20261206T062630Z/`.

### Real trained artifact

Install the pair and the two packages under a directory such as
`/sdcard/real`, then pass the paths to both apps:

```sh
bash -lc 'source /home/dhruvk/esp/esp-idf-v5.4.4/export.sh >/dev/null 2>&1 &&
  idf.py -C examples/moe_stream_exec -B /var/tmp/m3-real-accept \
    -DMOE_ACCEPT_M8=/sdcard/real/base.m8 \
    -DMOE_ACCEPT_MOE=/sdcard/real/base.moe \
    -DMOE_ACCEPT_PKG_A=/sdcard/real/pkg8k \
    -DMOE_ACCEPT_PKG_B=/sdcard/real/pkg4k -p /dev/ttyACM0 flash'
```

Run the same cache variables on `examples/moe_ablation` with
`-DABLATION_PROFILE=1` and `0` for the two builds. Capture with
`--reset` and the `ABLATION_DONE` marker. The real acceptance capture is
`logs/m3-real/20261206T065210Z/`; the real ablation capture is
`logs/perf/20261206T070254Z/`. Summarise the acceptance logs with:

```sh
tools/m3_accept_report.py --json logs/m3-real/<stamp>/summary.json \
    --md logs/m3-real/<stamp>/summary.md logs/m3-real/<stamp>/serial_r*.log
```

The raw `serial_r*.log` files are the primary evidence. The derived
`summary.md` and `summary.json` name their sources.

## Next

1. Measure a tile-size sweep on the real artifact. The 8 KiB advantage is
   larger there than on the synthetic fixture, but peak residency and package
   entries both change.
2. Re-run the real acceptance with a longer sequence that does not select every
   expert, so `distinct_expert_bytes` demonstrates selectivity over time as well
   as per decision.
3. M4 key provisioning, eFuse-backed trust, rollback protection and
   device-authenticated measurement stay deferred. They are a different problem
   from the M1 to M3 confidentiality cost.
