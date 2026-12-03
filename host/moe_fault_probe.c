// SPDX-License-Identifier: GPL-3.0-only
// Host regression for the v0.4.0 Stage 4E failure and lifecycle matrix.
//
// The streamed expert source is driven through the storage faults a device can
// see: a missing sidecar, a missing or truncated expert block, a corrupt
// header and a bad per-expert CRC. Each case must fail the forward before the
// kernels read a partial block, must leave the valid KV length unchanged, and
// must recover when the bytes are restored.
//
// The probe mutates a scratch copy of a version 3 sidecar. The staged file
// descriptor is opened before the mutation, so pread() sees the same short
// read or bad CRC that a failing card would produce.
//
// The allocation cases run with -DRT_TEST_FAULTS. A fragmented PSRAM heap is
// not reproducible on a host, but its observable outcome is an allocation
// failure, so rt_fault_alloc_after() injects exactly that and the test checks
// that the previous hot set survives.
//
// Usage: moe_fault_probe <model.m8> <badshape.m8> <v3a.moe> <v3b.moe>
//        <eight.moe> <scratch-dir>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rt_core.h"

void rt_fault_alloc_after(int n);
void rt_core_test_fail_commit_after(int n);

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

static rt_moe_config_t cfg_make(int source, int policy, uint32_t capacity,
                                uint32_t mask)
{
    rt_moe_config_t cfg;
    cfg.source = source;
    cfg.policy = policy;
    cfg.capacity_bytes = capacity;
    cfg.static_mask = mask;
    return cfg;
}

static int bind_stream(rt_core_t *c, const char *path, int policy,
                       uint32_t capacity, uint32_t mask)
{
    rt_moe_config_t cfg = cfg_make(1, policy, capacity, mask);
    return rt_core_bind_moe_ex(c, path, &cfg);
}

static int bind_resident(rt_core_t *c, const char *path)
{
    rt_moe_config_t cfg = cfg_make(0, 0, 0, 0);
    return rt_core_bind_moe_ex(c, path, &cfg);
}

static int fwd_at(rt_core_t *c, int token, int pos)
{
    return rt_core_forward(c, token, pos, c->llm.logits);
}

static void core_reset(rt_core_t *c, const char *model)
{
    rt_core_free(c);
    rt_core_init(c);
    check(rt_core_load(c, model) == RT_OK, "reload the synthetic model");
}

// ------------------------------------------------------------- file tools ----

static uint8_t *pristine = NULL;
static size_t pristine_len = 0;
static char scratch_path[512];

static uint8_t *read_file(const char *path, size_t *out_len)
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
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) {
        free(buf);
        return NULL;
    }
    *out_len = got;
    return buf;
}

static int write_file(const char *path, const uint8_t *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    size_t put = fwrite(buf, 1, len, f);
    int rc = fclose(f);
    return (put == len && rc == 0) ? 0 : -1;
}

static int copy_file(const char *src, const char *dst)
{
    size_t len = 0;
    uint8_t *buf = read_file(src, &len);
    if (!buf) {
        return -1;
    }
    int rc = write_file(dst, buf, len);
    free(buf);
    return rc;
}

static int restore_scratch(void)
{
    return write_file(scratch_path, pristine, pristine_len);
}

static int truncate_scratch(size_t len)
{
    return truncate(scratch_path, (off_t)len);
}

