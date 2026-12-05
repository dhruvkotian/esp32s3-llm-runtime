# Bounded Tile Execution (M2)

Status: **PASS** for the M2 baseline on 2026-12-05. Energy per token is
**BLOCKED** by the missing current-sense instrument.

This document records the M2 design and evidence. M2 takes the M1c loader,
which reconstructed a whole artifact into PSRAM, and runs the existing int8
engine with one authenticated weight tile resident at a time. The package
format is unchanged from revision 2. The M1c baseline and its tag are
preserved; M2 is a separate revision.

The threat model and the claims are in
[`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md). The format is in
[`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md). The M1c loader is in
[`docs/CONFIDENTIAL-LOADER.md`](CONFIDENTIAL-LOADER.md).

## Question

M1c proved that a package can be authenticated and reconstructed exactly. It
did not bound how much model plaintext exists at once: the full model was
resident before inference started. M2 answers three questions:

1. Can the engine consume weights directly from authenticated tiles without a
   full plaintext copy?
2. How small can simultaneous plaintext residency be made?
3. What do the smaller tiles cost in throughput, memory and integrated
   plaintext exposure?

The primary result is the exposure versus performance curve, not a single
throughput number.

## Design

The engine is unchanged. M2 adds a seam at the point where `mm_q_pre()` reads
weight rows, plus a package-backed producer behind that seam.

| Piece | Files | Responsibility |
| --- | --- | --- |
| Tile source seam | `src/core/rt_tile_source.h` | Borrow rows from a producer until `release()` |
| Row-tiled matmul | `src/core/rt_tile_matmul.c/.h` | Same MAC loop as `mm_q_pre()`, rows from a source |
| Authenticated tile reader | `src/secure/rt_sec_stream.c/.h` | Read, authenticate, decrypt in place, account exposure, wipe |
| qmat source | `src/secure/rt_sec_stream.c` | Pair one int8 entry and one fp32 scale entry as a `qmat_t` source |
| Streaming model | `src/secure/rt_sec_model.c/.h` | Open a package, reconstruct the small regions, wire the weight sources |
| DMA probe | `src/secure/rt_sec_dma.c/.h` | Measure contiguous internal DMA memory and in-place AES-CTR |
| DMA allocation flag | `src/platform/rt_platform.h/.c` | `RT_MEM_DMA` maps to `MALLOC_CAP_DMA` |

### qmat source seam

`qmat_t` gains one optional field, `const rt_tile_source_t *source`. The dense
path leaves it `NULL` and is unchanged. When it is set:

- `mm_q_pre()` calls `rt_tile_matmul()`, which fetches the tile that covers the
  requested row window, runs the existing `llm_mm_s8_generic()` on it, and
  releases it before fetching the next tile.
- The token-embedding gather calls `qmat_row()`, which copies one row out of a
  tile, then releases the tile. No tile pointer escapes the call.
- The logits matmul and every per-layer matmul use the same path, because they
  all go through `mm_q()` and `mm_q_pre()`.

The arithmetic is the same function the dense path uses, so a tile and a
resident matrix produce bit-identical output for the same bytes.

### Authenticated tile reader

`rt_sec_tile_reader_fetch()` performs the fixed order:

1. Read the ciphertext and its 32-byte tag.
2. Build the canonical AAD for the entry and tile index.
3. Compute HMAC-SHA256 and compare it with the tag in constant time.
4. Only after the tag passes, start the exposure window and decrypt in place.
5. Return a view of the tile.
6. `release()` accounts the residency window and wipes the tile.

A tag failure wipes the buffer and returns `RT_SEC_ERR_TAG`. Nothing is
decrypted. A short read, a bounds error or a meta mismatch wipes and returns
before decryption.

The reader keeps a sequential cursor, so walking tiles in order does not
re-walk the record chain from tile zero for every fetch. Random access, such
as a token-embedding row, recomputes the offset.

### qmat source

`rt_sec_qmat_source_open()` pairs the int8 entry and the fp32 scale entry for
one tensor. It opens one tile reader for each. Because the scale row stride is
4 bytes and every int8 row stride is a multiple of 16, a q8 tile always fits
inside one scale tile. The source exposes the q8 rows and the matching scale
rows to `rt_tile_matmul()`.

One q8 buffer and one scale buffer are shared by all matrices. Execution is
sequential, so only one source has a resident tile at a time. This is the
physical footprint that the peak exposure measures.

### Streaming model open

`rt_sec_model_open()` runs in this order:

1. Parse the manifest and verify the publisher signature.
2. Unwrap the DEK and derive the encryption and MAC keys.
3. Verify every tile tag and entry root, fold the entry roots into the package
   root, and compare it with the signed value. This reads all ciphertext but
   decrypts nothing.
