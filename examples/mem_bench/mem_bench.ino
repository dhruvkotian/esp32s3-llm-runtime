// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 1: memory and storage characterisation.
//
// This sketch only measures. It does not change the allocator, the KV cache or
// the expert cache. Every result line is machine-readable:
//
//   MEM <phase> int_free=... int_largest=... int_min_free=...
//       psram_free=... psram_largest=... psram_min_free=...
//       dma_largest=... stack_free=...
//   PART label=... type=... subtype=... addr=... size=...
//   S <backend> <pattern> <bytes> <align> <pass> <us>
//   KV est_bytes=... geometry=...
//   MOE ...
//
// `tools/bench_summary.py` turns the S lines into medians, p95 and worst-case
// latency. Raw captures are committed under logs/hw/.
//
// The storage benchmark uses a 4 MiB file, created once if absent. The first
// pass after creation is labelled `first` and the second `repeat`; the card may
// cache either, so these are not power-cycle cold reads. The flash benchmark
// maps the FAT data partition read-only as a proxy for a dedicated weight
// partition. It is not a commitment to flash paging.

#include <LlmRuntime.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/bench_cfg.h"
#include "platform/rt_platform.h"
#include "rt_plan.h"

static LlmRuntime rt;

static const size_t BUF_BYTES = 64 * 1024;
static const size_t BENCH_BYTES = 4 * 1024 * 1024;
static const int SAMPLES = 32;
static const char *BENCH_PATH = "/sdcard/mem_bench.bin";
static const char *MODEL1 = "/sdcard/models/stories260k-q8.m8";
static const char *MOE1 = "/sdcard/models/moe.bin";
static const char *MODEL2 = "/sdcard/models/synthetic48-q8.m8";
static const char *MODEL1_ALT[] = {
  "/sdcard/models/default.m8",
  "/sdcard/stories260k-q8.m8",
  nullptr,
};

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

static void list_dir(const char *path)
{
  DIR *d = opendir(path);
  if (!d) {
    Serial.printf("DIR %s unavailable\n", path);
    return;
  }
  struct dirent *e;
  while ((e = readdir(d)) != nullptr) {
    struct stat st;
    char full[320];
    snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
    if (stat(full, &st) == 0) {
      Serial.printf("FILE %s bytes=%u\n", full, (unsigned)st.st_size);
    }
  }
  closedir(d);
}

static uint8_t *g_buf;
static uint32_t g_rng = 0x12345678u;

static uint32_t rnd(void)
{
  g_rng = g_rng * 1664525u + 1013904223u;
  return g_rng;
}

static uint64_t now_us(void)
{
  return (uint64_t)esp_timer_get_time();
}

static void mem_line(const char *phase)
{
  rt_mem_snapshot_t s;
  if (rt_mem_snapshot(&s) != 0) {
    Serial.printf("MEM %s unavailable\n", phase);
    return;
  }
  Serial.printf("MEM %s int_free=%u int_largest=%u int_min_free=%u "
                "psram_free=%u psram_largest=%u psram_min_free=%u "
                "dma_largest=%u stack_free=%u\n",
                phase, (unsigned)s.internal.free,
                (unsigned)s.internal.largest,
                (unsigned)s.internal.min_free,
                (unsigned)s.psram.free, (unsigned)s.psram.largest,
                (unsigned)s.psram.min_free, (unsigned)s.dma_largest,
                (unsigned)s.stack_free);
}

