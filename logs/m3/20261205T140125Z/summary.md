# M3 hardware capture, 2026-12-05

Raw serial output: `serial_r1.log`, `serial_r2.log`, `serial_r3.log`.
Machine-readable medians: `summary.json`.

Three consecutive runs of the same binary were captured. Each value below is
the median of the three runs. The runs agree to within about 0.1 percent.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3 rev v0.2, 2 cores at 240 MHz, 8 MB octal PSRAM, 16 MB flash |
| App | `examples/moe_stream_exec`, version `p4.3-runtime-baseline-m3-5-g17d` |
| Source commit | `17d365a` on top of the M3 runtime baseline `p4.3-runtime-baseline-m3` |
| Model | synthetic `.m8`, 131,464 B, dim 48, hidden 128, 4 layers, vocab 259 |
| Sidecar | synthetic `MOE1`, 162,816 B, 4 layers, 2 experts, layer mask 0x0f |
| Prompt | `Once upon a time` |
| Generated | 16 greedy tokens |
| Packages | revision 2, tiles 8 KiB and 4 KiB, real RSA-3072 and mbedTLS |
| Crypto | AES-256-CTR, HMAC-SHA256, HKDF-SHA256, RSA-3072 |

Model hashes:

- `.m8` `f0bdc963feec8947243bab2678dd201a45fe2d532f199c6291834095ed536be6`
- `MOE1` `97ebc7f45648cc342b2ca7ed76dc5c189b480ab934d88c22405297f4d66eab01`
- 8 KiB payload `840f9d0115d479b61d1bd0b99ee909d180c81b97b92b5e34216b154169899c23`
- 4 KiB payload `e48470d1bc5cf14b27f7ff2bc0057a09733c0fc39848c008953ac3f64d11f78d`

## Reference tokens

The resident dense MoE path produced the same 16 tokens in every run.

Top-1:

`8,11,13,10,10,10,10,10,10,10,10,10,10,11,11,11`

Top-2:

`8,8,8,13,10,10,1,11,6,11,11,6,11,11,11,11`

The secure selective path produced the same tokens for both packages at both
top-k settings. The `PASS` lines for those four cases are in each serial log.

## Same-run performance reference

The resident dense reference and the secure path were timed over the same
encode, prefill and decode span in the same run. The dense reference loads the
model and sidecar before the timer starts, as the secure path does, so the
comparison is the forward work rather than the open cost.

| Case | Dense tok/s | Secure tok/s | Dense / secure |
|---|---:|---:|---:|
| top-1, 8 KiB | 245.55 | 10.98 | 22.4x |
| top-1, 4 KiB | 245.55 | 10.51 | 23.4x |
| top-2, 8 KiB | 142.08 | 7.38 | 19.3x |
| top-2, 4 KiB | 142.08 | 7.02 | 20.2x |

The dense numbers are the median of the three runs: 65,159 us for top-1 and
112,611 us for top-2. On this synthetic model, encrypted selective execution
costs about 19x to 23x the resident dense path. That is the price of
authenticating and decrypting tiles and running the kernel from internal
buffers instead of resident PSRAM weights. It is a same-run ratio for this
fixture, not a claim about a trained checkpoint.

## Expert selection and distinct-byte accounting

`expert_distinct_bytes` is the sum of unique expert plaintext bytes ever
exposed across the whole run. It is deduplicated per entry tile, so a tile
fetched twice is counted once. It is cumulative, not simultaneous residency.

The counter is not per-expert footprint and it is not the peak. It is the
union of the entry tiles that were decrypted at least once. Each expert's six
entries total 78,592 B, so both experts together total 157,184 B.

| Case | Expert 0 calls | Expert 1 calls | Distinct selected | Expert 0 plaintext | Expert 1 plaintext | Selected full | Distinct |
|---|---:|---:|---:|---:|---:|---:|---:|
| top-1, 8 KiB | 75 | 57 | 2 | 78,592 B | 78,592 B | 157,184 B | 157,184 B |
| top-1, 4 KiB | 75 | 57 | 2 | 78,592 B | 78,592 B | 157,184 B | 157,184 B |
| top-2, 8 KiB | 132 | 132 | 2 | 78,592 B | 78,592 B | 157,184 B | 157,184 B |
| top-2, 4 KiB | 132 | 132 | 2 | 78,592 B | 78,592 B | 157,184 B | 157,184 B |

