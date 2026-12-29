/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdint.h>

// Work between samples. Use unsigned differences for short operations across a cycle wrap.
// The totals span minutes, far longer than one wrap at 240 MHz.
struct audio_companion_work {
  uint64_t prepare;
  uint64_t primary;
  uint64_t secondary;
  uint64_t store;
  uint64_t pack;
  uint64_t submit;
  uint32_t input;
  uint32_t quiet;
  uint32_t first_calls;
  uint32_t second_calls;
  uint32_t held;
  uint32_t stored;
  uint32_t batches;
  uint32_t frames;
  uint32_t bytes;
  uint32_t refused;
  uint32_t replayed;
  uint32_t pending;
  uint32_t mode;
  uint32_t max_encode_cycles;
  uint32_t external;
};

//! Take and clear recording counters, leaving the session and its lifetime counters intact.
void audio_companion_take_work(struct audio_companion_work *out);

//! Run on SysWorkq, never from a mic or transport callback.
void audio_companion_power_poll(void *data);
