# Expert cache audit

v0.4.0 Stage 4. The first sections are the Stage 4A audit of the expert
mechanism that shipped in v0.3.0, written before adding a replacement policy or
an external fetch path. They record what existed, what the counters mean, and
where the design differed from the Stage 4 objective. Later sections record
Stage 4B, the streamed source and bounded hot set, Stage 4C, the planner terms,
and Stage 4D, the board policy comparison. The audit text itself is unchanged,
so the record of what was there before stays intact.

- Sidecar contract: `docs/MOE.md`
- Implementation: `src/core/moe.c`, `src/core/moe.h`
- Planner rows: `docs/ALLOCATIONS.md`
- Public controls: `src/rt_core.h`, `src/LlmRuntime.h`

## What exists today

The runtime already has two expert access paths, selected at run time with
`rt_core_set_access()`:

| Mode | Weights read from | Copy per layer call | Published default |
|---|---|---|---|
| A, arena copy | internal SRAM FFN arena | yes, one layer slice | yes (`MOE_ACCESS_MODE 1`) |
| B, direct PSRAM | the sidecar blob in PSRAM | no, pointer retarget | no |

Neither mode fetches from SD or flash after bind. `moe_stage_file()` reads the
whole sidecar into one PSRAM allocation and verifies the payload SHA-256 once.
Every expert block is therefore resident in PSRAM for the lifetime of the
binding. The word "cache" in the current code means the internal-SRAM
residency of one layer slice, not a bounded PSRAM hot set.

For the committed `moe.bin` (stories260k geometry: dim 64, hidden 172,
5 layers, 4 experts):

| Allocation | Bytes | Tier | Lifetime |
|---|---:|---|---|
| Sidecar blob, all experts and layers | 707,456 | PSRAM | `moe_bind()` to `moe_unbind()` |
| Router table, inside the blob | 5,120 | PSRAM | same |
| One expert block, inside the blob | 174,560 | PSRAM | same |
| Backbone FFN backup | 174,560 | PSRAM | same |
| Internal FFN arena (`w1`/`w2`/`w3` q and scales) | 174,560 | internal | model load to unload |
| Top-2 output buffers | 512 | internal | `moe_bind()` to `moe_unbind()` |
| Trace ring, 4,096 records of 80 B | 327,680 | PSRAM | `moe_bind()` to `moe_unbind()` |
| `moe_ctx_t` | 3,048 | internal | `moe_bind()` to `moe_unbind()` |

The internal arena total equals exactly one expert block. That is not a
coincidence: the arena holds the backbone FFN for all layers, and one expert
block holds the same rows for all layers. Mode A therefore has capacity for
one expert, spread as one slice per layer.

## How an expert reaches the kernel

Mode A, per layer call:

1. The router selects `k` experts.
2. `ensure_expert()` checks `cur[layer]`. If it equals the selected expert,
   this is a hit and no bytes move.
3. Otherwise the selected expert's slice for this layer is copied from the
   PSRAM blob into the internal arena rows for that layer. That is
   `layer_bytes = 34,912` for the committed fixture.
4. The int8 FFN kernels run against the arena.
5. For top-k, the weighted sum uses `buf0`; the last executed expert is left
   resident because execution runs in reverse score order unless the resident
   expert is selected, in which case it runs first.

Mode B, per layer call:

1. The router selects `k` experts.
2. `ensure_expert()` retargets `m->w1.q`, `m->w2.q`, `m->w3.q` and their
   scales at the selected expert's block in PSRAM. If the pointer already
   targets that expert, this is a hit.
3. The kernels read PSRAM directly. No bytes move.

## Slot count and identity

| Property | Mode A | Mode B |
|---|---|---|
| Resident slots | one per layer, `layers` total | one global pointer target |
| Capacity | one expert block | one expert block addressed |
| Two experts resident for the same layer | no | no |
| Replacement decision | overwrite the layer slice | retarget the pointers |
| Identity of a slot | the expert index in `cur[layer]` | `ptr_expert` |

