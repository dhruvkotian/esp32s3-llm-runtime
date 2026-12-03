// SPDX-License-Identifier: GPL-3.0-only
// P2 attention geometry validation on a real ESP32-S3.
//
// The host gate builds nine deterministic fixtures and compares the runtime
// logits with an independent fp32 numpy reference. This sketch replays the
// same fixtures on the board, where the int8 dot product and the four-at-a-
// time tails use the actual Xtensa SIMD backend.
//
// Each cell checks:
//   * the loaded geometry and projection shapes
//   * the rotary table against its formula
//   * the fixture target at every position, including every tail
//   * the last query head's attention peak on the key
//   * int8 K/V top-1 against the fp32 K/V cache on the same weights
//
// Models live under /sdcard/models/geometry-hs<head>-kv<kv>.m8. The host
// runner tools/run_geometry_board.py installs them and flashes this sketch.
//
// Capture until GEOMETRY_DONE.

#include <Arduino.h>
#include <driver/sdmmc_host.h>
#include <esp_vfs_fat.h>
#include <math.h>
#include <sdmmc_cmd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "rt_core.h"
#include "rt_envelope.h"

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static const int HEAD_SIZES[3] = {8, 16, 32};
static const int KV_HEADS[3] = {8, 2, 1};
static const int PROMPT_N = 67;
static const int KEY = 7;
static const int TARGET = 258;

static int g_checks;
static int g_fails;

static sdmmc_card_t *g_card = nullptr;

static bool mountCard() {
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
                                          &g_card);
  if (err == ESP_ERR_INVALID_STATE) {
    g_card = nullptr;
    return true;
  }
  return err == ESP_OK;
}

