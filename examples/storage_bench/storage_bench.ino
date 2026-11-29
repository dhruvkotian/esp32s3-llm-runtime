// SPDX-License-Identifier: GPL-3.0-only
// v0.4.0 Stage 5: compare storage backends for the expert loader.
//
// The same sidecar image is served three ways with the same cache policy and
// the same 24-token greedy trace:
//
//   sd        a streamed file on the SD card
//   partread  streamed reads from a raw flash partition
//   partmap   streamed reads copied from a read-only mapping of that partition
//
// The raw partition is the unused `ffat` data area of the current
// app3M_fat9M_16MB table. Nothing mounts it, so the firmware and both OTA slots
// are untouched. A shipping design must carve this area explicitly instead of
// borrowing an unused filesystem partition.
//
// The sketch also measures the mapping setup cost, the largest mapping that
// succeeds, and the heap during the mapping. Cache miss latency comes from the
// runtime's own read timer, so it covers the loader path rather than a raw
// read loop.
//
// Output is machine-readable. Raw captures are committed under logs/hw/.

#include <LlmRuntime.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/moe.h"

static LlmRuntime rt;
static LlmRuntime::Config g_cfg;

static const char *MOE_PATH = "/sdcard/models/moe_v3.bin";
static const char *PART_LABEL = "ffat";

static const int EXPECT_T2[24] = {
    432, 383, 261, 378, 432, 383, 261, 376, 298, 315, 421, 395,
    317, 263, 377, 267, 265, 282, 295, 433, 335, 311, 357, 426,
};

static int g_ids[32];
static int g_n;

// Offset of the expert_bytes field inside the 4096-byte sidecar header.
#define MOE_OFF_EXPERT_BYTES 80

struct Arm {
  const char *label;
  int kind;  // 0 sd, 1 partition reads, 2 mapped partition
  int policy;
  uint32_t blocks;
  int access;
};

static bool collect(void *user, int token, const char *piece) {
  (void)user;
  (void)piece;
  if (g_n < (int)(sizeof(g_ids) / sizeof(g_ids[0]))) {
    g_ids[g_n] = token;
  }
  g_n++;
  return true;
}

static uint64_t now_us(void) {
  return (uint64_t)esp_timer_get_time();
}

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void memLine(const char *phase) {
  multi_heap_info_t in, sp;
  heap_caps_get_info(&in, MALLOC_CAP_INTERNAL);
  heap_caps_get_info(&sp, MALLOC_CAP_SPIRAM);
  Serial.printf("MEM %s int_free=%u int_largest=%u psram_free=%u "
                "psram_largest=%u\n",
                phase, (unsigned)in.total_free_bytes,
                (unsigned)in.largest_free_block,
                (unsigned)sp.total_free_bytes,
                (unsigned)sp.largest_free_block);
}

// Read the sidecar into a 16-byte aligned partition image: a little-endian
// length, 12 reserved bytes, then the file bytes.
static uint8_t *buildImage(size_t *image_bytes, uint32_t *expert_bytes) {
  struct stat sb;
  if (stat(MOE_PATH, &sb) != 0 || sb.st_size < MOE_HEADER_BYTES) {
    Serial.printf("INSTALL stat failed errno=%d\n", errno);
    return nullptr;
  }
  size_t file_bytes = (size_t)sb.st_size;
  size_t total = MOE_PART_PREFIX + file_bytes;
  uint8_t *img = (uint8_t *)heap_caps_aligned_alloc(
      16, total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!img) {
    Serial.println("INSTALL no PSRAM for the image");
    return nullptr;
  }
  int fd = open(MOE_PATH, O_RDONLY);
  if (fd < 0) {
    Serial.println("INSTALL open failed");
    free(img);
    return nullptr;
  }
  size_t got = 0;
  while (got < file_bytes) {
    ssize_t n = read(fd, img + MOE_PART_PREFIX + got, file_bytes - got);
    if (n <= 0) {
      close(fd);
      free(img);
      Serial.println("INSTALL short read");
      return nullptr;
    }
    got += (size_t)n;
  }
  close(fd);
  uint32_t len = (uint32_t)file_bytes;
  memcpy(img, &len, 4);
  memset(img + 4, 0, MOE_PART_PREFIX - 4);
  *image_bytes = total;
  *expert_bytes = rd32(img + MOE_PART_PREFIX + MOE_OFF_EXPERT_BYTES);
  return img;
}

