// SPDX-License-Identifier: GPL-3.0-only
// P4.1 performance regression capture (native ESP-IDF backend).
//
// This uses Layer 1 directly, so the capture exercises the same engine sources
// as the Arduino adapter without the Arduino runtime. Configuration comes from
// Kconfig: CONFIG_PERF_CONFIG_ID, CONFIG_PERF_MODEL_PATH,
// CONFIG_PERF_MODEL_SHA256, CONFIG_PERF_MAX_TOKENS, CONFIG_PERF_WARM_TOKENS,
// CONFIG_PERF_CONTEXT and CONFIG_PERF_MOE_PATH.
//
// The host tool tools/run_perf_suite.py generates the sdkconfig fragment and
// aggregates the raw capture with tools/perf_suite.py.

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <esp_psram.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>

#include "rt_core.h"
#include "rt_version.h"

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const int RUNS = 5;
#define MAX_SAMPLES 512
static const char *PROMPT = "Once upon a time";

static sdmmc_card_t *s_card = NULL;
static int64_t s_emit_us[MAX_SAMPLES];
static int s_emit_count;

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

static void print_metadata(const rt_core_t *core) {
  printf(
      "PERF_META board=esp32s3 cpu_mhz=%u firmware=%s arduino_core=none "
      "idf=%d.%d.%d context=%d psram_total=%u model_sha256=%s\n",
      (unsigned)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, RT_VERSION_STRING,
      ESP_IDF_VERSION_MAJOR, ESP_IDF_VERSION_MINOR, ESP_IDF_VERSION_PATCH,
      core->ctx, (unsigned)esp_psram_get_size(), CONFIG_PERF_MODEL_SHA256);
}

