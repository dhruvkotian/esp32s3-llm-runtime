# Performance attribution for encrypted selective execution

Status on 2026-12-06: stage attribution is **PASS** on the synthetic M3
fixture and on the real trained 3.87M MoE artifact. Real-artifact hardware
validation is **PASS**. Energy per token remains **BLOCKED** because no
current-sense instrument is attached.

This document answers one question: where does the cost of encrypted selective
execution go? It does not propose a new format, and it does not change the M3
architecture. The attribution in the first part was captured before any
optimisation; the performance milestone section records the changes that
followed and keeps the original numbers as the comparison point.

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
  mask `0x00000007`, the same prompt, packed at 4, 8 and 16 KiB. The
  sustained acceptance uses 64 tokens; the routing study uses six prompts and
  32 tokens each. The hashes are in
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

## Performance milestone

Status on branch `perf/m3-stage-profiling`: **PASS** for the measured
reductions, the fine-grained attribution and the 64-token regression. Energy
stays **BLOCKED**. This section is the optimisation pass. The attribution above
it was captured before any optimisation and remains the comparison point.

### Fine-grained attribution

The first step split each hot call into setup and work. Medians are per event
from three profiled captures of the real artifact, 16 greedy tokens, full mode.
Counts are 5,115 at 8 KiB and 8,745 at 4 KiB.

| Part | 8 KiB us | 4 KiB us | Note |
|---|---:|---:|---|
| HMAC total | 248 | 206 | |
| HMAC setup | 43 | 42 | 17% to 20% of HMAC |
| HMAC update | 117 | 78 | 38% to 47% |
| HMAC finish | 62 | 62 | 25% to 30% |
| HMAC free | 12 | 11 | 5% |
| AES total | 192 | 120 | |
| AES setup | 1 | 1 | about 1% |
| AES process | 182 | 111 | 93% to 95% |
| AES free | 2 | 2 | 1% to 2% |
| Payload read | 111 | 67 | PSRAM to internal copy |
| Wipe | 171 | 86 | byte-at-a-time volatile loop |

The read sub-stages separate offset seeking (`read_seek`), the byte move
(`read_call`, which includes the driver wait for a file and is the PSRAM copy
for a memory image), and the optional observer. Neither path exposes a separate
cache synchronisation call, so any storage wait sits inside `read_call`.

The fixed per-call cost was the target. HMAC setup, keyed start and teardown
were paid on every tile although the key is constant within an entry. The wipe
was the slowest part of release and dominated the read-only mode.

### Changes

1. **HMAC keyed state.** The backend precomputes the SHA-256 state after the
   ipad block and after the opad block once per entry. Each tile clones both
   states, hashes AAD and ciphertext in full, and finishes the inner and outer
   hashes. Every tile still gets a complete HMAC over AAD and ciphertext.
   `mbedtls_md_clone` is not used: it copies the digest context but not the
   HMAC opad, so a finish on the clone would use the wrong outer pad. The
   implementation clones the SHA-256 contexts directly.
2. **AES round keys.** The backend keeps the AES-256 key schedule for the
   package DEK for the life of an entry. Each tile still starts from its own
   counter with a zeroed stream block. Only the repeated key schedule is
   removed.
3. **Wipe.** The plaintext erase uses volatile 32-bit stores after aligning
   the head, then volatile bytes for the tail. Every byte is still overwritten
   and the stores stay volatile, so the erasure guarantee is unchanged.
4. **File-backed read position.** The file payload source tracks the current
   offset and skips `lseek` when the next tile is sequential. A tile reader
   opens its own descriptor so the q8 and scale streams do not force each
   other backwards through FAT. This is for the storage study; the acceptance
   path keeps ciphertext in PSRAM.
5. **Stack placement.** The model and MoE state are about 15 KiB together. The
   apps keep them in static storage rather than on the 16 KiB main-task stack
   now that each reader carries a little more state. Behaviour is unchanged.

None of these removes authentication, changes a tag, reuses a counter or skips
an erase. The fail-closed ordering is the same: read, authenticate, decrypt,
consume, wipe.

### Result

Uninstrumented control build, real artifact, 16 greedy tokens, medians over
three captures:

| Mode | 8 KiB tok/s | 8 KiB ms | 4 KiB tok/s | 4 KiB ms |
|---|---:|---:|---:|---:|
| full | 7.19 | 2227 | 6.25 | 2561 |
| plain_tiled | 23.91 | 669 | 26.12 | 613 |
| auth_only | 11.12 | 1438 | 9.58 | 1670 |
| crypto_nocompute | 7.35 | 2177 | 6.37 | 2512 |
| read_only | 25.65 | 624 | 28.20 | 567 |

