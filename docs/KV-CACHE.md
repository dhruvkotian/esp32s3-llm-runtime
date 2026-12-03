# KV cache manager

v0.4.0 Stage 3. Before this stage the KV caches were fields inside `llm_t`
that `llm_alloc_state()` allocated and `llm_free_state()` freed, with the
valid position implied by the caller's `pos` argument. The manager gives the
context-sized state one owner, one allocation path and an explicit valid
length, without changing a single arithmetic operation.

- Header: `src/core/kv_cache.h`
- Implementation: `src/core/kv_cache.c`
- Host gate: `make -C host check-kv`
- Allocation inventory: `docs/ALLOCATIONS.md`
- Planner: `docs/MEMORY-PLANNER.md`

## Configured context length

`LlmRuntime::Config::contextLength` selects the number of positions to
reserve. `0` keeps the model's own `ctx`; a value from `RT_CTX_MIN` (16) to the
model's `seq` is accepted.

```cpp
LlmRuntime::Config cfg;
cfg.contextLength = 128;   // reserve 128 positions, not the model maximum
rt.begin(cfg);
```

The loader passes the value through `rt_core_load_ctx()` to
`model_commit_ctx()`, so `llm_init_config()` sizes the KV manager and the
rotary table to it. The model's weights and the arithmetic do not depend on
the capacity: the first `n` positions produce the same logits at any capacity
at or above `n`, which `host/kv_probe.c` checks bit for bit.

The lower bound is the loader's sanity fingerprint, which walks up to 16
positions. A request outside `16..seq` is refused with `RT_ERR_ARG` before the
live model is touched. The effective context is recorded in `rt_core_t.ctx`
and restored if a later switch fails and the old model is re-committed.

`requiredMemory()` applies the same rule, so the plan for a 128-position
context is smaller than the plan for the model's 512-position maximum. The
reduction is exactly the buffers that scale with capacity: fp32 K/V, int8 K/V,
scales, rotary table and the attention scratch. The hot window and the fixed
staging do not change.

## What the manager owns

Every buffer that scales with the context length, plus the fixed-size staging
that only the KV path uses. The tier is the same one the old `al()` call
requested, so the heap layout does not change.

| Buffer | Formula | Tier | Notes |
|---|---|---|---|
| `k`, `v` | `2 * layers * capacity * kv_dim * 4` | PSRAM | fp32 K/V |
| `kq`, `vq` | `2 * layers * capacity * kv_dim` | PSRAM | int8 copies |
| `ks`, `vs` | `2 * layers * capacity * kv_heads * 4` | PSRAM | one scale per head per position |
| `rope_cos`, `rope_sin` | `2 * capacity * (dim/2) * 4` | PSRAM | rotary table |
| `khot`, `vhot` | `2 * layers * kv_heads * hot * head_size * 4` | internal | fp32 hot window |
| `att` | `capacity * 4` | internal | scores |
| `att2` | `capacity * 4` | internal | worker scores |
| `a8`, `a8_2` | `capacity` each | internal | folded softmax weights |
| `ktmp`, `vtmp` | `2 * kv_dim * 4` | internal | current-position K/V |
| `kdeq`, `vdeq` | `2 * head_size * 4` | internal | dequantised head |
| `qpad` | `heads * q_stride` | internal | packed int8 query; `q_stride` is 16 for 8/16-wide heads and 32 for 32-wide heads |
| `qscale` | `heads * 4` | internal | query scale |

`capacity` is the configured context length. Before Stage 3B it is always the
model's `ctx`, so the totals match the Stage 1 measurement. The manager does
not decide the capacity; `llm_init_config()` passes it in.

The fp32 caches are always allocated, even when the int8 path is active and
even when an unsupported head size disables that path. This is deliberate: the
planner models the runtime as it allocates today, and `memory.kv_bytes` is the
exact int8 footprint. Removing the unused int8 buffers for unsupported head
sizes is a separate optimisation, and it must be validated on its own.

## Representations stay distinct

The runtime keeps five separate representations, and the manager keeps them
separate too:

1. **fp32 K/V** (`k`, `v`). The short-context path, the wide-head fallback and
   the fp32 reference all read this.
