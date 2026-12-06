# Encrypted MoE Expert Streaming (M3)

Status: **PASS** for synthetic M3 validation on 2026-12-05, on the host and on
the ESP32-S3. **PASS** for real-artifact hardware validation on 2026-12-06 with
the trained 3.87M checkpoint: the pair packed and reconstructed under revision
2, and the secure path reproduced the dense tokens at 8 KiB and 4 KiB, top-1
and top-2. Energy per token remains **BLOCKED** by the missing current-sense
instrument.

This document records the M3 design and evidence. M3 takes the M2 authenticated
tile executor and adds selective decryption of sparse mixture-of-experts (MoE)
experts. It does not change the package wire format. The M1c and M2 baselines
and their tags are preserved.

The threat model and claims are in
[`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md). The format is in
[`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md). The M2 executor is in
[`docs/BOUNDED-TILE-EXECUTION.md`](BOUNDED-TILE-EXECUTION.md). The sidecar
contract is in [`docs/MOE.md`](MOE.md).

## Question

M2 proved that a dense model can run with one authenticated weight tile in
plaintext at a time. A sparse MoE model has more weights than a dense model of
the same active width, but only a few experts run per token. M3 answers four
questions:

1. Can the authenticated package act as the expert directory, so the device
   knows which experts exist, where their weights are and how they are shaped
   without trusting an unsigned sidecar?
2. Can inference authenticate the selected experts and decrypt only those,
   while proving that unselected experts are never read into plaintext?
3. Can one expert run at a time through the existing int8 kernels, with the
   router-weighted outputs accumulated in the same arithmetic the dense MoE
   path uses?
4. What does selectivity cost in encrypted bytes, decrypted bytes, peak
   plaintext residency and throughput, measured rather than estimated?

## Assumption check: is the package already an expert directory?

M3 starts from the M1b finding that the package already carries every `MOE1`
region as a signed entry. The assumption was checked against
[`docs/MODEL-ARTIFACT-INVENTORY.md`](MODEL-ARTIFACT-INVENTORY.md) and
`tools/model_artifact.py` before any code was written.

The signed manifest contains, for every expert `e` and region `t` in 1 to 6:

- `kind = EXPERT`
- `artifact_id = MOE1`
- `expert_id = e`
- `tensor_id = t` (1 w1q, 2 w1s, 3 w2q, 4 w2s, 5 w3q, 6 w3s)
- `rows`, `cols`, `row_stride`, `tile_count` and `plaintext_bytes`
- the ordered tile tags folded into an entry root

The router is a separate signed entry with `kind = ROUTER`,
`artifact_id = MOE1`, `tensor_id = 0xFFF4`, `rows = layers * experts`,
`cols = dim` and `row_stride = dim * 4`.

The `MOE1` header is a signed `RAW` entry with `artifact_id = MOE1` and
`tensor_id = 0xFFF0`. It carries the sidecar version, the layer mask and the
expert-block layout. The header is small (4 KiB) and is the only sidecar byte
range M3 reconstructs outside the expert path.

Conclusion: the signed manifest plus the authenticated `MOE1` header is
sufficient as the expert directory. No package format revision is required for
M3. The six expert entries per expert and the router entry are already the
selective-verification unit. M3 does not add a group root, a new entry kind or a
new AAD field. A group root remains an option if the six-root check proves
awkward on a larger checkpoint, but it is not needed for the synthetic layout.

The one field the manifest does not carry is the sidecar layer mask. M3 reads it
from the authenticated `MOE1` header, exactly as the dense loader reads the
`.m8` header. A tampered mask fails the header entry tag before it is used.

## Authenticated expert directory

`rt_sec_moe_open()` builds a directory view from the parsed package. It does not
decrypt expert weights. For every declared expert it records:

- the six entry indices, keyed by `expert_id` and `tensor_id`
- the expected geometry for each region
- the expert block layout offsets from the authenticated `MOE1` header
- the router entry index and its geometry
- the resolved layer mask