static void print_memory(void) {
  printf(
      "PERF_MEM internal_total=%u internal_free=%u internal_min_free=%u "
      "psram_total=%u psram_free=%u psram_min_free=%u\n",
      (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
      (unsigned)esp_psram_get_size(),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

static void decode_window(int *tokens, int64_t *us, float *tok_s) {
  if (s_emit_count < 2) {
    *tokens = 0;
    *us = 0;
    *tok_s = 0.0f;
    return;
  }
  *tokens = s_emit_count - 1;
  *us = s_emit_us[s_emit_count - 1] - s_emit_us[0];
  *tok_s = *us > 0 ? (float)((double)*tokens * 1e6 / (double)*us) : 0.0f;
}

static bool position_sample(int position, int prompt_tokens, int64_t *us,
                            float *tok_s) {
  int index = position - prompt_tokens;
  if (index < 0 || index + 1 >= s_emit_count) {
    return false;
  }
  int64_t delta = s_emit_us[index + 1] - s_emit_us[index];
  if (delta <= 0) {
    return false;
  }
  *us = delta;
  *tok_s = (float)(1e6 / (double)delta);
  return true;
}

// Greedy prefill and decode. `max_tokens` emits at most that many tokens and
// stores one emit timestamp per token. The first emit needs no forward pass,
// so the steady-state window starts at emit 0 and ends at the last emit.
static int generate(rt_core_t *core, const char *prompt, int max_tokens,
                    int *prompt_tokens, int64_t *ttft_us,
                    int *produced_out) {
  int ids[512];
  int count = rt_core_encode(core, prompt, 1, ids, 512);
  if (count <= 0) {
    return count;
  }
  int start = rt_core_begin_prompt(core, ids, count);
  if (start < 0) {
    return start;
  }

  int64_t t0 = esp_timer_get_time();
  for (int i = start; i < count; i++) {
    int rc = rt_core_forward(core, ids[i], i, core->llm.logits);
    if (rc != RT_OK) {
      return rc;
    }
  }
  *ttft_us = esp_timer_get_time() - t0;
  *prompt_tokens = count - start;
  rt_core_end_prompt(core, ids, count);

  s_emit_count = 0;
  int pos = count;
  int prev = ids[count - 1];
  int produced = 0;
  for (;;) {
    int tok = rt_core_argmax(core->llm.logits, core->llm.vocab_size);
    if (tok < 0) {
      break;
    }
    char piece[64];
    rt_core_decode(core, prev, tok, piece, sizeof(piece));
    if (s_emit_count < MAX_SAMPLES) {
      s_emit_us[s_emit_count++] = esp_timer_get_time();
    }
    produced++;
    if (produced >= max_tokens || pos >= core->ctx) {
      break;
    }
    int rc = rt_core_forward(core, tok, pos, core->llm.logits);
    if (rc != RT_OK) {
      return rc;
    }
    pos++;
    prev = tok;
  }
  *produced_out = produced;
  return RT_OK;
}

static bool run_cycle(int run) {
  rt_core_t core;
  rt_core_init(&core);
  int64_t t0 = esp_timer_get_time();
  int rc = rt_core_load_ctx(&core, CONFIG_PERF_MODEL_PATH, CONFIG_PERF_CONTEXT);
  int64_t load_us = esp_timer_get_time() - t0;
  if (rc != RT_OK) {
    printf("PERF_ERROR stage=load message=%s code=%d\n", error_name(rc), rc);
    return false;
  }
  if (CONFIG_PERF_MOE_PATH[0] != '\0') {
    rc = rt_core_bind_moe(&core, CONFIG_PERF_MOE_PATH);
    if (rc != RT_OK) {
      printf("PERF_ERROR stage=bind_moe message=%s code=%d\n",
             error_name(rc), rc);
      rt_core_free(&core);
      return false;
    }
  }

  printf("PERF_BEGIN run=%d config=%s backend=idf\n", run,
         CONFIG_PERF_CONFIG_ID);
  printf("PERF_LOAD run=%d us=%lld\n", run, (long long)load_us);
  print_metadata(&core);

  int prompt_tokens = 0;
  int64_t ttft_us = 0;
  int produced = 0;
  rc = generate(&core, PROMPT, CONFIG_PERF_MAX_TOKENS, &prompt_tokens,
                &ttft_us, &produced);
  if (rc != RT_OK) {
    printf("PERF_ERROR stage=cold message=%s code=%d\n", error_name(rc), rc);
    rt_core_free(&core);
    return false;
  }
  int cold_tokens = 0;
  int64_t cold_us = 0;
  float cold_tok_s = 0.0f;
  decode_window(&cold_tokens, &cold_us, &cold_tok_s);
  printf(
      "PERF_COLD run=%d ttft_us=%lld prefill_us=%lld prefill_tokens=%d "
      "tokens=%d decode_us=%lld tok_s=%.3f\n",
      run, (long long)ttft_us, (long long)ttft_us, prompt_tokens, produced,
      (long long)cold_us, cold_tok_s);

  const int positions[] = {16, 32, 64, 128, 192};
  for (size_t i = 0; i < sizeof(positions) / sizeof(positions[0]); i++) {
    int64_t us = 0;
    float tok_s = 0.0f;
    if (position_sample(positions[i], prompt_tokens, &us, &tok_s)) {
      printf("PERF_POS run=%d position=%d us=%lld tok_s=%.3f\n", run,
             positions[i], (long long)us, tok_s);
    }
  }

  int warm_prompt = 0;
  int64_t warm_ttft = 0;
  int warm = 0;
  rc = generate(&core, PROMPT, CONFIG_PERF_WARM_TOKENS, &warm_prompt,
                &warm_ttft, &warm);
  if (rc != RT_OK) {
    printf("PERF_ERROR stage=warm message=%s code=%d\n", error_name(rc), rc);
    rt_core_free(&core);
    return false;
  }
  int warm_tokens = 0;
  int64_t warm_us = 0;
  float warm_tok_s = 0.0f;
  decode_window(&warm_tokens, &warm_us, &warm_tok_s);
  printf(
      "PERF_WARM run=%d ttft_us=%lld prefill_us=%lld prefill_tokens=%d "
      "tokens=%d decode_us=%lld tok_s=%.3f\n",
      run, (long long)warm_ttft, (long long)warm_ttft, warm_prompt, warm,
      (long long)warm_us, warm_tok_s);

  printf("PERF_SUSTAINED run=%d tokens=%d us=%lld tok_s=%.3f\n", run,
         cold_tokens, (long long)cold_us, cold_tok_s);
  print_memory();
  printf("PERF_END run=%d status=OK\n", run);
  fflush(stdout);
  rt_core_free(&core);
  return true;
}

void app_main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  // Let the host open the capture port after idf.py flash returns. Opening the
  // port can reset the board again, and this delay is repeated after a reset.
  vTaskDelay(pdMS_TO_TICKS(4000));

  printf("PERF_START config=%s backend=idf firmware=%s\n",
         CONFIG_PERF_CONFIG_ID, RT_VERSION_STRING);
  fflush(stdout);

  if (!mount_sd()) {
    printf("PERF_ERROR stage=sd message=SD mount failed code=0\n");
    printf("PERF_DONE\n");
    fflush(stdout);
    return;
  }

  for (int run = 1; run <= RUNS; run++) {
    if (!run_cycle(run)) {
      printf("PERF_FAIL run=%d\n", run);
      break;
    }
  }

  printf("PERF_DONE\n");
  fflush(stdout);
  vTaskDelay(portMAX_DELAY);
}
