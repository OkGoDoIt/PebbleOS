/* SPDX-License-Identifier: BSD-3-Clause */

#include "pair.h"

#define vq_nbest speex_generic_vq_nbest
#include "speex/libspeex/vq.c"
#undef vq_nbest

void vq_nbest(spx_word16_t *in, const spx_word16_t *codebook, int len, int entries,
              spx_word32_t *energy, int count, int *nbest, spx_word32_t *best_dist, char *stack) {
  if (count != 1 || len != 5 || entries <= 0) {
    speex_generic_vq_nbest(in, codebook, len, entries, energy, count, nbest, best_dist, stack);
    return;
  }

  // At complexity 1, a single minimum replaces the ordered list of candidates.
  const int16x2_t first = prv_pair(in);
  const int16x2_t second = prv_pair(in + 2);
  int32_t best = INT32_MAX;
  int index = 0;
  for (int i = 0; i < entries; ++i, codebook += 5) {
    int32_t dot = __smuad(first, prv_pair(codebook));
    dot = __smlad(second, prv_pair(codebook + 2), dot);
    dot += in[4] * codebook[4];
    const int32_t distance = (energy[i] >> 1) - dot;
    if (distance < best) {
      best = distance;
      index = i;
    }
  }
  *nbest = index;
  *best_dist = best;
}
