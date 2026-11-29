# MoE sidecar contract

This is the contract for the `MOE1` sidecar that `bindMoe()` attaches to a
loaded `.m8` model. It covers the file layout, the routing and gate semantics,
per-layer enablement, integrity, and the statistics the runtime reports.

The sidecar is a synthetic prototype, not a trained MoE. It supplies
alternative FFN parameter sets; attention, embeddings and norms stay with the
backbone model. Quality and routing-quality claims are explicitly out of scope.

## What the sidecar contains

A sidecar is a 4 KiB header followed by a payload. All integers are
little-endian. Offsets in the header are relative to the payload, except
`header_bytes` and `file_bytes`.

| Offset | Type | Field | Meaning |
|---:|---|---|---|
| 0 | char[4] | magic | `MOE1` |
| 4 | u16 | version | 1, 2 or 3 |
| 6 | u16 | header_bytes | 4096 |
| 8 | u32 | file_bytes | whole file |
| 12 | u32 | payload_bytes | `file_bytes - header_bytes` |
| 16 | u32 | flags | bit 0: router is float32; bit 1: synthetic |
| 20 | u32 | header_crc32 | CRC-32 of the header with this field zero |
| 24 | u8[32] | payload_sha256 | SHA-256 of the payload |
| 56 | u16 | dim | model embedding width |
| 58 | u16 | hidden | model FFN width |
| 60 | u16 | layers | model layer count, at most 32 |
| 62 | u16 | experts | expert count, 1 to 8 |
| 64 | u8 | row_align | 16 |
| 65 | u8[3] | reserved | zero |
| 68 | u32 | model_sanity_crc | sanity fingerprint of expert 0's source model, advisory |
| 72 | u32 | router_off | payload-relative, 4-byte aligned |
| 76 | u32 | router_bytes | `layers * experts * dim * 4` |
| 80 | u32 | expert_bytes | size of one expert block |
| 84 | u32 | expert_off | payload-relative, 16-byte aligned |
| 88 | u32 | w1q_off | expert-block-relative |
| 92 | u32 | w1q_bytes | `layers * hidden * stride(dim)` |
| 96 | u32 | w1s_off | expert-block-relative, 4-byte aligned |
| 100 | u32 | w1s_bytes | `layers * hidden * 4` |
| 104 | u32 | w2q_off | expert-block-relative |
| 108 | u32 | w2q_bytes | `layers * dim * stride(hidden)` |
| 112 | u32 | w2s_off | expert-block-relative |
| 116 | u32 | w2s_bytes | `layers * dim * 4` |
| 120 | u32 | w3q_off | expert-block-relative |
| 124 | u32 | w3q_bytes | same as `w1q_bytes` |
| 128 | u32 | w3s_off | expert-block-relative |
| 132 | u32 | w3s_bytes | same as `w1s_bytes` |
| 136 | char[32] | name | free-form |
| 168 | char[32] | build | free-form |
| 256 | u32 | layer_mask | version 2 and later, see below |
| 260 | u32[experts] | expert_crc32 | version 3 only, one CRC-32 per expert block |

Version 3 is the streamed-capable form. It keeps the version 2 layer mask and
adds the per-expert CRC table inside the header, so the existing header CRC
covers the table too. Versions 1 and 2 are unchanged and remain resident-only.

`stride(n)` is `(n + 15) & ~15`. Each expert block holds the three FFN
matrices in the same row-major, 16-byte-strided int8 form as the `.m8` arena,
so an expert update is a row-range copy. The block layout is:

```
w1q | w1s | w2q | w2s | w3q | w3s
```

with `w1q` at offset 0 and the other offsets given by the header. Bytes between
regions are allowed and ignored.

## Expert mapping

All experts cover all layers. Expert `e` contributes rows
`[layer * hidden, (layer + 1) * hidden)` of `w1`/`w3` and
`[layer * dim, (layer + 1) * dim)` of `w2` for every layer. Version 2 does not
add per-layer expert subsets; a sidecar that needs that is a future format
version, not a reinterpretation of version 2.

A missing or mismatched expert table is rejected at bind time:

- `experts` outside 1 to 8 is `MOE_ERR_SHAPE`.
- A tensor size that does not match the declared geometry is `MOE_ERR_SHAPE`.
- `expert_off + experts * expert_bytes` beyond the payload is
  `MOE_ERR_SHAPE`.
- A sidecar whose `dim`, `hidden` or `layers` does not match the model is
  `MOE_ERR_SHAPE`.

## Router and gates

The router is `float32[layers][experts][dim]`. For layer `l` the score of
expert `i` is the dot product of the router row with the FFN input `xb`.

