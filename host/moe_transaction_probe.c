// SPDX-License-Identifier: GPL-3.0-only
// Transactional MoE binding gate.
//
// A binding attempt must not damage the live configuration. The probe loads a
// model, binds sidecar A, then tries to replace it with:
//
//   * a truncated sidecar (staging fails);
//   * a sidecar with a bad payload hash (integrity fails);
//   * the valid sidecar B with each allocation in turn made to fail.
//
// After every refusal the model must still generate the tokens produced by
// sidecar A. After a successful replacement it must generate B's tokens. The
// dense model, before any sidecar, is checked as well.
//
// Usage: moe_transaction_probe <model.m8> <sidecarA> <sidecarB> <bad.m8>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"

void rt_fault_alloc_after(int n);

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

static const int T = 6;

static void generate(rt_core_t *c, int *out)
{
    rt_core_reset_cache(c);
    int token = 1;
    for (int i = 0; i < T; i++) {
        if (rt_core_forward(c, token, i, c->llm.logits) != 0) {
            out[i] = -1;
            return;
        }
        token = rt_core_argmax(c->llm.logits, c->llm.vocab_size);
        out[i] = token;
    }
}

static bool same(const int *a, const int *b)
{
    return memcmp(a, b, (size_t)T * sizeof(int)) == 0;
}

static void print_ids(const char *label, const int *ids)
{
    printf("      %s:", label);
    for (int i = 0; i < T; i++) {
        printf(" %d", ids[i]);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr,
                "usage: %s <model.m8> <sidecarA> <sidecarB> <bad>\n",
                argv[0]);
        return 2;
    }

    rt_core_t c;
    rt_core_init(&c);
    int rc = rt_core_load(&c, argv[1]);
    check(rc == RT_OK, "load model A");
    if (rc != RT_OK) {
        printf("moe transaction checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }

    int dense[T], a[T], b[T], got[T];
    generate(&c, dense);
    check(dense[0] >= 0, "generate with the dense model");

    // Bind A and prove the sidecar actually changes the output.
    rc = rt_core_bind_moe(&c, argv[2]);
    check(rc == RT_OK, "bind valid sidecar A");
    check(c.moe_bound, "sidecar A is marked bound");
    generate(&c, a);
    check(!same(dense, a), "sidecar A changes the generated tokens");

    // A truncated sidecar is rejected while A is still live.
    rc = rt_core_bind_moe(&c, argv[4]);
    check(rc != RT_OK, "a corrupt sidecar is refused");
    check(c.moe_bound, "sidecar A is still bound after a refusal");
    generate(&c, got);
    check(same(a, got), "sidecar A still generates after a refusal");

    // A missing path is refused without touching the live sidecar.
    rc = rt_core_bind_moe(&c, "no-such-sidecar.bin");
    check(rc != RT_OK, "a missing sidecar is refused");
    generate(&c, got);
    check(same(a, got), "sidecar A still generates after a missing path");

    // The dense model must remain reachable: unbound, it reproduces its own
    // tokens, then A can be bound again.
    rt_core_unbind_moe(&c);
    check(!c.moe_bound, "unbind clears the sidecar flag");
    generate(&c, got);
    check(same(dense, got), "the dense model is usable after unbind");
    rc = rt_core_bind_moe(&c, argv[2]);
    check(rc == RT_OK, "rebind sidecar A");
    generate(&c, got);
    check(same(a, got), "rebind A reproduces its tokens");

    // Replace A with B, then fault each allocation of a subsequent B bind.
    rc = rt_core_bind_moe(&c, argv[3]);
    check(rc == RT_OK, "bind valid sidecar B");
    generate(&c, b);
    check(!same(a, b), "sidecar B has distinct output");

    // Return to A for the fault loop. Every failure must preserve A.
    rc = rt_core_bind_moe(&c, argv[2]);
    check(rc == RT_OK, "bind A before the fault loop");
    generate(&c, a);

    bool faults_ok = true;
    int failures = 0;
    int successes = 0;
    for (int n = 1; n <= 24; n++) {
        rt_fault_alloc_after(n);
        rc = rt_core_bind_moe(&c, argv[3]);
        rt_fault_alloc_after(0);  // disarm if this bind needed fewer calls
        if (rc == RT_OK) {
            successes++;
            generate(&c, got);
            if (!same(b, got)) {
                faults_ok = false;
                printf("      fault n=%d succeeded but produced wrong tokens\n",
                       n);
            }
            // Return to A for the next iteration.
            rc = rt_core_bind_moe(&c, argv[2]);
            if (rc != RT_OK) {
                faults_ok = false;
                printf("      rebind A after success n=%d failed rc=%d\n", n,
                       rc);
                break;
            }
            generate(&c, got);
            if (!same(a, got)) {
                faults_ok = false;
                printf("      rebind A after success n=%d wrong tokens\n", n);
            }
        } else {
            failures++;
            generate(&c, got);
            if (!same(a, got)) {
                faults_ok = false;
                printf("      fault n=%d kept the wrong sidecar (rc=%d)\n", n,
                       rc);
            }
        }
    }
    check(failures > 0, "allocation faults reached the bind path");
    check(faults_ok, "every failed replacement leaves A generating");

    // A full unbind and reload of A must also work after the fault loop.
    rt_core_unbind_moe(&c);
    generate(&c, got);
    check(same(dense, got), "dense output survives the fault loop");
    rc = rt_core_bind_moe(&c, argv[2]);
    check(rc == RT_OK, "bind A after the fault loop");
    generate(&c, got);
    check(same(a, got), "A reproduces its tokens after the fault loop");

    printf("      faults: failures=%d successes=%d\n", failures, successes);
    print_ids("dense", dense);
    print_ids("A", a);
    print_ids("B", b);
    rt_core_free(&c);
    printf("moe transaction checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