An entry is identified only by its expert index. There is no per-entry tag for
the model, layer, tensor layout or quantization, because the whole sidecar is
replaced on rebind and is validated against the model geometry at bind time.
That is sufficient today: a stale index cannot survive `moe_unbind()`.

The sidecar itself has identity: `payload_sha256` covers the payload, the
header CRC covers the layout, and the geometry must match the model. The
`model_sanity_crc` field is advisory and is logged, not enforced.

## Hit, miss and eviction accounting

A request is one expert selected for one layer call, so a top-k call makes `k`
requests. `ensure_expert()` returns true when no transfer is needed:

- Mode A: `cur[layer] == e`.
- Mode B: `ptr_expert == e`.

A false return increments `misses` and one of `copies` (A) or `direct_calls`
(B). An eviction is counted when a slot that held a different expert is
replaced. `occupancy` counts valid slots, `peak_occupancy` its high-water
mark, and `hit_rate` is `hits / expert_requests`.

Two properties matter for the next stage:

- The counters are per request, not per unique expert. A repeated top-2 call
  can produce one hit and one miss.
- The execution order is already tuned so the resident expert, when selected,
  runs first. That is a one-slot, one-call heuristic, not a replacement
  policy.

## Invalidation and lifecycle

| Event | Effect on expert state |
|---|---|
| `rt_core_load()` | `drop_live_model()` calls `moe_unbind()`, which restores the backbone rows and frees the blob and context |
| `rt_core_bind_moe()` | unbinds the previous sidecar, stages and binds the new one; a failed stage leaves the model dense |
| `rt_core_reset_cache()` | `moe_cache_reset()` clears `cur[]`, `ptr_expert` and `prev_expert` |
| `rt_core_free()` | unbinds, then frees the model |
| `LlmRuntime::resetContext()` | resets the KV cache, the MoE cache and the retained prefix |
| prefix reuse | cleared by any of the events above; a retained prefix is never used with a different sidecar |

The sidecar blob is not shared between models. A switch stages a second blob
while the active model still holds its own, which is why the planner counts
both in the switch peak.

## Interaction with the attention worker

The attention worker runs the upper half of the attention heads. The MoE hook
runs later in the same layer, in the caller's FFN section, after the worker has
finished its half of attention and is waiting for the next notification. There
is no overlap between an expert transfer and attention today.

That idle window is the natural place to issue a prefetch in Stage 4B, but it
is not used now. The worker stack is 4 KB and the transfer would have to run on
the caller or a third task; either choice needs its own measurement.

## Gap against the Stage 4 objective

| Stage 4 requirement | Current state |
|---|---|
| Keep frequent experts in a bounded PSRAM hot set | the whole sidecar is in PSRAM, unbounded except by `MOE_MAX_BYTES` |
| Fetch a missing expert from backing storage | no fetch path after bind; the file is read once |
| Choose which experts stay resident | no policy; Mode A keeps the last expert per layer |
| Per-entry identity | implicit in the bound sidecar, not tagged per entry |
| Configurable capacity in bytes | no; capacity is the sidecar size |
| Planner accounts for the cache | it counts the whole blob, not a budget |
| Eight experts | the format caps experts at 4 (`MOE_MAX_EXPERTS`) |
| Per-block integrity on a re-read | only the whole payload is hashed, at bind |

The important conclusion is that Stage 4B cannot be a small policy switch on
top of the current allocator. A bounded PSRAM hot set needs a second source
mode that does not stage the whole file, and a per-block fetch path with its
own integrity check. The existing Mode A mechanism should stay as the default
and as the reference implementation.

## Proposed design for 4B

Additive, not a rewrite:

1. **Source mode.** Keep `RESIDENT` as the default: the whole sidecar is
   staged as today. Add `STREAMED`: read the header and router, then fetch
   expert blocks into a bounded PSRAM arena on demand. The per-layer internal
   arena and the kernels do not change.
