// SPDX-License-Identifier: GPL-3.0-only
// Minimal native ESP-IDF application installed through the Component Manager.
//
// This is the same Layer 1 flow as examples/idf_minimal: mount the card, load
// an .m8 model, tokenize, prefill, generate greedy tokens and print them. The
// difference is packaging. main/idf_component.yml names the published
// component, so `idf.py build` fetches it from the ESP Component Registry and
// puts rt_core.h on the include path. No Arduino header is included or linked.
//
// The model path and board pins match the published board configuration.

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>

#include "rt_core.h"

static const char *TAG = "idf_component_manager";

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const char *MODEL_PATH = "/sdcard/models/default.m8";
static const char *PROMPT = "Once upon a time";
static const int MAX_TOKENS = 32;
static const int MAX_PROMPT_IDS = 128;

static sdmmc_card_t *s_card = NULL;

static bool mount_sd(void) {
  struct stat st;
  if (stat("/sdcard", &st) == 0) {
    return true;
  }
  esp_vfs_fat_sdmmc_mount_config_t mc = {};
  mc.format_if_mount_failed = false;
  mc.max_files = 5;
  mc.allocation_unit_size = 16 * 1024;

  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = 40000;

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = 1;
  slot.clk = (gpio_num_t)PIN_CLK;
  slot.cmd = (gpio_num_t)PIN_CMD;
  slot.d0 = (gpio_num_t)PIN_D0;
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc,
                                          &s_card);
  if (err == ESP_ERR_INVALID_STATE) {
    s_card = NULL;
    return true;
  }
  return err == ESP_OK;
}

static const char *error_name(int rc) {
  switch (rc) {
    case RT_ERR_NOT_READY: return "not ready";
    case RT_ERR_ARG: return "invalid argument";
    case RT_ERR_UNSUPPORTED: return "unsupported";
    case RT_ERR_NO_PSRAM: return "PSRAM not detected";
    case RT_ERR_NO_MODEL: return "no model";
    case RT_ERR_NO_MEMORY: return "out of memory";
    case RT_ERR_CORRUPT: return "corrupt model";
    case RT_ERR_RUNTIME_TOO_OLD: return "needs a newer runtime";
    case RT_ERR_MANIFEST: return "bad or missing manifest";
    case RT_ERR_INTEGRITY: return "integrity check failed";
    case RT_ERR_NOTFOUND: return "model not found";
    case RT_ERR_ROLLBACK: return "rollback failed";
    case RT_ERR_CTX: return "context exhausted";
    default: return "engine error";
  }
}

static void report(const char *what, int rc) {
  ESP_LOGE(TAG, "%s: %s (%d)", what, error_name(rc), rc);
}

void app_main(void) {
  printf("IDF_COMPONENT_MANAGER ready\n");
  fflush(stdout);

  if (!mount_sd()) {
    ESP_LOGE(TAG, "SD mount failed");
    printf("IDF_COMPONENT_MANAGER_DONE\n");
    return;
  }

  rt_core_t core;
  rt_core_init(&core);
  int rc = rt_core_load(&core, MODEL_PATH);
  if (rc != RT_OK) {
    report("load", rc);
    rt_core_free(&core);
    printf("IDF_COMPONENT_MANAGER_DONE\n");
    return;
  }

  int ids[MAX_PROMPT_IDS];
  int count = rt_core_encode(&core, PROMPT, 1, ids, MAX_PROMPT_IDS);
  if (count <= 0) {
    report("encode", count);
    rt_core_free(&core);
    printf("IDF_COMPONENT_MANAGER_DONE\n");
    return;
  }

  int start = rt_core_begin_prompt(&core, ids, count);
  if (start < 0) {
    report("begin_prompt", start);
    rt_core_free(&core);
    printf("IDF_COMPONENT_MANAGER_DONE\n");
    return;
  }

  int64_t t0 = esp_timer_get_time();
  for (int i = start; i < count; i++) {
    rc = rt_core_forward(&core, ids[i], i, core.llm.logits);
    if (rc != RT_OK) {
      report("prompt forward", rc);
      rt_core_free(&core);
      printf("IDF_COMPONENT_MANAGER_DONE\n");
      return;
    }
  }
  rt_core_end_prompt(&core, ids, count);
  int64_t ttft_us = esp_timer_get_time() - t0;

  int pos = count;
  int prev = ids[count - 1];
  int produced = 0;
  int64_t gen0 = esp_timer_get_time();
  printf("IDF_COMPONENT_MANAGER ids:");
  for (int i = 0; i < MAX_TOKENS; i++) {
    int tok = rt_core_argmax(core.llm.logits, core.llm.vocab_size);
    if (tok < 0) {
      break;
    }
    char piece[64];
    int n = rt_core_decode(&core, prev, tok, piece, sizeof(piece));
    if (n > 0) {
      fwrite(piece, 1, (size_t)n, stdout);
    }
    printf("%s%d", produced ? "," : "", tok);
    produced++;
    if (produced >= MAX_TOKENS || pos >= core.ctx) {
      break;
    }
    rc = rt_core_forward(&core, tok, pos, core.llm.logits);
    if (rc != RT_OK) {
      report("decode forward", rc);
      break;
    }
    pos++;
    prev = tok;
  }
  int64_t gen_us = esp_timer_get_time() - gen0;

  printf("\n");
  printf("IDF_COMPONENT_MANAGER prompt=%d generated=%d ttft_us=%lld gen_us=%lld\n",
         count, produced, (long long)ttft_us, (long long)gen_us);
  printf("IDF_COMPONENT_MANAGER_DONE\n");
  fflush(stdout);

  rt_core_free(&core);
  vTaskDelay(portMAX_DELAY);
}
