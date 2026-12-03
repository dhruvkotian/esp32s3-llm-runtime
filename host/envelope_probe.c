// SPDX-License-Identifier: GPL-3.0-only
// Shape-envelope regression. Host only.
//
// Two things are checked:
//
//   1. rt_shape_check() accepts every shape the shipped models use and rejects
//      each documented rule with a reason that names the rule.
//   2. A structurally valid container outside the envelope is refused by
//      rt_core_load() with RT_ERR_UNSUPPORTED, before the live model is
//      touched, and the live model still generates the same ids afterwards.
//
// Usage: envelope_probe <valid.m8> <too_deep.m8> [real.m8]
//
// real.m8 is the committed second model when available. Using it makes the
// "previous model still works" half meaningful: its weights are real, so the
// ids are not a constant zero.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"
#include "rt_envelope.h"
#include "rt_manifest.h"
#include "rt_platform.h"

#define GEN_TOKENS 8
#define ID_CAP 128

static int checks;
static int fails;

static void check(const char *name, int ok, const char *detail)
{
    checks++;
    if (ok) {
        printf("PASS  %s\n", name);
    } else {
        fails++;
        printf("FAIL  %s%s%s\n", name, detail && *detail ? ": " : "",
               detail ? detail : "");
    }
}

static bool has(const char *s, const char *needle)
{
    return s && strstr(s, needle) != NULL;
}

struct shape_case {
    const char *name;
    int dim, hidden, layers, heads, kv_heads, vocab, seq, ctx;
    bool ok;
    const char *reason;
};

static void run_shape_table(void)
{
    static const struct shape_case cases[] = {
        // Shapes the shipped models and the test fixture use.
        {"stories260K accepted", 64, 172, 5, 8, 4, 512, 512, 512, true, ""},
        {"synthetic48 accepted", 48, 128, 4, 4, 2, 512, 256, 256, true, ""},
        {"test fixture accepted", 8, 16, 1, 2, 1, 259, 64, 64, true, ""},
        // The int8 K/V path covers head sizes 8, 16 and 32.
        {"head_size 8 with one KV head accepted", 8, 16, 1, 1, 1, 259, 64, 64,
         true, ""},
        {"head_size 16 accepted", 64, 16, 1, 4, 2, 259, 64, 64, true, ""},
        {"head_size 32 accepted", 64, 16, 1, 2, 1, 259, 64, 64, true, ""},
        // ctx is clamped to seq, as llm_init_config() always did.
        {"ctx zero clamps to seq", 64, 172, 5, 8, 4, 512, 512, 0, true, ""},
        {"ctx above seq clamps", 64, 172, 5, 8, 4, 512, 512, 9999, true, ""},

        {"dim below minimum", 7, 16, 1, 2, 1, 259, 64, 64, false,
         "dim outside"},
        {"dim above maximum", 4100, 16, 1, 2, 1, 259, 64, 64, false,
         "dim outside"},
        {"dim zero", 0, 16, 1, 2, 1, 259, 64, 64, false, "dim outside"},
        {"dim odd", 51, 16, 1, 3, 1, 259, 64, 64, false, "even"},
        {"hidden below minimum", 8, 15, 1, 2, 1, 259, 64, 64, false,
         "hidden outside"},
        {"hidden above maximum", 8, 20000, 1, 2, 1, 259, 64, 64, false,
         "hidden outside"},
        {"layers zero", 8, 16, 0, 2, 1, 259, 64, 64, false, "layers outside"},
        {"layers above maximum", 8, 16, 33, 2, 1, 259, 64, 64, false,
         "layers outside"},
        {"heads zero", 8, 16, 1, 0, 1, 259, 64, 64, false, "heads outside"},
        {"heads above maximum", 256, 16, 1, 65, 1, 259, 64, 64, false,
         "heads outside"},
        {"kv_heads zero", 8, 16, 1, 2, 0, 259, 64, 64, false,
         "kv_heads outside"},
        {"kv_heads above maximum", 128, 16, 1, 2, 65, 259, 64, 64, false,
         "kv_heads outside"},
        {"heads not a multiple of kv_heads", 12, 16, 1, 6, 4, 259, 64, 64,
         false, "multiple of kv_heads"},
        {"dim not a multiple of heads", 50, 16, 1, 4, 2, 259, 64, 64, false,
         "multiple of heads"},
        {"head_size above maximum", 1024, 16, 1, 2, 1, 259, 64, 64, false,
         "head_size outside"},
        {"head_size 8 with three KV heads", 48, 16, 1, 6, 3, 259, 64, 64,
         false, "even number of kv_heads"},
        {"head_size odd", 56, 16, 1, 8, 2, 259, 64, 64, false, "even"},
        {"vocab below minimum", 8, 16, 1, 2, 1, 258, 64, 64, false,
         "vocab outside"},
        {"vocab above maximum", 8, 16, 1, 2, 1, 65536, 64, 64, false,
         "vocab outside"},
        {"seq zero", 8, 16, 1, 2, 1, 259, 0, 64, false, "seq outside"},
        {"seq above maximum", 8, 16, 1, 2, 1, 259, 8193, 8193, false,
         "seq outside"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct shape_case *c = &cases[i];
        char why[96];
        int rc = rt_shape_check(c->dim, c->hidden, c->layers, c->heads,
                                c->kv_heads, c->vocab, c->seq, c->ctx,
                                why, sizeof(why));
        bool ok = c->ok ? rc == RT_OK : rc == RT_ERR_UNSUPPORTED;
        if (ok && !c->ok) {
            ok = has(why, c->reason);
        }
        if (ok && c->ok) {
            ok = why[0] == '\0';
        }
        if (!ok) {
            printf("      %s: rc=%d why=\"%s\"\n", c->name, rc, why);
        }
        check(c->name, ok, NULL);
    }
}

static int forward_prompt(rt_core_t *c, const char *text, int *ids, int cap)
{
    int n = rt_core_encode(c, text, 1, ids, cap);
    if (n <= 0) {
        return n;
    }
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(c, ids[i], i, c->llm.logits) != 0) {
            return -1;
        }
    }
    return n;
}

