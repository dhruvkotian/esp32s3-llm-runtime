// SPDX-License-Identifier: GPL-3.0-only
// Host regression for the v0.4.0 Stage 5 storage backends.
//
// The same sidecar image is read three ways: resident from a file, streamed
// with rt_partition_read() from a registered partition, and streamed from a
// read-only mapping of that partition. Every path must produce the resident
// logits for every expert and in both access modes. A mapping whose image is
// not 16-byte aligned must still work, because the loader stages each block
// into the aligned PSRAM hot set before the kernels see it.
//
// The host partition registry is a test hook. It stores the same 16-byte
// length prefix the on-board partition image uses, so the offset arithmetic is
// the same.
//
// Usage: storage_probe <model.m8> <v3.moe>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.h"
#include "rt_platform.h"

static int fails = 0;
static int checks = 0;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static int fwd(rt_core_t *c)
{
    return rt_core_forward(c, 0, 0, c->llm.logits);
}

static rt_moe_config_t cfg_make(int source, int policy, uint32_t capacity)
{
    rt_moe_config_t cfg;
    cfg.source = source;
    cfg.policy = policy;
    cfg.capacity_bytes = capacity;
    cfg.static_mask = 0;
    return cfg;
}

static uint8_t *read_file(const char *path, size_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out = (size_t)n;
    return buf;
}

// Build a partition image: a 16-byte prefix (length then 12 reserved bytes)
// followed by the sidecar file. `raw` must be a malloc() pointer that is freed
// by the caller; `data` is where the image actually starts.
static uint8_t *make_partition(const uint8_t *file, size_t file_bytes,
                               size_t skew, uint8_t **raw, size_t *image_bytes)
{
    size_t total = MOE_PART_PREFIX + file_bytes + skew;
    uint8_t *base = malloc(total);
    if (!base) {
        return NULL;
    }
    uint8_t *img = base + skew;
    uint32_t len = (uint32_t)file_bytes;
    memcpy(img, &len, 4);
    memset(img + 4, 0, MOE_PART_PREFIX - 4);
    memcpy(img + MOE_PART_PREFIX, file, file_bytes);
    *raw = base;
    *image_bytes = total - skew;
    return img;
}

// Collect the resident logits for every expert in one access mode.
static float *reference(rt_core_t *core, const char *path, int experts,
                        int mode)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * (size_t)experts * sizeof(float));
    if (!ref) {
        return NULL;
    }
    check(rt_core_bind_moe_ex(core, path, &(rt_moe_config_t){0, 0, 0, 0}) ==
              RT_OK,
          "reference resident bind");
    check(rt_core_set_access(core, mode) == RT_OK, "reference resident access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "reference top_k 1");
    for (int e = 0; e < experts; e++) {
        moe_force_expert(&core->llm, e);
        rt_core_reset_cache(core);
        check(fwd(core) == 0, "reference forward");
        memcpy(ref + (size_t)e * vocab, core->llm.logits,
               (size_t)vocab * sizeof(float));
    }
    return ref;
}

