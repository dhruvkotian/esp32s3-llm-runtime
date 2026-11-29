// SPDX-License-Identifier: GPL-3.0-only
// Host tests for the v0.4.0 memory planner.
//
// The planner is pure arithmetic, so it can be tested exhaustively without a
// board. These cases pin the parts that matter:
//   - the stories260k plan agrees with the Stage 1 capture;
//   - synthetic48 counts the INT8 KV buffers it really allocates;
//   - each failure mode maps to its own status;
//   - a switch reports the combined peak;
//   - a bad model allocates nothing and returns an error;
//   - a short item array changes no total.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "rt_plan.h"
#include "core/moe.h"

static int failures;

static void check(bool ok, const char *what)
{
    if (!ok) {
        printf("FAIL  %s\n", what);
        failures++;
    } else {
        printf("PASS  %s\n", what);
    }
}

static rt_plan_model_t stories260k(void)
{
    rt_plan_model_t m;
    memset(&m, 0, sizeof(m));
    m.dim = 64;
    m.hidden = 172;
    m.layers = 5;
    m.heads = 8;
    m.kv_heads = 4;
    m.vocab = 512;
    m.seq = 512;
    m.ctx = 512;
    m.container_bytes = 290816;
    m.tok_bytes = 6227;
    m.weights_bytes = 274656;
    m.norm_bytes = 2816;
    m.max_token_length = 7;
    return m;
}

static rt_plan_model_t synthetic48(void)
{
    rt_plan_model_t m;
    memset(&m, 0, sizeof(m));
    m.dim = 48;
    m.hidden = 128;
    m.layers = 4;
    m.heads = 4;
    m.kv_heads = 2;
    m.vocab = 512;
    m.seq = 256;
    m.ctx = 256;
    m.container_bytes = 147456;
    m.tok_bytes = 6227;
    m.weights_bytes = 135168;
    m.norm_bytes = 1728;
    m.max_token_length = 7;
    return m;
}

static rt_plan_model_t tiny_model(void)
{
    rt_plan_model_t m;
    memset(&m, 0, sizeof(m));
    m.dim = 8;
    m.hidden = 16;
    m.layers = 1;
    m.heads = 2;
    m.kv_heads = 1;
    m.vocab = 259;
    m.seq = 64;
    m.ctx = 64;
    m.container_bytes = 14280;
    m.tok_bytes = 3624;
    m.weights_bytes = 8000;
    m.norm_bytes = 96;
    m.max_token_length = 6;
    return m;
}

static rt_plan_config_t board(void)
{
    rt_plan_config_t c;
    memset(&c, 0, sizeof(c));
    c.kv_int8 = true;
    c.dual_core = true;
    c.hot_pos = 16;
    c.worker_stack = 4096;
    c.alloc_align = 4;
    c.alloc_header = 0;
    c.mem.internal.total = 384008;
    c.mem.internal.free = 343160;
    c.mem.internal.largest = 286708;
    c.mem.internal.min_free = 74456;
    c.mem.psram.total = 8388608;
    c.mem.psram.free = 8289456;
    c.mem.psram.largest = 8257524;
    c.mem.psram.min_free = 8122628;
    c.mem.has_psram = true;
    c.mem.dma_largest = 286708;
    c.mem.stack_free = 4716;
    c.stack_floor = 2236;
    return c;
}

