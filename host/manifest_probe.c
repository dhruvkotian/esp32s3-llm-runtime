// SPDX-License-Identifier: GPL-3.0-only
// Manifest inspect harness for host tests. Not part of the library.
//
//   manifest_probe inspect <model> <flags>
//   manifest_probe find <dir> <id>
//   manifest_probe load <dir> <id>
//   manifest_probe gen <dir> <id> <prompt> <tokens>
//
// Prints `key=value` lines and exits 0 when the runtime returned RT_OK.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"
#include "rt_manifest.h"

static void print_info(const rt_model_info_t *info)
{
    printf("id=%s\n", info->manifest.id);
    printf("name=%s\n", info->manifest.name);
    printf("manifest=%d\n", info->manifest_present ? 1 : 0);
    printf("hash_checked=%d\n", info->hash_checked ? 1 : 0);
    printf("features=0x%x\n", (unsigned)info->manifest.features);
    printf("dim=%d\n", info->shape.dim);
    printf("shape_supported=%d\n", info->shape_supported ? 1 : 0);
    printf("shape_reason=%s\n", info->shape_reason);
    printf("probed_bytes=%u\n", (unsigned)info->probed_bytes);
    printf("container_bytes=%u\n", (unsigned)info->manifest.container_bytes);
    printf("moe=%d\n", info->manifest.has_moe ? 1 : 0);
    printf("moe_experts=%u\n", (unsigned)info->manifest.moe_experts);
    printf("moe_header_bytes=%u\n",
           (unsigned)info->manifest.moe_header_bytes);
    printf("moe_router_bytes=%u\n",
           (unsigned)info->manifest.moe_router_bytes);
    printf("moe_expert_bytes=%u\n",
           (unsigned)info->manifest.moe_expert_bytes);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s inspect <model> [flags] | find <dir> <id>\n",
                argv[0]);
        return 2;
    }

    rt_model_info_t info;
    memset(&info, 0, sizeof(info));
    int rc;

    if (strcmp(argv[1], "inspect") == 0) {
        if (argc < 3) {
            return 2;
        }
        unsigned flags = 0;
        if (argc > 3) {
            if (strchr(argv[3], 'h')) {
                flags |= RT_INSPECT_HASH;
            }
            if (strchr(argv[3], 'v')) {
                flags |= RT_INSPECT_VERBOSE;
            }
        }
        rc = rt_model_inspect(argv[2], flags, &info);
    } else if (strcmp(argv[1], "find") == 0) {
        if (argc < 4) {
            return 2;
        }
        rc = rt_model_find(argv[2], argv[3], &info);
    } else if (strcmp(argv[1], "load") == 0) {
        if (argc < 4) {
            return 2;
        }
        rt_core_t core;
        rt_core_init(&core);
        rc = rt_core_load_id(&core, argv[2], argv[3]);
        printf("rc=%d\n", rc);
        if (rc == RT_OK) {
            printf("loaded=%d\n", core.model_loaded ? 1 : 0);
            printf("moe=%d\n", core.moe_bound ? 1 : 0);
            printf("dim=%d\n", core.llm.dim);
        } else {
            printf("error=%s\n", rt_manifest_strerror(rc));
        }
        rt_core_free(&core);
        return rc == RT_OK ? 0 : 1;
    } else if (strcmp(argv[1], "gen") == 0) {
        if (argc < 6) {
            return 2;
        }
        rt_core_t core;
        rt_core_init(&core);
        rc = rt_core_load_id(&core, argv[2], argv[3]);
        if (rc != RT_OK) {
            printf("rc=%d\nerror=%s\n", rc, rt_manifest_strerror(rc));
            rt_core_free(&core);
            return 1;
        }
        int ids[256];
        int pn = rt_core_encode(&core, argv[4], 1, ids, 256);
        if (pn <= 0) {
            printf("encode failed\n");
            rt_core_free(&core);
            return 1;
        }
        for (int i = 0; i < pn; i++) {
            if (rt_core_forward(&core, ids[i], i, core.llm.logits) != 0) {
                printf("forward failed at %d\n", i);
                rt_core_free(&core);
                return 1;
            }
        }
        printf("dim=%d\nlayers=%d\nprompt_ids=", core.llm.dim, core.llm.n_layers);
        for (int i = 0; i < pn; i++) {
            printf("%s%d", i ? "," : "", ids[i]);
        }
        printf("\nids=");
        int want = atoi(argv[5]);
        int pos = pn;
        int prev = ids[pn - 1];
        char text[512];
        size_t tl = 0;
        text[0] = '\0';
        for (int i = 0; i < want; i++) {
            int tok = rt_core_argmax(core.llm.logits, core.llm.vocab_size);
            if (tok < 0) {
                break;
            }
            printf("%s%d", i ? "," : "", tok);
            char piece[64];
            rt_core_decode(&core, prev, tok, piece, sizeof(piece));
            size_t pl = strlen(piece);
            if (tl + pl + 1 < sizeof(text)) {
                memcpy(text + tl, piece, pl);
                tl += pl;
                text[tl] = '\0';
            }
            if (i + 1 < want &&
                rt_core_forward(&core, tok, pos++, core.llm.logits) != 0) {
                break;
            }
            prev = tok;
        }
        printf("\ntext=%s\n", text);
        rt_core_free(&core);
        return 0;
    } else if (strcmp(argv[1], "logits") == 0) {
        // logits <dir> <id> <csv-ids> [topk]
        if (argc < 5) {
            return 2;
        }
        rt_core_t core;
        rt_core_init(&core);
        rc = rt_core_load_id(&core, argv[2], argv[3]);
        if (rc != RT_OK) {
            printf("rc=%d\nerror=%s\n", rc, rt_manifest_strerror(rc));
            rt_core_free(&core);
            return 1;
        }
        int topk = argc > 5 ? atoi(argv[5]) : 5;
        if (topk < 1 || topk > 32) {
            topk = 5;
        }
        int pos = 0;
        const char *p = argv[4];
        while (*p) {
            int id = atoi(p);
            if (rt_core_forward(&core, id, pos, core.llm.logits) != 0) {
                printf("forward failed at %d\n", pos);
                rt_core_free(&core);
                return 1;
            }
            pos++;
            while (*p && *p != ',') {
                p++;
            }
            if (*p == ',') {
                p++;
            }
        }
        for (int k = 0; k < topk; k++) {
            int best = -1;
            float bv = -1e30f;
            for (int i = 0; i < core.llm.vocab_size; i++) {
                int taken = 0;
                for (int j = 0; j < k; j++) {
                    if (core.llm.logits[i] >= bv) {
                        taken = 1;
                    }
                }
                (void)taken;
                if (core.llm.logits[i] > bv) {
                    bv = core.llm.logits[i];
                    best = i;
                }
            }
            printf("top%d=%d:%.6f\n", k, best, bv);
            core.llm.logits[best] = -1e30f;
        }
        rt_core_free(&core);
        return 0;
    } else {
        return 2;
    }

    printf("rc=%d\n", rc);
    if (rc == RT_OK) {
        print_info(&info);
    } else {
        printf("error=%s\n", rt_manifest_strerror(rc));
    }
    return rc == RT_OK ? 0 : 1;
}
