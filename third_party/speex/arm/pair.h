/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

#include <stdint.h>

#include <arm_acle.h>

// Pairs can start on odd sample indices. Do not promise word alignment or alias an int16 array.
static inline int16x2_t prv_pair(const int16_t *samples) {
  int16x2_t pair;
  __builtin_memcpy(&pair, samples, sizeof(pair));
  return pair;
}