static int flip_scratch(size_t off)
{
    int fd = open(scratch_path, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    uint8_t b = 0;
    if (pread(fd, &b, 1, (off_t)off) != 1) {
        close(fd);
        return -1;
    }
    b ^= 0xFF;
    int rc = (pwrite(fd, &b, 1, (off_t)off) == 1) ? 0 : -1;
    close(fd);
    return rc;
}

// ------------------------------------------------------------- references ----

// One forced-expert pass at position 0, so the KV cache starts clean.
static void ref_forced(rt_core_t *core, const char *path, int expert,
                       float *out, int vocab)
{
    check(bind_resident(core, path) == RT_OK, "resident reference bind");
    check(rt_core_set_access(core, 1) == RT_OK, "resident reference access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "resident reference top_k 1");
    moe_force_expert(&core->llm, expert);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "resident reference forward");
    memcpy(out, core->llm.logits, (size_t)vocab * sizeof(float));
}

// A greedy run of `n` tokens. Returns the emitted id per position, or -1 at
// the first failed forward.
static void run_sequence(rt_core_t *core, int k, int *ids, int n)
{
    rt_core_reset_cache(core);
    moe_force_expert(&core->llm, -1);
    rt_core_set_top_k(core, k);
    int tok = 1;
    for (int i = 0; i < n; i++) {
        ids[i] = -1;
        if (fwd_at(core, tok, i) != 0) {
            return;
        }
        ids[i] = rt_core_argmax(core->llm.logits, core->llm.vocab_size);
        tok = ids[i];
    }
}

// ------------------------------------------------------- A. storage faults ----

static void test_missing_sidecar(rt_core_t *core, const char *model)
{
    core_reset(core, model);
    rt_moe_config_t cfg = cfg_make(1, MOE_POLICY_LRU, 0, 0);
    check(rt_core_bind_moe_ex(core, "/nonexistent/missing.moe", &cfg) ==
              MOE_ERR_IO,
          "missing sidecar is rejected");
    check(!core->moe_bound, "missing sidecar leaves the model dense");
    check(fwd_at(core, 1, 0) == 0, "dense model still runs after a failed bind");
    check(rt_core_bind_moe_ex(core, NULL, &cfg) == RT_ERR_ARG,
          "null sidecar path is a structured argument error");
}

static void test_corrupt_header(rt_core_t *core, const char *model,
                                const char *pristine_path, const char *tmp)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/header.moe", tmp);
    core_reset(core, model);

    check(copy_file(pristine_path, path) == 0, "copy sidecar for header test");
    int fd = open(path, O_RDWR);
    check(fd >= 0, "open header fixture");
    if (fd >= 0) {
        uint8_t b = 0;
        check(pread(fd, &b, 1, 0) == 1, "read magic");
        b ^= 0xFF;
        check(pwrite(fd, &b, 1, 0) == 1, "write bad magic");
        close(fd);
    }
    rt_moe_config_t cfg = cfg_make(1, MOE_POLICY_LRU, 0, 0);
    check(rt_core_bind_moe_ex(core, path, &cfg) == MOE_ERR_MAGIC,
          "bad magic is rejected at bind");
    check(!core->moe_bound, "bad magic leaves the model dense");
    check(fwd_at(core, 1, 0) == 0, "dense forward after a bad-magic bind");

    // Keep the magic and break only the header CRC.
    check(copy_file(pristine_path, path) == 0, "recopy header fixture");
    fd = open(path, O_RDWR);
    check(fd >= 0, "reopen header fixture");
    if (fd >= 0) {
        uint8_t b = 0;
        check(pread(fd, &b, 1, 20) == 1, "read header CRC");
        b ^= 0xFF;
        check(pwrite(fd, &b, 1, 20) == 1, "write bad header CRC");
        close(fd);
    }
    check(rt_core_bind_moe_ex(core, path, &cfg) == MOE_ERR_HEADER_CRC,
          "bad header CRC is rejected at bind");
    check(!core->moe_bound, "bad header CRC leaves the model dense");
}

// Truncate the scratch sidecar so expert 0 is missing or only partly present.
static void test_short_expert(rt_core_t *core, const char *model,
                              int layers, uint32_t expert_off,
                              uint32_t expert_bytes, const char *what,
                              size_t keep)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "short-read reference buffer");
    if (!ref) {
        return;
    }

    restore_scratch();
    core_reset(core, model);
    check(bind_stream(core, scratch_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "short-read streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "short-read access mode A");
    check(rt_core_set_top_k(core, 1) == RT_OK, "short-read top_k 1");
    moe_force_expert(&core->llm, 0);

    // Clean two-position reference so the recovered logits can be compared.
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "short-read clean pos 0");
    check(fwd_at(core, 1, 1) == 0, "short-read clean pos 1");
    memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));

    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "short-read fault pos 0");
    check(truncate_scratch(keep) == 0, "truncate the scratch sidecar");
    moe_cache_reset(&core->llm);
    moe_reset_stats(&core->llm);

    int rc = fwd_at(core, 1, 1);
    check(rc != 0, what);
    check(core->llm.kv.length == 1, "failed fetch does not advance the KV length");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_io_errors >= 1, "failed fetch is counted as an I/O error");
    check(s.cache_hits == 0, "failed fetch is not a cache hit");
    check(s.cache_misses == 0, "failed fetch is not a cache miss");
    check(s.cache_occupancy == 0, "failed fetch leaves no valid entry");

    // A second attempt must read again, not serve a partial block.
    uint32_t hits_before = s.cache_hits;
    rc = fwd_at(core, 1, 1);
    check(rc != 0, "second attempt still fails while the block is bad");
    moe_get_stats(&core->llm, &s);
    check(s.cache_hits == hits_before, "partial block never becomes a hit");
    check(s.cache_io_errors >= 2, "second attempt is counted again");
    check(core->llm.kv.length == 1, "second failure leaves the KV length alone");

    // Restore the bytes and retry at the same position.
    check(restore_scratch() == 0, "restore the scratch sidecar");
    rc = fwd_at(core, 1, 1);
    check(rc == 0, "retry after restoring storage succeeds");
    check(core->llm.kv.length == 2, "retry commits the KV position");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "recovered logits match the clean run");

    (void)layers;
    free(ref);
}