static const esp_partition_t *findPartition(void) {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, PART_LABEL);
  if (!p) {
    p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_ANY, PART_LABEL);
  }
  return p;
}

static bool installPartition(const uint8_t *img, size_t image_bytes) {
  const esp_partition_t *p = findPartition();
  if (!p) {
    Serial.printf("INSTALL partition %s not found\n", PART_LABEL);
    return false;
  }
  if (image_bytes > p->size) {
    Serial.printf("INSTALL image %u > partition %u\n", (unsigned)image_bytes,
                  (unsigned)p->size);
    return false;
  }
  size_t erase = (image_bytes + 4095u) & ~(size_t)4095u;
  int64_t t0 = (int64_t)now_us();
  esp_err_t err = esp_partition_erase_range(p, 0, erase);
  if (err != ESP_OK) {
    Serial.printf("INSTALL erase failed err=%d\n", (int)err);
    return false;
  }
  err = esp_partition_write(p, 0, img, image_bytes);
  if (err != ESP_OK) {
    Serial.printf("INSTALL write failed err=%d\n", (int)err);
    return false;
  }
  int64_t dt = (int64_t)now_us() - t0;

  uint8_t *back = (uint8_t *)malloc(image_bytes);
  if (!back) {
    return false;
  }
  err = esp_partition_read(p, 0, back, image_bytes);
  bool same = err == ESP_OK && memcmp(back, img, image_bytes) == 0;
  free(back);
  Serial.printf("INSTALL label=%s part_bytes=%u image=%u erase_write_us=%lld "
                "readback=%d\n",
                PART_LABEL, (unsigned)p->size, (unsigned)image_bytes,
                (long long)dt, same ? 1 : 0);
  return same;
}

static void mapWindow(const esp_partition_t *p, size_t want) {
  size_t bytes = want & ~(size_t)4095u;
  if (bytes > p->size) {
    bytes = p->size & ~(size_t)4095u;
  }
  size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t pbefore = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  int64_t t0 = (int64_t)now_us();
  const void *ptr = nullptr;
  esp_partition_mmap_handle_t h = 0;
  esp_err_t err = esp_partition_mmap(p, 0, bytes, ESP_PARTITION_MMAP_DATA,
                                     &ptr, &h);
  int64_t dt = (int64_t)now_us() - t0;
  size_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t pafter = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  Serial.printf("MAPWIN bytes=%u us=%lld ok=%d int_free_delta=%d "
                "psram_free_delta=%d\n",
                (unsigned)bytes, (long long)dt, err == ESP_OK && ptr ? 1 : 0,
                (int)before - (int)after, (int)pbefore - (int)pafter);
  if (err == ESP_OK && ptr) {
    esp_partition_munmap(h);
  }
}

static void mapSetup(const esp_partition_t *p, size_t sidecar) {
  size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t pbefore = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  int64_t t0 = (int64_t)now_us();
  const void *ptr = nullptr;
  esp_partition_mmap_handle_t h = 0;
  esp_err_t err = esp_partition_mmap(p, MOE_PART_PREFIX, sidecar,
                                     ESP_PARTITION_MMAP_DATA, &ptr, &h);
  int64_t dt = (int64_t)now_us() - t0;
  size_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t pafter = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  bool aligned = ptr && (((uintptr_t)ptr) & 15u) == 0;
  Serial.printf("MAPSETUP sidecar=%u us=%lld ok=%d aligned=%d "
                "int_free_delta=%d psram_free_delta=%d\n",
                (unsigned)sidecar, (long long)dt,
                err == ESP_OK && ptr ? 1 : 0, aligned ? 1 : 0,
                (int)before - (int)after, (int)pbefore - (int)pafter);
  if (err == ESP_OK && ptr) {
    esp_partition_munmap(h);
  }
}