2. **INT8 K/V copies** (`kq`, `vq`). Written only for positions at or beyond
   the hot window, and only when the head is 8, 16 or 32 wide. An 8-wide head
   packs two KV heads into one 16-byte record unless there is a single KV head,
   which uses the narrow eight-byte dot. A 16-wide head fills one record and a
   32-wide head fills two.
3. **Scales** (`ks`, `vs`). One fp32 scale per KV head per position. They are
   not shared with the weight scales.
4. **Rotary table** (`rope_cos`, `rope_sin`). Built once per capacity.
5. **Hot window** (`khot`, `vhot`). The most recent `hot` positions in fp32,
   mirrored into internal SRAM on write.

A position below `hot` lives in the fp32 cache and the hot window. A position
at or beyond `hot` lives in the fp32 cache, and, on the 8-wide int8 path, in
the int8 copy plus its scales. No read crosses representations: attention
splits at `tsplit = min(pos + 1, hot)`.

## Read and write paths

| Operation | Where | Buffers |
|---|---|---|
| Allocate | `kv_cache_alloc()` from `llm_alloc_state()` | all |
| Free | `kv_cache_free()` from `llm_free_state()` | all |
| Reset | `kv_cache_reset()` from `rt_core_reset_cache()` and `pos == 0` | length only |
| Truncate | `kv_cache_truncate()` | length only |
| Publish a position | `kv_cache_commit()` at the end of `forward_impl()` | length only |
| Write K/V | `forward_impl()`, per layer | `ktmp`/`vtmp` or `k`/`v` |
| Mirror hot | `forward_impl()` | `khot`, `vhot` |
| Quantise K/V | `forward_impl()` on the 8/16/32-wide path | `kq`, `vq`, `ks`, `vs` |
| Quantise Q | `forward_impl()` on the 8/16/32-wide path | `qpad`, `qscale` |
| Read K | `attn_heads()` | `khot` then `kq`/`ks`, or `k` |
| Read V | `attn_heads()` | `vhot` then `vq`/`vs`, or `v` |
| Score buffer | `attn_heads()` | `att` or `att2` |
| Folded weights | `attn_heads()` | `a8` or `a8_2` |

## Length invariant and lifecycle

`length` is the number of valid positions. `forward_impl()` enforces:

- `pos == 0` starts a new sequence and resets `length` to 0;
- any other `pos` must equal `length`, so a gap is refused with `-3`;
- the position is published only after every layer, the hot mirror and the
  int8 copy have been written, so a failed pass cannot expose a half-written
  position.

A caller that wants to reuse a shorter prefix calls `kv_cache_truncate()`
first. Stage 3D uses exactly that operation after it has verified the prefix.

Reset is O(1) and does not zero the buffers. That is safe because every read
is bounded by `length`: attention loops to `pos`, and `pos < length` on entry.
The first write to a position overwrites the fp32 cache, the hot mirror and,
where applicable, the int8 copy and its scale. Stale bytes are therefore never
observable, which is the property the lifecycle requires.

The public operations are:

| Operation | Effect |
|---|---|
| `generate()` / `generateTokens()` | start a sequence, reuse the longest valid prefix, prefill the rest |
| `resetContext()` | invalidate the KV cache, the retained prefix and the MoE cache |
| `loadModel()` | free the old working set, allocate an empty cache for the new model |
| `bindMoe()` | reset the sequence and the expert cache after the sidecar binds |
| `end()` | free the cache with the rest of the run state |

A prompt that does not fit the configured context returns `RT_ERR_CTX`
(`-116`) before any position is written. If generation reaches the context
limit before `maxTokens`, it returns the tokens it produced and sets
`stats().contextLimited`; the tokens are valid, only the request was longer
than the context.

## Prefix reuse

The generation path reuses the leading part of a repeated prompt, which is
what a fixed system instruction needs. It is a single active session: one
retained prefix, exact matching, no multi-user table and no snapshot on SD.