static void test_crc_mismatch(rt_core_t *core, const char *model, int layers,
                              uint32_t expert_off, uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "CRC reference buffer");
    if (!ref) {
        return;
    }

    restore_scratch();
    core_reset(core, model);
    check(bind_stream(core, scratch_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "CRC streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "CRC access mode A");
    check(rt_core_set_top_k(core, 1) == RT_OK, "CRC top_k 1");
    moe_force_expert(&core->llm, 0);

    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "CRC clean pos 0");
    check(fwd_at(core, 1, 1) == 0, "CRC clean pos 1");
    memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));

    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "CRC fault pos 0");
    check(flip_scratch(MOE_HEADER_BYTES + expert_off + 100) == 0,
          "flip one payload byte in expert 0");
    moe_cache_reset(&core->llm);
    moe_reset_stats(&core->llm);

    int rc = fwd_at(core, 1, 1);
    check(rc != 0, "CRC mismatch fails the forward");
    check(core->llm.kv.length == 1, "CRC mismatch does not advance the KV length");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_io_errors >= 1, "CRC mismatch is counted as an I/O error");
    check(s.cache_hits == 0, "CRC mismatch is not a cache hit");
    check(s.cache_occupancy == 0, "CRC mismatch leaves no valid entry");

    // A second attempt must fail again and still not hit.
    rc = fwd_at(core, 1, 1);
    check(rc != 0, "second CRC attempt still fails");
    moe_get_stats(&core->llm, &s);
    check(s.cache_hits == 0, "bad CRC block never becomes a hit");

    // A valid block in another slot must survive the failed fetch. Warm
    // expert 1 at position 0, then fail expert 0 at position 1.
    rt_core_reset_cache(core);
    moe_force_expert(&core->llm, 1);
    moe_reset_stats(&core->llm);
    check(fwd_at(core, 1, 0) == 0, "preservation warm expert 1");
    moe_force_expert(&core->llm, 0);
    check(fwd_at(core, 1, 1) != 0, "preservation expert 0 still fails");
    moe_get_stats(&core->llm, &s);
    check(s.cache_occupancy == 1, "failed fetch keeps the other valid block");
    moe_force_expert(&core->llm, 1);
    check(fwd_at(core, 1, 1) == 0, "surviving expert 1 still runs");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 1, "surviving expert 1 is a cache hit");

    // Restore and prove the retry succeeds with the reference logits.
    check(restore_scratch() == 0, "restore after CRC mismatch");
    rt_core_reset_cache(core);
    moe_force_expert(&core->llm, 0);
    check(fwd_at(core, 1, 0) == 0, "CRC recovery pos 0");
    check(fwd_at(core, 1, 1) == 0, "CRC recovery pos 1");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "CRC recovery logits match the clean run");

    (void)layers;
    free(ref);
}

static void test_invalid_index(rt_core_t *core, const char *model,
                               const char *pristine_path, int experts,
                               uint32_t expert_bytes)
{
    core_reset(core, model);
    check(bind_stream(core, pristine_path, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
              RT_OK,
          "index streamed bind");
    check(rt_core_set_top_k(core, 0) == RT_ERR_ARG,
          "top_k 0 is a structured argument error");
    check(rt_core_set_top_k(core, -1) == RT_ERR_ARG,
          "negative top_k is a structured argument error");
    check(rt_core_set_top_k(core, experts + 1) == RT_ERR_ARG,
          "top_k beyond the expert count is refused");
    check(rt_core_set_top_k(core, experts) == RT_OK,
          "top_k at the expert count is accepted");
    check(rt_core_set_moe_cache(core, MOE_POLICY_STATIC, 2 * expert_bytes,
                                1u << experts) == RT_ERR_ARG,
          "static mask bit beyond the expert count is refused");
    check(rt_core_moe_policy(core) == MOE_POLICY_LRU,
          "refused static mask leaves the policy unchanged");

    // An out-of-range force is ignored, so the previous pin still selects.
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "index reference buffer");
    if (ref) {
        check(rt_core_set_top_k(core, 1) == RT_OK, "index top_k 1");
        rt_core_reset_cache(core);
        moe_force_expert(&core->llm, 1);
        check(fwd_at(core, 1, 0) == 0, "index reference forward");
        memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));
        moe_force_expert(&core->llm, experts);
        rt_core_reset_cache(core);
        check(fwd_at(core, 1, 0) == 0, "index forward after a bad force");
        check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
              "out-of-range force is ignored, not applied");
        free(ref);
    }
}