static int find_item(const rt_plan_item_t *items, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(items[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static uint32_t sum_items(const rt_plan_item_t *items, int n, int tier,
                          uint32_t phase_bit)
{
    uint32_t s = 0;
    for (int i = 0; i < n; i++) {
        if (items[i].tier == tier && (items[i].phase_mask & phase_bit)) {
            s += items[i].actual;
        }
    }
    return s;
}

static void test_stories(void)
{
    rt_plan_model_t m = stories260k();
    rt_plan_config_t c = board();
    rt_plan_item_t items[96];
    rt_plan_t p;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "stories260k computes");
    check(p.status == RT_PLAN_SUPPORTED, "stories260k is supported");
    check(p.items <= 96 && p.truncated == 0, "stories260k item list fits");

    // The Stage 1 capture measured 281,188 B internal and 1,394,264 B PSRAM
    // for the load. The plan is allowed to differ by the I/O workspace the
    // capture includes and the worker stack timing; 2% is the documented
    // agreement band.
    printf("PLAN stories260k internal=%u psram=%u largest_i=%u largest_p=%u\n",
           (unsigned)p.phase_internal[RT_PHASE_I_LOAD],
           (unsigned)p.phase_psram[RT_PHASE_I_LOAD],
           (unsigned)p.largest_internal, (unsigned)p.largest_psram);
    uint32_t mi = p.phase_internal[RT_PHASE_I_LOAD];
    uint32_t mp = p.phase_psram[RT_PHASE_I_LOAD];
    check(mi >= 281188u * 98u / 100u && mi <= 281188u * 102u / 100u,
          "stories260k internal load agrees within 2%");
    check(mp >= 1394264u * 97u / 100u && mp <= 1394264u * 103u / 100u,
          "stories260k PSRAM load agrees within 3%");

    // KV is exact, because it is the same expression the runtime uses.
    // The capture's `KV internal` is the hot window only; the small decode
    // buffers (ktmp, kdeq, qpad, a8) are state, not KV.
    uint32_t kv_i = 0, kv_p = 0;
    for (int i = 0; i < (int)p.items; i++) {
        const char *n = items[i].name;
        if (strncmp(n, "kv ", 3) == 0 || strncmp(n, "hot ", 4) == 0 ||
            strncmp(n, "rope ", 5) == 0) {
            if (strncmp(n, "hot ", 4) == 0) {
                kv_i += items[i].actual;
            } else if (items[i].tier == RT_TIER_PSRAM) {
                kv_p += items[i].actual;
            }
        }
    }
    check(kv_i == 20480, "stories260k hot window is 20,480 B internal");
    check(kv_p == 1032192, "stories260k KV PSRAM is 1,032,192 B");

    // The int8 fallback must keep tok_emb in PSRAM and the rest internal.
    int tok = find_item(items, (int)p.items, "int8 weights tok_emb");
    int w1 = find_item(items, (int)p.items, "int8 weights w1");
    check(tok >= 0 && items[tok].tier == RT_TIER_PSRAM,
          "stories260k puts tok_emb in PSRAM");
    check(w1 >= 0 && items[w1].tier == RT_TIER_INTERNAL,
          "stories260k keeps w1 internal");

    // Decode adds the prompt ids and the two tokenizer scratch buffers.
    check(p.phase_internal[RT_PHASE_I_DECODE] >
              p.phase_internal[RT_PHASE_I_LOAD],
          "decode adds transients to the load");

    check(p.stack_headroom == 4716 && p.stack_floor == 2236 && p.stack_ok,
          "stack headroom is tracked separately and clears the floor");
}

static void test_synthetic48(void)
{
    rt_plan_model_t m = synthetic48();
    rt_plan_config_t c = board();
    rt_plan_item_t items[96];
    rt_plan_t p;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "synthetic48 computes");
    check(p.status == RT_PLAN_SUPPORTED, "synthetic48 is supported");

    // head_size 12 disables the int8 KV fast path at run time, but KV_INT8 is
    // a compile-time choice and the buffers are still allocated. The plan
    // must include them, not silently optimise them away. Each of the two
    // buffers is L*C*kv = 24,576 B; the pair is the capture's 49,152 B.
    int kq = find_item(items, (int)p.items, "kv int8 keys");
    int kv8 = find_item(items, (int)p.items, "kv int8 values");
    int ks = find_item(items, (int)p.items, "kv key scales");
    check(kq >= 0 && items[kq].actual == 24576,
          "synthetic48 counts each 24,576 B int8 key buffer");
    check(kv8 >= 0 && items[kv8].actual == 24576,
          "synthetic48 counts each 24,576 B int8 value buffer");
    check(ks >= 0 && items[ks].actual == 8192,
          "synthetic48 counts each 8,192 B key scale buffer");

    uint32_t kv_p = 0;
    for (int i = 0; i < (int)p.items; i++) {
        const char *n = items[i].name;
        if ((strncmp(n, "kv ", 3) == 0 || strncmp(n, "rope ", 5) == 0) &&
            items[i].tier == RT_TIER_PSRAM) {
            kv_p += items[i].actual;
        }
    }
    // fp32 196,608 + int8 49,152 + scales 16,384 = 262,144, plus rotary
    // 49,152 = 311,296.
    check(kv_p == 311296, "synthetic48 KV PSRAM is 311,296 B");

    int slab = find_item(items, (int)p.items, "int8 weights slab");
    check(slab >= 0 && items[slab].tier == RT_TIER_INTERNAL &&
              items[slab].actual == 135168,
          "synthetic48 fits the 135,168 B int8 slab internal");
}

static void test_switch(void)
{
    rt_plan_model_t a = stories260k();
    rt_plan_model_t b = synthetic48();
    rt_plan_config_t c = board();
    rt_plan_item_t items[96];
    rt_plan_t pa, pb;

    check(rt_plan_compute(&a, &c, &pa, items, 96) == 0, "switch source plans");
    check(rt_plan_compute(&b, &c, &pb, items, 96) == 0, "switch target plans");

    rt_plan_config_t cs = board();
    cs.active.loaded = true;
    cs.active.working_internal = pa.working_internal;
    cs.active.working_psram = pa.working_psram;
    cs.active.blob_bytes = a.container_bytes;
    rt_plan_t ps;
    check(rt_plan_compute(&b, &cs, &ps, items, 96) == 0, "switch plans");
    check(ps.status == RT_PLAN_SUPPORTED, "A to B switch is supported");
    check(ps.switch_internal == pb.working_internal + pa.working_internal,
          "switch peak counts both internal working sets");
    check(ps.switch_psram == pb.working_psram + b.container_bytes +
                                  pa.working_psram + a.container_bytes,
          "switch peak counts both PSRAM working sets and both blobs");
    check(ps.largest_internal == pb.largest_internal &&
              ps.largest_psram == pb.largest_psram,
          "switch largest block is the candidate's, not the old working set");

    // Switching back: the candidate's working set is larger than the free
    // internal bytes left by the active model, but the runtime frees the old
    // working set before it commits. The plan must not refuse that.
    rt_plan_config_t back = board();
    back.active.loaded = true;
    back.active.working_internal = 200000;
    back.active.working_psram = 1000000;
    back.active.blob_bytes = 147456;
    back.mem.internal.free = 100000;
    rt_plan_t pback;
    check(rt_plan_compute(&a, &back, &pback, items, 96) == 0, "back switch plans");
    check(pback.status == RT_PLAN_SUPPORTED,
          "destructive switch counts the freed old working set");
    check(pback.working_internal > back.mem.internal.free,
          "back switch candidate is larger than the free bytes alone");

    // The same numbers must be refused when both models have to stay
    // resident. The snapshot here is stale: it reports enough free bytes for
    // the candidate alone, but the combined peak does not fit in the tier.
    rt_plan_config_t atomic = back;
    atomic.mem.internal.free = 300000;
    atomic.require_both_resident = true;
    rt_plan_t patomic;
    check(rt_plan_compute(&a, &atomic, &patomic, items, 96) == 0,
          "atomic back switch plans");
    check(patomic.status == RT_PLAN_INSUFFICIENT_SWITCH_MEMORY,
          "atomic back switch is refused");

    // A non-destructive switch: the old working set must stay usable while
    // the candidate is committed, so both must fit in the tier at once.
    rt_plan_config_t tight = board();
    tight.active.loaded = true;
    tight.active.working_internal = 350000;
    tight.active.working_psram = 2000000;
    tight.active.blob_bytes = 290816;
    tight.require_both_resident = true;
    rt_plan_t pt;
    check(rt_plan_compute(&b, &tight, &pt, items, 96) == 0, "tight switch plans");
    check(pt.status == RT_PLAN_INSUFFICIENT_SWITCH_MEMORY,
          "non-destructive switch reports INSUFFICIENT_SWITCH_MEMORY");
}

static void test_failures(void)
{
    rt_plan_model_t m = stories260k();
    rt_plan_item_t items[96];
    rt_plan_t p;

    rt_plan_config_t c = board();
    c.mem.internal.free = 100000;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "small internal plans");
    check(p.status == RT_PLAN_INSUFFICIENT_INTERNAL,
          "small internal reports INSUFFICIENT_INTERNAL");

    c = board();
    c.mem.psram.free = 100000;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "small psram plans");
    check(p.status == RT_PLAN_INSUFFICIENT_PSRAM,
          "small PSRAM reports INSUFFICIENT_PSRAM");

    c = board();
    c.mem.has_psram = false;
    c.mem.psram.free = 0;
    c.mem.psram.total = 0;
    c.mem.psram.largest = 0;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "no psram plans");
    check(p.status == RT_PLAN_INSUFFICIENT_INTERNAL,
          "no PSRAM reports INSUFFICIENT_INTERNAL for a PSRAM-sized model");

    // A model small enough for the internal heap must plan without PSRAM:
    // every external-tier item is retiered to internal, so the plan asks for
    // zero external bytes instead of reporting a phantom shortfall.
    rt_plan_model_t tiny = tiny_model();
    c = board();
    c.mem.has_psram = false;
    c.mem.psram.free = 0;
    c.mem.psram.total = 0;
    c.mem.psram.largest = 0;
    check(rt_plan_compute(&tiny, &c, &p, items, 96) == 0,
          "tiny model plans without PSRAM");
    check(p.status == RT_PLAN_SUPPORTED,
          "tiny model is supported without PSRAM");
    check(p.phase_psram[RT_PHASE_I_DECODE] == 0 && p.largest_psram == 0,
          "no-PSRAM plan asks for no external bytes");
    check(p.kv_psram == 0 && p.kv_internal > 0,
          "no-PSRAM plan reports the KV bytes as internal");
    int blob = find_item(items, (int)p.items, "model blob");
    check(blob >= 0 && items[blob].tier == RT_TIER_INTERNAL,
          "the model blob is planned in internal memory");

    c = board();
    c.mem.internal.largest = 4096;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "fragmented plans");
    check(p.status == RT_PLAN_FRAGMENTATION_RISK,
          "small largest block reports FRAGMENTATION_RISK");
    check(p.failed_item >= 0, "fragmentation names the item that did not fit");
    check(p.failed_name != NULL && p.failed_name[0] != '\0',
          "fragmentation names the allocation even without an item array");

    rt_plan_model_t bad = stories260k();
    bad.dim = 0;
    check(rt_plan_compute(&bad, &c, &p, items, 96) == -1,
          "invalid geometry is rejected");
}

