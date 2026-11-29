// SPDX-License-Identifier: GPL-3.0-only
// ESP-IDF backend for the Layer 1 platform boundary.

#include "rt_platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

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
  return caps;
}

void *rt_alloc(size_t bytes, unsigned flags) {
  return heap_caps_malloc(bytes, caps_from_flags(flags));
}

void *rt_alloc_aligned(size_t align, size_t bytes, unsigned flags) {
  return heap_caps_aligned_alloc(align, bytes, caps_from_flags(flags));
}

void *rt_calloc(size_t count, size_t size, unsigned flags) {
  return heap_caps_calloc(count, size, caps_from_flags(flags));
}

void rt_free(void *p) { free(p); }

size_t rt_largest_free(unsigned flags) {
  return heap_caps_get_largest_free_block(caps_from_flags(flags));
}

bool rt_ptr_internal(const void *p) { return esp_ptr_internal(p); }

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
    return -1;
  }
  return esp_partition_read(p, off, dst, bytes) == ESP_OK ? 0 : -1;
}

int rt_partition_size(const char *label, size_t *out) {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
  if (!p || !out) {
    return -1;
  }
  *out = p->size;
  return 0;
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

void rt_task_stop(void *handle) {
  if (handle) {
    vTaskDelete((TaskHandle_t)handle);
  }
}