// Requested vs actual allocator consumption. The planner rounds every request
// and adds the allocator's own metadata; this probe records what that costs on
// this board instead of guessing a percentage. Each line is machine-readable.
static void alloc_probe_line(void)
{
  static const size_t sizes[] = {
      1, 8, 15, 16, 17, 64, 100, 1000, 4096, 32768, 262144,
  };
  static const unsigned tiers[2] = {
      RT_MEM_INTERNAL | RT_MEM_8BIT,
      RT_MEM_SPIRAM | RT_MEM_8BIT,
  };
  static const char *names[2] = {"internal", "psram"};
  for (int t = 0; t < 2; t++) {
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
      void *p = rt_alloc_aligned(16, sizes[i], tiers[t]);
      size_t actual = rt_alloc_size(p);
      Serial.printf("ALLOC tier=%s req=%u actual=%u delta=%d\n", names[t],
                    (unsigned)sizes[i], (unsigned)actual,
                    p ? (int)actual - (int)sizes[i] : -1);
      if (p) {
        rt_free(p);
      }
    }
  }
}

static void parts_line(void)
{
  esp_partition_iterator_t it = esp_partition_find(
      ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
  for (; it; it = esp_partition_next(it)) {
    const esp_partition_t *p = esp_partition_get(it);
    Serial.printf("PART label=%s type=%u subtype=%u addr=0x%x size=%u\n",
                  p->label, (unsigned)p->type, (unsigned)p->subtype,
                  (unsigned)p->address, (unsigned)p->size);
  }
  esp_partition_iterator_release(it);
}

// Create the 4 MiB benchmark file once. Returns the usable size, or 0 on
// failure. A smaller existing file is extended by rewriting it.
static size_t ensure_bench_file(void)
{
  struct stat st;
  if (stat(BENCH_PATH, &st) == 0 && (size_t)st.st_size == BENCH_BYTES) {
    return BENCH_BYTES;
  }
  int fd = open(BENCH_PATH, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    Serial.printf("SD file open failed: %s\n", BENCH_PATH);
    return 0;
  }
  for (size_t off = 0; off < BENCH_BYTES; off += BUF_BYTES) {
    for (size_t i = 0; i < BUF_BYTES; i++) {
      g_buf[i] = (uint8_t)((off + i) * 31u + 7u);
    }
    ssize_t n = write(fd, g_buf, BUF_BYTES);
    if (n != (ssize_t)BUF_BYTES) {
      Serial.printf("SD file write failed at %u\n", (unsigned)off);
      close(fd);
      return 0;
    }
  }
  close(fd);
  return BENCH_BYTES;
}

static void sd_sample(int fd, const char *pattern, size_t bytes, bool aligned,
                      const char *pass, size_t span)
{
  for (int i = 0; i < SAMPLES; i++) {
    size_t off;
    if (strcmp(pattern, "seq") == 0) {
      off = (size_t)i * bytes % span;
    } else if (aligned) {
      off = (size_t)(rnd() % (uint32_t)(span / 4096)) * 4096;
    } else {
      off = (size_t)(rnd() % (uint32_t)span) & ~(size_t)15;
    }
    uint64_t t0 = now_us();
    ssize_t n = pread(fd, g_buf, bytes, (off_t)off);
    uint64_t dt = now_us() - t0;
    if (n != (ssize_t)bytes) {
      Serial.printf("S sd %s %u %s %s error n=%d\n", pattern,
                    (unsigned)bytes, aligned ? "aligned" : "unaligned", pass,
                    (int)n);
      return;
    }
    Serial.printf("S sd %s %u %s %s %llu\n", pattern, (unsigned)bytes,
                  aligned ? "aligned" : "unaligned", pass,
                  (unsigned long long)dt);
  }
}

static void bench_sd(const char *fallback)
{
  size_t size = ensure_bench_file();
  const char *path = BENCH_PATH;
  if (size == 0) {
    // Fall back to the published model so the run still produces numbers.
    path = fallback;
    struct stat st;
    if (!path || stat(path, &st) != 0) {
      Serial.println("SD no benchmark file and no model");
      return;
    }
    size = (size_t)st.st_size;
    Serial.printf("SD fallback=%s bytes=%u\n", path, (unsigned)size);
  } else {
    Serial.printf("SD file=%s bytes=%u\n", path, (unsigned)size);
  }
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    Serial.println("SD open failed");
    return;
  }
  const size_t sizes[3] = { 4096, 16384, 65536 };
  for (int pass = 0; pass < 2; pass++) {
    const char *label = pass == 0 ? "first" : "repeat";
    for (int si = 0; si < 3; si++) {
      size_t bytes = sizes[si];
      if (bytes > size) {
        continue;
      }
      size_t span = size - bytes;
      sd_sample(fd, "seq", bytes, true, label, span);
      sd_sample(fd, "rand", bytes, true, label, span);
      sd_sample(fd, "rand", bytes, false, label, span);
    }
  }
  close(fd);
}