`rt_core_begin_prompt()` compares the new token ids with the retained ids and
truncates the cache to the longest common prefix. `rt_core_end_prompt()`
records the prompt that the cache now holds. The runtime retains at most
`RT_PREFIX_MAX` (256) leading ids, so a longer prompt still works; only its
first 256 tokens are eligible.

Two rules make the result identical to a cold prefill:

- the final prompt token is always forwarded, because the cache does not store
  logits and the first generated token is predicted from them;
- a prefix is reused only when its identity fingerprint matches. The
  fingerprint covers the weights CRC over the payload before the tokenizer,
  the tokenizer CRC, `dim`, `layers`, `heads`, `kv_heads`, `head_size`,
  `vocab`, `seq`, the configured `ctx`, and the compile-time cache format
  (`KV_INT8`, `HOT_POS`, `DUAL_CORE`, `DMA_PREFETCH`).

Matching text alone is not sufficient: two models can share a tokenizer, and
two builds can share weights but differ in KV precision or head geometry.
Matching token ids alone is not sufficient either, for the same reason.

Reuse is dropped when the state it depends on changes:

| Event | Why the prefix is invalid |
|---|---|
| `loadModel()` | new weights, tokenizer or geometry |
| `resetContext()` | the caller asked to forget the sequence |
| `bindMoe()` or a router, layer or access change | the FFN path changed |
| `rt_core_forward()` at position 0 | a new sequence started outside the prompt API |

`stats().prefixReused` reports how many leading tokens the last call skipped.
The Stage 3E benchmark uses it to separate a cold prefill from a warm one.

This stage deliberately does not add multi-session state, approximate or
fuzzy prefix matching, or persistence of the cache to flash.

## Measured footprint

The manager owns two kinds of memory: the caches that scale with the context
and the attention scratch that only the KV path uses. For stories260k (dim 64,
5 layers, kv_dim 32, 4 KV heads, ctx 512, hot 16):

| Group | Bytes |
|---|---:|
| fp32 K/V | 655,360 |
| int8 K/V | 163,840 |
| scales | 81,920 |
| hot window | 20,480 |
| rotary table | 131,072 |
| **cache subtotal** | **1,052,672** |
| attention scratch | 5,600 |
| **manager total** | **1,058,272** |

The 1,052,672 B subtotal is what the Stage 1 audit found, and it is why the
earlier 266,240 B int8-only estimate was wrong. The 5,600 B of scratch is
`att`, `att2`, `a8`, `a8_2` plus the fixed per-position staging; Stage 1 did
not count it. `LlmRuntime::kvBytes().total()` reports the manager total, and
`docs/KV-BENCH.md` records both numbers at four context lengths.

For synthetic48 (dim 48, 4 layers, kv_dim 24, 2 KV heads, ctx 256, head size
12):

| Group | Bytes | Tier |
|---|---:|---|
| fp32 K/V | 196,608 | PSRAM |
| int8 K/V | 49,152 | PSRAM |
| scales | 16,384 | PSRAM |
| rotary table | 49,152 | PSRAM |
| hot window | 12,288 | internal |

The int8 copies exist even though head size 12 never reads them. The planner
counts them, and the benchmark records them, until a validated optimisation
removes them.

## Host gate

`host/kv_probe.c` loads the committed synthetic fixture and checks:

- the byte counts above against the live geometry;
- a fresh cache has `length == 0`;
- prefill advances the length one position at a time;
- a forward with a gap or past the capacity is refused and leaves the length
  unchanged;
- reset plus replay reproduces the logits bit for bit;
- truncate plus replay reproduces the logits bit for bit;
- an identical prompt reuses all but the last token and reproduces the
  cold-prefill logits;
- a partially shared prompt reuses exactly the common tokens and reproduces a
  cold prefill of the modified prompt;
- a disjoint prompt and a changed identity reuse nothing;
- reset forgets the retained prefix;
- commit refuses a gap and a negative position;
- free returns the manager to zero;
- a 64-position context sizes the caches down and reproduces the
  full-context logits, and a refused context leaves the live model working.

The golden top-1 and top-2 sequences still match after the isolation:
`host_probe` reports `t1A_vs_frozen=MATCH` and `t2A_vs_frozen=MATCH`.