// -------------------------------------------------- B. allocation failures ----

static void test_capacity(rt_core_t *core, const char *model,
                          const char *path, int experts, uint32_t expert_bytes)
{
    core_reset(core, model);
    check(bind_stream(core, path, MOE_POLICY_LRU, 0, 0) == RT_OK,
          "capacity zero bind");
    uint32_t want_two = (uint32_t)(experts < 2 ? experts : 2) * expert_bytes;
    check(rt_core_moe_cache_capacity(core) == want_two,
          "zero capacity means two blocks, clamped to the expert count");

    check(rt_core_set_moe_cache(core, MOE_POLICY_LRU, expert_bytes / 2, 0) ==
              RT_ERR_ARG,
          "capacity below one block is refused");
    check(rt_core_moe_cache_capacity(core) == want_two,
          "refused resize keeps the old capacity");
    check(rt_core_moe_policy(core) == MOE_POLICY_LRU,
          "refused resize keeps the old policy");

    check(rt_core_set_moe_cache(core, MOE_POLICY_LRU, expert_bytes, 0) == RT_OK,
          "one-block capacity is accepted");
    check(rt_core_moe_cache_capacity(core) == expert_bytes,
          "one-block capacity reports one block");

    check(rt_core_set_moe_cache(core, MOE_POLICY_LRU, UINT32_MAX, 0) == RT_OK,
          "capacity above PSRAM is clamped, not attempted");
    uint32_t want_max =
        (uint32_t)(experts < MOE_MAX_CACHE_SLOTS ? experts
                                                 : MOE_MAX_CACHE_SLOTS) *
        expert_bytes;
    check(rt_core_moe_cache_capacity(core) == want_max,
          "huge capacity clamps to the expert count and slot cap");

    check(rt_core_set_moe_cache(core, MOE_POLICY_DISABLED, 0, 0) == RT_OK,
          "disabled policy resize");
    check(rt_core_moe_cache_capacity(core) == expert_bytes,
          "disabled keeps one staging block");

    check(rt_core_set_moe_cache(core, MOE_POLICY_ORDER_AWARE,
                                3 * expert_bytes, 0) == RT_OK,
          "order-aware three-block resize");
    check(rt_core_moe_cache_capacity(core) == 3 * expert_bytes,
          "order-aware reports three blocks");

    check(rt_core_set_moe_cache(core, MOE_POLICY_STATIC, 2 * expert_bytes,
                                1u << 1) == RT_OK,
          "static two-block resize");
    check(rt_core_moe_cache_capacity(core) == 2 * expert_bytes,
          "static reports two blocks");

    // Every resize must leave a usable arena.
    check(rt_core_set_access(core, 1) == RT_OK, "capacity access mode A");
    check(rt_core_set_top_k(core, 1) == RT_OK, "capacity top_k 1");
    moe_force_expert(&core->llm, 1);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after a policy resize");
}

static void test_alloc_failure(rt_core_t *core, const char *model,
                               const char *path, uint32_t expert_bytes)
{
    core_reset(core, model);
    check(bind_stream(core, path, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "alloc-failure bind");
    check(rt_core_set_access(core, 1) == RT_OK, "alloc-failure access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "alloc-failure top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "alloc-failure warm forward");

    // The next rt_alloc_aligned call is the resize arena.
    rt_fault_alloc_after(1);
    check(rt_core_set_moe_cache(core, MOE_POLICY_LRU, 4 * expert_bytes, 0) ==
              RT_ERR_PLAN_PSRAM,
          "arena allocation failure is reported as a plan error");
    check(rt_core_moe_policy(core) == MOE_POLICY_LRU,
          "failed resize keeps the policy");
    check(rt_core_moe_cache_capacity(core) == 2 * expert_bytes,
          "failed resize keeps the old capacity");

    // The old hot set must still answer.
    moe_reset_stats(&core->llm);
    check(fwd_at(core, 1, 0) == 0, "forward after a failed resize");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 0, "old hot set survives a failed resize");
    check(s.cache_hits >= 1, "old hot set still hits after a failed resize");
}

static void test_eight(rt_core_t *core, const char *model, const char *path,
                       int experts, uint32_t expert_bytes)
{
    core_reset(core, model);
    check(bind_stream(core, path, MOE_POLICY_LRU, 64 * expert_bytes, 0) == RT_OK,
          "eight-slot bind");
    check(rt_core_moe_cache_capacity(core) == 8 * expert_bytes,
          "eight-slot arena holds every expert");
    check(rt_core_set_access(core, 1) == RT_OK, "eight-slot access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "eight-slot top_k 1");
    moe_force_expert(&core->llm, experts - 1);
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd_at(core, 1, 0) == 0, "eight-slot last expert forward");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_slots == 8, "eight slots are live");
    check(s.cache_misses == 1, "eight-slot cold read is one block");
    check(s.cache_occupancy == 1, "eight-slot occupancy after one fetch");
}

