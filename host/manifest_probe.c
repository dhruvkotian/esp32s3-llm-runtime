// Manifest inspect harness for host tests. Not part of the library.
//
//   manifest_probe inspect <model> <flags>
//   manifest_probe find <dir> <id>
//
// Prints `key=value` lines and exits 0 when the runtime returned RT_OK.

#include <stdio.h>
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
    printf("dim=%d\n", info->manifest.dim);
    printf("probed_bytes=%u\n", (unsigned)info->probed_bytes);
    printf("container_bytes=%u\n", (unsigned)info->manifest.container_bytes);
    printf("moe=%d\n", info->manifest.has_moe ? 1 : 0);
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