The geometry rules match `tools/model_artifact.py:moe_region_geometry()`:

| Region | `tensor_id` | `rows` | `cols` | `row_stride` | `quant` |
|---|---|---|---|---|---|
| w1q | 1 | `layers * hidden` | `dim` | `align(dim, 16)` | int8 |
| w1s | 2 | `layers * hidden` | 1 | 4 | fp32 |
| w2q | 3 | `layers * dim` | `hidden` | `align(hidden, 16)` | int8 |
| w2s | 4 | `layers * dim` | 1 | 4 | fp32 |
| w3q | 5 | `layers * hidden` | `dim` | `align(dim, 16)` | int8 |
| w3s | 6 | `layers * hidden` | 1 | 4 | fp32 |

A missing expert, a duplicate expert, a region with the wrong kind, quant or
geometry, a router that does not match `layers * experts` by `dim`, or an
expert count outside 1 to 8 is rejected with `RT_SEC_ERR_FORMAT` before any
forward pass runs.

The package root check at model open already authenticates every entry root and
every tile tag without decrypting anything. M3 relies on that check for the
directory, then relies on the per-tile tag for every expert tile it decrypts.
The AAD binds each tile to its `artifact_id`, `expert_id`, `tensor_id` and tile
index, so a tile cannot be moved from one expert to another and still verify.

## Selective execution

The M3 hook runs inside `llm_forward_int8()` through the existing
`llm_t.moe_ffn` callback. It is installed by `rt_sec_moe_open()` and removed by
`rt_sec_moe_close()`. The dense backbone, attention, embeddings and norms stay
on the M2 streaming path. Only the FFN is replaced.

Order for one layer:

1. Compute the router logits for the layer from the authenticated router entry.
   The dot product is the same sequential float32 sum the dense MoE path uses.
2. Select `top_k` experts with the deterministic rule in
   [`docs/MOE.md`](MOE.md): descending score, then ascending expert id. Gates
   are a softmax over the selected logits only.
3. Zero the output and, for each selected expert in selection order:
   a. Save the backbone `w1`, `w2` and `w3` views.
   b. Point them at that expert's authenticated q8 and scale sources.
   c. Run the existing `llm_ffn_int8()` for the layer.
   d. Add `gate * expert_output` to the accumulator.
   e. Restore the backbone views.
4. Release every tile. A tile that fails its tag sets `stream_error`, which the
   hook turns into `moe_error`. The forward pass returns before the KV position
   is committed and the failed expert output is not consumed.

Only the selected experts are decrypted. Unselected experts are never opened
for reading, never fetched and never decrypted during inference. The open-time
package root check reads their ciphertext tags to prove completeness, but it
releases no plaintext. M3 measures the difference and the host gate asserts it.

One expert runs at a time. The q8 tile, the scale tile and the optional joined
scale rows of one expert are the only expert plaintext resident at once. The
router entry is read one layer at a time and released before the FFN starts.

The claim is per routing decision, not a cumulative-confidentiality claim:

- No unselected expert payload is read during a routing decision.
- Simultaneous expert plaintext stays at one tile set: q8, scale and joined
  scale rows.
- Only the selected experts' weights are decrypted for that decision.

