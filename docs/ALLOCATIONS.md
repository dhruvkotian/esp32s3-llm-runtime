# Allocation inventory

v0.4.0 Stage 2, commit 1. This is the complete list of allocations the runtime
makes for a `.m8` model, an MOE1 sidecar and one generation. It exists so the
memory planner models the code that runs, not an idealised tensor sum.

Stage 3A moved the context-sized rows below into `src/core/kv_cache.c`. The
expressions, tiers and lifetimes are unchanged; `docs/KV-CACHE.md` describes
the manager and reconciles its totals with the Stage 1 measurement.

Every row states what the engine requests, which heap tier it prefers, when it
is live and which phase it belongs to. The actual allocator reservation is
`rt_alloc_size(ptr)`, added in this commit; `examples/mem_bench` prints it for
a range of sizes. The planner in the next commit uses the same hook and the
same phase names.

Symbols:

| Symbol | Meaning |
|---|---|
| `D` | `dim` |
| `H` | `hidden` |
| `L` | `layers` |
| `Nh` | attention heads |
| `Nkv` | key/value heads |
| `V` | vocabulary size |
| `C` | effective context, `ctx` clamped to `seq` |
| `hs` | `D / Nh` |
| `kv` | `Nkv * hs` |
| `S(x)` | `x` rounded up to a 16-byte stride |
| `A(x)` | `x` rounded up to the allocator's alignment |

The published build has `KV_INT8 1`, `DUAL_CORE 1`, `DMA_PREFETCH 0` and
`HOT_POS 16` (`src/core/bench_cfg.h`). The planner reads the same constants,
so a build that changes them changes the plan.

## Model state (`src/core/llm.c`, `llm_alloc_state`)

| # | Field | Requested | Tier | Align | Phase | Lifetime |
|---|---|---:|---|---|---|---|
| 1 | `x` | `D * 4` | internal | default | load | model |
| 2 | `xb` | `D * 4` | internal | default | load | model |
| 3 | `xb2` | `D * 4` | internal | default | load | model |
| 4 | `qbuf` | `D * 4` | internal | default | load | model |
| 5 | `hb` | `H * 4` | internal | default | load | model |
| 6 | `hb2` | `H * 4` | internal | default | load | model |
| 7 | `att` | `C * 4` | internal | default | load | model |
| 8 | `logits` | `V * 4` | internal | default | load | model |
| 9 | `key_cache` | `L * C * kv * 4` | PSRAM | default | load | model |
| 10 | `value_cache` | `L * C * kv * 4` | PSRAM | default | load | model |
| 11 | `key_q` | `L * C * kv` | PSRAM | 16 | load | model |
| 12 | `value_q` | `L * C * kv` | PSRAM | 16 | load | model |
| 13 | `key_scale` | `L * C * Nkv * 4` | PSRAM | default | load | model |
| 14 | `value_scale` | `L * C * Nkv * 4` | PSRAM | default | load | model |
| 15 | `ktmp` | `kv * 4` | internal | default | load | model |
| 16 | `vtmp` | `kv * 4` | internal | default | load | model |
| 17 | `kdeq` | `hs * 4` | internal | default | load | model |
| 18 | `vdeq` | `hs * 4` | internal | default | load | model |
| 19 | `qpad` | `Nh * q_stride` | internal | 16 | load | model |
| 20 | `qscale` | `Nh * 4` | internal | default | load | model |
| 21 | `a8` | `C` | internal | 16 | load | model |
| 22 | `att2` | `C * 4` | internal | default | load | model |
| 23 | `a8_2` | `C` | internal | 16 | load | model |
| 24 | `khot` | `L * Nkv * 16 * hs * 4` | internal | default | load | model |
| 25 | `vhot` | `L * Nkv * 16 * hs * 4` | internal | default | load | model |
| 26 | `qx` | `max(S(H), S(D))` | internal | 16 | load | model |
| 27 | `rope_cos` | `C * (D / 2) * 4` | PSRAM | default | load | model |
| 28 | `rope_sin` | `C * (D / 2) * 4` | PSRAM | default | load | model |
| 29 | worker stack | `4096` | internal | task | first forward | model |

Rows 22 and 23 exist only with `DUAL_CORE`. The worker stack is created on the
first forward pass (`dc_start`), which is inside the load sanity check on a
device build. The planner counts it in the load phase.

`al()` tries the requested tier and falls back to PSRAM when an internal
allocation fails. That fallback keeps the runtime alive but moves a hot buffer
to the slow tier, so the planner treats these rows as internal requirements and
reports `INSUFFICIENT_INTERNAL` rather than silently accepting the spill.

