// SPDX-License-Identifier: GPL-3.0-only
// Shared capture type for model_switch_test.ino.
//
// The Arduino builder inserts generated function prototypes above the first
// definition in the .ino, so a type used in a prototype must come from a
// header rather than from the sketch body.
#pragma once

#include <stddef.h>

struct Capture {
  int ids[16];
  int n;
  char text[192];
  size_t len;
};