static void printStats(const char *label) {
  LlmRuntime::MoeStats ms;
  if (!rt.moeStats(&ms)) {
    Serial.printf("STATS %s unavailable\n", label);
    return;
  }
  double read_us = ms.expertFetches ? (double)ms.expertFetchUs /
                                          (double)ms.expertFetches
                                    : 0.0;
  Serial.printf("STATS %s source=%d policy=%d slots=%u cap=%u hits=%u "
                "misses=%u evict=%u occ=%u fetch=%u bytes=%llu read_us=%llu "
                "mean_read_us=%.1f io_err=%u\n",
                label, ms.source, ms.policy, (unsigned)ms.cacheSlots,
                (unsigned)ms.cacheCapacityBytes, (unsigned)ms.cacheHits,
                (unsigned)ms.cacheMisses, (unsigned)ms.cacheEvictions,
                (unsigned)ms.cacheOccupancy, (unsigned)ms.expertFetches,
                (unsigned long long)ms.expertFetchBytes,
                (unsigned long long)ms.expertFetchUs, read_us,
                (unsigned)ms.cacheIoErrors);
}

static bool bindArm(const Arm &arm, uint32_t expert_bytes) {
  uint32_t cap = arm.blocks * expert_bytes;
  g_cfg.moeSource = 1;
  g_cfg.moePolicy = arm.policy;
  g_cfg.moeCacheBytes = cap;
  g_cfg.moeStaticMask = 0;
  g_cfg.accessMode = arm.access;
  if (arm.kind == 0) {
    return rt.rebindMoe(1, arm.policy, cap, 0, MOE_PATH);
  }
  if (!rt.bindMoePartition(PART_LABEL, arm.kind == 2)) {
    return false;
  }
  // bindMoePartition applies the policy and capacity from the stored config,
  // which is fixed at begin(). Apply this arm's capacity explicitly.
  if (!rt.setMoeCache(arm.policy, cap, 0)) {
    return false;
  }
  return rt.setAccess(arm.access);
}

static bool runArm(const Arm &arm, uint32_t expert_bytes, int *ids, int *n) {
  if (!bindArm(arm, expert_bytes)) {
    Serial.printf("ARM %s bind failed: %s\n", arm.label,
                  rt.lastErrorString());
    return false;
  }
  if (!rt.setTopK(2)) {
    Serial.printf("ARM %s setTopK failed: %s\n", arm.label,
                  rt.lastErrorString());
    return false;
  }
  g_n = 0;
  LlmRuntime::GenerateOptions opt;
  opt.maxTokens = 24;
  opt.greedy = true;
  int64_t t0 = (int64_t)now_us();
  int got = rt.generate("Once upon a time", opt, collect, nullptr);
  int64_t dt = (int64_t)now_us() - t0;
  Serial.printf("ARM %s kind=%d policy=%d access=%d generated=%d us=%lld "
                "tok_s=%.2f\n",
                arm.label, arm.kind, arm.policy, arm.access, got,
                (long long)dt, (double)rt.stats().tokensPerSecond);
  printStats(arm.label);
  *n = g_n;
  memcpy(ids, g_ids, sizeof(g_ids));
  return got == 24 && g_n == 24;
}