// ------------------------------------------------------- C. cache lifecycle ----

static void test_policies(rt_core_t *core, const char *model,
                          const char *res, const char *str, int experts,
                          uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * (size_t)experts * sizeof(float));
    check(ref != NULL, "policy reference buffer");
    if (!ref) {
        return;
    }
    for (int e = 0; e < experts; e++) {
        ref_forced(core, res, e, ref + (size_t)e * vocab, vocab);
    }

    const int policies[] = { MOE_POLICY_DISABLED, MOE_POLICY_LRU,
                             MOE_POLICY_ORDER_AWARE, MOE_POLICY_STATIC };
    for (size_t i = 0; i < sizeof(policies) / sizeof(policies[0]); i++) {
        int p = policies[i];
        uint32_t cap = (p == MOE_POLICY_DISABLED) ? 0 : 2 * expert_bytes;
        uint32_t mask = (p == MOE_POLICY_STATIC) ? (1u << 0) : 0;
        check(bind_stream(core, str, p, cap, mask) == RT_OK,
              "policy bind");
        check(rt_core_moe_policy(core) == p, "policy is reported");
        check(rt_core_set_access(core, 1) == RT_OK, "policy access mode A");
        check(rt_core_set_top_k(core, 1) == RT_OK, "policy top_k 1");
        for (int e = 0; e < experts; e++) {
            moe_force_expert(&core->llm, e);
            rt_core_reset_cache(core);
            check(fwd_at(core, 1, 0) == 0, "policy forward");
            check(memcmp(ref + (size_t)e * vocab, core->llm.logits,
                         (size_t)vocab * sizeof(float)) == 0,
                  "policy logits match resident");
        }
    }

    // Mode B hands the block straight to the kernels, so repeat LRU there.
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "policy mode B bind");
    check(rt_core_set_access(core, 2) == RT_OK, "policy mode B access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "policy mode B top_k 1");
    for (int e = 0; e < experts; e++) {
        moe_force_expert(&core->llm, e);
        rt_core_reset_cache(core);
        check(fwd_at(core, 1, 0) == 0, "policy mode B forward");
        check(memcmp(ref + (size_t)e * vocab, core->llm.logits,
                     (size_t)vocab * sizeof(float)) == 0,
              "policy mode B logits match resident");
    }

    (void)model;
    free(ref);
}

static void test_rebind_loop(rt_core_t *core, const char *model,
                             const char *str, uint32_t expert_bytes)
{
    core_reset(core, model);
    for (int i = 0; i < 8; i++) {
        check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) ==
                  RT_OK,
              "rebind loop streamed");
        check(core->moe_bound, "rebind loop reports a bound sidecar");
        moe_force_expert(&core->llm, 0);
        rt_core_reset_cache(core);
        check(fwd_at(core, 1, 0) == 0, "rebind loop streamed forward");

        check(bind_resident(core, str) == RT_OK, "rebind loop resident");
        check(core->moe_bound, "rebind loop resident is bound");
        moe_force_expert(&core->llm, 0);
        rt_core_reset_cache(core);
        check(fwd_at(core, 1, 0) == 0, "rebind loop resident forward");
    }
}

static void test_model_switch(rt_core_t *core, const char *model,
                              const char *badshape, const char *str,
                              uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "switch reference buffer");
    if (!ref) {
        return;
    }

    core_reset(core, model);
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "switch streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "switch access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "switch top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "switch reference forward");
    memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));

    // A successful reload drops the sidecar; the model stays dense until the
    // caller binds again.
    check(rt_core_load(core, model) == RT_OK, "successful model reload");
    check(!core->moe_bound, "reload drops the sidecar");
    check(fwd_at(core, 1, 0) == 0, "dense forward after a reload");
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "rebind after a reload");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after a reload and rebind");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "reload and rebind reproduce the reference logits");

    // A candidate rejected by shape validation never touches the live state.
    check(rt_core_load(core, badshape) != RT_OK, "bad-shape model is refused");
    check(core->model_loaded && core->moe_bound,
          "bad-shape load keeps the model and sidecar");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after a refused model");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "refused model leaves the reference logits intact");

    // A post-commit failure forces the rollback path, which re-commits the
    // old model and re-binds the saved sidecar from its path.
    rt_core_test_fail_commit_after(1);
    check(rt_core_load(core, model) != RT_OK, "post-commit failure is reported");
    check(core->model_loaded, "rollback keeps a model loaded");
    check(core->moe_bound, "rollback restores the sidecar");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after a rollback");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "rollback restores the reference logits");

    free(ref);
}