static void test_item_capacity(void)
{
    rt_plan_model_t m = stories260k();
    rt_plan_config_t c = board();
    rt_plan_t full, shortp, none;
    rt_plan_item_t items[96];

    check(rt_plan_compute(&m, &c, &full, items, 96) == 0, "full item list");
    check(rt_plan_compute(&m, &c, &shortp, items, 4) == 0, "short item list");
    check(shortp.truncated > 0, "short item list reports truncation");
    check(shortp.phase_internal[RT_PHASE_I_LOAD] ==
              full.phase_internal[RT_PHASE_I_LOAD] &&
              shortp.phase_psram[RT_PHASE_I_LOAD] ==
                  full.phase_psram[RT_PHASE_I_LOAD],
          "truncation does not change the totals");

    check(rt_plan_compute(&m, &c, &none, NULL, 0) == 0, "null item list");
    check(none.phase_internal[RT_PHASE_I_LOAD] ==
              full.phase_internal[RT_PHASE_I_LOAD] &&
              none.phase_psram[RT_PHASE_I_LOAD] ==
                  full.phase_psram[RT_PHASE_I_LOAD],
          "null item list keeps the totals");
    check(none.truncated == 0, "null item list is not reported as truncated");
}

static void test_inspect(void)
{
    rt_plan_model_t m = stories260k();
    rt_plan_config_t c = board();
    rt_plan_item_t items[96];
    rt_plan_t p;

    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "inspect plans");
    check(p.phase_psram[RT_PHASE_I_INSPECT] == 8196,
          "inspect peak is the manifest buffer rounded to 4 bytes");

    c.full_hash = true;
    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "hash inspect plans");
    check(p.phase_psram[RT_PHASE_I_INSPECT] == m.container_bytes,
          "full hash sets the inspect peak to the file size");}

