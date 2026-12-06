// SPDX-License-Identifier: GPL-3.0-only
// Measurement-only stage profiler for the confidential loader.
//
// This module exists to attribute time inside the M2/M3 tile pipeline. It is
// compiled out unless RT_SEC_PROFILE is defined, so the normal runtime carries
// no counter updates and no allocation. A benchmark build defines it and calls
// the reset and summary functions around a timed run.
//
// Every hook records one duration per event. The summary sorts the samples and
// reports the median, p95, maximum, count and total for the stage. Nothing is
// printed from inside the loader: a caller reads the summary after the run.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RT_SEC_PROFILE
#define RT_SEC_PROFILE 0
#endif

enum {
    RT_SEC_PROF_READ = 0,      // payload read into the tile buffer
    RT_SEC_PROF_READ_SEEK,     // lseek inside the file payload source
    RT_SEC_PROF_READ_CALL,     // read() syscall or memcpy into the tile buffer
    RT_SEC_PROF_READ_OBSERVE,  // optional read observer callback
    RT_SEC_PROF_HMAC,          // HMAC-SHA256 and tag compare, whole call
    RT_SEC_PROF_HMAC_AAD,      // AAD construction in the loader
    RT_SEC_PROF_HMAC_SETUP,    // md init, setup and keyed start
    RT_SEC_PROF_HMAC_UPDATE,   // AAD and tile update
    RT_SEC_PROF_HMAC_FINISH,   // HMAC finalisation
    RT_SEC_PROF_HMAC_FREE,     // context teardown
    RT_SEC_PROF_AES,           // AES-256-CTR in place, whole call
    RT_SEC_PROF_AES_SETUP,     // context init and key schedule
    RT_SEC_PROF_AES_PROCESS,   // CTR block processing
    RT_SEC_PROF_AES_FREE,      // context and stream block teardown
    RT_SEC_PROF_SCALE_JOIN,    // q8/scale straddle copy into the join buffer
    RT_SEC_PROF_WIPE,          // plaintext wipe on release
    RT_SEC_PROF_MATMUL,        // tiled int8 matrix kernel
    RT_SEC_PROF_TILE_TOTAL,    // fetch + matmul + release per tile
    RT_SEC_PROF_ROUTER,        // router logits and top-k selection
    RT_SEC_PROF_EXPERT,        // one expert FFN
    RT_SEC_PROF_ACCUM,         // router-weighted output accumulation
    RT_SEC_PROF_COUNT
};

typedef struct {
    uint64_t total_us;
    uint32_t count;
    uint32_t median_us;
    uint32_t p95_us;
    uint32_t max_us;
    uint32_t overflow;
} rt_sec_prof_summary_t;

#if RT_SEC_PROFILE

void rt_sec_profile_reset(void);
void rt_sec_profile_add(int stage, uint32_t us);
void rt_sec_profile_summary(int stage, rt_sec_prof_summary_t *out);
const char *rt_sec_profile_name(int stage);

#define RT_SEC_PROF_T0() int64_t rt_prof_t0 = rt_now_us()
#define RT_SEC_PROF_ADD(stage) \
    rt_sec_profile_add((stage), (uint32_t)(rt_now_us() - rt_prof_t0))
#define RT_SEC_PROF_RESTART() (rt_prof_t0 = rt_now_us())
#define RT_SEC_PROF_NOW() rt_now_us()
#define RT_SEC_PROF_SINCE(stage, t0) \
    rt_sec_profile_add((stage), (uint32_t)(rt_now_us() - (t0)))

#else

#define RT_SEC_PROF_T0() ((void)0)
#define RT_SEC_PROF_ADD(stage) ((void)0)
#define RT_SEC_PROF_RESTART() ((void)0)
#define RT_SEC_PROF_NOW() 0
#define RT_SEC_PROF_SINCE(stage, t0) ((void)0)

#endif

#ifdef __cplusplus
}
#endif
