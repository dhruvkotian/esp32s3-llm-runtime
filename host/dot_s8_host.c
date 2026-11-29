// SPDX-License-Identifier: GPL-3.0-only
// Portable C versions of the kernels exported by dot_s8.S.
//
// The int8 sums are exact, so the host results are identical to the vector
// unit's. llm_mm_s8_64 keeps the same float operation order as the assembly:
// (float)acc, then * xs, then * scale, with contraction disabled by the build.

#include <stdint.h>

// The host kernels exist only for a non-Xtensa build. If this file is ever
// compiled for the target it would shadow the PIE assembly, so fail instead.
#ifdef __XTENSA__
#error "dot_s8_host.c is the host backend; do not compile it for Xtensa"
#endif
#define RT_DOT_S8_NO_PRAGMA 1
#include "core/dot_s8_backend.h"

#include "llm.h"

int32_t llm_dot_s8(const int8_t *a, const int8_t *b, int n) {
  int32_t acc = 0;
  for (int i = 0; i < n; i++) {
    acc += (int32_t)a[i] * (int32_t)b[i];
  }
  return acc;
}

int32_t llm_dot_s8_scalar(const int8_t *a, const int8_t *b, int n) {
  return llm_dot_s8(a, b, n);
}

int32_t llm_dot16_s8(const int8_t *a, const int8_t *b) {
  return llm_dot_s8(a, b, 16);
}

int32_t llm_dot_s8_fused64(const int8_t *a, const int8_t *b) {
  return llm_dot_s8(a, b, 64);
}

void llm_dot16x4_s8(const int8_t *a, const int8_t *b, int stride,
                    int32_t out[4]) {
  for (int k = 0; k < 4; k++) {
    out[k] = llm_dot_s8(a, b + (size_t)k * (size_t)stride, 16);
  }
}

void llm_mm_s8_64(const int8_t *act, const int8_t *w, const float *scale,
                  const float *xs, float *out, int nrows) {
  for (int r = 0; r < nrows; r++) {
    int32_t acc = llm_dot_s8(act, w, 64);
    float f = (float)acc;
    f = f * *xs;
    f = f * scale[r];
    out[r] = f;
    w += 64;
  }
}