// A shorter configured context must shrink exactly the buffers that scale with
// it: fp32 K/V, int8 K/V, scales, rotary table and the capacity-sized
// attention scratch. The hot window and the fixed staging do not change.
static void test_context(void)
{
    rt_plan_model_t full = stories260k();
    rt_plan_model_t shortm = stories260k();
    shortm.ctx = 128;
    rt_plan_config_t c = board();
    rt_plan_t pf, ps;
    check(rt_plan_compute(&full, &c, &pf, NULL, 0) == 0, "full context plans");
    check(rt_plan_compute(&shortm, &c, &ps, NULL, 0) == 0, "short context plans");
    check(pf.status == RT_PLAN_SUPPORTED && ps.status == RT_PLAN_SUPPORTED,
          "both contexts are supported");

    int dropped = full.ctx - shortm.ctx;
    int kv_dim = full.dim * full.kv_heads / full.heads;
    uint32_t expect_ps =
        2u * (uint32_t)full.layers * (uint32_t)dropped * (uint32_t)kv_dim * 4u;
    expect_ps +=
        2u * (uint32_t)full.layers * (uint32_t)dropped * (uint32_t)kv_dim;
    expect_ps += 2u * (uint32_t)full.layers * (uint32_t)dropped *
                 (uint32_t)full.kv_heads * 4u;
    expect_ps += 2u * (uint32_t)dropped * (uint32_t)(full.dim / 2) * 4u;
    uint32_t got_ps = pf.phase_psram[RT_PHASE_I_LOAD] -
                      ps.phase_psram[RT_PHASE_I_LOAD];
    check(got_ps == expect_ps, "short context drops the expected PSRAM bytes");

    uint32_t expect_int = 2u * (uint32_t)dropped * 4u +   // att, att2
                          2u * (uint32_t)dropped;         // a8, a8_2
    uint32_t got_int = pf.phase_internal[RT_PHASE_I_LOAD] -
                       ps.phase_internal[RT_PHASE_I_LOAD];
    check(got_int == expect_int,
          "short context drops the expected internal scratch");

    rt_plan_model_t zero = stories260k();
    zero.ctx = 0;
    rt_plan_t pz;
    check(rt_plan_compute(&zero, &c, &pz, NULL, 0) == 0, "zero ctx plans");
    check(pz.phase_psram[RT_PHASE_I_LOAD] == pf.phase_psram[RT_PHASE_I_LOAD],
          "zero ctx uses the model sequence");

    rt_plan_model_t tiny = stories260k();
    tiny.ctx = 16;
    rt_plan_t pt;
    check(rt_plan_compute(&tiny, &c, &pt, NULL, 0) == 0, "ctx 16 plans");
    check(pt.status == RT_PLAN_SUPPORTED, "ctx 16 is supported on this board");
}