`expert_distinct_bytes` is a diagnostic, not a promise. It is cumulative and
will reach the full expert set once every expert has been routed at least once.
The six-prompt routing study in
[`PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md) shows that for the
8-expert, 3-layer checkpoint this happens during the first prompt's prefill, so
no long-term cumulative confidentiality should be claimed for that geometry.

The secure path does not reuse the core `moe.c` staging code. It keeps the
package entry indices and the tile sources, so there is no sidecar arena, no
hot set and no PSRAM copy of an expert. The deterministic selection rule is
implemented once in the secure path and compared against the core MoE path in
the host gate.

## q8/scale tile boundary fix

M2 had a known limitation. A q8 entry uses `row_stride` bytes per row, so a
tile holds `tile_size / row_stride` rows. A scale entry uses 4 bytes per row, so
a tile holds `tile_size / 4` scale rows. The two counts need not divide. When a
q8 tile starts near a scale-tile boundary, its scale rows can span two scale
tiles. M2 returned `RT_SEC_ERR_BOUNDS` in that case.

M3 fixes the loader, not the wire format:

- Fast path: when the q8 tile's scale rows fit in the fetched scale tile, the
  source returns a pointer into that tile, exactly as M2 did.
- Straddle path: when the rows cross a scale-tile boundary, the source fetches
  each overlapping scale tile, copies the needed rows into a shared
  `scale_join` buffer, releases the scale tiles and returns the joined rows.
  The joined rows are counted as plaintext residency and wiped on release.

The shared `scale_join` holds at most one q8 tile of scales. Its size is
`max(q8 rows per tile) * 4` bytes, computed from the package at open. The wire
format stays revision 2. The fix is loader-side and applies to dense backbone
matrices and expert matrices alike.

## Measurements

The M3 counters are measured, not modelled. They are split into backbone
exposure (M2, unchanged) and expert exposure (M3, isolated):

| Counter | Meaning |
|---|---|
| `route_calls` | layer calls that ran the secure MoE hook |
| `selected_experts` | selected experts summed over layer calls |
| `unselected_experts` | `(experts - k)` summed over layer calls |
| `distinct_selected` | unique expert ids selected at least once |
| `distinct_unselected` | `experts - distinct_selected` |
| `route_count[e]` | selections per expert |
| `expert_ciphertext_bytes` | ciphertext and tag bytes read for selected experts |
| `expert_decrypted_bytes` | plaintext bytes produced for selected experts, repeats included |
| `expert_distinct_bytes` | unique expert plaintext bytes ever exposed |
| `expert_peak_bytes` | largest simultaneous expert plaintext footprint |
| `expert_integrated_byte_us` | sum over expert tiles of bytes times residency time |
| `router_ciphertext_bytes` | ciphertext and tag bytes read for the router |
| `router_decrypted_bytes` | plaintext bytes produced for the router |
| `inference_us` | wall time inside the hook |
| `tokens` | forward passes measured by the caller |

Throughput is the caller's token count divided by the caller's wall time. It is
reported with the same caveat as M2: the host number is not an S3 number.

### Synthetic host evidence

`./host/check_m3.sh` runs the real secure loader and int8 engine with the
deterministic test-only crypto backend. It is labelled synthetic M3 validation.
Two fixtures are used: a small pair (dim 48, hidden 128, 4 layers, 2 experts)
and a wide pair (dim 48, hidden 520, 4 layers, 2 experts) whose w1/w3 rows are
taller than one 8 KiB scale tile, so the q8/scale join runs.

Representative 8 KiB results on the host:

| Fixture | Straddles | Route calls | Selected | Unselected | Distinct selected | Expert ciphertext | Expert plaintext | Expert distinct | Expert peak | Host tok/s |
|---|---|---|---|---|---|---|---|---|---|---|
| small | 0 | 40 | 40 | 40 | 2 | 181,824 B | 180,544 B | 78,592 B | 10,208 B | 106.9 |
| wide | 20 | 40 | 40 | 40 | 2 | 668,048 B | 664,848 B | 318,464 B | 16,352 B | 34.2 |

The counts are for the selectivity scenario with expert 0 pinned for one
forward. `distinct selected` is one expert's full plaintext, which shows that
only the pinned expert was exposed. The peak is one q8 tile plus one scale
tile, bounded by the tile size. The gate asserts that no read offset falls
inside an unselected expert's payload range and that the wide fixture actually
crosses a scale-tile boundary. It also compares the selective path against the
resident dense MoE path at top-1 and top-2 and requires bit-identical logits
and greedy tokens.

These numbers are a host measurement. They do not validate ESP32-S3 execution,
and they are not an energy measurement.

### Synthetic hardware evidence

`examples/moe_stream_exec` is the device counterpart. It uses the real
mbedTLS backend, real RSA-3072 packages and the real ESP32-S3 engine. It is
labelled synthetic M3 hardware validation. Three runs were captured at
`logs/m3/20261205T140125Z/` on 2026-12-05 from commit `17d365a` on top of the
frozen runtime baseline `p4.3-runtime-baseline-m3`. The app version is
`p4.3-runtime-baseline-m3-5-g17d`.

The fixture is the small pair: dim 48, hidden 128, 4 layers, 2 experts, 4
layers in the layer mask. The `.m8` and `MOE1` pair is packed at 8 KiB and
4 KiB. The secure path produced the same 16 greedy tokens as the resident
dense MoE path in all four cases: 8 KiB and 4 KiB at top-1 and top-2.

#### Same-run dense reference

The dense reference and the secure path were timed over the same encode,
prefill and decode span in the same run, with model open excluded from both.

| Case | Dense tok/s | Secure tok/s | Dense / secure |
|---|---:|---:|---:|
| top-1, 8 KiB | 245.55 | 10.98 | 22.4x |
| top-1, 4 KiB | 245.55 | 10.51 | 23.4x |
| top-2, 8 KiB | 142.08 | 7.38 | 19.3x |
| top-2, 4 KiB | 142.08 | 7.02 | 20.2x |

On this synthetic model, encrypted selective execution costs about 19x to 23x
the resident dense path. That is the cost of authenticating and decrypting
tiles and running the kernel from internal buffers instead of resident PSRAM
weights. It is a same-run ratio, not a claim about the trained checkpoint.

#### Expert selection and distinct bytes

`expert_distinct_bytes` is the sum of unique expert plaintext bytes ever
exposed across the run, deduplicated per entry tile. It is cumulative, not
simultaneous residency. It is not a per-expert footprint.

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
between top-1 and top-2 is repeat traffic and residency time, not the set of
expert bytes ever exposed.

`expert_peak_bytes` is the simultaneous figure: one q8 tile plus one scale
tile, 10,208 B at 8 KiB and 6,128 B at 4 KiB. The gap between 157,184 B of
cumulative distinct bytes and 10,208 B of peak is the selectivity claim.

The separate forced top-1 pass pins expert 0, so expert 1 is never selected.
The read observer sees 82 payload reads at 8 KiB and 110 at 4 KiB, with zero
reads inside expert 1's six payload ranges.

#### Expert-only and total system residency

The loader has separate backbone, expert and router plaintext exposure
counters. They share buffers, so the table reports the components and a
conservative sum.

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

The conservative bound is resident header, tokenizer and norms plus the
backbone, expert and router peaks plus the expert scratch. It assumes every
component peaks at once. The q8 and scale buffers are shared between the
backbone and expert sources, and the router runs before the experts in the
same layer, so the true simultaneous peak is lower. The bound is reported
because the counters do not record a single combined high-water mark.

The verify buffer holds ciphertext plus tag during open-time verification and
router plaintext during routing. The AES and HMAC working state and the tag
are transient stack values and are wiped. The q8 and scale buffers hold the
decrypted tile for one kernel step. `scale_join` is accounted in the source
exposure when it is live.

These counters cover model plaintext released by the secure loader. They do
not cover the engine's own working set: activations, KV cache and logits. That
working set is the same as the dense path and is outside the loader's exposure
accounting.

#### Full results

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
reconstructed once at open and are reported as resident plaintext.

Total decrypted tile bytes are the sum of the expert, backbone and router
classes. Resident plaintext is 9,448 B once at open and is not repeated per
token.

| Package | top-k | Expert decrypted | Backbone decrypted | Router decrypted | Total decrypted tiles |
|---|---:|---:|---:|---:|---:|
| 8 KiB | 1 | 5,957,952 B | 4,577,364 B | 202,752 B | 10,738,068 B |
| 4 KiB | 1 | 5,065,632 B | 3,674,748 B | 202,752 B | 8,943,132 B |
| 8 KiB | 2 | 11,915,904 B | 4,577,364 B | 202,752 B | 16,696,020 B |
| 4 KiB | 2 | 10,131,264 B | 3,674,748 B | 202,752 B | 14,008,764 B |

The five negative cases pass on the device with the real crypto backend:
selected-expert tampering and expert-ID substitution fail tile authentication,
directory modification fails the publisher signature, a truncated payload
fails bounds parsing, and invalid routing calls are rejected.

These numbers are an S3 measurement for the synthetic fixture. They do not
establish real MoE quality, real checkpoint compatibility or production key
provisioning, and they are not an energy measurement. Absolute throughput
varies between sessions; the dense/secure ratio within one capture is the
stable comparison. The raw serial logs, `summary.json` and `summary.md` are in
[`logs/m3/20261205T140125Z/`](../logs/m3/20261205T140125Z/).

### Stage attribution

The M2/M3 slowdown was attributed before any optimisation. On the real trained
artifact, HMAC is 37% to 46% of the full-mode wall time, AES-CTR is 26% to 27%,
read and wipe are 28% to 36%, and the int8 kernel is about 1.5%. The synthetic
fixture gives the same ranking at 41% to 47% HMAC, 28% AES, 25% to 31% read and
wipe, and under 1% kernel.

The end-to-end multiplier is not the same. The synthetic fixture is 22x dense,
while the real artifact is 4.5x to 5.8x. The crypto share is similar, so the
difference is the larger non-crypto baseline of the real model. The synthetic
22x must not be quoted as a product slowdown.

The synthetic per-call medians barely moved when the tile halved, but that
fixture is not tile-limited. On the real artifact, halving the tile lowers the
HMAC median from 248 to 208 us and the AES median from 198 to 126 us while the
call count rises from 5115 to 8745, so the totals rise. Both the call count and
the bytes per call matter on real expert sizes. The full method, control-build
overhead measurement and limits are in
[`PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md).