static void test_failed_bind(rt_core_t *core, const char *model,
                             const char *str, const char *bad_header,
                             uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "failed-bind reference buffer");
    if (!ref) {
        return;
    }

    core_reset(core, model);
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "failed-bind streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "failed-bind access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "failed-bind top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "failed-bind reference forward");
    memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));

    check(bind_stream(core, bad_header, MOE_POLICY_LRU, 2 * expert_bytes, 0) !=
              RT_OK,
          "bad sidecar is refused over a live one");
    check(core->moe_bound, "failed bind keeps the previous sidecar");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after a failed bind");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "failed bind leaves the reference logits intact");
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "rebind after a failed bind");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "forward after rebinding");
    check(memcmp(ref, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "rebind after a failure reproduces the reference logits");

    free(ref);
}

static void test_clear(rt_core_t *core, const char *model, const char *str,
                       int layers, uint32_t expert_bytes)
{
    core_reset(core, model);
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "clear streamed bind");
    check(rt_core_set_access(core, 1) == RT_OK, "clear access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "clear top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "clear warm forward");

    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_occupancy == 1, "clear warm occupancy");
    moe_cache_reset(&core->llm);
    moe_get_stats(&core->llm, &s);
    check(s.cache_occupancy == 0, "cache reset empties the hot set");
    moe_reset_stats(&core->llm);
    check(fwd_at(core, 1, 1) == 0, "clear cold forward");
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 1, "cache reset forces a refill");
    check(s.cache_hits == (uint32_t)(layers - 1),
          "refill serves the later layers");

    rt_core_reset_cache(core);
    check(core->llm.kv.length == 0, "sequence reset drops the valid KV length");
    check(fwd_at(core, 1, 0) == 0, "forward after a sequence reset");
}