| Metric | Before | After | Change |
|---|---:|---:|---:|
| 8 KiB full tok/s | 5.25 | 7.19 | +37% |
| 4 KiB full tok/s | 4.50 | 6.25 | +39% |
| 8 KiB full wall | 3050 ms | 2227 ms | -27% |
| 4 KiB full wall | 3553 ms | 2561 ms | -28% |
| 8 KiB HMAC median | 248 us | 180 us | -27% |
| 4 KiB HMAC median | 206 us | 142 us | -31% |
| 8 KiB wipe median | 171 us | 44 us | -74% |
| 4 KiB wipe median | 86 us | 22 us | -74% |
| 8 KiB AES median | 192 us | 187 us | -3% |
| 4 KiB AES median | 120 us | 117 us | -3% |

Mode rates are from the uninstrumented control build. Stage medians are from
the profiled builds before and after the change; they carry the profiler
overhead and are compared to each other, not to the control wall time.

The post-optimisation full-mode split, from the control deltas:

| Component | 8 KiB ms | 8 KiB share | 4 KiB ms | 4 KiB share |
|---|---:|---:|---:|---:|
| Read and wipe | 624 | 28.0% | 567 | 22.1% |
| HMAC | 814 | 36.6% | 1103 | 43.1% |
| AES-CTR | 739 | 33.2% | 842 | 32.9% |
| int8 kernel | 50 | 2.2% | 49 | 1.9% |

The split is constructed from control-mode deltas, so the four components sum
to the full wall time at both tile sizes. Mode differences are not perfectly
additive at the kernel level. HMAC is still the largest component, but its
absolute time fell and the fixed setup and teardown cost is gone.

### Investigated and not adopted

- **Double buffering: SKIPPED.** The tile pipeline is synchronous and
  single-threaded, and the tile is consumed immediately after authentication. A
  safe overlap needs a second authenticated plaintext buffer and a
  producer/consumer handshake that keeps the wipe order. On the production
  memory path read is 15% to 19% of the full run, and the measured kernel plus
  router is small, so the overlap cannot pay for the extra resident plaintext
  and the new failure modes. The file-backed study is storage-bound (read is
  82% to 86% of full wall before optimisation and 86% to 90% after) and could
  use readahead, but that path is not used by the acceptance app.
- **Larger contiguous AES blocks: SKIPPED.** Each tile is authenticated
  independently, and the 8 KiB tile is already one contiguous CTR transfer.
  Merging tiles would either weaken the per-tile tag or add a second
  authentication layer, so the tile stays the unit.
- **AES setup reuse: PASS.** Setup was about 1% of AES. The stage median moved
  from 192 us to 187 us at 8 KiB and from 120 us to 117 us at 4 KiB, which is
  within run-to-run variation. The key schedule is still built once per entry
  rather than once per tile.
- **File-backed read position: PASS.** Implemented for the study. The
  acceptance path still loads ciphertext into PSRAM once. The per-tile read
  there is a PSRAM copy, now about 15% to 19% of the run.

### File-backed storage study

The same artifact and the same five modes were run with `payload.bin` read from
the SD card per tile instead of held in PSRAM. This path is not used by the
acceptance app; it exists to measure the storage term. The pre-optimisation
capture has three profiled runs and the post-optimisation capture has one, with
three repetitions per mode. Full-mode rates are profiled, so compare them to
each other rather than to the control build.

| Package | Build | full tok/s | Wall ms | Read median us | Seek events | Seek total ms | Read share |
|---|---|---:|---:|---:|---:|---:|---:|
| 8 KiB | pre | 0.57 | 27993 | 5172 | 5115 | 5693 | 85.5% |
| 8 KiB | post | 0.67 | 23889 | 4511 | 3531 | 3287 | 90.1% |
| 4 KiB | pre | 0.46 | 34777 | 3339 | 8745 | 9891 | 81.7% |
| 4 KiB | post | 0.58 | 27451 | 2622 | 5400 | 4758 | 86.3% |

The sequential-position tracking removed 31% to 38% of the seek events and 42%
to 52% of the seek time. The read median fell 13% at 8 KiB and 22% at 4 KiB,
and full-mode throughput rose 18% and 26%. The remaining read call is still
17 to 18 seconds of the run, so storage remains the bound and double buffering
would only trade resident plaintext for a producer/consumer path.

### Sustained 64-token regression

The sustained run decodes 64 greedy tokens and repeats the tile-size
configurations. All three captures match the dense baseline token for token.

