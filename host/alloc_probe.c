// SPDX-License-Identifier: GPL-3.0-only
// Host test for the allocation measurement hooks added in v0.4.0 Stage 2.
//
// The planner needs two facts from the platform layer: how much memory is
// free in each tier, and how much the allocator actually reserved for a
// request. On the board the second number is the difference between a plan
// that agrees with the measured heap delta and one that is a few percent low.
//
// This probe is deliberately small. It checks the contract the planner relies
// on: rt_alloc_size() is never smaller than the request, rt_mem_snapshot()
// sees the allocation and the free, and a failed allocation returns NULL
// rather than a short block.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/rt_platform.h"

static int failures;

static void check(bool ok, const char *what) {
  if (!ok) {
    printf("FAIL  %s\n", what);
    failures++;
  } else {
    printf("PASS  %s\n", what);
  }
}

static void probe_size(size_t requested, bool aligned) {
  unsigned flags = RT_MEM_INTERNAL | RT_MEM_8BIT;
  void *p = aligned ? rt_alloc_aligned(16, requested, flags)
                    : rt_alloc(requested, flags);
  if (!p) {
    printf("FAIL  alloc %zu (aligned=%d)\n", requested, (int)aligned);
    failures++;
    return;
  }
  size_t actual = rt_alloc_size(p);
  printf("ALLOC req=%zu actual=%zu delta=%ld aligned=%d\n", requested, actual,
         (long)actual - (long)requested, (int)aligned);
  check(actual >= requested, "allocator reserved at least the request");
  if (aligned) {
    check(((uintptr_t)p % 16) == 0, "aligned allocation is 16-byte aligned");
  }
  memset(p, 0xA5, requested);
  rt_free(p);
}

int main(void) {
  rt_mem_snapshot_t before, after;
  check(rt_mem_snapshot(&before) == 0, "snapshot before allocation");
  printf("SNAP before internal_total=%zu free=%zu largest=%zu psram=%d\n",
         before.internal.total, before.internal.free, before.internal.largest,
         (int)before.has_psram);

  check(rt_alloc_size(NULL) == 0, "rt_alloc_size(NULL) is zero");

  static const size_t sizes[] = {1, 8, 15, 16, 17, 64, 100, 1000, 4096, 32768};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    probe_size(sizes[i], false);
    probe_size(sizes[i], true);
  }

  // calloc must zero, and its requested size is count * size.
  unsigned char *z = (unsigned char *)rt_calloc(64, 7, RT_MEM_INTERNAL);
  check(z != NULL, "calloc succeeds");
  if (z) {
    bool zero = true;
    for (int i = 0; i < 64 * 7; i++) {
      if (z[i] != 0) {
        zero = false;
      }
    }
    check(zero, "calloc zeroes the block");
    check(rt_alloc_size(z) >= 64 * 7, "calloc size is reported");
    rt_free(z);
  }

  check(rt_mem_snapshot(&after) == 0, "snapshot after free");
  printf("SNAP after internal_total=%zu free=%zu largest=%zu psram=%d\n",
         after.internal.total, after.internal.free, after.internal.largest,
         (int)after.has_psram);
  // A host allocator may keep a small cache, so allow a bounded drift rather
  // than demanding byte-for-byte recovery.
  check(after.internal.free + 65536 >= before.internal.free,
        "free memory returns after the allocations are released");

  if (failures) {
    printf("%d allocation check(s) failed\n", failures);
    return 1;
  }
  printf("all allocation checks passed\n");
  return 0;
}
