// SPDX-License-Identifier: GPL-3.0-only
// POSIX backend for the Layer 1 platform boundary.
//
// This is the host port used by host_probe: it implements the same services as
// rt_platform_espidf.c without ESP-IDF. Memory flags are ignored (all memory is
// one pool), logging goes to stderr, CRC/SHA are computed in software, and the
// attention-worker primitives map to pthreads. Data partitions do not exist on
// a host, so the partition calls fail and the file loaders are used instead.

#define _GNU_SOURCE

#include "rt_platform.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---------------------------------------------------------------- memory ----

#ifdef RT_TEST_FAULTS
// Implemented by rt_faults.c in the atomicity test build.
int rt_fault_alloc_trip(void);
#define RT_FAULT_ALLOC() rt_fault_alloc_trip()
#else
#define RT_FAULT_ALLOC() 0
#endif

void *rt_alloc(size_t bytes, unsigned flags) {
  (void)flags;
  if (RT_FAULT_ALLOC()) {
    return NULL;
  }
  return malloc(bytes);
}

void *rt_alloc_aligned(size_t align, size_t bytes, unsigned flags) {
  (void)flags;
  if (RT_FAULT_ALLOC()) {
    return NULL;
  }
  void *p = NULL;
  if (align < sizeof(void *)) {
    align = sizeof(void *);
  }
  if (posix_memalign(&p, align, bytes) != 0) {
    return NULL;
  }
  return p;
}

void *rt_calloc(size_t count, size_t size, unsigned flags) {
  (void)flags;
  if (RT_FAULT_ALLOC()) {
    return NULL;
  }
  return calloc(count, size);
}

void rt_free(void *p) { free(p); }

// The host has no PSRAM/internal split. Report a pool large enough that the
// engine's placement checks succeed, and treat every pointer as internal so
// the single-slab path is taken.
size_t rt_largest_free(unsigned flags) {
  // The host has no allocator hook that reports the largest block. Report the
  // total free heap instead; tests use it as a trend, not as a board model.
  (void)flags;
  struct mallinfo2 mi = mallinfo2();
  return mi.fordblks;
}

bool rt_ptr_internal(const void *p) {
  (void)p;
  return true;
}

// The host has one heap, so it reports that heap as internal and no PSRAM.
// `largest` is not available from mallinfo2; report the total free bytes and
// document that it is an upper bound. The planner tests pass their own
// snapshot, so this backend is only a truthful default for probes.
int rt_mem_snapshot(rt_mem_snapshot_t *out) {
  if (!out) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  struct mallinfo2 mi = mallinfo2();
  out->internal.total = mi.arena;
  out->internal.free = mi.fordblks;
  out->internal.largest = mi.fordblks;
  out->internal.min_free = 0;
  out->has_psram = false;
  out->dma_largest = mi.fordblks;
  out->stack_free = 0;
  return 0;
}

size_t rt_alloc_size(const void *p) {
  return p ? malloc_usable_size((void *)p) : 0;
}

// ------------------------------------------------------------------ time ----

int64_t rt_now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + (int64_t)ts.tv_nsec / 1000;
}

uint32_t rt_cycle_count(void) { return (uint32_t)rt_now_us(); }

// ------------------------------------------------------------------- log ----

void rt_log(int level, const char *tag, const char *fmt, ...) {
  static const char names[] = {'E', 'W', 'I', 'D'};
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  char c = (level >= 0 && level <= 3) ? names[level] : 'I';
  fprintf(stderr, "%c (%s) %s\n", c, tag ? tag : "rt", buf);
}

// ------------------------------------------------------------------ crc ------

// Standard reflected CRC-32, same convention as esp_rom_crc32_le: the caller's
// seed is the previous result, so chained calls behave like one buffer.
uint32_t rt_crc32(uint32_t seed, const void *data, size_t bytes) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = ~seed;
  while (bytes--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) {
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
  }
  return ~crc;
}

// ----------------------------------------------------------------- sha256 ----

typedef struct {
  uint32_t h[8];
  uint64_t len;
  uint8_t buf[64];
  size_t used;
} sha256_t;

static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(sha256_t *s, const uint8_t *p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
           ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
  }
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
  uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + s1 + ch + SHA_K[i] + w[i];
    uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = s0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  s->h[0] += a;
  s->h[1] += b;
  s->h[2] += c;
  s->h[3] += d;
  s->h[4] += e;
  s->h[5] += f;
  s->h[6] += g;
  s->h[7] += h;
}

