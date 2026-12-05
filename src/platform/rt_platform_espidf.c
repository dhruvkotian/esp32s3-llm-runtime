// SPDX-License-Identifier: GPL-3.0-only
// ESP-IDF backend for the Layer 1 platform boundary.

#include "rt_platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

static uint32_t caps_from_flags(unsigned flags) {
  uint32_t caps = 0;
  if (flags & RT_MEM_INTERNAL) {
    caps |= MALLOC_CAP_INTERNAL;
  }
  if (flags & RT_MEM_SPIRAM) {
    caps |= MALLOC_CAP_SPIRAM;
  }
  if (flags & RT_MEM_8BIT) {
    caps |= MALLOC_CAP_8BIT;
  }
  if (flags & RT_MEM_32BIT) {
    caps |= MALLOC_CAP_32BIT;
  }
  if (flags & RT_MEM_DMA) {
    caps |= MALLOC_CAP_DMA;
  }
  return caps;
}

// A build with PSRAM disabled still links the same core. A request for the
// external tier then has to be served from internal memory instead of failing
// on a heap that does not exist. The fallback only applies when the part is
// absent, so a board with PSRAM keeps its placement rules.
static uint32_t caps_for_alloc(unsigned flags) {
  uint32_t caps = caps_from_flags(flags);
  if ((caps & MALLOC_CAP_SPIRAM) &&
      heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) {
    caps &= ~MALLOC_CAP_SPIRAM;
    caps |= MALLOC_CAP_INTERNAL;
  }
  return caps;
}

void *rt_alloc(size_t bytes, unsigned flags) {
  return heap_caps_malloc(bytes, caps_for_alloc(flags));
}

void *rt_alloc_aligned(size_t align, size_t bytes, unsigned flags) {
  return heap_caps_aligned_alloc(align, bytes, caps_for_alloc(flags));
}

void *rt_calloc(size_t count, size_t size, unsigned flags) {
  return heap_caps_calloc(count, size, caps_for_alloc(flags));
}

void rt_free(void *p) { free(p); }

size_t rt_largest_free(unsigned flags) {
  return heap_caps_get_largest_free_block(caps_from_flags(flags));
}

bool rt_ptr_internal(const void *p) { return esp_ptr_internal(p); }

int rt_mem_snapshot(rt_mem_snapshot_t *out) {
  if (!out) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  multi_heap_info_t in, sp;
  heap_caps_get_info(&in, MALLOC_CAP_INTERNAL);
  heap_caps_get_info(&sp, MALLOC_CAP_SPIRAM);
  out->internal.total = in.total_free_bytes + in.total_allocated_bytes;
  out->internal.free = in.total_free_bytes;
  out->internal.largest = in.largest_free_block;
  out->internal.min_free = in.minimum_free_bytes;
  out->psram.total = sp.total_free_bytes + sp.total_allocated_bytes;
  out->psram.free = sp.total_free_bytes;
  out->psram.largest = sp.largest_free_block;
  out->psram.min_free = sp.minimum_free_bytes;
  out->has_psram = out->psram.total > 0;
  out->dma_largest = heap_caps_get_largest_free_block(
      MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  out->stack_free = uxTaskGetStackHighWaterMark(NULL);
  return 0;
}

size_t rt_alloc_size(const void *p) {
  return p ? heap_caps_get_allocated_size((void *)p) : 0;
}

int64_t rt_now_us(void) { return esp_timer_get_time(); }

uint32_t rt_cycle_count(void) { return esp_cpu_get_cycle_count(); }

void rt_log(int level, const char *tag, const char *fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);

  esp_log_level_t esp_level = ESP_LOG_INFO;
  switch (level) {
    case RT_LOG_ERROR: esp_level = ESP_LOG_ERROR; break;
    case RT_LOG_WARN: esp_level = ESP_LOG_WARN; break;
    case RT_LOG_DEBUG: esp_level = ESP_LOG_DEBUG; break;
    default: esp_level = ESP_LOG_INFO; break;
  }
  esp_log_write(esp_level, tag, "%s\n", buf);
}

uint32_t rt_crc32(uint32_t seed, const void *data, size_t bytes) {
  return esp_rom_crc32_le(seed, (const uint8_t *)data, (uint32_t)bytes);
}

int rt_sha256(const void *data, size_t bytes, uint8_t out[32]) {
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  int rc = mbedtls_sha256_starts(&ctx, 0);
  if (rc == 0) {
    rc = mbedtls_sha256_update(&ctx, (const unsigned char *)data, bytes);
  }
  if (rc == 0) {
    rc = mbedtls_sha256_finish(&ctx, out);
  }
  mbedtls_sha256_free(&ctx);
  return rc;
}

int rt_partition_read(const char *label, uint32_t off, void *dst,
                      size_t bytes) {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
  if (!p) {
    // A benchmark may reserve an unused application slot as a weights area.
    p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_ANY, label);
  }
  if (!p) {
    return -1;
  }
  return esp_partition_read(p, off, dst, bytes) == ESP_OK ? 0 : -1;
}

int rt_partition_size(const char *label, size_t *out) {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
  if (!p) {
    p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_ANY, label);
  }
  if (!p || !out) {
    return -1;
  }
  *out = p->size;
  return 0;
}

int rt_partition_map(const char *label, uint32_t off, size_t bytes,
                     const void **ptr, void **handle) {
  if (!ptr || !handle || bytes == 0) {
    return -1;
  }
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
  if (!p) {
    p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_ANY, label);
  }
  if (!p || (uint64_t)off + bytes > p->size) {
    return -1;
  }
  esp_partition_mmap_handle_t mh = 0;
  const void *base = NULL;
  if (esp_partition_mmap(p, off, bytes, ESP_PARTITION_MMAP_DATA, &base,
                         &mh) != ESP_OK || !base) {
    return -1;
  }
  *ptr = base;
  *handle = (void *)(uintptr_t)mh;
  return 0;
}

void rt_partition_unmap(void *handle) {
  if (handle) {
    esp_partition_munmap((esp_partition_mmap_handle_t)(uintptr_t)handle);
  }
}

int rt_task_start(void (*fn)(void *), void *arg, const char *name, int core,
                  uint32_t stack, int prio, void **handle) {
  BaseType_t ok = xTaskCreatePinnedToCore(fn, name, stack, arg, prio,
                                          (TaskHandle_t *)handle, core);
  return ok == pdPASS ? 0 : -1;
}

void *rt_task_current(void) { return (void *)xTaskGetCurrentTaskHandle(); }

int rt_task_core(void) { return (int)xPortGetCoreID(); }

void rt_task_notify(void *handle) {
  xTaskNotifyGive((TaskHandle_t)handle);
}

void rt_task_wait(void) { ulTaskNotifyTake(pdTRUE, portMAX_DELAY); }

int rt_task_wait_ms(uint32_t timeout_ms) {
  TickType_t ticks = timeout_ms == UINT32_MAX ? portMAX_DELAY
                                              : pdMS_TO_TICKS(timeout_ms);
  return ulTaskNotifyTake(pdTRUE, ticks) > 0 ? 0 : -1;
}

int rt_task_stop(void *handle) {
  if (handle) {
    // FreeRTOS removes the task immediately and leaves stack reclamation to
    // the idle task, so this call itself cannot block on the task body.
    vTaskDelete((TaskHandle_t)handle);
  }
  return 0;
}