static void bench_flash(void)
{
  // The largest data partition is the FAT volume on this board. Mapping it
  // read-only measures the flash cache and the mmap path, not a weight
  // partition that does not exist yet.
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, NULL);
  if (!p) {
    p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_ANY, NULL);
  }
  if (!p) {
    Serial.println("FLASH no data partition");
    return;
  }
  size_t map_bytes = p->size < (1024u * 1024u) ? p->size : (1024u * 1024u);
  map_bytes &= ~(size_t)4095;
  const void *mptr = NULL;
  esp_partition_mmap_handle_t mh = 0;
  esp_err_t err = esp_partition_mmap(p, 0, map_bytes,
                                     ESP_PARTITION_MMAP_DATA, &mptr, &mh);
  if (err != ESP_OK || !mptr) {
    Serial.printf("FLASH mmap failed part=%s bytes=%u err=%d\n", p->label,
                  (unsigned)map_bytes, (int)err);
    return;
  }
  Serial.printf("FLASH mmap part=%s addr=0x%x bytes=%u\n", p->label,
                (unsigned)p->address, (unsigned)map_bytes);

  const size_t sizes[3] = { 4096, 16384, 65536 };
  const uint8_t *base = (const uint8_t *)mptr;
  for (int si = 0; si < 3; si++) {
    size_t bytes = sizes[si];
    if (bytes > map_bytes) {
      continue;
    }
    size_t span = map_bytes - bytes;
    for (int pattern = 0; pattern < 2; pattern++) {
      const char *name = pattern == 0 ? "seq" : "rand";
      for (int i = 0; i < SAMPLES; i++) {
        size_t off = pattern == 0
                         ? ((size_t)i * bytes % span)
                         : ((size_t)(rnd() % (uint32_t)(span / 4096)) * 4096);
        uint64_t t0 = now_us();
        memcpy(g_buf, base + off, bytes);
        uint64_t dt = now_us() - t0;
        Serial.printf("S flashmap %s %u aligned first %llu\n", name,
                      (unsigned)bytes, (unsigned long long)dt);
      }
    }
  }

  // The driver path on the same partition, for a like-for-like comparison
  // with the mapped path. This is not the SD path.
  for (int si = 0; si < 3; si++) {
    size_t bytes = sizes[si];
    if (bytes > map_bytes) {
      continue;
    }
    size_t span = map_bytes - bytes;
    for (int i = 0; i < SAMPLES; i++) {
      size_t off = (size_t)(rnd() % (uint32_t)(span / 4096)) * 4096;
      uint64_t t0 = now_us();
      esp_err_t r = esp_partition_read(p, off, g_buf, bytes);
      uint64_t dt = now_us() - t0;
      if (r != ESP_OK) {
        Serial.printf("S flashread rand %u aligned first error=%d\n",
                      (unsigned)bytes, (int)r);
        break;
      }
      Serial.printf("S flashread rand %u aligned first %llu\n",
                    (unsigned)bytes, (unsigned long long)dt);
    }
  }
  esp_partition_munmap(mh);
}