static int generate(rt_core_t *c, int *out, int n)
{
    int prompt[ID_CAP];
    int pn = forward_prompt(c, "Ben has a blue flower.", prompt, ID_CAP);
    if (pn <= 0) {
        return -1;
    }
    int pos = pn;
    for (int i = 0; i < n; i++) {
        int tok = rt_core_argmax(c->llm.logits, c->llm.vocab_size);
        if (tok < 0) {
            return -2;
        }
        out[i] = tok;
        if (rt_core_forward(c, tok, pos, c->llm.logits) != 0) {
            return -3;
        }
        pos++;
    }
    return 0;
}

static bool same(const int *a, const int *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static void print_ids(const char *label, const int *ids, int n)
{
    printf("      %s", label);
    for (int i = 0; i < n; i++) {
        printf("%s%d", i ? "," : "=", ids[i]);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <valid.m8> <too_deep.m8> [real.m8]\n",
                argv[0]);
        return 2;
    }
    const char *valid = argv[1];
    const char *too_deep = argv[2];
    const char *live = (argc > 3) ? argv[3] : valid;

    // 1. The exported envelope agrees with the core constants.
    rt_envelope_t e;
    rt_envelope_get(&e);
    check("envelope dim 8..4096", e.dim_min == 8 && e.dim_max == 4096, NULL);
    check("envelope layers 1..32", e.layers_min == 1 && e.layers_max == 32,
          NULL);
    check("envelope vocab 259..65535",
          e.vocab_min == 259 && e.vocab_max == 65535, NULL);
    check("envelope requires even dim", e.dim_must_be_even, NULL);

    // 2. Kernel selection is stated, not inferred by the caller.
    check("head_size 8 selects int8 KV", strcmp(rt_kv_kernel(64, 8), "int8") == 0,
          rt_kv_kernel(64, 8));
    check("head_size 16 selects int8 KV",
          strcmp(rt_kv_kernel(64, 4), "int8") == 0, rt_kv_kernel(64, 4));
    check("head_size 32 selects int8 KV",
          strcmp(rt_kv_kernel(64, 2), "int8") == 0, rt_kv_kernel(64, 2));
    check("head_size 12 selects fp32 KV",
          strcmp(rt_kv_kernel(48, 4), "fp32") == 0, rt_kv_kernel(48, 4));

    // 3. Every rule, with a named reason.
    run_shape_table();

    // 4. inspect() reports the verdict without allocating the working set.
    rt_model_info_t info;
    int rc = rt_model_inspect(valid, RT_INSPECT_DEFAULT, &info);
    check("inspect accepts the valid container", rc == RT_OK, NULL);
    check("inspect reports the valid shape as supported",
          rc == RT_OK && info.shape_supported, NULL);

    rc = rt_model_inspect(too_deep, RT_INSPECT_DEFAULT, &info);
    check("inspect accepts the structurally valid container", rc == RT_OK,
          NULL);
    check("inspect reports the deep shape as unsupported",
          rc == RT_OK && !info.shape_supported, NULL);
    check("inspect names the violated rule",
          rc == RT_OK && has(info.shape_reason, "layers outside"),
          info.shape_reason);

    // 5. Load: a supported model first, then an unsupported one.
    rt_core_t c;
    rt_core_init(&c);
    rc = rt_core_load(&c, live);
    if (rc != RT_OK) {
        printf("      load %s rc=%d\n", live, rc);
        check("live model loads", false, NULL);
        printf("\nenvelope checks=%d fails=%d\n", checks, fails);
        return fails ? 1 : 0;
    }
    check("live model loads", true, NULL);

    int before[GEN_TOKENS];
    check("live model generates", generate(&c, before, GEN_TOKENS) == 0, NULL);
    print_ids("before", before, GEN_TOKENS);

    rc = rt_core_load(&c, too_deep);
    check("out-of-envelope load returns RT_ERR_UNSUPPORTED",
          rc == RT_ERR_UNSUPPORTED, NULL);
    if (rc != RT_ERR_UNSUPPORTED) {
        printf("      rc=%d\n", rc);
    }
    check("live model is still loaded", c.model_loaded, NULL);

    int after[GEN_TOKENS];
    check("live model still generates", generate(&c, after, GEN_TOKENS) == 0,
          NULL);
    print_ids("after ", after, GEN_TOKENS);
    check("ids are unchanged after the refusal",
          same(before, after, GEN_TOKENS), NULL);

    rt_core_free(&c);
    printf("\nenvelope checks=%d fails=%d\n", checks, fails);
    return fails ? 1 : 0;
}
