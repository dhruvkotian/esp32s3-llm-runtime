// SPDX-License-Identifier: GPL-3.0-only
// Which int8 dot-product backend this build selected.
//
// This is the single source of truth for the backend, so a build cannot claim
// one thing and run another. The selection is by target architecture, not by a
// tunable config macro: an architecture test cannot be switched off by a stray
// build flag, and a target that is neither Xtensa nor the host fails to
// compile instead of quietly taking the slow path.
//
// Why this file exists: the inline guard in llm.c was `#if defined(__riscv)`
// for a while. The ESP32-S3 is Xtensa, so the guard was false, the portable
// scalar loop compiled, and throughput halved (123 -> 64 tok/s) with no error,
// no warning and identical token ids. The #error and the DOT_S8_BACKEND
// diagnostic below make that class of regression loud and testable.
//
// Backends:
//   XTENSA_PIE_ASM   the 128-bit PIE MAC loop (dot_s8.S and the inlined copy)
//   HOST_PORTABLE    portable C kernels in host/dot_s8_host.c, host build only
//   SCALAR_FALLBACK  portable C on a target, opt-in with RT_ALLOW_SCALAR_DOT

#pragma once

#if defined(__XTENSA__)
#  define RT_DOT_S8_BACKEND "XTENSA_PIE_ASM"
#  define RT_DOT_S8_BACKEND_IS_ASM 1
#  ifndef RT_DOT_S8_NO_PRAGMA
#    pragma message("DOT_S8_BACKEND=XTENSA_PIE_ASM")
#  endif
#elif defined(RT_HOST_BUILD)
#  define RT_DOT_S8_BACKEND "HOST_PORTABLE"
#  define RT_DOT_S8_BACKEND_IS_ASM 0
#  ifndef RT_DOT_S8_NO_PRAGMA
#    pragma message("DOT_S8_BACKEND=HOST_PORTABLE")
#  endif
#elif defined(RT_ALLOW_SCALAR_DOT)
#  define RT_DOT_S8_BACKEND "SCALAR_FALLBACK"
#  define RT_DOT_S8_BACKEND_IS_ASM 0
#  ifndef RT_DOT_S8_NO_PRAGMA
#    pragma message("DOT_S8_BACKEND=SCALAR_FALLBACK")
#  endif
#else
#  error "No dot-product backend for this target: it is not Xtensa and RT_HOST_BUILD is not defined. Define RT_ALLOW_SCALAR_DOT to accept the ~2x slower portable path on purpose."
#endif

// Defence in depth: a target build must never describe itself as scalar.
#if defined(__XTENSA__) && !RT_DOT_S8_BACKEND_IS_ASM
#  error "Xtensa target without the PIE dot-product backend"
#endif