// KV footprint as the allocator actually builds it. The fp32 caches are
// allocated even when KV_INT8 is on; the int8 copies and their scales are
// additional. HOT_POS mirrors bench_cfg.h (16 positions). The rotary table is
// PSRAM. Reporting only the int8 part would understate the KV cost by about
// 4x on stories260k.
static void kv_line(const LlmRuntime::ModelInfo &mi)
{
  const int hs = mi.heads ? mi.dim / mi.heads : 0;
  const int kv = mi.kvHeads * hs;
  const int hot = 16;
  const size_t fp32 = (size_t)2 * mi.layers * mi.ctx * kv * 4;
  const size_t q8 = (size_t)2 * mi.layers * mi.ctx * kv;
  const size_t scales = (size_t)2 * mi.layers * mi.ctx * mi.kvHeads * 4;
  const size_t hot_bytes = (size_t)2 * mi.layers * mi.kvHeads * hot * hs * 4;
  const size_t rope = (size_t)2 * mi.ctx * (mi.dim / 2) * 4;
  const size_t psram = fp32 + q8 + scales + rope;
  Serial.printf("KV fp32=%u q8=%u scales=%u hot=%u rope=%u psram=%u "
                "internal=%u total=%u geometry=layers%d_ctx%d_kv%d_hs%d\n",
                (unsigned)fp32, (unsigned)q8, (unsigned)scales,
                (unsigned)hot_bytes, (unsigned)rope, (unsigned)psram,
                (unsigned)hot_bytes, (unsigned)(psram + hot_bytes),
                mi.layers, mi.ctx, kv, hs);
}

// ---- memory planner -------------------------------------------------------
//
// Stage 2 feasibility check. The planner is pure arithmetic: the sketch feeds
// it the container's own geometry and byte totals from inspect(), plus the
// heap snapshot taken just before the allocation, and prints the plan next to
// the measured deltas. A plan that is optimistic here is a planner bug.

static rt_plan_item_t g_plan_items[96];

static void plan_fill(const LlmRuntime::ModelInfo &mi, uint32_t moe_bytes,
                      rt_plan_model_t *m)
{
  memset(m, 0, sizeof(*m));
  m->dim = mi.dim;
  m->hidden = mi.hidden;
  m->layers = mi.layers;
  m->heads = mi.heads;
  m->kv_heads = mi.kvHeads;
  m->vocab = mi.vocab;
  m->seq = mi.seq;
  m->ctx = mi.ctx;
  m->container_bytes = mi.bytes;
  m->tok_bytes = mi.tokBytes;
  m->weights_bytes = mi.weightsBytes;
  m->norm_bytes = mi.normBytes;
  m->max_token_length = mi.maxTokenLength;
  if (moe_bytes > 0) {
    m->moe = true;
    m->moe_bytes = moe_bytes;
    m->moe_experts = mi.moeExperts;
    m->moe_layers = mi.layers;
  }
}

static void plan_config(const rt_mem_snapshot_t &snap, rt_plan_config_t *c)
{
  memset(c, 0, sizeof(*c));
  c->kv_int8 = KV_INT8 != 0;
  c->dual_core = DUAL_CORE != 0;
  c->dma_prefetch = DMA_PREFETCH != 0;
  c->hot_pos = HOT_POS;
  c->worker_stack = 4096;
  c->alloc_align = 4;
  c->alloc_header = 0;
  c->mem = snap;
  // Stage 1 measured 2,236 B of loop-task stack at the deepest point.
  c->stack_floor = 2236;
}

static bool plan_build(const LlmRuntime::ModelInfo &mi, uint32_t moe_bytes,
                       const rt_mem_snapshot_t &snap,
                       const rt_plan_t *active, uint32_t active_blob,
                       rt_plan_t *out)
{
  rt_plan_model_t m;
  rt_plan_config_t c;
  plan_fill(mi, moe_bytes, &m);
  plan_config(snap, &c);
  if (active) {
    c.active.loaded = true;
    c.active.working_internal = active->working_internal;
    c.active.working_psram = active->working_psram;
    c.active.blob_bytes = active_blob;
  }
  return rt_plan_compute(&m, &c, out, g_plan_items, 96) == 0;
}