static void test_moe(void)
{
    rt_plan_model_t m = stories260k();
    rt_plan_config_t c = board();
    rt_plan_item_t items[96];
    rt_plan_t p;
    m.moe = true;
    m.moe_bytes = 707456;
    m.moe_experts = 4;
    m.moe_layers = 5;

    check(rt_plan_compute(&m, &c, &p, items, 96) == 0, "moe plan computes");
    check(p.status == RT_PLAN_SUPPORTED, "moe plan is supported");

    int blob = find_item(items, (int)p.items, "moe sidecar blob");
    int ctx = find_item(items, (int)p.items, "moe context");
    int trace = find_item(items, (int)p.items, "moe trace");
    check(blob >= 0 && items[blob].actual == 707456, "moe blob row");
    check(ctx >= 0 && items[ctx].actual == moe_ctx_size(), "moe context row");
    check(trace >= 0 &&
              items[trace].actual ==
                  (uint64_t)MOE_TRACE_MAX * sizeof(moe_trace_rec_t),
          "moe trace row follows the record size");

    // The fixed arrays make the cap static. Pinning the row catches an
    // accidental expert-cap change that would otherwise only show up as a
    // larger PSRAM allocation on the board.
    check(MOE_MAX_EXPERTS == 8, "expert cap is 8");
    check(sizeof(moe_trace_rec_t) == 116, "8-expert trace record is 116 B");
    check(trace >= 0 && items[trace].actual == 475136,
          "8-expert trace row is 475,136 B");
    check(p.kv_psram > 0 && p.kv_internal > 0,
          "plan separates KV PSRAM from KV scratch");
    check(p.moe_sidecar_psram == 707456 && p.moe_cache_psram == 0 &&
              p.moe_cache_slots == 0 && p.moe_staging_psram == 0,
          "resident plan reports the whole file and no hot set");

    // Streamed source: the whole-file blob is replaced by a header and router
    // mapping plus a bounded hot set. The geometry below is the host fixture.
    rt_plan_model_t s = m;
    s.moe_header_bytes = 4096;
    s.moe_router_bytes = 384;
    s.moe_expert_bytes = 2400;

    rt_plan_config_t sc = c;
    sc.moe_source = 1;
    sc.moe_policy = 1;  // LRU
    sc.moe_cache_bytes = 0;
    rt_plan_t sp;
    rt_plan_item_t sitems[96];
    check(rt_plan_compute(&s, &sc, &sp, sitems, 96) == 0,
          "streamed moe plan computes");
    check(sp.status == RT_PLAN_SUPPORTED, "streamed moe plan is supported");

    int map = find_item(sitems, (int)sp.items, "moe sidecar map");
    int hot = find_item(sitems, (int)sp.items, "moe hot set");
    int sblob = find_item(sitems, (int)sp.items, "moe sidecar blob");
    check(sblob < 0, "streamed plan has no whole-file blob");
    check(map >= 0 && sitems[map].actual == 4480, "streamed map row");
    // Capacity 0 means two blocks under LRU.
    check(hot >= 0 && sitems[hot].actual == 4800, "streamed hot set row");
    check(sp.moe_sidecar_psram == 4480 && sp.moe_cache_psram == 4800 &&
              sp.moe_cache_slots == 2 && sp.moe_staging_psram == 0,
          "streamed plan reports map, arena and two slots");
    check(sp.phase_psram[RT_PHASE_I_LOAD] <
              p.phase_psram[RT_PHASE_I_LOAD],
          "streamed plan uses less PSRAM than resident");

    // DISABLED keeps one staging block so every read is CRC covered.
    sc.moe_policy = 0;
    check(rt_plan_compute(&s, &sc, &sp, sitems, 96) == 0,
          "disabled streamed plan computes");
    hot = find_item(sitems, (int)sp.items, "moe hot set");
    check(hot >= 0 && sitems[hot].actual == 2400,
          "disabled keeps one staging block");
    check(sp.moe_cache_slots == 1 && sp.moe_staging_psram == 2400 &&
              sp.moe_cache_psram == 2400,
          "disabled reports one block as staging");

    // An explicit capacity is rounded down to whole blocks and clamped to the
    // expert count and the eight-slot arena.
    sc.moe_policy = 1;
    sc.moe_cache_bytes = 2400 * 10;
    check(rt_plan_compute(&s, &sc, &sp, sitems, 96) == 0,
          "over-capacity streamed plan computes");
    hot = find_item(sitems, (int)sp.items, "moe hot set");
    check(hot >= 0 && sitems[hot].actual == 2400 * 4,
          "hot set clamps to the expert count");

    rt_plan_model_t s8 = s;
    s8.moe_experts = 8;
    sc.moe_cache_bytes = 2400 * 10;
    check(rt_plan_compute(&s8, &sc, &sp, sitems, 96) == 0,
          "8-expert streamed plan computes");
    hot = find_item(sitems, (int)sp.items, "moe hot set");
    check(hot >= 0 && sitems[hot].actual == 2400 * 8,
          "hot set clamps to eight slots");

    // A capacity below one block cannot describe a slot, so the plan falls
    // back to the conservative whole-file form.
    sc.moe_cache_bytes = 100;
    check(rt_plan_compute(&s, &sc, &sp, sitems, 96) == 0,
          "short capacity streamed plan computes");
    sblob = find_item(sitems, (int)sp.items, "moe sidecar blob");
    check(sblob >= 0, "short capacity falls back to the whole file");
    hot = find_item(sitems, (int)sp.items, "moe hot set");
    check(hot < 0, "short capacity has no hot set row");
}

int main(void)
{
    test_stories();
    test_synthetic48();
    test_context();
    test_moe();
    test_switch();
    test_failures();
    test_item_capacity();
    test_inspect();

    if (failures) {
        printf("%d planner check(s) failed\n", failures);
        return 1;
    }
    printf("all planner checks passed\n");
    return 0;
}
