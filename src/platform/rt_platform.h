// SPDX-License-Identifier: GPL-3.0-only
// Layer 1 platform boundary.
//
// The core engine includes only this header for platform services: memory,
// time, logging, crypto, flash-partition reads and the attention worker's task
// primitives. File I/O stays POSIX (open/read/stat/dirent), which is available
// on the ESP-IDF and on a host.
//
// A host port implements these functions without ESP-IDF; the core sources do
// not change. See rt_platform_espidf.c for the current backend.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Memory tier hints. RT_MEM_8BIT / RT_MEM_32BIT are capability hints; on the
// ESP32-S3 they map to the matching MALLOC_CAP_* bits.
enum {
    RT_MEM_INTERNAL = 1u << 0,
    RT_MEM_SPIRAM = 1u << 1,
    RT_MEM_8BIT = 1u << 2,
    RT_MEM_32BIT = 1u << 3,
    // DMA-capable memory. On the ESP32-S3 this is internal DRAM that the
    // AES/DMA engine can address directly; PSRAM is excluded. The host
    // backend ignores it because the host has one pool.
    RT_MEM_DMA = 1u << 4,
};

void *rt_alloc(size_t bytes, unsigned flags);
void *rt_alloc_aligned(size_t align, size_t bytes, unsigned flags);
void *rt_calloc(size_t count, size_t size, unsigned flags);
void rt_free(void *p);
size_t rt_largest_free(unsigned flags);
bool rt_ptr_internal(const void *p);

// One heap tier, as the allocator reports it. `total` is the bytes the heap
// manages, `free` the bytes available now, and `largest` the biggest single
// block a new allocation could take. `min_free` is the low-water mark since
// boot (0 when the backend does not track it).
typedef struct {
    size_t total;
    size_t free;
    size_t largest;
    size_t min_free;
} rt_heap_info_t;

// A point-in-time snapshot of the memory the runtime allocates from. This is
// the input to the v0.4.0 planner: it must be measured, not assumed.
typedef struct {
    rt_heap_info_t internal;   // internal SRAM
    rt_heap_info_t psram;      // PSRAM; zero when absent
    bool   has_psram;
    size_t dma_largest;        // largest internal block usable by DMA
    size_t stack_free;         // calling task's remaining stack, 0 unknown
} rt_mem_snapshot_t;

// Fill *out from the platform allocator. Returns 0 on success, -1 when the
// backend cannot report memory.
int rt_mem_snapshot(rt_mem_snapshot_t *out);

// Bytes the allocator actually reserved for `p`, including alignment and
// per-allocation metadata. Returns 0 for NULL or when the backend cannot
// report it. This is what turns a requested size into an actual cost.
size_t rt_alloc_size(const void *p);

int64_t rt_now_us(void);
uint32_t rt_cycle_count(void);

enum {
    RT_LOG_ERROR = 0,
    RT_LOG_WARN = 1,
    RT_LOG_INFO = 2,
    RT_LOG_DEBUG = 3,
};

void rt_log(int level, const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define RT_LOGE(tag, fmt, ...) rt_log(RT_LOG_ERROR, tag, fmt, ##__VA_ARGS__)
#define RT_LOGW(tag, fmt, ...) rt_log(RT_LOG_WARN, tag, fmt, ##__VA_ARGS__)
#define RT_LOGI(tag, fmt, ...) rt_log(RT_LOG_INFO, tag, fmt, ##__VA_ARGS__)
#define RT_LOGD(tag, fmt, ...) rt_log(RT_LOG_DEBUG, tag, fmt, ##__VA_ARGS__)

// Standard reflected CRC-32, seed 0, matching the .m8/MOE1 wire format.
uint32_t rt_crc32(uint32_t seed, const void *data, size_t bytes);

// SHA-256 over one contiguous buffer. Returns 0 on success.
int rt_sha256(const void *data, size_t bytes, uint8_t out[32]);

// Read `bytes` at `off` from a named data partition. Returns 0 on success.
int rt_partition_read(const char *label, uint32_t off, void *dst,
                      size_t bytes);

// Size of a named data partition. Returns 0 on success.
int rt_partition_size(const char *label, size_t *out);

// Map `bytes` at `off` from a named partition read-only. Returns 0 and writes
// the mapped pointer and an opaque handle. The pointer is adjusted to the
// requested offset. Release it with rt_partition_unmap().
int rt_partition_map(const char *label, uint32_t off, size_t bytes,
                     const void **ptr, void **handle);
void rt_partition_unmap(void *handle);

#ifdef RT_HOST_BUILD
// Host test hook: register an in-memory region under a partition label. The
// region must outlive every stage bound to it. Returns 0 on success.
int rt_host_partition_register(const char *label, const void *data,
                               size_t size);
void rt_host_partition_clear(void);
#endif

// Attention-worker primitives. rt_task_wait() waits on the calling task's own
// notification; rt_task_notify() targets another task. rt_task_core() reports
// the calling task's core so the engine can put the worker on the other one.
//
// rt_task_wait_ms() is the bounded form used for worker lifecycle management:
// it returns 0 when a notification was consumed and -1 on timeout. A timeout
// of UINT32_MAX waits forever. The engine never relies on a worker finishing:
// it either sees the completion state or cancels and joins the task.
int rt_task_start(void (*fn)(void *), void *arg, const char *name, int core,
                  uint32_t stack, int prio, void **handle);
void *rt_task_current(void);
int rt_task_core(void);
void rt_task_notify(void *handle);
void rt_task_wait(void);
int rt_task_wait_ms(uint32_t timeout_ms);
// Cancel and join the task. Returns 0 when the task is gone, -1 when the join
// bound expired. It never blocks indefinitely: a -1 means the caller must not
// free memory the task may still touch.
//
// RT_TASK_STOP_IS_JOIN says whether a successful return also proves the task
// body stopped. The POSIX backend joins a thread, so it does. FreeRTOS
// vTaskDelete only removes the task from the scheduler; on the dual-core S3
// the body can still be executing when the call returns. The core therefore
// requires an explicit acknowledgement from its worker before it treats a
// delete as a join.
#if defined(RT_HOST_BUILD)
#define RT_TASK_STOP_IS_JOIN 1
#else
#define RT_TASK_STOP_IS_JOIN 0
#endif
int rt_task_stop(void *handle);

#ifdef __cplusplus
}
#endif