Top-1 selects one expert per layer per forward. Over 132 route calls it picked
expert 0 75 times and expert 1 57 times, so both experts were selected at
different layers and tokens and both full plaintexts were touched. Top-2
selects both experts on every call, so each has 132 calls. The aggregate
unique bytes are therefore the same 157,184 B in both cases. The difference
between top-1 and top-2 is the repeat traffic and the residency time, not the
set of expert bytes ever exposed.

`expert_peak_bytes` is the simultaneous figure: one q8 tile plus one scale
tile, 10,208 B at 8 KiB and 6,128 B at 4 KiB. The gap between 157,184 B of
cumulative distinct bytes and 10,208 B of peak is the selectivity claim.

The separate forced top-1 pass pins expert 0, so expert 1 is never selected.
The read observer sees 82 payload reads at 8 KiB and 110 at 4 KiB, with zero
reads inside expert 1's six payload ranges.

| Package | Forced top-1 reads | Unselected hits |
|---|---:|---:|
| 8 KiB | 82 | 0 |
| 4 KiB | 110 | 0 |

## Residency accounting

The loader has three separate plaintext exposure counters: backbone, expert
and router. They do not overlap in time in the common path, but they share
buffers, so the table reports the components and a conservative sum.

| Component | 8 KiB | 4 KiB |
|---|---:|---:|
| Expert-only peak | 10,208 B | 6,128 B |
| Backbone peak | 9,196 B | 5,116 B |
| Router peak | 1,536 B | 1,536 B |
| Resident header | 4,096 B | 4,096 B |
| Resident tokenizer | 3,624 B | 3,624 B |
| Resident norms | 1,728 B | 1,728 B |
| Expert scratch (dim floats) | 192 B | 192 B |
| Conservative loader plaintext bound | 30,580 B | 22,420 B |

Buffer capacities:

| Buffer | 8 KiB | 4 KiB | Contents |
|---|---:|---:|---|
| q8 tile | 8,224 B | 4,128 B | decrypted q8 tile plus tag space |
| scale tile | 8,224 B | 4,128 B | decrypted fp32 scale tile plus tag space |
| verify | 8,224 B | 4,128 B | ciphertext plus tag during verification; router plaintext during routing |
| scale join | 680 B | 340 B | joined fp32 scale rows when a q8 tile crosses a scale tile |
| expert scratch | 192 B | 192 B | one expert output, dim floats |

The conservative bound is:

```
resident header + tokenizer + norms
+ backbone peak + expert peak + router peak + expert scratch
```

It assumes every component peaks at once. The q8 and scale buffers are shared
between the backbone and expert sources, and the router runs before the
experts in the same layer, so the true simultaneous peak is lower. The bound
is reported because the counters do not record a single combined high-water
mark.

The verify buffer holds ciphertext plus tag during open-time verification and
holds router plaintext during routing. The AES and HMAC working state and the
tag are transient stack values and are wiped. The q8 and scale buffers hold
the decrypted tile for the duration of one kernel step. `scale_join` is
accounted in the source exposure when it is live.

These counters cover model plaintext released by the secure loader. They do
not cover the engine's own working set: activations, KV cache and logits. That
working set is the same as the dense path and is outside the loader's
exposure accounting.

## Full results

| Package | top-k | tok/s | ms/token | Expert ciphertext | Expert decrypted | Expert distinct | Expert peak | Expert integrated |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 10.98 | 91.048 | 6,000,192 B | 5,957,952 B | 157,184 B | 10,208 B | 2.6198e9 B.us |
| 4 KiB | 1 | 10.51 | 95.171 | 5,124,768 B | 5,065,632 B | 157,184 B | 6,128 B | 1.6559e9 B.us |
| 8 KiB | 2 | 7.38 | 135.526 | 12,000,384 B | 11,915,904 B | 157,184 B | 10,208 B | 5.2060e9 B.us |
| 4 KiB | 2 | 7.02 | 142.446 | 10,249,536 B | 10,131,264 B | 157,184 B | 6,128 B | 3.3005e9 B.us |

Backbone and router exposure for the same runs:

| Package | top-k | Backbone cipher | Backbone decrypted | Backbone distinct | Backbone peak | Backbone integrated | Router cipher | Router decrypted | Router distinct | Router peak | Router integrated |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 4,621,716 B | 4,577,364 B | 43,420 B | 9,196 B | 1.9223e9 B.us | 206,976 B | 202,752 B | 1,536 B | 1,536 B | 1.7627e7 B.us |
| 4 KiB | 1 | 3,731,772 B | 3,674,748 B | 43,420 B | 5,116 B | 1.2330e9 B.us | 206,976 B | 202,752 B | 1,536 B | 1,536 B | 1.7383e7 B.us |
| 8 KiB | 2 | 4,621,716 B | 4,577,364 B | 43,420 B | 9,196 B | 1.9314e9 B.us | 206,976 B | 202,752 B | 1,536 B | 1,536 B | 1.7240e7 B.us |
| 4 KiB | 2 | 3,731,772 B | 3,674,748 B | 43,420 B | 5,116 B | 1.2428e9 B.us | 206,976 B | 202,752 B | 1,536 B | 1,536 B | 1.7100e7 B.us |

The backbone counters include the dense weight tiles streamed for the shared
backbone. They exclude the header, tokenizer and norms, which are
reconstructed once at open and are reported as resident plaintext above.

Total decrypted tile bytes are the sum of the expert, backbone and router
classes. Resident plaintext is 9,448 B once at open and is not repeated per
token.

| Package | top-k | Expert decrypted | Backbone decrypted | Router decrypted | Total decrypted tiles |
|---|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 5,957,952 B | 4,577,364 B | 202,752 B | 10,738,068 B |
| 4 KiB | 1 | 5,065,632 B | 3,674,748 B | 202,752 B | 8,943,132 B |
| 8 KiB | 2 | 11,915,904 B | 4,577,364 B | 202,752 B | 16,696,020 B |
| 4 KiB | 2 | 10,131,264 B | 3,674,748 B | 202,752 B | 14,008,764 B |

## Negative tests

Each case fails closed on the device with the real crypto backend.

| Test | Status | Observed |
|---|---|---|
| Selected-expert tampering | PASS | tile authentication failed |
| Expert-ID substitution | PASS | tile authentication failed |
| Directory modification | PASS | publisher signature failed |
| Truncated payload | PASS | field out of bounds |
| Invalid routing | PASS | top-k 0, top-k above experts, force out of range and a second bind rejected |

## Qualification

| Test | Status |
|---|---|
| Secure top-1 tokens match dense, 8 KiB and 4 KiB | PASS |
| Secure top-2 tokens match dense, 8 KiB and 4 KiB | PASS |
| Unselected expert ranges not read during inference | PASS |
| Bounded expert plaintext residency | PASS |
| Same-run dense performance reference | PASS |
| Five fail-closed negative cases | PASS |
| Energy per token | BLOCKED, no current-sense instrument |

## Interpretation

The secure selective path runs on the S3 with the real mbedTLS backend and
reproduces the dense MoE tokens at top-1 and top-2. Expert plaintext residency
tracks the package tile size, not the expert size: 10,208 B at 8 KiB and
6,128 B at 4 KiB, against 157,184 B of cumulative distinct expert plaintext.
Top-1 and top-2 expose the same 157,184 B over the run because both experts
are selected somewhere in the 16 tokens; top-2 does more repeat work and holds
the tiles longer, which is why its decrypted bytes and integrated exposure are
about twice top-1 and its throughput is about a third lower.

The 4 KiB package decrypts fewer expert bytes and has a smaller peak, but runs
slower than 8 KiB because it performs more tile fetches. The 8 KiB package is
the throughput choice; the 4 KiB package is the residency choice.

The same-run dense reference quantifies the cost: about 22x at top-1 and about
20x at top-2 on this synthetic model. That ratio is the target for future
optimisation, not a result for the trained artifact.

## Evidence limits

- The fixtures are synthetic. This capture validates the authenticated
  directory, selection logic, tile execution, the q8/scale join and the
  negative-test coverage on the S3. It does not establish real MoE quality or
  real checkpoint compatibility.
- The RSA-3072 keys are development keys on the SD card, not production
  provisioning. Production key storage and eFuse anchoring are M4.
- The timing is an S3 measurement for this synthetic model. Absolute numbers
  vary between sessions; the dense/secure ratio within one capture is the
  stable comparison.
- The loader counters do not include the engine's activations, KV cache or
  logits. Those are the same as the dense path.
- Energy per token is not measured. See `docs/ENERGY.md`.
- Real MoE support remains **BLOCKED** until the trained 3.87M checkpoint and
  its `MOE1` sidecar exist and pass this same hardware run.