| Package | top | Dense tok/s | Secure tok/s | Slowdown | Distinct B | Decrypted B | Peak B | Integrated B.us | Unselected hits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 16 KiB | 1 | 31.40 | 12.71 | 2.47x | 3,538,944 | 58,693,248 | 25,216 | 36,291,407,168 | 0 |
| 16 KiB | 2 | 15.38 | 7.28 | 2.11x | 3,538,944 | 117,386,496 | 25,216 | 72,595,753,856 | 0 |
| 8 KiB | 1 | 31.40 | 11.30 | 2.78x | 3,538,944 | 63,643,968 | 16,384 | 26,703,370,144 | 0 |
| 8 KiB | 2 | 15.38 | 6.29 | 2.45x | 3,538,944 | 127,287,936 | 16,384 | 53,497,531,616 | 0 |
| 4 KiB | 1 | 31.40 | 9.70 | 3.24x | 3,538,944 | 60,357,312 | 8,192 | 16,289,829,472 | 0 |
| 4 KiB | 2 | 15.38 | 5.27 | 2.92x | 3,538,944 | 120,714,624 | 8,192 | 32,652,053,408 | 0 |

The 64-token window amortises the fixed start-up share over four times as many
tokens. The earlier 16-token 23.69 tok/s came from the ablation app, whose
window starts after encode; the acceptance window starts before encode. The two
windows are not directly comparable, so compare secure and dense inside the
same run only. The 64-token sequence still selects every expert at least once,
and every capture reports zero reads inside an unselected range and the five
fail-closed negatives.

Qualification: **PASS**. Energy per token: **BLOCKED**.

The dense rate in this capture set is 31.40 tok/s, below the 40.02 tok/s in the
previous 64-token capture, while the secure rate is unchanged. The board has no
clock or power instrumentation, so this report does not attribute the
difference. It uses only the same-run ratio, which is why the sweep below
compares tiles inside one capture rather than across sessions.

### Tile-size sweep on the trained checkpoint

The same 64-token run repeats 4, 8 and 16 KiB packages built from the trained
checkpoint. Every configuration matches the dense tokens, reads no unselected
expert range and keeps peak expert plaintext at the package tile. The table
above is the evidence; the comparison is:

| Tile | Secure top-1 tok/s | Secure top-2 tok/s | Peak expert B | Integrated top-1 B.us | Decrypted top-1 B |
|---|---:|---:|---:|---:|---:|
| 4 KiB | 9.70 | 5.27 | 8,192 | 16,289,829,472 | 60,357,312 |
| 8 KiB | 11.30 | 6.29 | 16,384 | 26,703,370,144 | 63,643,968 |
| 16 KiB | 12.71 | 7.28 | 25,216 | 36,291,407,168 | 58,693,248 |

16 KiB is 12.5% faster than 8 KiB at top-1 and 15.7% faster at top-2. Against
4 KiB it is 31.0% and 38.1% faster. The cost is a 54% higher peak and a 36%
higher integrated exposure than 8 KiB. Total decrypted bytes do not rise: 16
KiB decodes 7.8% fewer plaintext bytes than 8 KiB and 2.8% fewer than 4 KiB,
because it issues fewer tile reads for nearly the same selected rows.

The sweep does not crown a single tile size. 16 KiB is not dominated on
throughput, but it is not a free win either: the larger peak and integrated
exposure are the price of the lower tile count. 8 KiB remains the
residency-first default, 16 KiB is the latency option, and 4 KiB is the choice
when peak exposure is the binding constraint. The earlier synthetic sweep still
shows 32 KiB as dominated, so the useful range ends at 16 KiB.

### Routing coverage over six prompts

The 64-token sequence selects all eight experts, which alone cannot show
whether selective execution keeps cumulative exposure below the full expert
set. The routing study therefore runs six TinyStories-style prompts, 32 top-1
generated tokens each, through one context per package. The counters are
cumulative and monotonic, so a snapshot at a prompt boundary is the exact union
across the prompts so far. All three captures agree; the numbers below are the
8 KiB package.

| Prompt | Selected experts | Selections per expert, e0..e7 | New distinct B, generated |
|---:|---|---|---:|
| 0 | e0 to e7 | 15,12,9,9,10,18,6,17 | 253,856 |
| 1 | e0 to e7 | 9,9,11,17,10,13,7,20 | 0 |
| 2 | e0 to e7 | 9,13,9,18,10,10,9,18 | 0 |
| 3 | e0 to e7 | 9,13,8,23,11,9,8,15 | 0 |
| 4 | e0 to e7 | 18,10,7,11,12,16,6,16 | 0 |
| 5 | e0 to e7 | 14,12,7,16,13,9,9,16 | 0 |

The result is sharper than the single-prompt run. The first prompt's 17-token
prefill already selects all eight experts and exposes 3,285,088 B, or 92.8% of
the 3,538,944 B of expert plaintext. Generated token 16 reaches 100%, and the
five later prompts add no new expert plaintext at all. The 4 KiB and 16 KiB
packages behave the same way: their prefill exposes 92.2% and 93.6%, and both
reach 100% by generated token 16. Selection counts are identical across tile
sizes because routing does not depend on the tile.