static void sha256_init(sha256_t *s) {
  static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                 0xa54ff53a, 0x510e527f, 0x9b05688c,
                                 0x1f83d9ab, 0x5be0cd19};
  memcpy(s->h, iv, sizeof(iv));
  s->len = 0;
  s->used = 0;
}

static void sha256_update(sha256_t *s, const uint8_t *p, size_t n) {
  s->len += (uint64_t)n;
  while (n) {
    size_t take = 64 - s->used;
    if (take > n) {
      take = n;
    }
    memcpy(s->buf + s->used, p, take);
    s->used += take;
    p += take;
    n -= take;
    if (s->used == 64) {
      sha256_block(s, s->buf);
      s->used = 0;
    }
  }
}

static void sha256_final(sha256_t *s, uint8_t out[32]) {
  uint64_t bits = s->len * 8;
  uint8_t pad = 0x80;
  sha256_update(s, &pad, 1);
  uint8_t zero = 0;
  while (s->used != 56) {
    sha256_update(s, &zero, 1);
  }
  uint8_t len[8];
  for (int i = 0; i < 8; i++) {
    len[i] = (uint8_t)(bits >> (56 - 8 * i));
  }
  sha256_update(s, len, 8);
  for (int i = 0; i < 8; i++) {
    out[i * 4] = (uint8_t)(s->h[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
    out[i * 4 + 3] = (uint8_t)s->h[i];
  }
}

int rt_sha256(const void *data, size_t bytes, uint8_t out[32]) {
  sha256_t s;
  sha256_init(&s);
  sha256_update(&s, (const uint8_t *)data, bytes);
  sha256_final(&s, out);
  return 0;
}

// ------------------------------------------------------------- partition ----
//
// A host has no data partitions, so a probe can register an in-memory region
// under a label. With no registration the calls fail exactly as before, and
// the file loaders are used.

#define RT_HOST_PART_MAX 4

typedef struct {
  char label[32];
  const uint8_t *data;
  size_t size;
} host_part_t;

static host_part_t g_host_parts[RT_HOST_PART_MAX];
static int g_host_part_count;

int rt_host_partition_register(const char *label, const void *data,
                               size_t size) {
  if (!label || !data || size == 0 || g_host_part_count >= RT_HOST_PART_MAX) {
    return -1;
  }
  host_part_t *p = &g_host_parts[g_host_part_count++];
  snprintf(p->label, sizeof(p->label), "%s", label);
  p->data = (const uint8_t *)data;
  p->size = size;
  return 0;
}

void rt_host_partition_clear(void) {
  memset(g_host_parts, 0, sizeof(g_host_parts));
  g_host_part_count = 0;
}

static const host_part_t *host_part_find(const char *label) {
  for (int i = 0; i < g_host_part_count; i++) {
    if (strcmp(g_host_parts[i].label, label) == 0) {
      return &g_host_parts[i];
    }
  }
  return NULL;
}

int rt_partition_read(const char *label, uint32_t off, void *dst,
                      size_t bytes) {
  const host_part_t *p = host_part_find(label);
  if (!p || !dst || (uint64_t)off + bytes > p->size) {
    return -1;
  }
  memcpy(dst, p->data + off, bytes);
  return 0;
}

int rt_partition_size(const char *label, size_t *out) {
  const host_part_t *p = host_part_find(label);
  if (!p || !out) {
    return -1;
  }
  *out = p->size;
  return 0;
}

int rt_partition_map(const char *label, uint32_t off, size_t bytes,
                     const void **ptr, void **handle) {
  const host_part_t *p = host_part_find(label);
  if (!p || !ptr || !handle || bytes == 0 ||
      (uint64_t)off + bytes > p->size) {
    return -1;
  }
  *ptr = p->data + off;
  *handle = (void *)p->data;
  return 0;
}

void rt_partition_unmap(void *handle) { (void)handle; }

// ---------------------------------------------------------------- tasks -----

// FreeRTOS task notifications map to a mutex/condvar pair with a counter.
// rt_task_current() returns a notification target for the calling thread, and
// an rt_task_t starts with the same notify_t so both can be passed to
// rt_task_notify().

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  unsigned count;
} notify_t;

typedef struct {
  notify_t n;
  pthread_t th;
  void (*fn)(void *);
  void *arg;
} rt_task_t;

static pthread_key_t g_key;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void key_init(void) { pthread_key_create(&g_key, NULL); }

static notify_t *current_notify(void) {
  pthread_once(&g_once, key_init);
  notify_t *n = (notify_t *)pthread_getspecific(g_key);
  if (!n) {
    n = (notify_t *)calloc(1, sizeof(*n));
    if (!n) {
      return NULL;
    }
    pthread_mutex_init(&n->mu, NULL);
    pthread_cond_init(&n->cv, NULL);
    pthread_setspecific(g_key, n);
  }
  return n;
}

static void *task_main(void *p) {
  rt_task_t *t = (rt_task_t *)p;
  pthread_once(&g_once, key_init);
  pthread_setspecific(g_key, &t->n);
  t->fn(t->arg);
  return NULL;
}

int rt_task_start(void (*fn)(void *), void *arg, const char *name, int core,
                  uint32_t stack, int prio, void **handle) {
  (void)name;
  (void)core;
  (void)stack;
  (void)prio;
  if (!fn || !handle) {
    return -1;
  }
  rt_task_t *t = (rt_task_t *)calloc(1, sizeof(*t));
  if (!t) {
    return -1;
  }
  pthread_mutex_init(&t->n.mu, NULL);
  pthread_cond_init(&t->n.cv, NULL);
  t->fn = fn;
  t->arg = arg;
  if (pthread_create(&t->th, NULL, task_main, t) != 0) {
    pthread_mutex_destroy(&t->n.mu);
    pthread_cond_destroy(&t->n.cv);
    free(t);
    return -1;
  }
  *handle = t;
  return 0;
}

void *rt_task_current(void) { return current_notify(); }

// One core on the host; the core argument to rt_task_start is ignored.
int rt_task_core(void) { return 0; }

void rt_task_notify(void *handle) {
  if (!handle) {
    return;
  }
  notify_t *n = (notify_t *)handle;
  pthread_mutex_lock(&n->mu);
  n->count++;
  pthread_cond_signal(&n->cv);
  pthread_mutex_unlock(&n->mu);
}

static void unlock_cleanup(void *p) {
  pthread_mutex_unlock((pthread_mutex_t *)p);
}

void rt_task_wait(void) {
  notify_t *n = current_notify();
  if (!n) {
    return;
  }
  pthread_mutex_lock(&n->mu);
  pthread_cleanup_push(unlock_cleanup, &n->mu);
  while (n->count == 0) {
    pthread_cond_wait(&n->cv, &n->mu);
  }
  n->count--;
  pthread_cleanup_pop(1);
}

int rt_task_wait_ms(uint32_t timeout_ms) {
  notify_t *n = current_notify();
  if (!n) {
    return -1;
  }
  if (timeout_ms == UINT32_MAX) {
    rt_task_wait();
    return 0;
  }
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += (time_t)(timeout_ms / 1000u);
  deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }
  int signalled = 0;
  pthread_mutex_lock(&n->mu);
  pthread_cleanup_push(unlock_cleanup, &n->mu);
  while (n->count == 0) {
    if (pthread_cond_timedwait(&n->cv, &n->mu, &deadline) != 0) {
      break;
    }
  }
  if (n->count > 0) {
    n->count--;
    signalled = 1;
  }
  pthread_cleanup_pop(1);
  return signalled ? 0 : -1;
}

int rt_task_stop(void *handle) {
  if (!handle) {
    return 0;
  }
  rt_task_t *t = (rt_task_t *)handle;
  pthread_cancel(t->th);
#if defined(__linux__)
  // A deferred cancel only takes effect at a cancellation point. Join with a
  // deadline so a task that never reaches one cannot hang the caller. On a
  // timeout the caller retains the task handle and the memory it may touch.
#ifndef RT_TASK_JOIN_MS
#define RT_TASK_JOIN_MS 5000
#endif
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += RT_TASK_JOIN_MS / 1000;
  deadline.tv_nsec += (long)(RT_TASK_JOIN_MS % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }
  int rc = pthread_timedjoin_np(t->th, NULL, &deadline);
  if (rc != 0) {
    return -1;
  }
#else
  pthread_join(t->th, NULL);
#endif
  pthread_mutex_destroy(&t->n.mu);
  pthread_cond_destroy(&t->n.cv);
  free(t);
  return 0;
}