## Negative tests

The host gate constructs each failure without a private key and requires a
closed failure:

1. Selected-expert tampering: flip a ciphertext byte in a selected expert's
   tile. The tile tag fails and the forward returns an error before the kernel
   consumes the tile.
2. Expert-ID substitution: move ciphertext from one expert to another. The AAD
   binds `expert_id`, so the tag fails.
3. Directory modification: change an entry field in the manifest. The publisher
   signature fails before the DEK is unwrapped.
4. Truncated expert payload: shorten the payload. Parsing or the first tile read
   fails closed.
5. Invalid routing: a `top_k` below 1 or above the expert count is rejected; a
   router entry with the wrong geometry is rejected at open.

The gate also asserts the positive selectivity property: after a forward pass,
no read offset falls inside the payload range of an expert that was not
selected, and `expert_decrypted_bytes` covers only selected experts.

## Evidence limits

These distinctions belong in the paper and in the repository documentation:

- The original M3 fixtures are synthetic. They establish the authenticated
  directory, selection logic, tile execution, the straddle fix and negative-test
  coverage. They do not establish real checkpoint compatibility. The separate
  real-artifact run supplies that evidence for one trained checkpoint.
- RSA-2048 fixtures validate development behaviour only. The production
  publisher profile remains RSA-3072.