2. **Cache object.** One PSRAM arena of `capacityBytes`, divided into whole
   expert-block slots. The block is the replacement unit because the sidecar
   layout is per expert across all layers. A partial block is not useful to
   any layer.
3. **Entry identity.** Each slot records the sidecar identity (payload
   SHA-256 or a short digest of it), the expert index, `expert_bytes`, the
   tensor offsets and the quantization layout. A slot is reusable only when
   all of them match. This is redundant in RESIDENT mode and necessary in
   STREAMED mode after a rebind.
4. **Policies.**
   - `DISABLED`: no hot set. In STREAMED mode every request reads from
     storage; in RESIDENT mode this is today's Mode A/B behavior.
   - `LRU`: evict the least recently used block.
   - `ORDER_AWARE`: the existing execution-order heuristic, extended to a
     multi-slot set. Keep the block that the current layer will use next and
     the block that the previous token used most.
   - `STATIC`: a configured list of experts stays pinned; the rest use LRU.
   - `PREFETCH`: deferred to a later experiment within Stage 4, as agreed.
5. **Integrity.** A streamed re-read must be checked before the kernels see
   it. The v1 and v2 headers only carry a whole-payload SHA-256, which is too
   expensive to verify per block. Proposal: sidecar version 3 adds a CRC-32
   per expert block, stored in a table after the header. v1 and v2 remain
   resident-only, so every frozen artifact keeps its exact behavior.
6. **Expert count.** The user-facing example uses eight experts. Raising
   `MOE_MAX_EXPERTS` from 4 to 8 is a format and API change, so it belongs in
   the same version 3 work. It should be a separate commit with its own
   envelope, host fixtures and planner rows.

Proposed public shape, subject to review before implementation:

```cpp
LlmRuntime::ExpertCacheConfig cache;
cache.enabled = true;
cache.capacityBytes = 512 * 1024;
cache.policy = LlmRuntime::ExpertPolicy::ORDER_AWARE;
```

The C facade would mirror it in `rt_core.h`. The default stays the resident
sidecar with the current policy, so existing sketches and measurements do not
change.

## 4C: planner integration

The planner counts the expert source explicitly:

```
PSRAM working set = KV + sidecar mapping + hot-set arena + model + other
```

- In RESIDENT mode the term is the whole sidecar file size, as in v0.3.0.
- In STREAMED mode the term is the header and router mapping
  (`4096 + router_bytes`) plus `slots * expert_bytes`, not the whole file.
- The arena is requested from the same PSRAM pool as the KV caches. A plan
  that fits only by overlapping them is refused, not accepted.
- A requested capacity below one expert block falls back to the whole-file
  term, which is conservative rather than unsafe.

`rt_plan_t` reports `kv_psram`, `kv_internal`, `moe_sidecar_psram`,
`moe_cache_psram`, `moe_staging_psram` and `moe_cache_slots`, and
`LlmRuntime::MemoryRequirements` mirrors them. `moe_staging_psram` is the one
verified block kept under `DISABLED`, a subset of the arena rather than a
second allocation.

The five questions from the brief map to these fields and calls:

| Question | Answer |
|---|---|
| How much PSRAM is free for experts? | `psramFree`, against the `psramLoad` the plan requests |
| How much KV occupies? | `kvPsram` plus `kvInternal` |
| Does the requested hot set fit? | `ok()`, or `psramLoad` against `psramFree` |
| Would a reduced capacity fit? | re-plan with a smaller `Config::moeCacheBytes` |
| Can inference continue with the cache disabled? | re-plan with `moePolicy = DISABLED`; the model stays dense until `bindMoe()` succeeds |

`requiredMemory()` includes a declared sidecar, so one call answers the first
three. `loadModel()` still plans only the dense model, because a sidecar that
does not fit must leave the model usable; `bindMoe()`, `rebindMoe()` and
`setMoeCache()` refresh the active plan afterwards. The resident and streamed
rows are pinned by `make check-plan`, and the geometry the planner reads is
pinned by `make check-manifest`.