static void test_sidecar_switch(rt_core_t *core, const char *model,
                                const char *res_a, const char *str_a,
                                const char *res_b, const char *str_b,
                                uint32_t expert_bytes)
{
    const int vocab = core->llm.vocab_size;
    float *a = malloc((size_t)vocab * sizeof(float));
    float *b = malloc((size_t)vocab * sizeof(float));
    check(a && b, "sidecar-switch buffers");
    if (!a || !b) {
        free(a);
        free(b);
        return;
    }

    core_reset(core, model);
    check(bind_stream(core, str_a, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "switch sidecar A");
    check(rt_core_set_access(core, 1) == RT_OK, "switch sidecar A access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "switch sidecar A top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "switch sidecar A forward");
    memcpy(a, core->llm.logits, (size_t)vocab * sizeof(float));

    ref_forced(core, res_b, 0, b, vocab);
    check(memcmp(a, b, (size_t)vocab * sizeof(float)) != 0,
          "different sidecars produce different logits");

    check(bind_stream(core, str_b, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "switch sidecar B");
    check(rt_core_set_access(core, 1) == RT_OK, "switch sidecar B access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "switch sidecar B top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    moe_reset_stats(&core->llm);
    check(fwd_at(core, 1, 0) == 0, "switch sidecar B forward");
    check(memcmp(b, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "sidecar B does not reuse sidecar A's block");
    moe_stats_t s;
    moe_get_stats(&core->llm, &s);
    check(s.cache_misses == 1, "sidecar switch starts the hot set cold");

    check(bind_stream(core, str_a, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "switch back to sidecar A");
    check(rt_core_set_access(core, 1) == RT_OK, "switch back A access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "switch back A top_k 1");
    moe_force_expert(&core->llm, 0);
    rt_core_reset_cache(core);
    check(fwd_at(core, 1, 0) == 0, "switch back A forward");
    check(memcmp(a, core->llm.logits, (size_t)vocab * sizeof(float)) == 0,
          "switching back reproduces sidecar A's logits");

    free(a);
    free(b);
}

static void test_reinit(const char *model, const char *str,
                        uint32_t expert_bytes)
{
    rt_core_t c;
    rt_core_init(&c);
    check(rt_core_load(&c, model) == RT_OK, "reinit load");
    check(bind_stream(&c, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "reinit bind");
    check(rt_core_set_access(&c, 1) == RT_OK, "reinit access");
    moe_force_expert(&c.llm, 0);
    rt_core_reset_cache(&c);
    check(fwd_at(&c, 1, 0) == 0, "reinit forward");
    rt_core_free(&c);
    check(!c.model_loaded, "reinit free clears the model");

    // The same context can be initialised and used again after free().
    rt_core_init(&c);
    check(rt_core_load(&c, model) == RT_OK, "second reinit load");
    check(bind_stream(&c, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "second reinit bind");
    moe_force_expert(&c.llm, 0);
    rt_core_reset_cache(&c);
    check(fwd_at(&c, 1, 0) == 0, "second reinit forward");
    rt_core_free(&c);
}

// ----------------------------------------- D. inference under a live failure ----

static void test_golden(rt_core_t *core, const char *model, const char *res,
                        const char *str, uint32_t expert_bytes)
{
    enum { N = 6 };
    int ref1[N], ref2[N], got[N];

    core_reset(core, model);
    check(bind_resident(core, res) == RT_OK, "golden resident bind");
    check(rt_core_set_access(core, 1) == RT_OK, "golden resident access");
    run_sequence(core, 1, ref1, N);
    run_sequence(core, 2, ref2, N);
    check(ref1[0] >= 0 && ref1[N - 1] >= 0,
          "top-1 golden sequence produced tokens");
    check(ref2[0] >= 0 && ref2[N - 1] >= 0,
          "top-2 golden sequence produced tokens");

    const int policies[] = { MOE_POLICY_DISABLED, MOE_POLICY_LRU,
                             MOE_POLICY_ORDER_AWARE, MOE_POLICY_STATIC };
    for (size_t i = 0; i < sizeof(policies) / sizeof(policies[0]); i++) {
        int p = policies[i];
        uint32_t cap = (p == MOE_POLICY_DISABLED) ? 0 : 2 * expert_bytes;
        uint32_t mask = (p == MOE_POLICY_STATIC) ? (1u << 0) : 0;
        check(bind_stream(core, str, p, cap, mask) == RT_OK,
              "golden streamed bind");
        check(rt_core_set_access(core, 1) == RT_OK, "golden streamed access");
        run_sequence(core, 1, got, N);
        check(memcmp(ref1, got, sizeof(ref1)) == 0,
              "streamed top-1 golden sequence matches resident");
        run_sequence(core, 2, got, N);
        check(memcmp(ref2, got, sizeof(ref2)) == 0,
              "streamed top-2 golden sequence matches resident");
    }

    // Mode B on the learned routes as well.
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "golden mode B bind");
    check(rt_core_set_access(core, 2) == RT_OK, "golden mode B access");
    run_sequence(core, 1, got, N);
    check(memcmp(ref1, got, sizeof(ref1)) == 0,
          "mode B top-1 golden sequence matches resident");
    run_sequence(core, 2, got, N);
    check(memcmp(ref2, got, sizeof(ref2)) == 0,
          "mode B top-2 golden sequence matches resident");
}

// Force expert 0, fail one fetch at position 1, recover, and prove the rest of
// the greedy sequence is unchanged.
static void test_kv_recovery(rt_core_t *core, const char *model,
                             const char *str, uint32_t expert_off,
                             uint32_t expert_bytes)
{
    enum { N = 6 };
    int clean[N], got[N];
    const int vocab = core->llm.vocab_size;
    float *ref = malloc((size_t)vocab * sizeof(float));
    check(ref != NULL, "KV recovery buffer");
    if (!ref) {
        return;
    }

    restore_scratch();
    core_reset(core, model);
    check(bind_stream(core, str, MOE_POLICY_LRU, 2 * expert_bytes, 0) == RT_OK,
          "KV recovery bind");
    check(rt_core_set_access(core, 1) == RT_OK, "KV recovery access");
    check(rt_core_set_top_k(core, 1) == RT_OK, "KV recovery top_k 1");

    // Clean forced-expert sequence.
    rt_core_reset_cache(core);
    moe_force_expert(&core->llm, 0);
    int tok = 1;
    for (int i = 0; i < N; i++) {
        clean[i] = -1;
        if (fwd_at(core, tok, i) != 0) {
            break;
        }
        clean[i] = rt_core_argmax(core->llm.logits, vocab);
        tok = clean[i];
    }
    check(clean[0] >= 0 && clean[N - 1] >= 0, "clean forced sequence produced");

    // Same sequence with a CRC failure at position 1.
    rt_core_reset_cache(core);
    moe_force_expert(&core->llm, 0);
    check(fwd_at(core, 1, 0) == 0, "KV recovery pos 0");
    check(flip_scratch(MOE_HEADER_BYTES + expert_off + 100) == 0,
          "corrupt expert 0 for KV recovery");
    moe_cache_reset(&core->llm);
    int emitted = 1;
    int rc = fwd_at(core, clean[0], 1);
    check(rc != 0, "failed forward at position 1");
    check(core->llm.kv.length == 1,
          "failed forward leaves the valid KV length at one");
    if (rc == 0) {
        emitted++;
    }
    check(emitted == 1, "failed forward emits no token");
    got[0] = clean[0];

    check(restore_scratch() == 0, "restore expert 0");
    rc = fwd_at(core, clean[0], 1);
    check(rc == 0, "retry at the same position succeeds");
    check(core->llm.kv.length == 2, "retry commits position 1");
    memcpy(ref, core->llm.logits, (size_t)vocab * sizeof(float));
    got[1] = rt_core_argmax(ref, vocab);
    check(got[1] == clean[1], "recovered token matches the clean run");

    tok = got[1];
    for (int i = 2; i < N; i++) {
        got[i] = -1;
        if (fwd_at(core, tok, i) != 0) {
            break;
        }
        got[i] = rt_core_argmax(core->llm.logits, vocab);
        tok = got[i];
    }
    check(memcmp(clean, got, sizeof(clean)) == 0,
          "recovered sequence matches the clean golden sequence");

    free(ref);
}

// ------------------------------------------------------------------- main ----

int main(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr, "usage: %s <model.m8> <badshape.m8> <v3a.moe> "
                        "<v3b.moe> <eight.moe> <scratch-dir>\n", argv[0]);
        return 2;
    }
    const char *model = argv[1];
    const char *badshape = argv[2];
    const char *a = argv[3];
    const char *b = argv[4];
    const char *eight = argv[5];
    const char *tmp = argv[6];

    snprintf(scratch_path, sizeof(scratch_path), "%s/work.moe", tmp);
    pristine = read_file(a, &pristine_len);
    check(pristine != NULL, "read the pristine sidecar");
    if (!pristine) {
        printf("moe_fault checks=%d fails=%d\n", checks, fails);
        return 1;
    }
    check(copy_file(a, scratch_path) == 0, "create the scratch sidecar");

    // Geometry and validation come from a staged copy.
    moe_stage_t st;
    int rc = moe_stage_file(a, &st);
    check(rc == MOE_OK, "stage the reference sidecar");
    if (rc != MOE_OK) {
        free(pristine);
        printf("moe_fault checks=%d fails=%d\n", checks, fails);
        return 1;
    }
    const int experts = st.experts;
    const int layers = st.layers;
    const uint32_t expert_off = st.expert_off;
    const uint32_t expert_bytes = st.expert_bytes;
    moe_stage_free(&st);

    int eight_experts = 0;
    uint32_t eight_bytes = 0;
    moe_stage_t st8;
    rc = moe_stage_file(eight, &st8);
    check(rc == MOE_OK, "stage the eight-expert sidecar");
    if (rc == MOE_OK) {
        eight_experts = st8.experts;
        eight_bytes = st8.expert_bytes;
        moe_stage_free(&st8);
    }

    rt_core_t core;
    rt_core_init(&core);
    check(rt_core_load(&core, model) == RT_OK, "load the synthetic model");

    char bad_header[512];
    snprintf(bad_header, sizeof(bad_header), "%s/header.moe", tmp);

    if (fails == 0) {
        test_missing_sidecar(&core, model);
        test_corrupt_header(&core, model, a, tmp);
        test_short_expert(&core, model, layers, expert_off, expert_bytes,
                          "missing expert data fails the forward",
                          MOE_HEADER_BYTES + expert_off);
        test_short_expert(&core, model, layers, expert_off, expert_bytes,
                          "short read fails the forward",
                          MOE_HEADER_BYTES + expert_off + expert_bytes / 2);
        test_crc_mismatch(&core, model, layers, expert_off, expert_bytes);
        test_invalid_index(&core, model, a, experts, expert_bytes);

        test_capacity(&core, model, a, experts, expert_bytes);
        test_alloc_failure(&core, model, a, expert_bytes);
        if (eight_experts == 8) {
            test_eight(&core, model, eight, eight_experts, eight_bytes);
        }

        test_policies(&core, model, a, a, experts, expert_bytes);
        test_rebind_loop(&core, model, a, expert_bytes);
        test_model_switch(&core, model, badshape, a, expert_bytes);
        test_failed_bind(&core, model, a, bad_header, expert_bytes);
        test_clear(&core, model, a, layers, expert_bytes);
        test_sidecar_switch(&core, model, a, a, b, b, expert_bytes);
        test_reinit(model, a, expert_bytes);

        test_golden(&core, model, a, a, expert_bytes);
        test_kv_recovery(&core, model, scratch_path, expert_off, expert_bytes);
    }

    rt_core_free(&core);
    free(pristine);
    printf("moe_fault checks=%d fails=%d\n", checks, fails);
    return fails ? 1 : 0;
}