- Host decryption does not validate ESP32-S3 hardware execution. The real
  artifact acceptance run on the reference board is the hardware evidence.
- A valid manifest signature proves publisher authorisation and package
  integrity. It does not prove that the device executed the model correctly.
- Selective decryption is not cryptographic isolation. All experts share the
  package DEK under the current design. The defensible claim is narrower:
  normal inference does not decrypt unselected experts and does not hold all
  expert weights in plaintext at once. A compromise of the running device can
  still reach any expert the package authorises.
- Energy per token is **BLOCKED** until a current-sense instrument exists.

## Real MoE status

The trained 3.87M MoE pair is available to this run outside the repository. It
is dim 64, hidden 736, 3 layers, 8 heads, 4 KV heads, vocabulary 259, context
512, 8 experts and layer mask `0x00000007`. The `.m8` is 512,000 B with SHA-256
`f192fbfbecb1577caf6d757ad11ca304a92443d1a249d50d8dc7f8519a8a5e4d`. The
`MOE1` sidecar is 3,549,184 B with SHA-256
`fd13cda6851680c3fcb54b5b9e3ecb2e00ab8b6988ddcc1affbf03137d2100da`. The pair
is not committed to this repository.

Real-artifact hardware validation is **PASS**. The pair packs and reconstructs
byte for byte under revision 2, the authenticated directory matches the real
`MOE1` schema, and the secure selective path ran on the reference board. Three
captures produced the same 16 greedy tokens as the resident dense path at top-1
and top-2, at 8 KiB and 4 KiB.