## 4D: policy comparison

The comparison runs on the same model, prompt, top-k and sidecar for every
arm. The sidecar is the published 4-expert file upgraded to version 3 by
`tools/moe_upgrade_v3.py`, which copies the payload byte for byte, so the
resident baseline and every streamed arm read identical weights. The sketch is
`examples/moe_policy_bench`, the raw capture is
`logs/hw/moe_policy_2026-11-29.log`, and every arm generates the same 24
greedy tokens at top-k 2.

| Arm | Source | Policy | Slots | tok/s | Hit rate | Misses | Evictions | Bytes read | Read time |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| resident | RESIDENT | disabled | 0 | 122.18 | n/a | 0 | 0 | 0 | 0 |
| stream_disabled | STREAMED | DISABLED | 1 | 1.86 | 10.3% | 260 | 259 | 45,385,600 | 13.04 s |
| stream_lru_2 | STREAMED | LRU | 2 | 2.65 | 37.2% | 182 | 180 | 31,769,920 | 9.15 s |
| stream_lru_4 | STREAMED | LRU | 4 | 121.81 | 98.6% | 4 | 0 | 698,240 | 0.20 s |
| stream_order_2 | STREAMED | ORDER_AWARE | 2 | 2.76 | 39.3% | 176 | 174 | 30,722,560 | 8.86 s |
| stream_static_3 | STREAMED | STATIC | 3 | 4.39 | 63.1% | 107 | 104 | 18,677,920 | 5.29 s |

Hit rate is `cacheHits / expertRequests` over 290 expert requests. The
router's own top-1 rate is 0.307 in every arm, which shows the routing did not
change. Every arm printed `MATCH` against the resident output and the frozen
top-2 sequence (`checks=6 fails=0`).

Findings:

- The storage read is the cost. One 174,560 B expert block takes about 50 ms,
  roughly 3.5 MB/s on this 1-bit 40 MHz SD setup. A policy only pays off when
  it avoids those reads.
- Four slots hold the whole 4-expert set, so `stream_lru_4` reads each block
  once (4 misses, 0 evictions) and lands within 0.3% of the resident arm
  (121.81 against 122.18 tok/s). That is the expected ceiling for this
  sidecar.
- Two slots cannot hold four experts, so the 2-slot arms thrash. Hit rates of
  37% and 39% still cost 176 to 182 reads and 8.9 to 9.2 s of storage time.
- ORDER_AWARE beats LRU slightly at two slots (39.3% against 37.2% hit rate,
  2.76 against 2.65 tok/s) because it keeps the current and previous call's
  experts. The margin is small and comes from one trace, so it is not a
  general claim.
- STATIC with three pinned slots reaches 63.1% and 4.39 tok/s. Pinning helps
  only because the same experts recur; a workload that rotates experts would
  do worse than LRU.
- DISABLED keeps one verified block and re-reads it for almost every request,
  so it is the slowest arm at 1.86 tok/s.

The planner matches the runs. `psramLoad` equals a common base plus the
sidecar term plus the arena term in every arm: 2,957,632 B resident,
2,433,952 B for one slot, 2,608,512 B for two, 2,783,072 B for three and
2,957,632 B for four. `psramFree` is the snapshot taken after the previous
arm, so it drifts with fragmentation (6,119,028 B after `stream_lru_2` and
5,595,348 B after `stream_order_2`, which have the same plan). The plan is
deterministic; the free snapshot is not.

The prefetch arm is not implemented, so the comparison covers resident plus
the streamed arms that exist. A fetch is about 50 ms and a layer's FFN is
about 1.6 ms, so overlapping a fetch with the previous layer's compute can
hide only a small fraction of the read. The larger lever is capacity: four
slots remove the reads entirely for this 4-expert sidecar.

## 4E: failure and lifecycle matrix

