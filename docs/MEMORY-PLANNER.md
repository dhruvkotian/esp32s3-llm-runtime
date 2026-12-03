# Memory planner

v0.4.0 Stage 2. The planner answers one question before the runtime allocates
anything: can this model, with this configuration, be loaded on this board?
It is pure arithmetic. It does not open the model, allocate memory or change
the live model.

- Header: `src/rt_plan.h`
- Implementation: `src/rt_plan.c`
- Host gate: `make -C host check-plan`
- Allocation inventory it is built from: `docs/ALLOCATIONS.md`

## API

```c
rt_plan_model_t  model = { ... };   // geometry and header byte totals
rt_plan_config_t cfg   = { ... };   // build flags, heaps, active model
rt_plan_t        plan;
rt_plan_item_t   items[64];

int rc = rt_plan_compute(&model, &cfg, &plan, items, 64);
if (rc == 0 && plan.status == RT_PLAN_SUPPORTED) {
    // safe to load
}
```

`items` is optional. Pass `NULL, 0` when only the totals are needed; the
verdict and the per-phase totals are identical.

## Runtime API

`LlmRuntime` exposes the same plan without the engine headers:

```cpp
LlmRuntime::ModelInfo model;
rt.findModel("/sdcard/models", "stories260k-q8", &model);

LlmRuntime::MemoryRequirements r = rt.requiredMemory(model, cfg);
if (!r.ok()) {
    Serial.println(r.statusName());   // INSUFFICIENT_INTERNAL, ...
    Serial.println(r.failedItem);     // "int8 weights slab"
}
```

`requiredMemory()` takes the live `rt_mem_snapshot()` and, when a model is
loaded, the active model's working set, so the same call answers both "can this
load?" and "can this switch?" It allocates nothing. `Config::contextLength`
is applied first: 0 keeps the model's ctx, and a value from 16 to `seq` sizes
the KV caches and rotary table to that capacity. `loadModel()` runs the check
after inspection and before `rt_core_load_ctx()`, so a refusal leaves the
running model exactly as it was and returns `RT_ERR_PLAN_INTERNAL`,
`RT_ERR_PLAN_PSRAM`, `RT_ERR_PLAN_FRAGMENTED` or `RT_ERR_PLAN_SWITCH`.

The error message names the largest allocation that did not fit and the tier's
free bytes. `Config::requirePsram` defaults to true, and `begin()` returns
`RT_ERR_NO_PSRAM` before any model is touched when the part is absent. A caller
that sets it to false opts into the no-PSRAM profile: `add()` then plans every
external-tier item in internal memory, and a model that does not fit is
`INSUFFICIENT_INTERNAL` rather than a phantom PSRAM shortfall. See
`docs/NO-PSRAM.md` for the board capture.

`Config::stackFloor` is the minimum calling-task headroom the caller accepts.
The default is the 2,236 B measured in the Stage 1 stress run. The plan reports
`stackHeadroom`, `stackFloor` and `stackOk` separately from the heap verdict,
because the high-water mark is a lifetime minimum and a deep earlier phase does
not mean the load itself is unsafe.

## Caveats

The plan is a prediction, not a guarantee. It is computed from one heap
snapshot and the runtime's allocation list. The allocator can still fail
later if the heap fragments further, if another task allocates, or if the
platform's I/O buffers grow. The preflight removes the avoidable failures that
come from loading a model that cannot fit; it does not make every later
allocation infallible. `rt_core_load()` still stages and validates, and a
failed switch still rolls back.

The 2,236 B stack floor from the Stage 1 stress run remains in force. The
1,036 B inspect-first high-water mark is recorded as an observation, not as a
new floor. One improved execution path is not enough to redefine the safety
boundary. Stage 3 and Stage 6 repeat the stress measurement before the default
changes.

## What it computes

The plan is built from the same expressions the runtime uses, in the order the
runtime uses them. Every row is an `rt_plan_item_t` with a name, a phase mask,
a tier, the requested size and the size after alignment. The five phases are:

| Phase | What is live |
|---|---|
| inspect | the 4 KiB header, the manifest text, and optionally a full-file hash |
| load | model blob, state, int8 weights, norms, tokenizer, worker stack, sidecar |
| steady | the resident set after the load, including the retained blob |
| decode | steady plus the prompt ids and the two tokenizer scratch buffers |
| switch | candidate resident set plus the previous model and its blob |

Inspect transients are sequential, so the inspect phase costs the largest of
them, not their sum. Every other phase is a sum.

The item list covers the categories the Stage 2 requirements name: runtime
structures, metadata, INT8 weights, FP32 KV caches, INT8 KV copies, KV scales,
rotary tables, the hot attention window, expert staging, the attention worker
stack, DMA workspace, temporary buffers, alignment and allocator overhead, and
an optional caller reserve.

## Expert source and hot set (Stage 4C)

`rt_plan_model_t` carries the sidecar header, router and expert-block sizes, and
`rt_plan_config_t` carries the source, policy and requested capacity. With
`moe_source = 0` the planner counts the whole sidecar file, which is the v0.3.0
form. With `moe_source = 1` it counts `header + router` for the streamed mapping
and `slots * expert_bytes` for the arena. `slots` follows `cache_alloc()`:
`DISABLED` keeps one block, a zero capacity means two, and the result is
clamped to `MOE_MAX_CACHE_SLOTS` and the expert count. A capacity below one
block falls back to the whole-file term.

The plan reports the breakdown as `kv_psram`, `kv_internal`,
`moe_sidecar_psram`, `moe_cache_psram`, `moe_staging_psram` and
`moe_cache_slots`. `moe_staging_psram` is a subset of `moe_cache_psram`, not an
extra allocation: it is the single verified block kept under `DISABLED`.
`LlmRuntime::MemoryRequirements` mirrors these fields.

`requiredMemory()` includes the declared sidecar, so the same call answers how
much PSRAM is free for experts and how much KV occupies. Re-planning with a
smaller `Config::moeCacheBytes` or with `moePolicy = DISABLED` answers the
reduced-capacity and cache-disabled questions. `loadModel()` plans only the
dense model, because a sidecar that does not fit must leave the model usable;
`bindMoe()`, `rebindMoe()` and `setMoeCache()` refresh the active plan
afterwards.

The Stage 4D capture confirms the split on the board: `psramLoad` is a common
base plus the sidecar term plus the arena term, and the four-slot plan reports
698,240 B of arena for four 174,560 B blocks. See `docs/EXPERT-CACHE.md`.

## Accounting rules

1. **Requested is not actual.** Each item is rounded to the allocator
   granularity (`alloc_align`, 4 on the target) and the per-allocation
   metadata (`alloc_header`, 0 on the target) is added. The board capture
   `logs/hw/mem_bench_alloc_2026-11-29.log` shows that
   `heap_caps_get_allocated_size()` returns the request for every allocation
   at or above 18 bytes, so the planner does not apply a percentage.
2. **Contiguous blocks matter.** The planner tracks the largest single request
   in each tier and compares it with the snapshot's `largest` block. Total free
   bytes alone are not enough.
3. **The two stacks are separate.** The 4,096 B attention worker stack is a
   heap allocation and is counted. The calling task's remaining stack is
   `mem.stack_free`, reported as `stack_headroom` and compared with
   `stack_floor`. They are never added together. The floor is supplied by the
   caller from measured stress runs, not invented by the planner.
4. **The blob is retained.** `rt_core_load()` keeps the validated blob as the
   rollback source, so it is resident in every phase after the load.
5. **No universal multiplier.** There is no `2.8%` or similar constant. A
   caller that wants headroom sets `reserve_internal` or `reserve_psram`; the
   default is zero.
6. **The cache is not the switch path.** `rt_core_load()` uses
   `model_commit()`, not `model_apply()`, so the `MODEL_CACHE_SLOTS` blobs are
   not counted.

## Int8 placement

`llm_int8_alloc()` first tries one internal slab holding all eight quantised
matrices and their scales. If no single block can take it, it keeps `tok_emb`
in PSRAM and places the other seven biggest-first, each internal when a block
is available. The planner reproduces both branches:

- `slab <= free_after_state` and `slab <= largest_after_state`: one internal
  `int8 weights slab` item;
- otherwise: `int8 weights tok_emb` in PSRAM, then the seven matrices in
  descending size order.

`largest_after_state` subtracts the internal state total from the snapshot's
largest block. That is conservative: the state allocations may not all come
from the largest block. On the reference board it reproduces the measured
stories260k split of 227,840 B internal and 32,768 B PSRAM for the quantised
bytes.

The int8 KV buffers are counted whenever `kv_int8` is set, even when an
unsupported head size disables the fast path. That is what the runtime actually
allocates today. Making the allocation conditional is a separate optimisation,
to be measured after the planner is validated.

## Switch accounting

`rt_plan_compute()` reports `switch_internal` and `switch_psram` as the
conservative sum of both working sets and both blobs. The verdict depends on
the switch the caller asks for:

- **Default (`require_both_resident == false`).** The runtime frees the old
  working set before it commits the candidate and keeps the old blob as the
  rollback source. The internal peak is the larger of the two working sets;
  the old blob, the staged candidate blob and the larger PSRAM working set are
  live together. This is the path `rt_core_load()` uses today.
- **`require_both_resident == true`.** A non-destructive switch: the old
  working set must stay usable while the candidate is committed, so both must
  fit in the tier at once. The plan returns
  `RT_PLAN_INSUFFICIENT_SWITCH_MEMORY` when they do not.

The peak is compared with the tier's total capacity, not with the current free
bytes. The old model is already resident, so free bytes alone would understate
what the switch has to hold.

### Placement on the destructive path

The peak and the placement are different questions. For the default
destructive switch, the candidate is committed after the old working set is
freed, so the planner adds the active working set back to the free bytes before
it places the candidate. Without that, switching from a small model back to a
large one would be refused even though the runtime has room: the free count
while the small model is resident is smaller than the large model's working
set. The host test pins this case.

The largest contiguous block is a harder question. Freeing the old working set
can coalesce blocks, so the post-drop largest block is at least the current
one but may be larger. The planner keeps the current `largest` value. That is
conservative for the int8 placement: it may choose the PSRAM fallback when the
real heap would have taken the slab. The total bytes are unchanged, and the
internal figure is then an understatement, never an overstatement. On the
reference board PSRAM is plentiful, so this does not change the verdict.
Predicting coalescing is deferred until the runtime records the pre-load
largest block and the planner can use it.

For `require_both_resident`, the candidate is placed in the current free bytes
because the old working set is still live.

## Statuses

| Status | Meaning | Runtime error |
|---|---|---|
| `SUPPORTED` | every phase fits, including the largest contiguous request | `RT_OK` |
| `INSUFFICIENT_INTERNAL` | internal SRAM cannot supply the resident set | `RT_ERR_PLAN_INTERNAL` |
| `INSUFFICIENT_PSRAM` | PSRAM is present but cannot supply the resident set | `RT_ERR_PLAN_PSRAM` |
| `FRAGMENTATION_RISK` | total free bytes suffice but no single block is large enough | `RT_ERR_PLAN_FRAGMENTED` |
| `INSUFFICIENT_SWITCH_MEMORY` | the switch peak does not fit next to the active model | `RT_ERR_PLAN_SWITCH` |

`failed_item` points at the largest item in the tier that failed, so a caller
can name the allocation that did not fit. `rt_plan_t.failed_name` carries the
name even when the caller passed no item array.

## Agreement with the Stage 1 capture

The host test pins the plan against `logs/hw/mem_bench_2026-11-29.log`:

| Quantity | Measured | Planned | Note |
|---|---:|---:|---|
| stories260k internal load | 281,188 | 285,476 | +1.5%, includes the 4 KiB worker stack |
| stories260k PSRAM load | 1,394,264 | 1,360,640 | -2.4%, see the residual below |
| stories260k KV internal | 20,480 | 20,480 | exact |
| stories260k KV PSRAM | 1,032,192 | 1,032,192 | exact |
| synthetic48 KV PSRAM | 311,296 | 311,296 | exact |
| synthetic48 int8 slab | not isolated | 135,168 | the plan chooses the slab branch |