static bool sameIds(const int *a, int an, const int *b, int bn) {
  if (an != bn) {
    return false;
  }
  for (int i = 0; i < an; i++) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

void setup() {
  Serial.begin(921600);
  delay(800);
  esp_log_level_set("llm", ESP_LOG_INFO);
  esp_log_level_set("model", ESP_LOG_INFO);
  esp_log_level_set("moe", ESP_LOG_INFO);

  // Gate: wait for one host byte before printing anything, so the capture
  // starts at the first line even when the port open does not reset the board.
  uint32_t wait = millis();
  while (!Serial.available() && millis() - wait < 60000) {
    delay(20);
  }
  while (Serial.available()) {
    Serial.read();
  }

  int checks = 0;
  int fails = 0;
  Serial.println("\nSTORAGE begin");
  Serial.printf("arduino_core=%d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
                ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  Serial.printf("DOT_S8_BACKEND=%s\n", LlmRuntime::dotS8Backend());

  g_cfg.modelPath = nullptr;
  g_cfg.moePath = nullptr;
  g_cfg.topK = 2;
  g_cfg.accessMode = 1;
  g_cfg.moeSource = 1;
  g_cfg.moePolicy = 1;
  g_cfg.workerCore = -1;
  g_cfg.verbose = false;
  g_cfg.mountSd = true;
  g_cfg.requirePsram = true;

  if (!rt.begin(g_cfg)) {
    Serial.printf("STORAGE begin failed: %s\n", rt.lastErrorString());
    Serial.println("STORAGE pass=0");
    Serial.println("STORAGE_DONE");
    return;
  }
  if (!rt.loadModel()) {
    Serial.printf("STORAGE load failed: %s\n", rt.lastErrorString());
    Serial.println("STORAGE pass=0");
    Serial.println("STORAGE_DONE");
    return;
  }
  memLine("begin");

  size_t image_bytes = 0;
  uint32_t expert_bytes = 0;
  uint8_t *img = buildImage(&image_bytes, &expert_bytes);
  checks++;
  if (!img) {
    fails++;
    Serial.println("STORAGE pass=0");
    Serial.println("STORAGE_DONE");
    return;
  }
  Serial.printf("IMAGE bytes=%u prefix=%d expert_bytes=%u\n",
                (unsigned)image_bytes, MOE_PART_PREFIX,
                (unsigned)expert_bytes);

  const esp_partition_t *p = findPartition();
  checks++;
  if (!p) {
    fails++;
    free(img);
    Serial.println("STORAGE pass=0");
    Serial.println("STORAGE_DONE");
    return;
  }
  Serial.printf("PART label=%s addr=0x%x size=%u image=%u headroom=%d\n",
                p->label, (unsigned)p->address, (unsigned)p->size,
                (unsigned)image_bytes, (int)p->size - (int)image_bytes);

  checks++;
  if (!installPartition(img, image_bytes)) {
    fails++;
    free(img);
    Serial.println("STORAGE pass=0");
    Serial.println("STORAGE_DONE");
    return;
  }
  memLine("after_install");

  // Mapping setup and the largest window. The sidecar itself is mapped from
  // its 16-byte prefix so the block pointer stays aligned.
  mapSetup(p, image_bytes - MOE_PART_PREFIX);
  static const size_t windows[] = {256u * 1024u,  512u * 1024u,
                                   1024u * 1024u, 2048u * 1024u,
                                   4096u * 1024u, 8192u * 1024u,
                                   10354688u};
  for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]); i++) {
    mapWindow(p, windows[i]);
  }
  memLine("after_map");

  free(img);

  static const Arm arms[] = {
      {"sd_lru2", 0, 1, 2, 1},
      {"sd_lru4", 0, 1, 4, 1},
      {"partread_lru2", 1, 1, 2, 1},
      {"partread_lru4", 1, 1, 4, 1},
      {"partmap_lru2_a", 2, 1, 2, 1},
      {"partmap_lru2_b", 2, 1, 2, 2},
      {"partmap_lru4_a", 2, 1, 4, 1},
      {"partmap_lru4_b", 2, 1, 4, 2},
  };
  int ref[32];
  int ref_n = 0;
  bool have_ref = false;

  for (size_t i = 0; i < sizeof(arms) / sizeof(arms[0]); i++) {
    int ids[32];
    int n = 0;
    checks++;
    if (!runArm(arms[i], expert_bytes, ids, &n)) {
      fails++;
      continue;
    }
    checks++;
    bool expected = sameIds(ids, n, EXPECT_T2, 24);
    if (!expected) {
      fails++;
      Serial.printf("CHECK %s tokens differ from the published trace\n",
                    arms[i].label);
    }
    if (!have_ref) {
      memcpy(ref, ids, sizeof(ref));
      ref_n = n;
      have_ref = true;
    } else {
      checks++;
      if (!sameIds(ids, n, ref, ref_n)) {
        fails++;
        Serial.printf("CHECK %s tokens differ from sd_lru2\n", arms[i].label);
      }
    }
  }

  memLine("end");
  Serial.printf("STORAGE checks=%d fails=%d\n", checks, fails);
  Serial.println(fails ? "STORAGE pass=0" : "STORAGE pass=1");
  Serial.println("STORAGE_DONE");
}

void loop() {
  delay(1000);
}