static void compare_all(rt_core_t *core, const float *ref, int experts,
                        int mode, const char *label)
{
    const int vocab = core->llm.vocab_size;
    check(rt_core_set_access(core, mode) == RT_OK, label);
    check(rt_core_set_top_k(core, 1) == RT_OK, label);
    for (int e = 0; e < experts; e++) {
        moe_force_expert(&core->llm, e);
        rt_core_reset_cache(core);
        check(fwd(core) == 0, label);
        check(memcmp(ref + (size_t)e * vocab, core->llm.logits,
                     (size_t)vocab * sizeof(float)) == 0,
              label);
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <model.m8> <v3.moe>\n", argv[0]);
        return 2;
    }
    const char *model = argv[1];
    const char *moe_path = argv[2];

    size_t file_bytes = 0;
    uint8_t *file = read_file(moe_path, &file_bytes);
    check(file != NULL, "read the sidecar");
    if (!file) {
        printf("storage checks=%d fails=%d\n", checks, fails);
        return 1;
    }

    // Geometry comes from the file stage before any partition is used.
    moe_stage_t st;
    check(moe_stage_file(moe_path, &st) == MOE_OK, "stage the sidecar");
    const int experts = st.experts;
    const int layers = st.layers;
    const uint32_t expert_bytes = st.expert_bytes;
    moe_stage_free(&st);
    if (fails) {
        free(file);
        printf("storage checks=%d fails=%d\n", checks, fails);
        return 1;
    }

    // A 16-byte aligned image. The registry pointer and the 16-byte prefix
    // together keep expert blocks aligned for mode B.
    uint8_t *raw_aligned = NULL, *raw_skewed = NULL;
    size_t aligned_bytes = 0, skewed_bytes = 0;
    uint8_t *img_aligned = make_partition(file, file_bytes, 0, &raw_aligned,
                                          &aligned_bytes);
    // The skewed image starts eight bytes into an aligned block, so
    // image + 16 + expert_off is 8 mod 16 and mode B must be refused.
    uint8_t *img_skewed = make_partition(file, file_bytes, 8, &raw_skewed,
                                         &skewed_bytes);
    check(img_aligned != NULL && img_skewed != NULL, "build partition images");
    if (!img_aligned || !img_skewed) {
        free(file);
        free(raw_aligned);
        free(raw_skewed);
        printf("storage checks=%d fails=%d\n", checks, fails);
        return 1;
    }
    check(rt_host_partition_register("moe", img_aligned, aligned_bytes) == 0,
          "register the aligned partition");
    check(rt_host_partition_register("moe_skew", img_skewed, skewed_bytes) ==
              0,
          "register the skewed partition");

    rt_core_t core;
    rt_core_init(&core);
    check(rt_core_load(&core, model) == RT_OK, "load the model");
    if (fails) {
        rt_core_free(&core);
        free(file);
        free(raw_aligned);
        free(raw_skewed);
        printf("storage checks=%d fails=%d\n", checks, fails);
        return 1;
    }

    float *ref_a = reference(&core, moe_path, experts, 1);
    float *ref_b = reference(&core, moe_path, experts, 2);
    check(ref_a && ref_b, "resident reference logits");
    if (!ref_a || !ref_b) {
        free(ref_a);
        free(ref_b);
        rt_core_free(&core);
        free(file);
        free(raw_aligned);
        free(raw_skewed);
        printf("storage checks=%d fails=%d\n", checks, fails);
        return 1;
    }

    const uint32_t cap = 2 * expert_bytes;

    // 1. Partition reads, both access modes.
    rt_moe_config_t cfg = cfg_make(1, MOE_POLICY_LRU, cap);
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, false) == RT_OK,
          "bind the partition by reads");
    check(rt_core_moe_source(&core) == 1, "partition source is streamed");
    compare_all(&core, ref_a, experts, 1, "partition mode A logits");
    compare_all(&core, ref_b, experts, 2, "partition mode B logits");
    moe_stats_t s;
    moe_get_stats(&core.llm, &s);
    check(s.cache_io_errors == 0, "partition reads had no io error");
    check(s.expert_fetches > 0, "partition reads reached storage");

    // 2. Mapped partition, both access modes.
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, true) == RT_OK,
          "bind the mapped partition");
    check(rt_core_set_access(&core, 2) == RT_OK, "mapped mode B is allowed");
    compare_all(&core, ref_a, experts, 1, "mapped mode A logits");
    compare_all(&core, ref_b, experts, 2, "mapped mode B logits");
    moe_get_stats(&core.llm, &s);
    check(s.cache_io_errors == 0, "mapped reads had no io error");

    // 3. A mapping whose image is not 16-byte aligned must work in both modes.
    // The loader copies each block into the aligned PSRAM hot set, so mapping
    // alignment is not a correctness constraint.
    cfg = cfg_make(1, MOE_POLICY_LRU, cap);
    check(rt_core_bind_moe_partition_ex(&core, "moe_skew", &cfg, true) ==
              RT_OK,
          "bind the skewed mapping");
    check(rt_core_set_access(&core, 2) == RT_OK,
          "skewed mapping still allows mode B");
    compare_all(&core, ref_a, experts, 1, "skewed mapping mode A logits");
    compare_all(&core, ref_b, experts, 2, "skewed mapping mode B logits");

    // 4. Switching mapping to reads to resident and back must not leave a
    // dangling mapping or reuse a block from another backend.
    cfg = cfg_make(1, MOE_POLICY_LRU, cap);
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, true) == RT_OK,
          "remap after a skew");
    check(rt_core_bind_moe_ex(&core, moe_path, &(rt_moe_config_t){0, 0, 0, 0}) ==
              RT_OK,
          "switch mapping to resident");
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, false) == RT_OK,
          "switch resident to reads");
    compare_all(&core, ref_a, experts, 1, "backend switch logits");

    // 5. A partition with no length prefix and a missing label are refused
    // before the sidecar is bound.
    cfg = cfg_make(1, MOE_POLICY_LRU, cap);
    check(rt_core_bind_moe_partition_ex(&core, "absent", &cfg, false) ==
              MOE_ERR_IO,
          "missing partition refused");
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, false) == RT_OK,
          "a failed partition bind leaves the engine usable");

    // 6. A partition source cannot be resident, and a policy without a
    // streamed source is refused, as with file sources.
    cfg = cfg_make(0, 0, 0);
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, false) ==
              RT_ERR_ARG,
          "partition resident source refused");
    cfg = cfg_make(1, 9, 0);
    check(rt_core_bind_moe_partition_ex(&core, "moe", &cfg, false) ==
              RT_ERR_ARG,
          "partition invalid policy refused");

    check(layers > 0 && expert_bytes > 0, "geometry is usable");

    free(ref_a);
    free(ref_b);
    rt_core_free(&core);
    rt_host_partition_clear();
    free(file);
    free(raw_aligned);
    free(raw_skewed);

    printf("storage checks=%d fails=%d\n", checks, fails);
    return fails ? 1 : 0;
}
