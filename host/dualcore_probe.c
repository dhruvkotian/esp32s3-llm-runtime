// SPDX-License-Identifier: GPL-3.0-only
// Dual-core worker protocol stress gate.
//
// The attention split runs the upper head range on a worker task. The caller
// must never read the worker's rows unless the worker published DC_DONE, and
// a timeout must cancel and join the worker before recomputing every head.
// This probe drives the five cases that used to be untested:
//
//   1. completion that lands on the caller's deadline;
//   2. a cancel before the worker reached its loop;
//   3. a cancel while the worker was writing its head rows;
//   4. a stale notification that arrives after the next operation began;
//   5. repeated timeout and re-arm cycles.
//
// Every case compares the full logits stream against the single-core result
// for the same weights. The probe is built with a short DC_TIMEOUT_MS so a
// forced timeout costs milliseconds rather than seconds.
//
// Usage: dualcore_probe <model.m8>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/llm.h"
#include "platform/rt_platform.h"
#include "rt_core.h"

// Host-only hooks compiled into llm.c with RT_TEST_ATTN.
extern int llm_test_dc_start_delay_us;
extern int llm_test_dc_head_delay_us;
void llm_test_dc_disable(llm_t *m);

// Must match the -DDC_TIMEOUT_MS value used to build llm.c for this probe.
#ifndef DC_TIMEOUT_MS_TEST
#define DC_TIMEOUT_MS_TEST 100
#endif

static int g_checks;
static int g_fails;

