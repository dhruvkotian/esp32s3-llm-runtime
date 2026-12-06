// SPDX-License-Identifier: GPL-3.0-only
// Measurement-only stage profiler. See rt_sec_profile.h.

#include "secure/rt_sec_profile.h"

#if RT_SEC_PROFILE

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "platform/rt_platform.h"

// Enough for a 16-token run of the trained artifact at top-2. The synthetic
// fixture needs about 3,800 events per stage at 4 KiB; the trained artifact
// needs about 8,800 at top-1 and about 17,600 at top-2. The flat array is
// allocated in PSRAM on first use so the samples do not compete with the
// model's internal working set.
#define RT_SEC_PROF_SAMPLES 32768u

typedef struct {
    uint64_t total_us;
    uint32_t count;
    uint32_t n;
    uint32_t overflow;
    uint32_t *samples;
} prof_stage_t;

static prof_stage_t g_stage[RT_SEC_PROF_COUNT];
static uint32_t *g_samples;
static uint32_t g_cap;

static const char *const g_names[RT_SEC_PROF_COUNT] = {
    "read", "read_seek", "read_call", "read_observe",
    "hmac", "hmac_aad", "hmac_setup", "hmac_update", "hmac_finish",
    "hmac_free",
    "aes", "aes_setup", "aes_process", "aes_free",
    "scale_join", "wipe", "matmul", "tile_total", "router", "expert",
    "accum",
};

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static bool ensure_samples(void)
{
    if (g_samples) {
        return true;
    }
    g_samples = rt_alloc((size_t)RT_SEC_PROF_SAMPLES * RT_SEC_PROF_COUNT *
                             sizeof(uint32_t),
                         RT_MEM_SPIRAM | RT_MEM_32BIT);
    if (!g_samples) {
        return false;
    }
    g_cap = RT_SEC_PROF_SAMPLES;
    for (int i = 0; i < RT_SEC_PROF_COUNT; i++) {
        g_stage[i].samples = g_samples + (size_t)i * g_cap;
    }
    return true;
}

void rt_sec_profile_reset(void)
{
    ensure_samples();
    for (int i = 0; i < RT_SEC_PROF_COUNT; i++) {
        g_stage[i].total_us = 0;
        g_stage[i].count = 0;
        g_stage[i].n = 0;
        g_stage[i].overflow = 0;
    }
}

void rt_sec_profile_add(int stage, uint32_t us)
{
    if (stage < 0 || stage >= RT_SEC_PROF_COUNT) {
        return;
    }
    prof_stage_t *s = &g_stage[stage];
    s->total_us += us;
    s->count++;
    if (!s->samples && !ensure_samples()) {
        return;
    }
    if (s->n < g_cap) {
        s->samples[s->n++] = us;
    } else {
        s->overflow++;
    }
}

void rt_sec_profile_summary(int stage, rt_sec_prof_summary_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (stage < 0 || stage >= RT_SEC_PROF_COUNT) {
        return;
    }
    prof_stage_t *s = &g_stage[stage];
    out->total_us = s->total_us;
    out->count = s->count;
    out->overflow = s->overflow;
    if (s->n == 0) {
        return;
    }
    qsort(s->samples, s->n, sizeof(uint32_t), cmp_u32);
    out->median_us = s->samples[s->n / 2u];
    uint32_t idx = (uint32_t)(((uint64_t)s->n * 95u) / 100u);
    if (idx >= s->n) {
        idx = s->n - 1u;
    }
    out->p95_us = s->samples[idx];
    out->max_us = s->samples[s->n - 1u];
}

const char *rt_sec_profile_name(int stage)
{
    if (stage < 0 || stage >= RT_SEC_PROF_COUNT) {
        return "?";
    }
    return g_names[stage];
}

#endif
