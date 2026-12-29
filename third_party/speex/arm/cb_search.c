/* SPDX-License-Identifier: BSD-3-Clause */

#include "arch.h"
#include "config.h"

// Convolve directly from the signed byte codebook. The fixed-point encoder does not use resp2.
static inline __attribute__((always_inline)) void prv_weight(const signed char *shape,
                                                             const spx_word16_t *impulse,
                                                             spx_word16_t *out,
                                                             spx_word32_t *energy, int entries,
                                                             int size) {
  for (int i = 0; i < entries; ++i, shape += size) {
    int32_t sum = 0;
    for (int j = 0; j < size; ++j) {
      int32_t sample = 0;
      for (int k = 0; k <= j; ++k) {
        sample += shape[k] * impulse[j - k];
      }
      const int16_t value = sample >> 13;
      *out++ = value;
      sum += value * value;
    }
    energy[i] = sum;
  }
}

static void compute_weighted_codebook(const signed char *shape, const spx_word16_t *impulse,
                                      spx_word16_t *out, spx_word16_t *resp2, spx_word32_t *energy,
                                      int entries, int size, char *stack) {
  if (size == 5) {
    prv_weight(shape, impulse, out, energy, entries, 5);
  } else {
    prv_weight(shape, impulse, out, energy, entries, size);
  }
}

#define OVERRIDE_COMPUTE_WEIGHTED_CODEBOOK
#include "speex/libspeex/cb_search.c"