static void plan_emit(const char *tag, const rt_plan_t &p)
{
  Serial.printf("PLAN %s status=%s int_load=%u psram_load=%u int_decode=%u "
                "psram_decode=%u largest_i=%u largest_p=%u switch_i=%u "
                "switch_p=%u working_i=%u working_p=%u stack_free=%u "
                "stack_floor=%u stack_ok=%d items=%u truncated=%u\n",
                tag, rt_plan_status_name(p.status),
                (unsigned)p.phase_internal[RT_PHASE_I_LOAD],
                (unsigned)p.phase_psram[RT_PHASE_I_LOAD],
                (unsigned)p.phase_internal[RT_PHASE_I_DECODE],
                (unsigned)p.phase_psram[RT_PHASE_I_DECODE],
                (unsigned)p.largest_internal, (unsigned)p.largest_psram,
                (unsigned)p.switch_internal, (unsigned)p.switch_psram,
                (unsigned)p.working_internal, (unsigned)p.working_psram,
                (unsigned)p.stack_headroom, (unsigned)p.stack_floor,
                (int)p.stack_ok, (unsigned)p.items, (unsigned)p.truncated);
  uint32_t n = p.items < 96 ? p.items : 96;
  for (uint32_t i = 0; i < n; i++) {
    const rt_plan_item_t &it = g_plan_items[i];
    Serial.printf("PLANITEM %s tier=%s phases=0x%x req=%u act=%u %s\n", it.name,
                  it.tier == RT_TIER_INTERNAL ? "int" : "psram",
                  (unsigned)it.phase_mask, (unsigned)it.requested,
                  (unsigned)it.actual, it.transient ? "transient" : "resident");
  }
}

// Planned load against the measured heap delta. `baseline` is the snapshot
// taken before the allocation; `after` is the snapshot once it is complete.
static void plan_compare(const char *tag, const rt_plan_t &p,
                         const rt_mem_snapshot_t &baseline,
                         const rt_mem_snapshot_t &after)
{
  long mi = (long)baseline.internal.free - (long)after.internal.free;
  long mp = (long)baseline.psram.free - (long)after.psram.free;
  long pi = (long)p.phase_internal[RT_PHASE_I_LOAD];
  long pp = (long)p.phase_psram[RT_PHASE_I_LOAD];
  Serial.printf("PLANCHECK %s int_plan=%ld int_measured=%ld int_delta=%ld "
                "psram_plan=%ld psram_measured=%ld psram_delta=%ld\n",
                tag, pi, mi, pi - mi, pp, mp, pp - mp);
}

// Planned switch peak against the low-water mark. The runtime frees the old
// working set before it commits the candidate, so the peak is not the sum the
// planner reports conservatively; it is what the allocator actually reached.
// `min_free` is the minimum free count since boot, so `baseline.free` minus it
// is the largest amount ever live in that tier.
static void plan_switch_compare(const char *tag, const rt_plan_t &p,
                                const rt_mem_snapshot_t &baseline,
                                const rt_mem_snapshot_t &after)
{
  long mi = (long)baseline.internal.free - (long)after.internal.min_free;
  long mp = (long)baseline.psram.free - (long)after.psram.min_free;
  if (mi < 0) {
    mi = 0;
  }
  if (mp < 0) {
    mp = 0;
  }
  long pi = (long)p.switch_internal;
  long pp = (long)p.switch_psram;
  Serial.printf("SWITCHCHECK %s int_plan=%ld int_peak=%ld int_over=%ld "
                "psram_plan=%ld psram_peak=%ld psram_over=%ld\n",
                tag, pi, mi, pi - mi, pp, mp, pp - mp);
}

static void gen8(const char *label)
{
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 8;
  opt.greedy = true;
  int n = rt.generate("Once upon a time", opt, nullptr, nullptr);
  Serial.printf("RT gen=%s tokens=%d tok_s=%.2f\n", label, n,
                (double)rt.stats().tokensPerSecond);
}

