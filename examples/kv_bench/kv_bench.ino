// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 3E: KV-cache benchmark on the board.
//
// This sketch measures the cost of the context, not the model. For each
// configured context length it reports:
//
//   KV ctx=<n> capacity=<n> fp32=... int8=... hot=... rope=... scratch=...
//       total=...
//   KV ctx=<n> cold_prefill tokens=<n> us=<n> per_token_us=<n>
//   KV ctx=<n> decode tokens=<n> us=<n> per_token_us=<n> tok_s=<n>
//   KV ctx=<n> prefix identical reuse=<n> ttft_us=<n> top1_match=1
//   KV ctx=<n> prefix shared reuse=<n> ttft_us=<n> top1_match=1
//   KV ctx=<n> reset us=<n> iters=<n>
//   KV ctx=<n> peak psram_min_free=... internal_min_free=...
//
// The prompt is synthetic: exact token ids, no tokenizer dependency, so the
// same ids can be replayed at every context length. The top-1 comparison is
// between a cold prefill and a reused prefix of the same ids; it is the
// board-level agreement check. Bit-for-bit logit agreement is the host gate
// (`make -C host check-kv`).
//
// Capture until KV_BENCH_DONE. The final line is KV_BENCH pass=1|0.

#include <LlmRuntime.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static LlmRuntime rt;
static LlmRuntime::ModelInfo g_info;

static int g_checks;
static int g_fails;

static const char *MODEL1 = "/sdcard/models/stories260k-q8.m8";
static const char *MODEL1_ALT[] = {
  "/sdcard/models/default.m8",
  "/sdcard/stories260k-q8.m8",
  nullptr,
};

static const int CONTEXTS[] = {64, 128, 256, 512};
static const int DECODE_TOKENS = 16;
static const int RESET_ITERS = 1000;

static const char *pick_model(void)
{
  if (access(MODEL1, F_OK) == 0) {
    return MODEL1;
  }
  for (int i = 0; MODEL1_ALT[i]; i++) {
    if (access(MODEL1_ALT[i], F_OK) == 0) {
      return MODEL1_ALT[i];
    }
  }
  return nullptr;
}

