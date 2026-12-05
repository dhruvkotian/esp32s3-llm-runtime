# M3 hardware capture, 2026-12-05

Raw serial output: `serial_r1.log`, `serial_r2.log`, `serial_r3.log`.
Machine-readable medians: `summary.json`.

Three consecutive runs of the same binary were captured. Each value below is
the median of the three runs. The runs agree to within about 0.1 percent.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3 rev v0.2, 2 cores at 240 MHz, 8 MB octal PSRAM, 16 MB flash |
| App | `examples/moe_stream_exec`, version `p4.3-runtime-baseline-m3-3-ga1a` |
| Source commit | `a1aa8c9` on top of the M3 runtime baseline `p4.3-runtime-baseline-m3` |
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

## Results

| Package | top-k | tok/s | ms/token | Expert ciphertext | Expert decrypted | Expert distinct | Expert peak | Expert integrated | Selectivity reads | Unselected hits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 10.28 | 97.313 | 6,000,192 B | 5,957,952 B | 157,184 B | 10,208 B | 2.8565e9 B.us | 82 | 0 |
| 4 KiB | 1 | 9.61 | 104.074 | 5,124,768 B | 5,065,632 B | 157,184 B | 6,128 B | 1.8509e9 B.us | 110 | 0 |
| 8 KiB | 2 | 6.93 | 144.298 | 12,000,384 B | 11,915,904 B | 157,184 B | 10,208 B | 5.6834e9 B.us | 82 | 0 |
| 4 KiB | 2 | 6.44 | 155.311 | 10,249,536 B | 10,131,264 B | 157,184 B | 6,128 B | 3.6838e9 B.us | 110 | 0 |

`Expert distinct` is the unique expert plaintext ever exposed. It is 157,184 B
in every case, which is the sum of both experts' full plaintext. That is
expected because the 16-token run routes to both experts at different layers.
It is not the peak: the peak is one q8 tile plus one scale tile at a time,
10,208 B for 8 KiB and 6,128 B for 4 KiB.

`Expert peak` is below the host gate's bound of `2 * tile_size + tile_size / 4`:
10,240 B for 8 KiB and 5,120 B for 4 KiB. The join buffer is not resident
unless a q8 tile crosses a scale-tile boundary.

The top-2 rows show `unselected_experts = 0` because the fixture has exactly
two experts and top-2 selects both. The selectivity proof is the separate
forced top-1 pass: expert 0 is pinned, expert 1 is unselected, and the read
observer sees 82 reads (8 KiB) or 110 reads (4 KiB) with zero reads inside
expert 1's six payload ranges.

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
| Five fail-closed negative cases | PASS |
| Energy per token | BLOCKED, no current-sense instrument |

## Interpretation

The secure selective path runs on the S3 with the real mbedTLS backend and
reproduces the dense MoE tokens at top-1 and top-2. The expert plaintext peak
tracks the package tile size, not the expert size: 10,208 B at 8 KiB and
6,128 B at 4 KiB, against 157,184 B of distinct expert plaintext exposed over
the whole run. Normal inference reads only the routed expert, and the forced
top-1 guard finds no read in the unselected expert's ranges.

The 4 KiB package decrypts fewer expert bytes (5.06 MB against 5.96 MB at
top-1) and has a smaller peak, but runs slower (9.61 against 10.28 tok/s)
because it performs more tile fetches. The 8 KiB package is the throughput
choice; the 4 KiB package is the residency choice. Top-2 roughly doubles the
expert bytes and the integrated exposure and costs about a third of the
throughput, which is the expected price of selecting both experts.

## Evidence limits

- The fixtures are synthetic. This capture validates the authenticated
  directory, selection logic, tile execution, the q8/scale join and the
  negative-test coverage on the S3. It does not establish real MoE quality or
  real checkpoint compatibility.
- The RSA-3072 keys are development keys on the SD card, not production
  provisioning. Production key storage and eFuse anchoring are M4.
- The timing is an S3 measurement for this synthetic model. It is not a
  performance claim for a trained checkpoint.
- Energy per token is not measured. See `docs/ENERGY.md`.
- Real MoE support remains **BLOCKED** until the trained 3.87M checkpoint and
  its `MOE1` sidecar exist and pass this same hardware run.