Selection is deterministic: experts are ordered by descending score, then by
ascending expert id. Equal scores therefore always pick the lower id first.
The runtime never relies on a sort's stability.

`k = 1` can be overridden by the pinned and round-robin experiment controls.
Any `k > 1` uses the learned router, as top-2 did in v0.2.0.

`top_k` may be 1 to `experts`. The gates are a softmax over the selected
logits only:

```
g_j = exp(score_j - max) / sum_m exp(score_m - max)
```

and the FFN contribution is `sum_j g_j * expert_j(xb)`. For `k = 1` the gate is
1. This matches the top-2 behaviour that shipped in v0.2.0, extended to any
`k` up to the expert count.

`moe_set_top_k()` rejects `k < 1` or `k > experts` with `MOE_ERR_SHAPE`.
`rt_core_set_top_k()` and `LlmRuntime::setTopK()` return `RT_ERR_ARG` for the
same input.

## Per-layer enablement

Version 1 has no mask: every layer uses MoE.

Version 2 adds `layer_mask` at offset 256, and version 3 keeps it. Bit `l` set means layer `l` runs
the MoE hook. Bit `l` clear means layer `l` runs the dense int8 FFN from the
backbone model. A mask of 0 is a valid control: no layer uses MoE, and the
model behaves exactly like the dense model. Bits at or above `layers` are
invalid and the sidecar is rejected with `MOE_ERR_SHAPE`.

The mask is a `uint32`, so 32 layers is the format maximum. That matches the
runtime envelope; a sidecar with more layers is rejected with `MOE_ERR_SHAPE`.

The runtime can override the mask after binding:

```c
moe_set_layer_enabled(&llm, 0, false);   // layer 0 dense
moe_get_layer_enabled(&llm, 0);          // false
```

`moe_bind()` sets `llm_t.moe_layer_mask` from the sidecar. `llm.c` tests the
bit before calling the hook, so a disabled layer never routes, never copies an
expert and never records MoE statistics. `moe_ffn_done()` is gated by the same
bit, so the per-layer FFN timing stays dense for disabled layers.

Mode A stages an expert into the backbone int8 arena, one layer slice at a time.
The backbone rows for that layer are therefore overwritten. `moe_bind()` copies
the whole backbone FFN into a PSRAM backup first, and `moe_set_layer_enabled()`
restores a layer's rows when it is turned off, so a dense layer reads the `.m8`
weights even after it has routed. Restoring only touches the disabled layer, so
the hot arena stays in internal SRAM and the cost is one model FFN in PSRAM.
Mode B never writes the arena, so its dense layers read the untouched backbone.
The v0.4.0 memory planner will account for the backup block.

A mask of 0 is the dense control. `host/check_moe.sh` records the logits of the
model before a sidecar is bound, then binds a mask-0 sidecar and requires the
logits to be bit-exact, so an all-dense mask cannot silently change the
backbone. It repeats the check after the k arms have staged experts, and again
after mode B retargets, because those are the paths that could leave the arena
holding expert weights.

Versions 2 and 3 are opt-in. A version 1 sidecar keeps its exact previous
meaning, so the frozen experimental artifacts still load and route on every
layer.

## Streamed source and the PSRAM hot set

`moe_bind()` keeps the v0.3.0 behavior: the whole sidecar is staged in PSRAM
and every expert is resident. That is the published default and the reference
implementation. `moe_bind_ex()` adds a second source mode:

| Source | What is mapped at bind | What a fetch reads |
|---|---|---|
| `MOE_SOURCE_RESIDENT` (0) | the whole sidecar, SHA-256 verified | nothing; blocks are in PSRAM |
| `MOE_SOURCE_STREAMED` (1) | header and router only | one whole expert block |

Streamed mode requires sidecar version 3. Versions 1 and 2 are refused with
`MOE_ERR_UNSUPPORTED`, because their only integrity field covers the whole
payload and cannot be checked per block.

The streamed hot set is one PSRAM arena divided into whole expert-block slots.
The block is the replacement unit because the sidecar layout is per expert
across all layers. Each slot records the expert index, and the arena records
the sidecar identity (a digest of the payload SHA-256 and the layout offsets).
A rebind allocates a fresh arena, so a block from an earlier sidecar is never
reused even when the expert index matches.

Policies:

| Policy | Behavior |
|---|---|
| `MOE_POLICY_DISABLED` (0) | one staging block; every change of expert reads storage |
| `MOE_POLICY_LRU` (1) | evict the least recently used block |
| `MOE_POLICY_ORDER_AWARE` (2) | LRU, but avoid evicting an expert selected for this call or the previous call's top expert |
| `MOE_POLICY_STATIC` (3) | experts whose bit is set in `static_mask` are pinned; the rest use LRU |