4. Reconstruct only the small non-weight regions: the 4 KiB header, the
   tokenizer and the fp32 RMS norms.
5. Initialize the engine from the header geometry.
6. Open one qmat source per weight matrix.
7. Parse the embedded tokenizer.

The package root pass is the completeness check. It proves the whole package
is intact before the first token runs, including entries the model may not
touch in a short generation. It costs one full ciphertext pass at open time.

### Failure semantics

`llm_t` gains `stream_error`. If a tile cannot be authenticated or fetched,
`rt_tile_matmul()` returns before consuming it and `mm_q_pre()` records the
error and zeroes that output window. The forward pass continues with zeros,
but `forward_impl()` refuses to commit the KV position and returns an error.
The caller never observes logits from a pass that consumed a failed tile.

`rt_sec_model_forward()` returns the loader's specific error (tag, root or
bounds) rather than collapsing every streaming failure into one engine code.

## Security properties

| Property | Mechanism |
| --- | --- |
| No key before signature | Signature check precedes DEK unwrap and HKDF |
| No decrypt before tag | HMAC is checked in constant time before AES-CTR |
| No execution before completeness | Package root is checked over every entry before inference |
| No plaintext after failure | Buffer is wiped on every failure path; destination is not touched |
| Bounded residency | At most one q8 tile and one scale tile per matrix are resident |
| Wipe on release | `release()` zeroes the tile before the next fetch |
| Keys wiped on close | `rt_sec_model_close()` wipes the derived keys |

### What M2 does not claim

- The payload is resident in PSRAM in this acceptance build. M2 bounds
  plaintext residency, not ciphertext residency. Streaming the payload from SD
  is a separate change.
- The DMA probe proves that 16-byte aligned, DMA-capable internal blocks exist
  and that AES-256-CTR works in place on them. It does not prove DMA
  double-buffering or overlap. The data path stages ciphertext with the CPU.
- Double buffering is not implemented. The measured peak is one q8 tile plus
  one scale tile.
- The exposure counters describe logical plaintext residency. They do not
  model cache lines, speculative reads or physical DRAM retention.
- The test model is small and dense. Sparse MoE expert streaming is M3; the
  synthetic result is in [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md). Real MoE
  support remains **BLOCKED** until the trained checkpoint and its `MOE1`
  sidecar exist.
- The q8 and scale tiles are paired by row. M2 required a q8 tile to fall
  inside one scale tile and returned a bounds error otherwise. M3 fixed this
  in the loader without changing the wire format: when the rows cross a
  scale-tile boundary, the source joins the needed scale rows into a shared
  `scale_join` buffer, counts its residency and wipes it on release. The dense
  and expert paths both use the fix. See
  [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md).
- Energy per token is not measured. See the status section.
- PEM keys on the SD card are acceptance credentials, not production
  provisioning. Production provisioning is M4.

## Exposure metrics

The counters are in `rt_sec_exposure_t`:

| Field | Meaning |
| --- | --- |
| `peak_bytes` | Largest simultaneous plaintext footprint |
| `integrated_byte_us` | Sum over tiles of plaintext bytes times the residency window |
| `decrypted_bytes` | Every plaintext byte produced, including repeats |
| `distinct_bytes` | Unique model bytes ever decrypted |
| `total_residency_us` | Sum of every tile residency window |
| `max_residency_us` | Longest single tile residency window |
| `tiles` | Number of decrypt operations |
| `resident_bytes` | Current plaintext footprint |

The residency window starts immediately before decryption, after the tag
passes, and ends immediately before the wipe. It therefore includes the
decryption time, during which plaintext is being produced, and the kernel time,
during which the kernel reads it.

`peak_bytes` is the physical footprint bound. `integrated_byte_us` is the
exposure cost. `decrypted_bytes` grows with tile size when a sparse access
pattern decrypts unused rows. `distinct_bytes` is the model size actually
touched.

## Verification

### Host gate

`host/check_stream.sh`, run by `make check-stream-loader`:

- Builds revision 2 packages over the committed synthetic model at 4, 8, 16
  and 32 KiB with the deterministic test-only crypto backend.
- Checks `rt_tile_matmul()` against `llm_mm_s8_generic()` for tile-aligned and
  tile-unaligned windows, including a window that starts and ends mid-tile.
- Runs the DMA probe at all four sizes.
- Compares streamed greedy tokens with the resident dense model.
- Flips a ciphertext byte and checks rejection before execution.
- Checks that peak residency does not exceed two tile buffers and that the
  exposure counters are internally consistent.