static void bench_runtime(const char *model1, const char *model2,
                          const char *moe)
{
  mem_line("runtime_start");
  LlmRuntime::Config cfg;
  cfg.modelPath = model1;
  cfg.moePath = nullptr;
  cfg.topK = 1;
  cfg.accessMode = 1;
  cfg.mountSd = true;
  cfg.requirePsram = true;
  cfg.verbose = true;
  if (!rt.begin(cfg)) {
    Serial.printf("RT begin failed: %s\n", rt.lastErrorString());
    return;
  }
  mem_line("begin");
  rt_mem_snapshot_t snap_begin;
  rt_mem_snapshot(&snap_begin);

  // Inspect before loading. inspect() reads the header, the tokenizer and the
  // manifest and frees its scratch, so it does not allocate the working set.
  LlmRuntime::ModelInfo mi1;
  bool have1 = rt.inspectModel(model1, &mi1, false);
  if (have1) {
    Serial.printf("RT model id=%s dim=%d hidden=%d layers=%d heads=%d "
                  "kv=%d vocab=%d ctx=%d bytes=%u\n",
                  mi1.id, mi1.dim, mi1.hidden, mi1.layers, mi1.heads,
                  mi1.kvHeads, mi1.vocab, mi1.ctx, (unsigned)mi1.bytes);
    kv_line(mi1);
  }

  rt_mem_snapshot_t snap_pre_load;
  rt_mem_snapshot(&snap_pre_load);
  rt_plan_t plan1;
  bool have_plan1 =
      have1 && plan_build(mi1, 0, snap_pre_load, nullptr, 0, &plan1);
  if (have_plan1) {
    plan_emit("model1", plan1);
  }

  if (!rt.loadModel(model1)) {
    Serial.printf("RT load model1 failed: %s\n", rt.lastErrorString());
    return;
  }
  mem_line("model1");
  rt_mem_snapshot_t snap_post_load;
  rt_mem_snapshot(&snap_post_load);
  if (have_plan1) {
    plan_compare("model1", plan1, snap_pre_load, snap_post_load);
  }
  gen8("dense");

  uint32_t moe_bytes = 0;
  if (moe) {
    struct stat sb;
    if (stat(moe, &sb) == 0 && sb.st_size > 0) {
      moe_bytes = (uint32_t)sb.st_size;
    }
  }
  bool moe_bound = false;
  if (!moe || !rt.bindMoe(moe)) {
    Serial.printf("RT bind moe failed: %s\n", rt.lastErrorString());
  } else {
    moe_bound = true;
    mem_line("moe");
    gen8("moe");
    LlmRuntime::MoeStats ms;
    if (rt.moeStats(&ms)) {
      Serial.printf("MOE k=%d experts=%d enabled=%d req=%u hits=%u "
                    "misses=%u rate=%.3f evict=%u occ=%u peak=%u "
                    "fetch=%u bytes=%llu us=%llu\n",
                    ms.topK, ms.experts, ms.enabledLayers,
                    (unsigned)ms.expertRequests, (unsigned)ms.hits,
                    (unsigned)ms.misses, (double)ms.hitRate,
                    (unsigned)ms.evictions, (unsigned)ms.occupancy,
                    (unsigned)ms.peakOccupancy, (unsigned)ms.expertFetches,
                    (unsigned long long)ms.expertFetchBytes,
                    (unsigned long long)ms.expertFetchUs);
    }
  }

  // The active working set for switch accounting, including the sidecar when
  // one is bound.
  rt_plan_t plan_active;
  bool have_active =
      have1 && plan_build(mi1, moe_bound ? moe_bytes : 0, snap_pre_load,
                          nullptr, 0, &plan_active);
  if (have_active && moe_bound) {
    plan_emit("model1+moe", plan_active);
  }

  // Repeated switches. The runtime keeps a rollback blob, so this is the
  // path that can fragment PSRAM. Three round trips are enough to see a
  // trend; the low-water mark is global since boot. The first switch also
  // prints the plan and compares it with the measured resident set.
  if (model2) {
    LlmRuntime::ModelInfo mi2;
    bool have2 = rt.inspectModel(model2, &mi2, false);
    if (have2) {
      Serial.printf("RT model2 id=%s dim=%d hidden=%d layers=%d heads=%d "
                    "kv=%d vocab=%d ctx=%d bytes=%u\n",
                    mi2.id, mi2.dim, mi2.hidden, mi2.layers, mi2.heads,
                    mi2.kvHeads, mi2.vocab, mi2.ctx, (unsigned)mi2.bytes);
      kv_line(mi2);
    }
    rt_mem_snapshot_t snap_pre_switch;
    rt_mem_snapshot(&snap_pre_switch);
    rt_plan_t plan2;
    bool have_plan2 =
        have2 && plan_build(mi2, 0, snap_pre_switch,
                            have_active ? &plan_active : nullptr,
                            have_active ? mi1.bytes : 0, &plan2);
    if (have_plan2) {
      plan_emit("switch model2", plan2);
    }

    for (int i = 0; i < 3; i++) {
      char label[24];
      if (!rt.loadModel(model2)) {
        Serial.printf("RT switch model2 failed: %s\n", rt.lastErrorString());
        break;
      }
      snprintf(label, sizeof(label), "switch2_%d", i);
      mem_line(label);
      if (i == 0 && have_plan2) {
        rt_mem_snapshot_t snap_after;
        rt_mem_snapshot(&snap_after);
        plan_switch_compare("switch model2", plan2, snap_begin, snap_after);
      }
      if (!rt.loadModel(model1)) {
        Serial.printf("RT switch model1 failed: %s\n", rt.lastErrorString());
        break;
      }
      snprintf(label, sizeof(label), "switch1_%d", i);
      mem_line(label);
    }
  } else {
    Serial.println("RT switch skipped: no second model");
  }

  rt.end();
  mem_line("end");
}

