// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 6: an energy measurement harness.
//
// This sketch does not measure current. It fixes the workload and prints
// timestamped windows so an external meter (INA219, USB power meter or a
// programmable supply) can be joined to the same run. The clock is fixed by
// the build (240 MHz), the SD card stays mounted, and no radio is started, so
// the only variable between runs is the generation work.
//
//   1. load the default model and warm up once;
//   2. idle for 5 s with no serial traffic;
//   3. run a long prompt and 128 greedy tokens;
//   4. print the idle, prefill and decode windows and the token count.
//
// The power columns are filled from the meter trace. Energy is P * t for each
// window, and energy per token is (E_generation - P_idle * t_generation) /
// tokens. docs/ENERGY.md gives the arithmetic and the run that produced the
// committed timing capture.
//
// Capture until ENERGY_DONE.

#include <LlmRuntime.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

static LlmRuntime rt;
static int64_t g_gen_start;
static int64_t g_first_token;
static int g_tokens;

static bool onToken(void *, int, const char *) {
  if (g_first_token == 0) {
    g_first_token = esp_timer_get_time();
  }
  g_tokens++;
  return true;
}

void setup() {
  Serial.begin(921600);
  delay(300);
  Serial.println("\nENERGY ready");
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  LlmRuntime::Config cfg;
  cfg.mountSd = true;
  cfg.requirePsram = true;
  cfg.verbose = false;
  if (!rt.begin(cfg)) {
    Serial.printf("ENERGY begin failed: %s\n", rt.lastErrorString());
    Serial.println("ENERGY pass=0");
    Serial.println("ENERGY_DONE");
    return;
  }
  if (!rt.loadModel()) {
    Serial.printf("ENERGY load failed: %s\n", rt.lastErrorString());
    Serial.println("ENERGY pass=0");
    Serial.println("ENERGY_DONE");
    return;
  }

  // A short warm-up keeps the first measured call from paying lazy table
  // construction, and it puts the SD card and flash cache in the same state
  // as the timed run.
  LlmRuntime::GenerateOptions warm;
  warm.maxTokens = 4;
  warm.greedy = true;
  rt.generate("Once upon a time", warm, nullptr, nullptr);
  rt.resetContext();
  delay(500);

  // Idle window. No serial output until it closes, so the meter sees the
  // board at rest with the card mounted and the radio off.
  int64_t idle0 = esp_timer_get_time();
  Serial.printf("ENERGY idle_begin us=%lld\n", (long long)idle0);
  delay(5000);
  int64_t idle1 = esp_timer_get_time();
  Serial.printf("ENERGY idle_end us=%lld window_us=%lld\n", (long long)idle1,
                (long long)(idle1 - idle0));

  // A 128-token prompt makes the prefill window long enough for a meter that
  // samples at 10 Hz to resolve. The ids are built directly instead of through
  // the text tokenizer, so the window is the model's prefill and not the BPE
  // merge loop. 128 generated tokens give about one second of decode on the
  // reference board.
  int ids[128];
  ids[0] = 1;  // BOS
  for (int i = 1; i < 128; i++) {
    ids[i] = 3 + 'a';  // the byte-fallback token for 'a'
  }

  g_first_token = 0;
  g_tokens = 0;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 128;
  opt.greedy = true;
  g_gen_start = esp_timer_get_time();
  Serial.printf("ENERGY gen_begin us=%lld\n", (long long)g_gen_start);
  int n = rt.generateTokens(ids, 128, opt, onToken, nullptr);
  int64_t gen_end = esp_timer_get_time();
  Serial.printf("ENERGY gen_end us=%lld window_us=%lld\n", (long long)gen_end,
                (long long)(gen_end - g_gen_start));

  const LlmRuntime::Stats &s = rt.stats();
  Serial.printf("ENERGY result generated=%d returned=%d prompt_tokens=%u "
                "ttft_us=%u decode_us=%u total_us=%u tok_s=%.2f\n",
                n, g_tokens, (unsigned)s.promptTokens, (unsigned)s.ttftUs,
                (unsigned)s.genUs, (unsigned)(gen_end - g_gen_start),
                (double)s.tokensPerSecond);
  Serial.printf("ENERGY prefill_begin us=%lld prefill_end us=%lld "
                "prefill_us=%lld\n",
                (long long)g_gen_start, (long long)g_first_token,
                (long long)(g_first_token - g_gen_start));
  Serial.printf("ENERGY decode_begin us=%lld decode_end us=%lld "
                "decode_us=%lld\n",
                (long long)g_first_token, (long long)gen_end,
                (long long)(gen_end - g_first_token));
  Serial.println("ENERGY note=current_not_measured");
  Serial.printf("ENERGY pass=%d\n", n == 128 && g_tokens == 128 ? 1 : 0);
  rt.end();
  Serial.println("ENERGY_DONE");
}

void loop() { delay(1000); }
