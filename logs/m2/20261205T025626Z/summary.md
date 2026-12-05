# M2 hardware capture, 2026-12-05

Raw serial output: `serial_r1.log`, `serial_r2.log`, `serial_r3.log`.
Machine-readable medians: `summary.json`.

Three consecutive runs of the same binary were captured. Each value below is
the median of the three runs. The three runs agree to within about 1 percent;
the only visible spread is a small drift in the integrated-exposure figure,
which is expected because it is a time integral.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3 rev v0.2, 2 cores at 240 MHz, 8 MB octal PSRAM, 16 MB flash |
| App | `examples/stream_exec` |
| Model | `models/synthetic48-q8.m8`, 147,456 B, dim 48, hidden 128, 4 layers, vocab 512 |
| Prompt | `Once upon a time` |
| Generated | 16 greedy tokens |
| Packages | four revision 2 packages, same plaintext, tiles 4, 8, 16 and 32 KiB |
| Crypto | AES-256-CTR, HMAC-SHA256, HKDF-SHA256, RSA-3072 |

## Results

The dense baseline produced 16 tokens in 29,070 us, or 550.40 tok/s. Every
streamed package produced the same 16 tokens:

`356,272,293,415,404,295,265,272,295,423,426,410,459,363,328,432`

| Tile | tok/s | ms/token | Peak plaintext | Integrated exposure | Decrypted | Distinct | Tiles | Max residency | Mean residency |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | 12.03 | 83.136 | 6,128 B | 2.9908e9 B.us | 6,052,368 B | 135,168 B | 2,436 | 782 us | 396 us |
| 8 KiB | 13.69 | 73.029 | 10,208 B | 4.2775e9 B.us | 7,109,088 B | 135,168 B | 1,806 | 859 us | 454 us |
| 16 KiB | 14.51 | 68.899 | 18,416 B | 5.7278e9 B.us | 8,045,712 B | 135,168 B | 1,428 | 976 us | 525 us |
| 32 KiB | 13.56 | 73.743 | 26,624 B | 9.0442e9 B.us | 10,235,904 B | 135,168 B | 1,260 | 1,136 us | 624 us |

Integrated exposure is the sum over tiles of plaintext bytes times the
residency window, in byte-microseconds. The window starts immediately before
decryption, after the tag passes, and ends immediately before the wipe.

## DMA and in-place AES-CTR

The largest contiguous internal DMA block was 262,144 B before the probe and
258,048 B after it. All four tile sizes allocated as one 16-byte aligned
internal block and survived an in-place AES-256-CTR encrypt/decrypt round trip.

## Qualification

| Test | Status |
|---|---|
| DMA probe, 4/8/16/32 KiB in-place CTR | PASS |
| Streamed greedy tokens match dense, 4/8/16/32 KiB | PASS |
| Tampered ciphertext rejected before execution | PASS |
| Energy per token | BLOCKED, no current-sense instrument |

## Interpretation

The 16 KiB tile is the throughput maximum at 14.51 tok/s. The 4 KiB tile has
the smallest peak residency (6,128 B) and the smallest integrated exposure, at
about half the integrated exposure of 16 KiB, but it does the most tile
operations (2,436 against 1,428) and runs at 12.03 tok/s. The 32 KiB tile is
dominated: it has the largest peak and integrated exposure and lower throughput
than 16 KiB, because each 32 KiB tile is held for longer and the sparse
token-embedding gather decrypts far more unused rows.

The decrypted-byte count grows with tile size even though the distinct model
bytes stay at 135,168 B. That is the cost of coarse tiles on sparse access:
the token-embedding gather decrypts a whole tile to read one row.

A separate build of the same design measured about 9 percent higher streaming
throughput in an earlier session while the dense baseline stayed flat. The
difference tracks the PSRAM-bound streaming path, not the SRAM-bound dense
path, so it is most likely PSRAM timing state. Comparisons should be made
within one capture, as the table above does.