void setup()
{
  Serial.begin(921600);
  delay(300);
  // Wait for the host to attach before the timed work starts. Upload resets
  // the board, so without this gate the first seconds of a capture are lost.
  Serial.println("\nMEM_BENCH ready");
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }
  Serial.println("MEM_BENCH begin");
  Serial.printf("arduino_core=%d.%d.%d cpu_mhz=%d\n",
                ESP_ARDUINO_VERSION_MAJOR, ESP_ARDUINO_VERSION_MINOR,
                ESP_ARDUINO_VERSION_PATCH, (int)getCpuFrequencyMhz());
  Serial.printf("sizes internal_total=%u psram_total=%u\n",
                (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
  mem_line("pre");
  alloc_probe_line();

  g_buf = (uint8_t *)heap_caps_aligned_alloc(
      16, BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_buf) {
    Serial.println("no PSRAM buffer");
    Serial.println("MEM_BENCH_DONE");
    return;
  }
  parts_line();

  // Mount through the runtime so the SD path matches inference.
  LlmRuntime::Config cfg;
  cfg.modelPath = nullptr;
  cfg.mountSd = true;
  cfg.requirePsram = true;
  cfg.verbose = false;
  if (!rt.begin(cfg)) {
    Serial.printf("begin failed: %s\n", rt.lastErrorString());
  } else {
    list_dir("/sdcard");
    list_dir("/sdcard/models");
    const char *model1 = pick_model();
    const char *model2 = access(MODEL2, F_OK) == 0 ? MODEL2 : nullptr;
    const char *moe = access(MOE1, F_OK) == 0 ? MOE1 : nullptr;
    Serial.printf("RT pick model1=%s model2=%s moe=%s\n",
                  model1 ? model1 : "none", model2 ? model2 : "none",
                  moe ? moe : "none");
    bench_sd(model1);
    bench_flash();
    rt.end();
    mem_line("post_storage");
    if (model1) {
      bench_runtime(model1, model2, moe);
    }
  }

  heap_caps_free(g_buf);
  g_buf = nullptr;
  mem_line("final");
  Serial.println("MEM_BENCH_DONE");
}

void loop()
{
  delay(1000);
}
