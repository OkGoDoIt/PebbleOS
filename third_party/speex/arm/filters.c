/* SPDX-License-Identifier: BSD-3-Clause */

#include "pair.h"

#include <stddef.h>

#define OVERRIDE_FILTER_MEM16
#define OVERRIDE_FIR_MEM16
#define OVERRIDE_IIR_MEM16
// Speex has no override switch for the band splitter. Keep the generic implementation for
// dimensions other than those of the 16 kHz encoder.
#define qmf_decomp speex_generic_qmf_decomp
#include "speex/libspeex/filters.c"
#undef qmf_decomp

// Input and output may be the same buffer. Only the filter history is independent. Specialize
// on order and the presence of the numerator/denominator so GCC can keep the taps in registers.
static inline __attribute__((always_inline)) void prv_filter(const int16_t *x, const int16_t *num,
                                                             const int16_t *den, int16_t *y, int n,
                                                             int order, int32_t *restrict mem) {
  for (int i = 0; i < n; ++i) {
    const int16_t input = x[i];
    const int16_t output = SATURATE(input + PSHR32(mem[0], LPC_SHIFT), 32767);
    for (int j = 0; j < order; ++j) {
      int32_t next = j + 1 < order ? mem[j + 1] : 0;
      if (num) {
        next += num[j] * input;
      }
      if (den) {
        next -= den[j] * output;
      }
      mem[j] = next;
    }
    y[i] = output;
  }
}

static inline __attribute__((always_inline)) void prv_apply(const int16_t *x, const int16_t *num,
                                                            const int16_t *den, int16_t *y, int n,
                                                            int order, int32_t *mem) {
  if (order == 10) {
    prv_filter(x, num, den, y, n, 10, mem);
  } else if (order == 8) {
    prv_filter(x, num, den, y, n, 8, mem);
  } else {
    prv_filter(x, num, den, y, n, order, mem);
  }
}

void filter_mem16(const int16_t *x, const int16_t *num, const int16_t *den, int16_t *y, int n,
                  int order, int32_t *mem, char *stack) {
  prv_apply(x, num, den, y, n, order, mem);
}

void fir_mem16(const int16_t *x, const int16_t *num, int16_t *y, int n, int order, int32_t *mem,
               char *stack) {
  prv_apply(x, num, NULL, y, n, order, mem);
}

void iir_mem16(const int16_t *x, const int16_t *den, int16_t *y, int n, int order, int32_t *mem,
               char *stack) {
  prv_apply(x, NULL, den, y, n, order, mem);
}

void qmf_decomp(const int16_t *input, const int16_t *coeff, int16_t *low, int16_t *high, int n,
                int taps, int16_t *mem, char *stack) {
  if (taps != 64 || n != 320) {
    speex_generic_qmf_decomp(input, coeff, low, high, n, taps, mem, stack);
    return;
  }

  // Same scratch layout as the upstream QMF. Each mirrored pair is half-scale, so both the
  // sum and difference fit in signed halfwords even for clipped input.
  VARDECL(int16_t *a);
  VARDECL(int16_t *x);
  ALLOC(a, 64, int16_t);
  ALLOC(x, 320 + 63, int16_t);
  for (int i = 0; i < 32; ++i) {
    a[i] = coeff[63 - i];
  }
  for (int i = 0; i < 63; ++i) {
    x[i] = mem[62 - i];
  }
  for (int i = 0; i < 320; ++i) {
    x[i + 63] = input[i] >> 1;
  }
  for (int i = 0; i < 63; ++i) {
    mem[i] = x[382 - i];
  }
  for (int i = 0; i < 320; i += 2) {
    int32_t lo = 0, hi = 0;
    for (int j = 0; j < 32; j += 2) {
      const int16x2_t weights = prv_pair(a + j);
      const int16x2_t forward = prv_pair(x + i + j);
      const uint32_t pair = prv_pair(x + i + 62 - j);
      const int16x2_t backward = (pair >> 16) | (pair << 16);
      lo = __smlad(weights, __sadd16(forward, backward), lo);
      hi -= __smusd(weights, __ssub16(forward, backward));
    }
    low[i / 2] = SATURATE(PSHR32(lo, 15), 32767);
    high[i / 2] = SATURATE(PSHR32(hi, 15), 32767);
  }
}