`capacity_bytes` is rounded down to whole blocks and clamped to the expert
count and to `MOE_MAX_CACHE_SLOTS` (8). Zero means two blocks, except for
`DISABLED`, which always keeps one. A capacity below one block is
`MOE_ERR_CACHE` and a failed arena allocation is `MOE_ERR_NOMEM`; both leave
the previous hot set in place. A resident source with any policy other than
`DISABLED` is refused rather than silently ignored.

On stories260k with the 4-expert sidecar, one block is 174,560 B and a streamed
read takes about 50 ms on the 1-bit 40 MHz SD setup, roughly 3.5 MB/s. Four
slots therefore hold the whole set and read each block once; two slots cannot,
so they thrash. The Stage 4D comparison is in `docs/EXPERT-CACHE.md` and the raw
capture is `logs/hw/moe_policy_2026-11-29.log`.

Every streamed read, including `DISABLED`, fetches a whole block and checks its
per-expert CRC before a layer slice reaches a kernel. A short read or a CRC
mismatch sets `llm_t.moe_error`; `forward_impl()` stops and returns an error
before the KV position is committed, and the failed slot is left empty so a
later request retries instead of reading a partial block.

The public controls are `rt_core_bind_moe_ex()`, `rt_core_set_moe_cache()`,
`rt_core_moe_source()`, `rt_core_moe_policy()` and
`rt_core_moe_cache_capacity()`. `LlmRuntime::Config` carries the same four
fields (`moeSource`, `moePolicy`, `moeCacheBytes`, `moeStaticMask`) and
`LlmRuntime::setMoeCache()` changes the policy without rebinding.
`LlmRuntime::rebindMoe()` applies a new source, policy, capacity and static
mask without reloading the model or remounting storage.

## Expert cap

The format cap is 8 experts. The cap is a limit, not a default: a 4-expert
sidecar still has the same payload, routing and resident behavior as v0.3.0,
and the published artifacts are unchanged. The fixed-size arrays that make the
cap static are the per-expert counters, the trace record and the hot-set
bookkeeping.

On the target the cap raises `sizeof(moe_ctx_t)` by 544 bytes in internal SRAM
and `sizeof(moe_trace_rec_t)` by 36 bytes, so the 4,096-record trace buffer
grows by 147,456 bytes of PSRAM, from 327,680 to 475,136. The trace allocation
is optional at bind time: if it fails, tracing is disabled and the MoE path
still runs. The planner counts it at the compile-time maximum. Stage 4C adds
the streamed mapping and hot-set terms; it does not resize the trace.

## Integrity

- `header_crc32` covers the header with the CRC field zeroed. A mismatch is
  `MOE_ERR_HEADER_CRC`.
- `payload_sha256` covers the payload. It is verified on the load path and by
  `RT_INSPECT_HASH`. A mismatch is `MOE_ERR_SHA`.
- Version 3 adds one CRC-32 per expert block at offset 260. Resident loads
  check the whole table after the payload SHA-256. Streamed loads check the
  CRC of each block they fetch. A mismatch is `MOE_ERR_SHA` on the resident
  path and `MOE_ERR_CACHE` through the forward path.
- `model_sanity_crc` is advisory. It records the sanity fingerprint of the
  model the experts were extracted from, so a mismatch is logged, not fatal,
  because a sidecar can legitimately be paired with a retrained backbone.
- There is no signature. Integrity is not authenticity: SHA-256 detects
  corruption, it does not prove who produced the file.

## Statistics

`moe_get_stats()` reports counters and derived fields. Counters are reset by
`moe_reset_stats()`; the derived fields are recomputed on every call.

A *request* is one expert selected for one layer call, so a top-k call makes k
requests. A request is a *hit* when the resident expert already answers it and
a *miss* when a copy or retarget is needed. This is a cache view: `pairs`
stays a per-layer-call count.