static void check(const char *name, bool ok)
{
  g_checks++;
  if (!ok) {
    g_fails++;
  }
  Serial.printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

struct Cap {
  int token;
  bool have;
};

static bool capture(void *user, int token, const char *)
{
  Cap *c = (Cap *)user;
  if (!c->have) {
    c->token = token;
    c->have = true;
  }
  return false;  // one token is enough
}

// Synthetic prompt ids. They avoid 0 and 1 so the first token is a normal
// vocabulary entry, and they stay below the model's vocabulary.
static void fill_ids(int *ids, int n, int vocab, int salt)
{
  int span = vocab > 4 ? vocab - 4 : 1;
  for (int i = 0; i < n; i++) {
    ids[i] = 2 + ((i * 7 + salt) % span);
  }
}

static void run_context(const char *path, int ctx)
{
  LlmRuntime::Config cfg;
  cfg.contextLength = ctx;
  cfg.verbose = false;

  rt.end();
  if (!rt.begin(cfg)) {
    Serial.printf("KV ctx=%d load_failed=begin err=%d\n", ctx, rt.lastError());
    g_fails++;
    return;
  }
  if (!rt.loadModel(path)) {
    Serial.printf("KV ctx=%d load_failed=%d\n", ctx, rt.lastError());
    g_fails++;
    return;
  }

  int eff = rt.contextLength();
  LlmRuntime::KvBytes kb = rt.kvBytes();
  Serial.printf("KV ctx=%d capacity=%d fp32=%u int8=%u hot=%u rope=%u "
                "scratch=%u total=%u\n",
                ctx, eff, (unsigned)kb.fp32, (unsigned)kb.int8Cache,
                (unsigned)kb.hot, (unsigned)kb.rope, (unsigned)kb.scratch,
                (unsigned)kb.total());
  check("configured context is applied", eff == ctx);

  int vocab = g_info.vocab;
  int len = ctx - 16;
  if (len > 48) {
    len = 48;
  }
  if (len < 8) {
    len = 8;
  }
  if (len >= ctx) {
    len = ctx - 1;
  }
  int ids[64];
  int ids2[64];
  fill_ids(ids, len, vocab, 0);
  memcpy(ids2, ids, sizeof(int) * (size_t)len);
  // A shared prefix with a different tail: the first len-8 tokens match. The
  // first differing token is forced, so the common prefix is exactly len-8.
  fill_ids(ids2 + len - 8, 8, vocab, 3);
  ids2[len - 8] = (ids[len - 8] + 1) % vocab;

  LlmRuntime::GenerateOptions one;
  one.maxTokens = 1;

  // Cold prefill.
  rt.resetContext();
  Cap a = {0, false};
  int rc = rt.generateTokens(ids, len, one, capture, &a);
  check("cold prefill runs", rc == 1 && a.have);
  uint32_t coldUs = rt.stats().ttftUs;
  uint32_t coldReuse = rt.stats().prefixReused;
  check("a cold prefill reuses nothing", coldReuse == 0);
  Serial.printf("KV ctx=%d cold_prefill tokens=%d us=%u per_token_us=%u\n",
                ctx, len, (unsigned)coldUs,
                (unsigned)(len > 0 ? coldUs / (uint32_t)len : 0));

  // The same prompt again: all but the final token come from the cache.
  Cap b = {0, false};
  rc = rt.generateTokens(ids, len, one, capture, &b);
  uint32_t warmUs = rt.stats().ttftUs;
  uint32_t warmReuse = rt.stats().prefixReused;
  check("an identical prompt reuses all but one token",
        rc == 1 && warmReuse == (uint32_t)(len - 1));
  check("the reused prefix predicts the same first token",
        a.have && b.have && a.token == b.token);
  Serial.printf("KV ctx=%d prefix identical reuse=%u ttft_us=%u "
                "top1_match=%d\n",
                ctx, (unsigned)warmReuse, (unsigned)warmUs,
                (a.have && b.have && a.token == b.token) ? 1 : 0);

  // A prompt that shares only the leading part.
  Cap c = {0, false};
  rc = rt.generateTokens(ids2, len, one, capture, &c);
  uint32_t sharedUs = rt.stats().ttftUs;
  uint32_t sharedReuse = rt.stats().prefixReused;
  check("a shared prefix reuses the common tokens",
        rc == 1 && sharedReuse == (uint32_t)(len - 8));
  Serial.printf("KV ctx=%d prefix shared reuse=%u ttft_us=%u\n", ctx,
                (unsigned)sharedReuse, (unsigned)sharedUs);

  // Cold run of the second prompt: its first token must match the reused run.
  rt.resetContext();
  Cap d = {0, false};
  rc = rt.generateTokens(ids2, len, one, capture, &d);
  check("cold prefill of the second prompt runs", rc == 1 && d.have);
  check("the shared prefix predicts the same first token",
        c.have && d.have && c.token == d.token);
  Serial.printf("KV ctx=%d prefix shared top1_match=%d\n", ctx,
                (c.have && d.have && c.token == d.token) ? 1 : 0);

  // Decode latency from a cold cache.
  rt.resetContext();
  LlmRuntime::GenerateOptions gen;
  gen.maxTokens = DECODE_TOKENS;
  rc = rt.generateTokens(ids, len, gen);
  uint32_t genUs = rt.stats().genUs;
  uint32_t got = rt.stats().genTokens;
  check("decode runs", rc == DECODE_TOKENS && got == DECODE_TOKENS);
  Serial.printf("KV ctx=%d decode tokens=%u us=%u per_token_us=%u "
                "tok_s=%u\n",
                ctx, (unsigned)got, (unsigned)genUs,
                (unsigned)(got ? genUs / got : 0),
                (unsigned)(got ? (uint32_t)((double)got * 1e6 /
                                            (double)(genUs ? genUs : 1))
                               : 0));

  // Reset is bookkeeping only; it must not touch the buffers.
  int64_t t0 = esp_timer_get_time();
  for (int i = 0; i < RESET_ITERS; i++) {
    rt.resetContext();
  }
  int64_t dt = esp_timer_get_time() - t0;
  Serial.printf("KV ctx=%d reset us=%u iters=%d\n", ctx,
                (unsigned)(dt / RESET_ITERS), RESET_ITERS);
  check("reset is cheap", (dt / RESET_ITERS) < 50);

  Serial.printf("KV ctx=%d peak psram_min_free=%u psram_free=%u "
                "internal_min_free=%u internal_free=%u\n",
                ctx,
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  rt.end();
}

void setup()
{
  Serial.begin(921600);
  delay(300);
  Serial.println("\nKV_BENCH ready");
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }
  Serial.println("KV_BENCH begin");
  Serial.printf("arduino_core=%d.%d.%d cpu_mhz=%d backend=%s\n",
                ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
                ESP_ARDUINO_VERSION_PATCH, (int)getCpuFrequencyMhz(),
                LlmRuntime::dotS8Backend());

  const char *path = nullptr;
  {
    // begin() mounts the card, so the path probe has to run after it.
    LlmRuntime::Config cfg;
    cfg.verbose = false;
    if (!rt.begin(cfg)) {
      Serial.printf("KV begin_failed=%d\n", rt.lastError());
      Serial.println("KV_BENCH_DONE");
      return;
    }
    path = pick_model();
  }
  if (!path) {
    Serial.println("KV no model found");
    Serial.println("KV_BENCH_DONE");
    return;
  }
  Serial.printf("KV model=%s\n", path);

  // Inspect once for the vocabulary and the model maximum.
  if (!rt.inspectModel(path, &g_info, false)) {
    Serial.printf("KV inspect_failed=%d\n", rt.lastError());
    Serial.println("KV_BENCH_DONE");
    return;
  }
  Serial.printf("KV geometry dim=%d hidden=%d layers=%d heads=%d kv=%d "
                "vocab=%d seq=%d ctx=%d\n",
                g_info.dim, g_info.hidden, g_info.layers, g_info.heads,
                g_info.kvHeads, g_info.vocab, g_info.seq, g_info.ctx);

  for (size_t i = 0; i < sizeof(CONTEXTS) / sizeof(CONTEXTS[0]); i++) {
    int ctx = CONTEXTS[i];
    if (ctx > g_info.seq) {
      continue;
    }
    run_context(path, ctx);
  }

  Serial.printf("KV_BENCH checks=%d fails=%d\n", g_checks, g_fails);
  Serial.printf("KV_BENCH pass=%d\n", g_fails == 0 ? 1 : 0);
  Serial.println("KV_BENCH_DONE");
}

void loop()
{
  delay(1000);
}