The PSRAM load is about 33.6 KiB below the measured delta. That residual is
not a tensor. It is consistent with the file-system and SD driver workspace
the first read allocates: the switch deltas, which do not re-open the card for
the first time, match the model to within a few percent. The planner models
the runtime's allocations, not the platform's I/O buffers, and the host test
allows a 3% band. The internal direction is the safe one: the plan is slightly
above the measurement.

## Board validation

`logs/hw/mem_bench_plan_2026-11-29.log` runs the planner inside
`examples/mem_bench` and prints the plan next to the measured heap. The sketch
inspects first, snapshots the heap, plans, loads, and prints `PLANCHECK`.
`SWITCHCHECK` compares the conservative switch peak with the low-water mark
since boot.

| Quantity | Measured | Planned | Delta |
|---|---:|---:|---:|
| stories260k internal load | 281,188 | 285,476 | +4,288 (+1.5%) |
| stories260k PSRAM load | 1,394,264 | 1,360,640 | -33,624 (-2.4%) |
| switch internal peak | 293,252 | 328,064 | +34,812 (+11.9%) |
| switch PSRAM peak | 2,763,744 | 3,160,992 | +397,248 (+14.4%) |

The switch peak is an upper bound by construction: it adds both working sets,
while the runtime frees the old one first. The 12 to 14 percent overestimate is
the price of a rollback-safe refusal that does not depend on allocator
coalescing.

The capture also records that the calling task's high-water mark is 1,036 B,
below the 2,236 B Stage 1 floor. That is not a planner regression. This sketch
now calls `inspectModel()` before the load and holds two `ModelInfo` values, so
the deepest point is earlier and deeper than in Stage 1. The planner reports
the headroom it was given and keeps `stack_ok` separate from the heap verdict.
The 2,236 B floor stays in force until repeated stress runs establish a more
representative minimum. A single improved path is not enough to redefine the
safety boundary.

## Board acceptance test

`examples/mem_plan/` checks the parts that only the board can show. The
capture is `logs/hw/mem_plan_2026-11-29.log` (3,064 bytes, SHA-256
`56fbb0dd5e2b45956d710ae2073933bbe1ce6c1530ce0f2a962e0fbe7a392128`), 19
checks, 0 failures:

- `requiredMemory()` leaves both heaps byte-for-byte unchanged;
- an oversized internal model returns `INSUFFICIENT_INTERNAL`, names `hot k
  window`, and allocates nothing;
- a long-context model returns `INSUFFICIENT_PSRAM` with `RT_ERR_PLAN_PSRAM`,
  names `kv fp32 keys`, and allocates nothing;
- the switch plan reports a peak larger than either model alone, and both
  switches load;
- 50 inspections return the same free counts;
- a malformed manifest is refused with `RT_ERR_MANIFEST` before allocation,
  and the active model still generates.

The no-PSRAM status is covered by the host gate, because the board has an 8 MB
OPI part. The largest-block refusal is also a host case: it needs a heap the
sketch cannot create without changing the board.

The existing switch regression also runs with the preflight in place:
`logs/hw/model_switch_plan_2026-11-29.log` (1,248 bytes, SHA-256
`76902df24a0ee253753c08701fef80aa0a846637641f36a09e70571ee010e765`), 23
checks, 0 failures, including the truncated and missing candidate cases that
prove a refused load leaves the active model usable.

## Edge cases in the host gate

`host/plan_probe.c` covers:

- the stories260k and synthetic48 plans above;
- synthetic48 counting the INT8 KV buffers that its head size never uses;
- oversized internal memory refused before any allocation;
- insufficient PSRAM with its own status;
- a board with no PSRAM at all;
- a fragmented internal heap that fails on the largest block, not the total;
- an A to B switch that reports both working sets and both blobs;
- a switch back whose candidate is larger than the free bytes alone, which the
  destructive path must accept because the old working set is freed first;
- a non-destructive switch that does not fit;
- a failed switch naming the allocation even with no item array;
- an invalid geometry that returns an error;
- a short item array and a `NULL` item array that change no total;
- the inspect phase using the largest transient, not the sum.