| Field | Meaning |
|---|---|
| `route_calls` | hook invocations, `enabled_layers * forwards` |
| `enabled_layers`, `layer_enabled[]` | current mask |
| `route_count[e]`, `layer_count[l][e]` | selections per expert and per layer |
| `expert_requests` | selected experts, summed over layer calls |
| `hits`, `misses`, `hit_rate` | requests served by the resident expert, requests that needed a fetch, and `hits / expert_requests` (0 when none) |
| `copies`, `copy_bytes`, `copy_us` | mode A transfers into the arena |
| `direct_calls`, `direct_bytes`, `direct_us` | mode B pointer retargets |
| `expert_fetches`, `expert_fetch_bytes`, `expert_fetch_us` | the mode's own fetch counters, so a caller does not branch |
| `evictions` | resident slot replaced by a different expert |
| `occupancy`, `peak_occupancy` | resident slots currently valid, and the high-water mark since the last reset |
| `pairs` | layer calls with `k >= 2` |
| `k_hist[k]` | layer calls per `k` |
| `last_k[l]`, `last_pair[l][0..1]`, `last_gates[l][0..1]` | last decision per layer; `moe_trace_rec_t.ek/gk` carries the full selection |
| `source`, `policy` | current source and hot-set policy |
| `cache_slots`, `cache_capacity_bytes` | whole blocks in the arena, and their byte total |
| `cache_hits`, `cache_misses` | block requests served by a resident block, and storage reads |
| `cache_evictions` | valid blocks replaced by a different expert |
| `cache_occupancy`, `cache_peak_occupancy` | valid blocks now, and the high-water mark since the last reset |
| `cache_bytes_read`, `cache_read_us` | bytes and wall time spent in storage reads |
| `cache_io_errors` | short reads and CRC mismatches |

Mode A keeps one slot per layer, so its occupancy counts the layers that have
a resident expert. Mode B keeps a single resident slot for the whole model, so
its occupancy is 0 or 1. An eviction is counted whenever a slot that held a
different expert is replaced, which is the signal a v0.4.0 replacement policy
will act on.

Mode A moves bytes with `memcpy`; `copy_bytes` is the amount moved. Mode B
leaves the weights in PSRAM and retargets the `qmat_t` pointers, so
`direct_bytes` is the amount addressed, not moved. `expert_fetch_bytes` is
therefore mode-specific by design; comparing the two modes means comparing
`expert_fetch_us` and the wall time, not the byte counters.

In RESIDENT mode the policy is still trivial: mode A has one slot per layer
and mode B has no cache, so nothing is chosen or evicted by a heuristic. The
resident counters measure that baseline and are unchanged. In STREAMED mode
`cache_hits`, `cache_misses` and `cache_evictions` describe the PSRAM hot set,
and `expert_fetches` / `expert_fetch_bytes` / `expert_fetch_us` report the
storage read rather than the arena copy, so the fetch view stays mode
independent. Prefetching is deliberately not implemented; it is a later
experiment judged against these numbers.

## Evidence

`host/check_moe.sh` builds five synthetic fixtures and runs 516 checks under
ASan/UBSan: deterministic selection for `k = 1..8`, equal-score ties, gate
sums, a partial mask, both access modes, a mask-0 dense control compared
bit-for-bit with the same model loaded without a sidecar, a version 1 sidecar,
a 32-layer version 2 sidecar at the layer maximum, and an 8-expert version 2
sidecar at the expert maximum. The dense control is repeated after experts have
been staged, because that is when a disabled layer could still be holding
expert weights.

`host/check_moe_cache.sh` adds 200 checks over version 3 fixtures with finite,
expert-dependent weights: resident and streamed logits are bit-identical for
every expert in both access modes and for the learned top-1 and top-2 routes;
LRU miss, hit and eviction counts are pinned; a STATIC pinned expert survives a
sequence that evicts it under LRU; reset invalidates the hot set; a rebind to a
different sidecar does not reuse a stale block; a corrupt block fails the
forward and a later good block still runs; an 8-expert sidecar fills the
clamped eight-slot arena; and a capacity below one block, a streamed version 2
sidecar and a resident source with a policy are refused.

The same probe pins the silu/exp interpolation edges. Those tables are part of
the FFN the MoE hook calls, and the clamp index used to read one entry past the
end.

`examples/moe_generalisation` runs the published stories260K pair on the board.
`logs/hw/moe_generalisation_2026-11-29.log` is the raw capture: `k = 1` and
`k = 2` match the v0.2.0 frozen ids, `k = 3` and `k = 4` record their ids, a
single disabled layer and a mask of 0 both run, and the mask-0 sequence matches
a fresh load of the same model without a sidecar. The two earlier captures are
kept because they show why the fix looks the way it does: `_pre_fix` is the
mask-0 mismatch, `_psram_arena` is the separate-arena version at roughly half
the top-1 throughput.

## What is deliberately not in the sidecar

- Per-layer expert subsets. All experts serve all MoE layers.
- A trained router or gate normalisation beyond the selected-logit softmax.
- Attention, embedding or norm overrides.
- A signature or a key id.
- A default `top_k`. The runtime chooses it; the manifest declares the range
  the model supports.