static void check(bool ok, const char *name)
{
    g_checks++;
    if (!ok) {
        g_fails++;
    }
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static const int PROMPT[] = {7, 41, 99, 3, 200, 17};
static const int N = (int)(sizeof(PROMPT) / sizeof(PROMPT[0]));

// Run the fixed sequence from a cold cache and copy every position's logits.
static bool run_seq(rt_core_t *c, float **out)
{
    rt_core_reset_cache(c);
    for (int i = 0; i < N; i++) {
        if (rt_core_forward(c, PROMPT[i], i, c->llm.logits) != 0) {
            return false;
        }
        memcpy(*out + (size_t)i * c->llm.vocab_size, c->llm.logits,
               (size_t)c->llm.vocab_size * sizeof(float));
    }
    return true;
}

static bool same_all(const float *a, const float *b, int vocab)
{
    return memcmp(a, b, (size_t)N * (size_t)vocab * sizeof(float)) == 0;
}

static void rearm(rt_core_t *c)
{
    // Re-applying the same policy is the documented retry path; it must clear
    // the retired flag and create a fresh worker.
    llm_set_worker_core(&c->llm, c->llm.worker_core);
}

int main(int argc, char **argv)
{
    const char *model = argc > 1 ? argv[1] : "build/dualcore/model.m8";
    rt_core_t core;
    rt_core_init(&core);
    int rc = rt_core_load(&core, model);
    check(rc == RT_OK, "load the stress model");
    if (rc != RT_OK) {
        printf("dualcore checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }
    llm_t *m = &core.llm;
    const int vb = m->vocab_size;
    check(m->n_heads >= 2 && (m->n_heads % 2) == 0,
          "model has an even number of query heads");

    float *base = malloc((size_t)N * (size_t)vb * sizeof(float));
    float *got = malloc((size_t)N * (size_t)vb * sizeof(float));
    check(base && got, "allocate the logits buffers");
    if (!base || !got) {
        return 1;
    }

    // Baseline: every head on the caller. This is the arithmetic the split
    // must reproduce; the worker only moves disjoint heads to another core.
    llm_test_dc_disable(m);
    check(run_seq(&core, &base), "single-core baseline runs");
    check(m->dc_timeouts == 0, "baseline records no timeout");

    // 1. Normal split: no delay, the worker must be used and must produce the
    // same logits as the single-core baseline.
    rearm(&core);
    uint32_t t0 = m->dc_timeouts;
    bool ok = run_seq(&core, &got);
    check(ok, "normal split runs");
    check(m->dc_ready, "normal split kept the worker alive");
    check(m->dc_timeouts == t0, "normal split records no timeout");
    check(same_all(base, got, vb), "normal split matches single-core logits");

    // 2. Completion at the deadline. Sweep the head delay from below to above
    // DC_TIMEOUT_MS. Some trials finish just in time and some time out; both
    // branches must return the baseline logits. The branch is recorded but
    // not required, because the scheduler decides which side of the line the
    // completion lands on.
    const int timeout_us =
        (int)((int64_t)DC_TIMEOUT_MS_TEST * 1000);
    int near_seen[2] = {0, 0};
    bool near_ok = true;
    for (int k = -4; k <= 4; k++) {
        llm_test_dc_start_delay_us = 0;
        llm_test_dc_head_delay_us = timeout_us + k * 20000;
        rearm(&core);
        uint32_t before = m->dc_timeouts;
        bool fresh = true;
        if (!run_seq(&core, &got) || !same_all(base, got, vb)) {
            fresh = false;
        }
        int timed_out = m->dc_timeouts != before;
        near_seen[timed_out ? 1 : 0] = 1;
        if (!fresh) {
            near_ok = false;
            printf("      deadline trial k=%d failed timed_out=%d\n", k,
                   timed_out);
        }
    }
    llm_test_dc_head_delay_us = 0;
    check(near_ok, "deadline sweep matches single core on both branches");
    check(near_seen[0] || near_seen[1],
          "deadline sweep exercised at least one branch");

    // 3. Cancel before the worker reaches its loop. The worker is still in its
    // start delay when the caller gives up, so this is the "never started"
    // case from the protocol.
    rearm(&core);
    t0 = m->dc_timeouts;
    llm_test_dc_start_delay_us = timeout_us * 3;
    int64_t began = rt_now_us();
    ok = run_seq(&core, &got);
    int64_t elapsed = rt_now_us() - began;
    llm_test_dc_start_delay_us = 0;
    check(ok && same_all(base, got, vb),
          "cancel before start still returns baseline logits");
    check(m->dc_timeouts == t0 + 1, "cancel before start counts one timeout");
    check(elapsed < (int64_t)DC_TIMEOUT_MS_TEST * 1000 * 8,
          "cancel before start stays within the join bound");
    check(!m->dc_ready, "cancel before start released the worker");

    // 4. Cancel while the worker is writing its head rows. The worker has
    // entered attn_heads and is delayed inside the first head, so the cancel
    // lands mid-layer rather than between requests.
    rearm(&core);
    t0 = m->dc_timeouts;
    llm_test_dc_head_delay_us = timeout_us * 3;
    began = rt_now_us();
    ok = run_seq(&core, &got);
    elapsed = rt_now_us() - began;
    llm_test_dc_head_delay_us = 0;
    check(ok && same_all(base, got, vb),
          "cancel while writing still returns baseline logits");
    check(m->dc_timeouts == t0 + 1, "cancel while writing counts one timeout");
    check(elapsed < (int64_t)DC_TIMEOUT_MS_TEST * 1000 * 8,
          "cancel while writing stays within the join bound");

    // 5. A notification left behind by the cancelled worker must not corrupt
    // the next operation. Run once on the retired path, then re-arm and run a
    // normal split again. The stale notification is consumed by the wait loop
    // and the state check rejects it.
    rearm(&core);
    t0 = m->dc_timeouts;
    llm_test_dc_head_delay_us = timeout_us * 3;
    run_seq(&core, &got);
    llm_test_dc_head_delay_us = 0;
    check(m->dc_timeouts == t0 + 1, "stale-notification setup timed out");
    ok = run_seq(&core, &got);
    check(ok && same_all(base, got, vb),
          "operation after a timeout matches single-core logits");
    rearm(&core);
    ok = run_seq(&core, &got);
    check(ok && same_all(base, got, vb),
          "re-armed split after a timeout matches single-core logits");
    check(m->dc_ready, "re-armed split recreated the worker");

    // 6. Repeated timeout and recovery cycles. Each cycle must count one
    // timeout, release the worker, and still produce the baseline result.
    bool cycles_ok = true;
    for (int cycle = 0; cycle < 5; cycle++) {
        rearm(&core);
        t0 = m->dc_timeouts;
        llm_test_dc_head_delay_us = timeout_us * 3;
        if (!run_seq(&core, &got) || !same_all(base, got, vb) ||
            m->dc_timeouts != t0 + 1 || m->dc_ready) {
            cycles_ok = false;
            printf("      cycle %d failed (timeouts %u)\n", cycle,
                   (unsigned)m->dc_timeouts);
        }
        llm_test_dc_head_delay_us = 0;
    }
    check(cycles_ok, "five timeout and re-arm cycles stay correct");

    // Leave the model in the normal split for teardown: llm_free_state() must
    // join and reclaim a live worker.
    rearm(&core);
    run_seq(&core, &got);

    free(base);
    free(got);
    rt_core_free(&core);
    printf("dualcore checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