Every row must either produce correct weights or refuse, never a silent mix.
The host gate is `host/check_moe_faults.sh` (`make check-moe-faults`), 388
checks under ASan/UBSan with allocation fault injection. It mutates a scratch
copy of a version 3 sidecar after the streamed stage has opened it, so the
runtime sees the same short read or bad CRC that a failing card produces.

| Case | Injection | Observed outcome |
|---|---|---|
| Missing sidecar | path does not exist | `MOE_ERR_IO`; model stays dense and runs |
| Corrupt header | bad magic, then bad header CRC | `MOE_ERR_MAGIC`, then `MOE_ERR_HEADER_CRC`; model stays dense |
| Missing expert data | truncate at the expert table start | forward fails; KV length unchanged; no valid entry |
| Short read | truncate mid block | forward fails; no partial entry; retry after repair succeeds |
| CRC mismatch | flip one payload byte, header intact | forward fails; block never becomes a hit |
| Invalid expert index | `top_k` 0, negative, or above the count | `RT_ERR_ARG`; previous policy and pin unchanged |
| Storage read error | truncate to zero after staging | same path as a short read; model recovers after repair |
| Cache full | two slots, third expert | LRU evicts; no partial block |
| Insufficient PSRAM | injected arena allocation failure | `RT_ERR_PLAN_PSRAM`; old hot set still hits |
| Zero capacity | `capacity_bytes` 0 | two blocks, clamped to the expert count |
| Below one block | half a block | `RT_ERR_ARG`; old capacity and policy kept |
| Above available PSRAM | `UINT32_MAX` | clamped to `min(8, experts)`; no oversized allocation |
| Eight slots | 8-expert sidecar, large request | eight slots, last expert matches resident |
| Model switch | successful reload | sidecar unbound; new model starts dense and cold |
| Failed model load | 33-layer candidate | live model and sidecar untouched |
| Failed model commit | post-commit fault | rollback re-commits the model and re-binds the sidecar |
| Failed MoE bind | corrupt header over a live sidecar | model stays dense and usable; good bind works again |
| Repeated rebind | eight streamed and resident cycles | no stale entry, no leak under ASan |
| Cache clear | `moe_cache_reset` | occupancy 0; next forward misses once |
| Sidecar switch | A, then B, then A | B is cold and correct; A's logits return exactly |
| Free and re-init | `rt_core_free` then `rt_core_init` twice | reload, bind and forward succeed |
| Top-1 and top-2 | six greedy tokens, every policy | identical ids to the resident baseline |
| Maximum top-k | `top_k == experts` | accepted; every selected expert is fetched or resident |

The critical invariant is enforced in one place. `cache_fetch()` writes a slot
only after `source_read()` has returned the whole block and the version 3
per-expert CRC has matched. On a short read or a CRC mismatch it sets
`slot[v].expert = -1`, counts `cache_io_errors`, and returns an error before
any layer slice reaches a kernel. A second attempt reads again; it never
serves the failed bytes. The failed read may discard the victim slot it was
reading into, but that slot is marked invalid rather than exposed, and a valid
block in another slot still hits. The FFN hook is the only writer, so there is
no concurrent reader of a slot being refilled.

Inference correctness is checked directly, not inferred from the error code.
After a failed fetch at position 1 the valid KV length is still 1, a token
counter that only increments on a successful forward stays at 1, and a retry
after restoring the bytes commits position 1 with logits that match a clean
run. A six-token forced-expert sequence with a CRC failure in the middle and a
repair produces the same ids as the same sequence without the failure.

One limitation is explicit: a fragmented PSRAM heap is not reproducible on a
host. Its observable outcome is an allocation failure, so the probe injects
that failure at the arena allocation and checks the recovery contract. The
fragmentation shape itself, and card removal on a real board, are not measured
here. The file-layer faults use the same `pread()` path as a card that returns
a short read, so the code under test is the shipping path.

## Decisions needed before 4B

1. Confirm that Stage 4B should add a streamed source mode, rather than only
   adding a replacement policy over the fully resident sidecar. The current
   fixtures fit in PSRAM, so a policy alone would not change their memory
   use.
