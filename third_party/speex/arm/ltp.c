/* SPDX-License-Identifier: BSD-3-Clause */

#include "pair.h"

#define OVERRIDE_INNER_PROD
#include "speex/libspeex/ltp.c"

spx_word32_t inner_prod(const spx_word16_t *x, const spx_word16_t *y, int len) {
  int32_t sum = 0;
  // Preserve the fixed-point shift after each group of four products.
  for (int i = 0; i < (len >> 2); ++i) {
    int32_t part = __smuad(prv_pair(x), prv_pair(y));
    part = __smlad(prv_pair(x + 2), prv_pair(y + 2), part);
    sum += part >> 6;
    x += 4;
    y += 4;
  }
  return sum;
}
