// SPDX-License-Identifier: GPL-3.0-only
// Machine-readable inspect harness for host tests. Not part of the library.
//
//   inspect_json <model> [flags]
//
// Runs the real rt_model_inspect() and prints one JSON object. The Python
// tool (tools/model_tool.py) consumes this to cross-check its own parser
// against the firmware. Keeping the verdict in one C implementation means the
// PC inspector and the device cannot disagree about what "supported" means.
//
// flags: h = RT_INSPECT_HASH, v = RT_INSPECT_VERBOSE.
//
// Exit status is 0 when the runtime returned RT_OK, 1 otherwise. The JSON is
// printed in both cases, with rc and error populated.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"
#include "rt_manifest.h"

static void jstr(const char *s)
{
    putchar('"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
            case '"':  fputs("\\\"", stdout); break;
            case '\\': fputs("\\\\", stdout); break;
            case '\b': fputs("\\b", stdout); break;
            case '\f': fputs("\\f", stdout); break;
            case '\n': fputs("\\n", stdout); break;
            case '\r': fputs("\\r", stdout); break;
            case '\t': fputs("\\t", stdout); break;
            default:
                if (*p < 0x20) {
                    printf("\\u%04x", *p);
                } else {
                    putchar(*p);
                }
            }
        }
    }
    putchar('"');
}

static void jhex(const uint8_t *b, size_t n)
{
    putchar('"');
    for (size_t i = 0; i < n; i++) {
        printf("%02x", b[i]);
    }
    putchar('"');
}

static void jbool(const char *key, bool v, bool comma)
{
    printf("\"%s\":%s%s", key, v ? "true" : "false", comma ? "," : "");
}

static void jint(const char *key, long v, bool comma)
{
    printf("\"%s\":%ld%s", key, v, comma ? "," : "");
}

static void jstrkv(const char *key, const char *v, bool comma)
{
    printf("\"%s\":", key);
    jstr(v);
    if (comma) {
        putchar(',');
    }
}

static void print_shape(const rt_probe_shape_t *s)
{
    printf("\"shape\":{");
    jint("dim", s->dim, true);
    jint("hidden", s->hidden, true);
    jint("layers", s->layers, true);
    jint("heads", s->heads, true);
    jint("kv_heads", s->kv_heads, true);
    jint("vocab", s->vocab, true);
    jint("seq", s->seq, true);
    jint("ctx", s->ctx, false);
    printf("}");
}

static void print_manifest(const rt_manifest_t *m)
{
    printf("\"manifest\":{");
    jint("schema", m->schema, true);
    jstrkv("id", m->id, true);
    jstrkv("name", m->name, true);
    jint("container_version", m->container_version, true);
    jint("container_bytes", m->container_bytes, true);
    printf("\"container_sha256\":");
    if (m->has_container_sha256) {
        jhex(m->container_sha256, 32);
    } else {
        printf("null");
    }
    putchar(',');
    jbool("has_container_sha256", m->has_container_sha256, true);
    printf("\"config\":{");
    jint("dim", m->dim, true);
    jint("hidden", m->hidden, true);
    jint("layers", m->layers, true);
    jint("heads", m->heads, true);
    jint("kv_heads", m->kv_heads, true);
    jint("vocab", m->vocab, true);
    jint("seq", m->seq, true);
    jint("ctx", m->ctx, true);
    jstrkv("weights", m->weights_quant, true);
    jstrkv("kv", m->kv_quant, false);
    printf("},");
    printf("\"tokenizer\":{");
    printf("\"crc32\":\"0x%08x\",", (unsigned)m->tokenizer_crc);
    jbool("has_crc32", m->has_tokenizer_crc, false);
    printf("},");
    printf("\"runtime_min\":[%u,%u,%u],",
           (unsigned)m->runtime_min[0], (unsigned)m->runtime_min[1],
           (unsigned)m->runtime_min[2]);
    jbool("has_runtime_min", m->has_runtime_min, true);
    printf("\"features\":%u,", (unsigned)m->features);
    printf("\"moe\":{");
    jbool("present", m->has_moe, true);
    jstrkv("file", m->moe_file, true);
    jint("bytes", m->moe_bytes, true);
    printf("\"sha256\":");
    if (m->has_moe_sha256) {
        jhex(m->moe_sha256, 32);
    } else {
        printf("null");
    }
    putchar(',');
    jbool("has_sha256", m->has_moe_sha256, true);
    jint("experts", m->moe_experts, true);
    jint("expert_bytes", m->moe_expert_bytes, true);
    jint("router_bytes", m->moe_router_bytes, true);
    jint("header_bytes", m->moe_header_bytes, true);
    jint("top_k_min", m->moe_top_k_min, true);
    jint("top_k_max", m->moe_top_k_max, false);
    printf("},");
    printf("\"memory\":{");
    jint("weights_bytes", m->mem_weights_bytes, true);
    jint("kv_bytes", m->mem_kv_bytes, true);
    jint("internal_bytes", m->mem_internal_bytes, true);
    jint("psram_bytes", m->mem_psram_bytes, false);
    printf("},");
    printf("\"licenses\":{");
    jstrkv("runtime", m->license_runtime, true);
    jstrkv("weights", m->license_weights, true);
    jstrkv("tokenizer", m->license_tokenizer, false);
    printf("}");
    printf("}");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <model> [h][v]\n", argv[0]);
        return 2;
    }
    unsigned flags = 0;
    if (argc > 2) {
        if (strchr(argv[2], 'h')) {
            flags |= RT_INSPECT_HASH;
        }
        if (strchr(argv[2], 'v')) {
            flags |= RT_INSPECT_VERBOSE;
        }
    }

    rt_model_info_t info;
    memset(&info, 0, sizeof(info));
    int rc = rt_model_inspect(argv[1], flags, &info);

    printf("{");
    jint("rc", rc, true);
    jstrkv("error", rt_manifest_strerror(rc), true);
    jstrkv("model_path", info.model_path, true);
    jbool("manifest_present", info.manifest_present, true);
    jstrkv("manifest_path", info.manifest_path, true);
    jstrkv("moe_path", info.moe_path, true);
    jbool("hash_checked", info.hash_checked, true);
    jbool("shape_supported", info.shape_supported, true);
    jstrkv("shape_reason", info.shape_reason, true);
    jint("probed_bytes", (long)info.probed_bytes, true);
    printf("\"probed\":{");
    jint("tokenizer_crc", (long)info.probed_tokenizer_crc, true);
    jint("tok_bytes", (long)info.probed_tok_bytes, true);
    jint("q_bytes", (long)info.probed_q_bytes, true);
    jint("scale_bytes", (long)info.probed_scale_bytes, true);
    jint("norm_bytes", (long)info.probed_norm_bytes, true);
    jint("max_token_length", (long)info.probed_max_token_length, false);
    printf("},");
    print_shape(&info.shape);
    putchar(',');
    if (info.manifest_present) {
        print_manifest(&info.manifest);
    } else {
        printf("\"manifest\":null");
    }
    printf("}\n");
    return rc == RT_OK ? 0 : 1;
}