2. Confirm whether raising the expert cap to 8 is part of Stage 4 or a later
   format change.
3. Confirm that a version 3 sidecar may add per-expert CRCs. v1 and v2 stay
   resident-only and byte-identical.
4. Confirm that the default remains RESIDENT with the current policy, so the
   published throughput and the frozen artifacts are unaffected.

Until those are settled, Stage 4B should not change the default path.

## Stage 4B as built

All four decisions were approved and the additive design above was implemented
without changing the resident default. The published 211.12 tok/s and the
frozen artifacts still use `MOE_SOURCE_RESIDENT` with `MOE_POLICY_DISABLED`,
which is the `moe_bind()` path from v0.3.0.

What changed:

| Area | Implementation |
|---|---|
| Source | `MOE_SOURCE_RESIDENT` (default) and `MOE_SOURCE_STREAMED` |
| Streamed bind | header and router mapped; file descriptor or partition handle kept open |
| Fetch unit | one whole expert block into a 16-byte-aligned PSRAM slot |
| Integrity | version 3 per-expert CRC-32 checked before the kernels read the block |
| Policies | `DISABLED`, `LRU`, `ORDER_AWARE`, `STATIC` |
| Capacity | `capacity_bytes`, rounded down to blocks, default two, at most eight |
| Identity | arena tagged with a digest of the payload SHA-256 and layout offsets; a rebind starts cold |
| Failure | short read or CRC mismatch sets `llm_t.moe_error`; the forward returns an error and does not commit KV |
| Controls | `moe_bind_ex`, `moe_set_cache_policy`, `rt_core_bind_moe_ex`, `rt_core_set_moe_cache`, `LlmRuntime::setMoeCache` |

One implementation detail differs from the sketch. `DISABLED` in streamed mode
keeps one staging block rather than reading a layer slice directly from
storage. A per-slice read cannot be covered by a per-block CRC, so the whole
block is fetched, verified and then the layer slice is copied out. The policy
still means "no reuse across experts": the single slot is overwritten on every
expert change.

The expert cap rises from 4 to 8 in a separate commit with its own fixtures and
envelope row. It is a limit, not a default: a 4-expert sidecar is unchanged.
The fixed arrays make the cap static, so `sizeof(moe_ctx_t)` grows by 544 bytes
of internal SRAM and the optional 4,096-record trace grows by 147,456 bytes of
PSRAM, from 327,680 to 475,136. The resident default and the hot path are
unchanged.

The planner is streamed-aware as of Stage 4C. `rt_plan.c` counts the header and
router mapping plus `slots * expert_bytes` for the hot set instead of the whole
file, using the same capacity clamp as `cache_alloc()`. The plan separates
`kv_psram`, `kv_internal`, `moe_sidecar_psram`, `moe_cache_psram`,
`moe_staging_psram` and `moe_cache_slots`, so the caller can read how much KV
occupies, how much the sidecar mapping and arena need, and whether the one
block kept under `DISABLED` is in place. A requested capacity below one expert
block falls back to the resident whole-file term, which is conservative rather
than unsafe.

`requiredMemory()` includes a sidecar when the model declares one. Passing a
smaller `Config::moeCacheBytes`, or `moePolicy = DISABLED`, answers the
reduced-capacity and cache-disabled questions by re-planning. `loadModel()`
still plans only the dense model, because a sidecar that does not fit must
leave the model usable; `bindMoe()` and `setMoeCache()` refresh the active plan
after the source or arena changes.

The host gate is `host/check_moe_cache.sh` (`make check-moe-cache`), 200 checks
under ASan/UBSan. It compares resident and streamed logits bit for bit on
finite synthetic weights, pins the LRU and STATIC counters, checks reset and
rebind invalidation, fills the eight-slot arena from an 8-expert sidecar, and
refuses a corrupt block, an undersized capacity and a streamed version 2
sidecar.