static void check(bool ok, const char *name) {
  g_checks++;
  if (!ok) {
    g_fails++;
  }
  Serial.printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static bool near(float a, float b, float tol) {
  return fabsf(a - b) <= tol;
}

static void checkRope(const llm_t *m) {
  const kv_cache_t *kv = &m->kv;
  check(kv->rope_stride == m->dim / 2,
        "rotary stride is the full dimension over two");
  if (!kv->rope_cos || !kv->rope_sin || kv->rope_stride != m->dim / 2) {
    return;
  }
  const int sample_pos[] = {0, 1, 7, 17, 63, m->ctx - 1};
  bool ok = true;
  for (size_t s = 0; s < sizeof(sample_pos) / sizeof(sample_pos[0]); s++) {
    int pos = sample_pos[s];
    if (pos < 0 || pos >= m->ctx) {
      continue;
    }
    for (int j = 0; j < kv->rope_stride; j++) {
      int i = j * 2;
      int head_dim = i % m->head_size;
      double freq =
          1.0 / pow(10000.0, (double)head_dim / (double)m->head_size);
      double val = (double)pos * freq;
      size_t idx = (size_t)pos * kv->rope_stride + (size_t)j;
      if (!near(kv->rope_cos[idx], (float)cos(val), 1e-5f) ||
          !near(kv->rope_sin[idx], (float)sin(val), 1e-5f)) {
        ok = false;
        Serial.printf("      rotary mismatch at pos %d pair %d\n", pos, j);
        break;
      }
    }
    if (!ok) {
      break;
    }
  }
  check(ok, "rotary table matches the adjacent-pair formula");
}

static void buildPrompt(int *prompt) {
  prompt[0] = KEY;
  for (int i = 0; i < PROMPT_N - 1; i++) {
    int v = 1 + (i * 13 + 17) % 256;
    prompt[1 + i] = v == KEY ? 8 : v;
  }
}

static void runCell(int want_hs, int want_kv, const int *prompt) {
  char path[80];
  snprintf(path, sizeof(path), "/sdcard/models/geometry-hs%d-kv%d.m8",
           want_hs, want_kv);
  Serial.printf("GEOMETRY_CELL hs=%d kv=%d\n", want_hs, want_kv);

  rt_core_t core;
  rt_core_init(&core);
  int rc = rt_core_load(&core, path);
  check(rc == RT_OK, "load the deterministic checkpoint");
  if (rc != RT_OK) {
    Serial.printf("geometry hs=%d kv=%d checks=%d fails=%d\n", want_hs,
                  want_kv, g_checks, g_fails);
    rt_core_free(&core);
    return;
  }
  llm_t *m = &core.llm;

  check(m->head_size == want_hs, "head size matches the matrix cell");
  check(m->n_kv_heads == want_kv, "KV-head count matches the matrix cell");
  check(m->n_heads == 8, "query-head count is eight");
  check(m->dim == 8 * want_hs, "dimension is query heads times head size");
  check(m->kv_dim == m->dim * m->n_kv_heads / m->n_heads,
        "KV dimension follows the head ratio");
  check(m->kv_mul == m->n_heads / m->n_kv_heads,
        "each KV head serves kv_mul query heads");
  check(m->wq.rows == m->n_layers * m->dim && m->wq.cols == m->dim,
        "Q projection is [layers*dim, dim]");
  check(m->wk.rows == m->n_layers * m->kv_dim && m->wk.cols == m->dim,
        "K projection is [layers*kv_dim, dim]");
  check(m->wv.rows == m->n_layers * m->kv_dim && m->wv.cols == m->dim,
        "V projection is [layers*kv_dim, dim]");
  check(m->wo.rows == m->n_layers * m->dim && m->wo.cols == m->dim,
        "output projection is [layers*dim, dim]");
  check(m->w1.rows == m->n_layers * m->hidden_dim && m->w1.cols == m->dim,
        "FFN gate is [layers*hidden, dim]");
  check(m->w2.rows == m->n_layers * m->dim && m->w2.cols == m->hidden_dim,
        "FFN down is [layers*dim, hidden]");
  check(m->w3.rows == m->n_layers * m->hidden_dim && m->w3.cols == m->dim,
        "FFN up is [layers*hidden, dim]");
  check(m->tok_emb.rows == m->vocab_size && m->tok_emb.cols == m->dim,
        "tied token embedding is [vocab, dim]");

  check(m->kv.capacity == m->ctx, "K/V capacity matches the context");
  check(m->kv.head_size == m->head_size && m->kv.kv_heads == m->n_kv_heads,
        "cache geometry matches the model");
  check(m->kv.int8_cache, "int8 K/V is active for this head size");
  check(m->kv.q_stride == (want_hs == 32 ? 32 : 16),
        "packed query stride matches the head size");
  check(strcmp(rt_kv_kernel(m->dim, m->n_heads), "int8") == 0,
        "kernel selector reports int8");
  checkRope(m);

  check(PROMPT_N > m->kv.hot + 3,
        "sequence covers the int8 window and every tail");
  check(PROMPT_N <= m->ctx, "sequence fits the configured context");

  int key_pos = -1;
  bool target_in_prompt = false;
  for (int i = 0; i < PROMPT_N; i++) {
    if (prompt[i] == KEY && key_pos < 0) {
      key_pos = i;
    }
    if (prompt[i] == TARGET) {
      target_in_prompt = true;
    }
  }
  check(key_pos >= 0, "prompt contains the fixture key token");
  check(!target_in_prompt, "prompt does not contain the fixture target");

  int *ref_ids = (int *)malloc((size_t)PROMPT_N * sizeof(int));
  int *got_ids = (int *)malloc((size_t)PROMPT_N * sizeof(int));
  float *logits = (float *)malloc((size_t)m->vocab_size * sizeof(float));
  check(ref_ids && got_ids && logits, "allocate the comparison buffers");
  if (!ref_ids || !got_ids || !logits) {
    free(ref_ids);
    free(got_ids);
    free(logits);
    rt_core_free(&core);
    return;
  }

  m->dc_disabled = true;

  const bool saved = m->kv.int8_cache;
  m->kv.int8_cache = false;
  rt_core_reset_cache(&core);
  bool ok = true;
  for (int i = 0; i < PROMPT_N; i++) {
    if (rt_core_forward(&core, prompt[i], i, logits) != 0) {
      ok = false;
      break;
    }
    ref_ids[i] = rt_core_argmax(logits, m->vocab_size);
  }
  check(ok, "reference run with the fp32 K/V cache");

  if (ok && key_pos >= 0) {
    const float *att = m->kv.att;
    int peak = 0;
    for (int t = 1; t < PROMPT_N; t++) {
      if (att[t] > att[peak]) {
        peak = t;
      }
    }
    check(peak == key_pos, "last query head attends to the key position");
    check(att[key_pos] > 0.9f,
          "last query head puts most weight on the key");
    Serial.printf("      attention peak=%d weight=%.6f\n", peak,
                  (double)att[key_pos]);
  }

  m->kv.int8_cache = saved;
  rt_core_reset_cache(&core);
  int first_bad = -1;
  int first_target_bad = -1;
  ok = true;
  for (int i = 0; i < PROMPT_N; i++) {
    if (rt_core_forward(&core, prompt[i], i, logits) != 0) {
      ok = false;
      break;
    }
    got_ids[i] = rt_core_argmax(logits, m->vocab_size);
    if (got_ids[i] != ref_ids[i] && first_bad < 0) {
      first_bad = i;
    }
    if (got_ids[i] != TARGET && first_target_bad < 0) {
      first_target_bad = i;
    }
  }
  check(ok, "candidate run with the int8 K/V cache");
  check(first_bad < 0,
        first_bad < 0
            ? "int8 K/V top-1 agrees with the fp32 K/V cache"
            : "int8 K/V top-1 differs from the fp32 K/V cache");
  if (first_bad >= 0) {
    Serial.printf("      first top-1 difference at position %d: %d vs %d\n",
                  first_bad, got_ids[first_bad], ref_ids[first_bad]);
  }
  check(first_target_bad < 0,
        first_target_bad < 0
            ? "runtime predicts the fixture target at every position"
            : "runtime misses the fixture target");
  if (first_target_bad >= 0) {
    Serial.printf("      first target miss at position %d: %d not %d\n",
                  first_target_bad, got_ids[first_target_bad], TARGET);
  }

  free(ref_ids);
  free(got_ids);
  free(logits);
  rt_core_free(&core);
  Serial.printf("geometry hs=%d kv=%d checks=%d fails=%d\n", want_hs, want_kv,
                g_checks, g_fails);
}

void setup() {
  Serial.begin(921600);
  delay(500);
  Serial.println("GEOMETRY_READY");
  uint32_t start = millis();
  while (!Serial.available() && millis() - start < 20000) {
    delay(10);
  }
  while (Serial.available()) {
    Serial.read();
  }

  if (!mountCard()) {
    Serial.println("GEOMETRY mount failed");
    Serial.println("GEOMETRY_DONE");
    return;
  }

  int prompt[PROMPT_N];
  buildPrompt(prompt);
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      runCell(HEAD_SIZES[i], KV_HEADS[j], prompt);
    }
  }

  Serial.printf("GEOMETRY_TOTAL checks=%d fails=%d\n", g_checks, g_fails);
  Serial.printf("GEOMETRY pass=%d\n", g_fails == 0 ? 1 : 0);
  Serial.println("GEOMETRY_DONE");
}

void loop() { delay(1000); }