For this geometry, a cumulative-exposure argument is only defensible inside
the first prompt, and really only for the first 16 forwards. After that the
union has saturated and selective execution is buying per-decision properties,
not cumulative ones: an unselected range is never read, peak plaintext stays at
one expert tile, and per-token read volume follows top-k rather than the full
expert count. The cumulative reduction would last longer with more experts,
fewer layers, narrower routing, or shorter sequences. With 8 experts and 3
layers it is gone almost immediately, and the report says so rather than
generalising from one 64-token prompt.

The top-1 study is a lower bound on a top-2 run, which touches experts faster.
Energy remains **BLOCKED**.

### Instrumentation overhead

The profiled build adds one timestamp pair per event. The control build times
the same work without it.

| Mode | 8 KiB profiled | 8 KiB control | Overhead | 4 KiB profiled | 4 KiB control | Overhead |
|---|---:|---:|---:|---:|---:|---:|
| full | 6.56 | 7.19 | +9.6% | 5.47 | 6.25 | +14.3% |
| plain_tiled | 21.81 | 23.91 | +9.6% | 22.08 | 26.12 | +18.3% |
| auth_only | 10.18 | 11.12 | +9.3% | 8.44 | 9.58 | +13.5% |
| read_only | 23.43 | 25.65 | +9.5% | 23.87 | 28.20 | +18.1% |

The control build supplies the headline numbers.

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
- The 16-token and 64-token sequences select all 8 experts, and the six-prompt
  routing study shows the cumulative union saturates during the first prompt.
  The defensible selectivity claim stays per decision: no unselected expert
  range was read in any forward pass, and peak plaintext stayed at one expert
  tile. The study does mean that cumulative expert exposure is not a durable
  advantage for this 8-expert, 3-layer geometry.
- The tile sweep spans 4, 8 and 16 KiB on the trained checkpoint. Secure rates
  were stable across sessions but the dense rate was not, so only same-run
  ratios support the slowdown column.
- The file-backed study is a storage ablation, not the acceptance path. It
  uses one profiled capture with three repetitions per mode, so read its
  ranking and the seek removal, not its absolute rate as a product number.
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
  idf.py -C examples/moe_stream_exec -B /var/tmp/m3-sweep \
    -DMOE_ACCEPT_M8=/sdcard/real/base.m8 \
    -DMOE_ACCEPT_MOE=/sdcard/real/base.moe \
    -DMOE_ACCEPT_PKG_A=/sdcard/real/pkg8k \
    -DMOE_ACCEPT_PKG_B=/sdcard/real/pkg4k \
    -DMOE_ACCEPT_PKG_C=/sdcard/real/pkg16k \
    -DMOE_ACCEPT_TILE_C=16384 \
    -DMOE_ACCEPT_TOKENS=64 \
    -DMOE_ROUTING_STUDY=1 -DMOE_STUDY_TOKENS=32 \
    -p /dev/ttyACM0 flash'
```

Build the third package with the same host tool and key-free inputs:

```sh
python3 host/make_device_package.py \
    /var/tmp/trained-moe/artifacts-final/pkg/moe39m-trained.m8 \
    /var/tmp/trained-moe/pkgs/pkg16k \
    --moe /var/tmp/trained-moe/artifacts-final/pkg/moe39m-trained.moe \
    --tile-size 16384
```

Run the same cache variables on `examples/moe_ablation` with
`-DABLATION_PROFILE=1` and `0` for the two builds. Capture with
`--reset` and the `ABLATION_DONE` marker. The real acceptance capture is
`logs/m3-real/20261206T065210Z/`; the real ablation capture is
`logs/perf/20261206T070254Z/`; the three-run sweep and routing study is
`logs/m3-sweep/20261206T115002Z/`. Summarise the logs with:

```sh
tools/m3_accept_report.py --json logs/m3-sweep/<stamp>/summary.json \
    --md logs/m3-sweep/<stamp>/summary.md logs/m3-sweep/<stamp>/serial_r*.log
tools/m3_routing_report.py --json logs/m3-sweep/<stamp>/routing.json \
    --md logs/m3-sweep/<stamp>/routing.md logs/m3-sweep/<stamp>/serial_r*.log
```

The raw `serial_r*.log` files are the primary evidence. The derived
`summary.md` and `summary.json` name their sources.

## Next

1. Extend the routing study to a model with more experts and fewer layers,
   where the cumulative union does not saturate in the first prompt.
2. M4 key provisioning, eFuse-backed trust, rollback protection and
   device-authenticated measurement are a different problem from the M1 to M3
   confidentiality cost. The design is now in
   [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md); implementation is deferred.