Rows 11 to 14 are allocated even when `hs` is outside 8/16/32. The int8 KV
fast path is guarded, but `KV_INT8` is a compile-time choice, so
`synthetic48` (hs 12) still pays for the int8 caches and scales. The planner
counts them until a later commit makes the allocation conditional.
`q_stride` is 16 for 8- and 16-wide heads and 32 for a 32-wide head; the
fallback still reserves 16.

## Int8 weights (`src/core/llm.c`, `llm_int8_alloc`)

The eight matrices are `tok_emb`, `wq`, `wk`, `wv`, `wo`, `w1`, `w2`, `w3`.
For matrix `i` with `rows[i]` and `cols[i]`:

```
stride[i] = S(cols[i])
q[i]      = rows[i] * stride[i]
scale[i]  = rows[i] * 4
```

| # | Item | Requested | Tier | Align | Phase | Lifetime |
|---|---|---:|---|---|---|---|
| 30 | int8 slab | `sum(q[i] + scale[i])` | internal preferred | 16 | load | model |

If no contiguous internal block can take the whole slab, the engine frees the
failed slab and allocates biggest-first. The tied embedding (`tok_emb`) stays
in PSRAM so the 4 KiB attention-worker stack can still be created; the other
seven matrices and their scales try internal and fall back to PSRAM per
matrix. The planner models both branches:

- preferred: one internal block of `sum(q + scale)`;
- fallback: `tok_emb` in PSRAM, the remaining seven matrices placed
  biggest-first, each one internal if the current largest block and free bytes
  allow it, otherwise PSRAM.

The fallback is why the published `stories260k` split is 227,840 B internal and
32,768 B PSRAM for the quantised bytes, not one 260,608 B block.

## Model blob and norms (`src/core/model_lib.c`, `model_commit`)

| # | Item | Requested | Tier | Align | Phase | Lifetime |
|---|---|---:|---|---|---|---|
| 31 | model blob | `file_bytes` | PSRAM | default | load | retained for rollback |
| 32 | `rms_store` | `(2 * L * D + D) * 4` | PSRAM | default | load | model |
| 33 | tokenizer `vocab` | `V * sizeof(char *)` | internal | default | load | model |
| 34 | tokenizer `scores` | `V * 4` | internal | default | load | model |
| 35 | tokenizer `pool` | `tok_bytes + V + 1` | internal | default | load | model |
| 36 | tokenizer `sorted` | `V * 4` | PSRAM | default | load | model |

The blob is the rollback source and is not freed on a switch. `rms_store` is
deliberately PSRAM: moving it internal was measured to push the int8 matrices
out and cost throughput.

The tokenizer arrays use plain `malloc`/`calloc`, so on the device they come
from the default internal heap. `sizeof(char *)` is 4 on the target and 8 on a
64-bit host; a host plan therefore overstates this row by `V * 4` bytes.

Row 36 is the binary-search index. It is allocated through the platform
boundary from PSRAM, so a large vocabulary does not compete with the model's
internal working set. It is built once by `tok_parse()` and freed with the
tokenizer.

## MOE1 sidecar (`src/core/moe.c`, `moe_bind`)

| # | Item | Requested | Tier | Align | Phase | Lifetime |
|---|---|---:|---|---|---|---|
| 37 | sidecar blob | `moe_bytes` | PSRAM | 16 | bind | sidecar |
| 38 | `moe_ctx_t` | `sizeof(moe_ctx_t)` | internal | default | bind | sidecar |
| 39 | `buf0` | `D * 4` | internal | 16 | bind | sidecar |
| 40 | `buf1` | `D * 4` | internal | 16 | bind | sidecar |
| 41 | trace | `4096 * sizeof(moe_trace_rec_t)` | PSRAM | default | bind | sidecar |
| 42 | `dense_blob` | `2*L*H*S(D) + L*D*S(H) + 2*L*H*4 + L*D*4` | PSRAM | 16 | bind | sidecar |

The trace is optional: a failed allocation disables tracing, not the MoE path.
The planner still counts it because the published benchmark build uses it.

With `MOE_MAX_EXPERTS` at 8, `sizeof(moe_trace_rec_t)` is 116 bytes, so row 41
is 475,136 bytes; at the old cap of 4 it was 80 bytes and 327,680 bytes. Row 37
grows by 544 bytes at the same time because the per-expert counters and the
resolved router widen. The 4-expert sidecar still has the same payload, so the
cap is a limit rather than a new default.

`dense_blob` is the backbone FFN backup. It exists because mode A stages an
expert into the backbone arena and a layer disabled after a transfer needs its
rows back. The arena itself is the existing int8 slab, not a second allocation.