All eight experts were selected at least once over the 16-token sequence, so
the cumulative diagnostic reached the full 3,538,944 B set. That is exactly why
the claim is stated per decision and not as a long-term cumulative bound. The
read observer still saw zero hits inside an unselected expert range, and peak
expert plaintext stayed at one tile: 16,384 B at 8 KiB and 8,192 B at 4 KiB.
The five negative cases failed closed on the real package. A later six-prompt
study confirmed that the cumulative union saturates during the first prompt;
see [`PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md).

Throughput including tokenizer encode: secure 4.91 tok/s at 8 KiB top-1 and
4.10 at 4 KiB top-1, against 23.69 dense. Top-2 is 2.73 and 2.22 against 12.16.
The control ablation, which excludes encode, is 5.25 and 4.50 tok/s. The two
boundaries are reported separately in
[`PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md).

This PASS covers execution equivalence, selectivity and fail-closed behaviour.
It does not establish model quality: the tokens matching the dense path means
the secure path executes the same model, not that the model is good. Energy per
token remains **BLOCKED**. The run record is
[`logs/m3-real/20261206T065210Z/`](../logs/m3-real/20261206T065210Z/).

## Freeze and next milestone

M3 is frozen at tag `p4.3-runtime-baseline-m3` (commit `cbc6fd8`, runtime lock
`8dc8cec`, 55 files, version 0.6.3). The tag is the qualified M3 runtime. A
change to a locked source is a new baseline revision, not an edit to this one.

The format stays revision 2. M3 did not add a group root, a new entry kind, a
new AAD field or per-expert envelopes. Per-expert envelopes are deferred and
would require a later format revision. They are not part of M3 and must not be
added under this freeze.

The stage profiler and the `*_open_ex` ablation APIs are a measurement-only
revision of the runtime. They compile out unless `RT_SEC_PROFILE` is defined
and do not change the default path. Their sources are recorded under the
baseline tag `p4.3-runtime-baseline-m3-attr2`. The qualified M3 tag
`p4.3-runtime-baseline-m3` and its lock remain the M3 qualification; the new
tag exists so the attribution and real-artifact builds are reproducible.

Real-artifact hardware validation is complete and recorded above. The later
tile sweep and the six-prompt routing study are in
[`docs/PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md). The sweep
covers 4, 8 and 16 KiB on the trained checkpoint, and the routing study shows
that the cumulative expert union saturates during the first prompt for this
8-expert, 3-layer geometry. That is why the selectivity claim is per decision,
not a long-term cumulative-confidentiality claim.

M4 production provisioning is a separate design milestone. It covers
eFuse-backed device roots, package key delivery, the anchored model version
floor, the provisioning lifecycle and a device-signed measurement report. The
design is frozen in [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md) and no
provisioning code is implemented yet. The M1 to M3 evidence does not satisfy
M4, and host or fixture evidence does not substitute for device trust. Energy
per token remains **BLOCKED** until a current-sense instrument exists.