Result: `PASS 45 checks, 0 failure(s)` at each tile size.

### Device acceptance

`examples/stream_exec` on the ESP32-S3, with four RSA-3072 packages installed
on SD, one per tile size. The app:

1. Measures the largest contiguous internal DMA block and validates in-place
   AES-256-CTR at 4, 8, 16 and 32 KiB.
2. Loads the unencrypted model, records the baseline greedy tokens and times
   the dense run.
3. Opens each package, runs the same 16-token greedy generation with streamed
   weights, compares the tokens and reports exposure, timing and heap.
4. Corrupts one ciphertext byte and checks that the package is rejected before
   execution.

Capture: `logs/m2/20261205T025626Z/`. Three consecutive runs were captured and
the table reports the median. Result: `PASS 0 failure(s)`.

Dense baseline: 16 tokens in 29,070 us, 550.40 tok/s.

| Tile | tok/s | ms/token | Peak plaintext | Integrated exposure | Decrypted | Distinct |
|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | 12.03 | 83.136 | 6,128 B | 2.9908e9 B.us | 6,052,368 B | 135,168 B |
| 8 KiB | 13.69 | 73.029 | 10,208 B | 4.2775e9 B.us | 7,109,088 B | 135,168 B |
| 16 KiB | 14.51 | 68.899 | 18,416 B | 5.7278e9 B.us | 8,045,712 B | 135,168 B |
| 32 KiB | 13.56 | 73.743 | 26,624 B | 9.0442e9 B.us | 10,235,904 B | 135,168 B |

All four produced the same 16 tokens as the dense baseline:

`356,272,293,415,404,295,265,272,295,423,426,410,459,363,328,432`

DMA: the largest contiguous internal DMA block was 262,144 B before the probe
and 258,048 B after it. Every tile size allocated as one 16-byte aligned
internal block and survived an in-place CTR round trip.

## Interpretation

The curve has a clear knee:

- 4 KiB minimizes peak residency (6,128 B) and integrated exposure, but pays
  the most tile operations (2,436) and the lowest throughput (12.03 tok/s).
- 16 KiB maximizes throughput (14.51 tok/s), at about twice the integrated
  exposure of 4 KiB.
- 8 KiB is the practical compromise: 10,208 B peak, 4.2775e9 B.us integrated
  exposure and 13.69 tok/s, within 6 percent of the 16 KiB throughput.
- 32 KiB is dominated: higher peak, higher integrated exposure and lower
  throughput than 16 KiB.

The decrypted-byte count rises with tile size even though the distinct bytes
stay fixed at 135,168 B. The token-embedding gather decrypts a whole tile to
read one row, so coarse tiles waste more plaintext on the same sparse access.
This is a real cost that a peak-only metric would hide.

Streaming is about 38 to 46 times slower than the dense resident path on this
model. The cost is per-tile HMAC, AES-CTR, PSRAM traffic and the loss of the
dense int8 slab. This is the price of bounded residency, and it is the number
M2 exists to quantify.

## Reproduce

Host:

```sh
make -C host check-stream-loader
```

Device:

```sh
# Build four packages, one per tile size.
for t in 4096 8192 16384 32768; do
  python3 host/make_device_package.py models/synthetic48-q8.m8 \
      /var/tmp/stream_pkgs/$t --tile-size $t
done

# Install each directory to /sdcard/stream4k, stream8k, stream16k, stream32k
# with tools/sd_install.py, then build and flash the app.
. $IDF_PATH/export.sh
idf.py -B /var/tmp/stream_exec_build -C examples/stream_exec build
idf.py -B /var/tmp/stream_exec_build -C examples/stream_exec \
    -p /dev/ttyACM0 flash monitor
```

## Limitations

- Energy per token is **BLOCKED**: the board has no current-sense instrument.
  The timing windows are recorded; a meter at the 5 V input or 3.3 V rail would
  complete the energy column, as described in [`docs/ENERGY.md`](ENERGY.md).
- The payload is PSRAM resident. SD-backed streaming would add I/O latency and
  a different exposure profile.
- Double buffering, DMA overlap and asynchronous AES are not implemented or
  measured. The peak is one q8 tile plus one scale tile.
- The test model is dense and small. The MoE expert path is M3; the synthetic
  selective result is in [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md), and real
  MoE support stays **BLOCKED** until the trained checkpoint exists.
- The q8/scale boundary limitation is fixed in M3 with the shared `scale_join`
  buffer. The wire format is unchanged. The wide dense fixture in
  `host/check_stream.sh` exercises the join path.
- The NVS version floor still has the snapshot-replay limitation recorded in
  the threat model. M2 does not change it.