In STREAMED mode (sidecar version 3) row 37 is replaced by two allocations:
the header and router (`4096 + router_bytes`, PSRAM, 16-byte aligned) and a
hot-set arena of `slots * expert_bytes`, PSRAM and 16-byte aligned. `DISABLED`
uses one slot, the other policies default to two, and `slots` is clamped to
`MOE_MAX_CACHE_SLOTS` and the expert count. Stage 4C adds both terms to the
planner, so a streamed plan no longer counts the whole sidecar file. The
planner reports the mapping, the arena, the slot count and the single staging
block separately in `rt_plan_t` and `LlmRuntime::MemoryRequirements`. A
requested capacity below one expert block falls back to the resident whole-file
term, which is the conservative form.

## Transient allocations

| # | Item | Requested | Tier | Phase | Lifetime |
|---|---|---:|---|---|---|
| 43 | probe header | `4096` | PSRAM | inspect | one probe |
| 44 | manifest text | `min(file_bytes + 1, 8193)` | PSRAM | inspect | one parse |
| 45 | hash buffer | `file_bytes` | PSRAM | full hash | one hash |
| 46 | tokenizer scratch `buf` | `max_token_length * 2 + 4` | internal | decode | one encode |
| 47 | tokenizer scratch `cand` | `max_token_length * 2 + 4` | internal | decode | one encode |
| 48 | prompt ids | `C * 4` | internal | decode | reused until `end()` |

Inspection is deliberately bounded: it reads the 4 KiB header, the embedded
tokenizer and the manifest, and it never allocates the inference working set.
A full-file hash is an explicit option and costs one file-sized buffer.

## Placement and accounting rules

1. **Requested is not actual.** Every allocation is rounded to the allocator's
   alignment and carries allocator metadata. `rt_alloc_size()` reports the
   reservation. The planner sums per-allocation reservations; it does not
   apply a percentage.
2. **Contiguous blocks matter.** Total free bytes are not enough. The planner
   compares the largest single request in each tier with the largest free
   block and reports `FRAGMENTATION_RISK` when the total would fit but no
   single block would.
3. **The two stacks are separate.** The 4,096 B attention-worker stack is a
   heap allocation and is counted. The loop task's remaining stack is measured
   with `uxTaskGetStackHighWaterMark`; it is not heap and is not double
   counted. The planner reserves the measured minimum headroom separately.
4. **The blob is retained.** A model switch keeps the previous blob as the
   rollback source. The switch phase counts the old blob plus the candidate
   blob plus the candidate working set.
5. **The cache is not the switch path.** `rt_core_load()` uses
   `model_commit()`, not `model_apply()`, so the three `MODEL_CACHE_SLOTS`
   blobs are not allocated on the runtime path. The planner does not count
   them. `model_apply()` users should add them explicitly.

## Measured reference

The Stage 1 capture (`logs/hw/mem_bench_2026-11-29.log`) gives the actual
deltas the planner must reproduce:

| Quantity | stories260k-q8 | synthetic48-q8 |
|---|---:|---:|
| Container bytes | 290,816 | 147,456 |
| Internal delta on load | 281,188 | 159,848 (switch) |
| PSRAM delta on load | 1,394,264 | 321,908 (switch) |
| KV total | 1,052,672 | 323,584 |
| KV in PSRAM | 1,032,192 | 311,296 |
| KV in internal | 20,480 | 12,288 |

The dense load's PSRAM delta is about 35.7 KiB above the sum of the container,
the PSRAM-resident embedding, `rms_store` and the KV table. That residual is
allocator reservation, not a tensor. The planner includes it as a measured
reserve and the next commit compares the predicted peak with these deltas
within a stated tolerance. It is not applied as a universal multiplier.

## Reproduce

```sh
make -C host check-alloc
arduino-cli compile --fqbn "$FQBN" --library . --warnings all \
  --output-dir /tmp/arduino-out examples/mem_bench
```

The `ALLOC` lines in a fresh capture are the board's requested-versus-actual
table. `MEM` lines are the phase snapshots the planner is checked against.
`logs/hw/mem_bench_alloc_2026-11-29.log` is the first such capture. It shows
that `heap_caps_get_allocated_size()` returns the requested size for every
allocation at or above 18 bytes, and rounds only the 1 to 17 byte requests to a
4-byte boundary. The planner therefore models alignment per allocation and
does not add a percentage. The remaining gap between a tensor sum and a phase
delta comes from whole structures and I/O workspace, which the itemised plan
lists by name.
