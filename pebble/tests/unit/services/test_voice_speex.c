/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <stdlib.h>
#include <string.h>

#include <pbl/kernel/heap.h>
#include <pbl/kernel/scratch.h>

#include <fake_mutex.h>
#include <fake_ram.h>
#include <pbl_test.h>
#include <pebble/services/voice/voice_speex.h>
#include <stubs_logging.h>

// The encoder state lives on the kernel heap
#define SCRATCH_STACK_BYTES 3000

static int s_kernel_allocations;
static uint8_t *s_scratch_stack;

void *pbl_zalloc_check(size_t bytes) {
  void *ptr = calloc(1, bytes);

  s_kernel_allocations++;
  if (bytes == SCRATCH_STACK_BYTES) {
    s_scratch_stack = ptr;
  }
  return ptr;
}

void *pbl_realloc(void *ptr, size_t bytes) {
  if (!ptr) {
    s_kernel_allocations++;
  }
  return realloc(ptr, bytes);
}

void pbl_free(void *ptr) {
  if (ptr) {
    s_kernel_allocations--;
  }
  free(ptr);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
static unsigned int s_heap_free = 60000;

struct pbl_heap *pbl_malloc_heap(void) {
  return nullptr;
}

void pbl_heap_stats(struct pbl_heap *heap, unsigned int *used, unsigned int *free,
                    unsigned int *max_free) {
  *used = 0;
  *free = s_heap_free;
  *max_free = s_heap_free;
}
#endif

static unsigned int prv_allocations(void) {
  return fake_ram_allocations();
}

static void prv_fill_frame(int16_t *frame, int n) {
  for (int i = 0; i < n; ++i) {
    frame[i] = (i % 40 < 20) ? 1000 : -1000;
  }
}

PBL_TEST_TEARDOWN(voice_speex) {
  pbl_test_assert(!voice_speex_is_initialized());
  pbl_test_assert_eq(prv_allocations(), 0);
  pbl_test_assert_eq(s_kernel_allocations, 0);
  pbl_test_assert_eq(fake_ram_allocations(), 0);
  fake_mutex_assert_all_unlocked();
}

PBL_TEST(voice_speex, last_reference_frees_everything) {
  pbl_test_assert(voice_speex_init());
  // The frame and bits buffers are in the volatile heap, the encoder state on the kernel heap
  const unsigned int allocations = prv_allocations();
  pbl_test_assert_eq(allocations, 2);
  pbl_test_assert(s_kernel_allocations > 0);
  pbl_test_assert(fake_ram_allocations() > 0);

  pbl_test_assert(voice_speex_init());
  pbl_test_assert_eq(prv_allocations(), allocations);

  voice_speex_deinit();
  pbl_test_assert(voice_speex_is_initialized());
  pbl_test_assert_eq(prv_allocations(), allocations);
  pbl_test_assert(fake_ram_allocations() > 0);

  voice_speex_deinit();
  pbl_test_assert(!voice_speex_is_initialized());
}

PBL_TEST(voice_speex, encodes_session_after_session) {
  for (int session = 0; session < 3; ++session) {
    pbl_test_assert(voice_speex_init());
    // The microphone ring shares the heap with the encoder
    void *mic_ring = pbl_scratch_malloc(10240);
    pbl_test_assert(mic_ring);

    const int frame_size = voice_speex_get_frame_size();
    pbl_test_assert_eq(frame_size, 320);
    int16_t *frame = voice_speex_get_frame_buffer();
    prv_fill_frame(frame, frame_size);
    uint8_t encoded[200];
    pbl_test_assert(voice_speex_encode_frame(frame, encoded, sizeof(encoded)) > 0);

    voice_speex_deinit();
    pbl_test_assert(fake_ram_allocations() > 0);
    pbl_scratch_free(mic_ring);
    pbl_test_assert_eq(fake_ram_allocations(), 0);
  }
}

PBL_TEST(voice_speex, encodes_at_the_advertised_bit_rate) {
  pbl_test_assert(voice_speex_init());

  // The rate the encoder settled on, which Speex rounds down to one of its modes
  AudioTransferInfoSpeex info;
  voice_speex_get_transfer_info(&info);
  pbl_test_assert_eq(info.bit_rate, VOICE_SPEEX_BIT_RATE);

  int16_t *frame = voice_speex_get_frame_buffer();
  prv_fill_frame(frame, voice_speex_get_frame_size());
  uint8_t encoded[200];
  const int bits_per_frame = VOICE_SPEEX_BIT_RATE / 50;
  pbl_test_assert_eq(voice_speex_encode_frame(frame, encoded, sizeof(encoded)),
                     (bits_per_frame + 7) / 8);

  voice_speex_deinit();
}

PBL_TEST(voice_speex, scratch_stack_holds_the_encoder) {
  s_scratch_stack = nullptr;
  pbl_test_assert(voice_speex_init());
  pbl_test_assert(s_scratch_stack);
  memset(s_scratch_stack, 0xa5, SCRATCH_STACK_BYTES);

  const int frame_size = voice_speex_get_frame_size();
  int16_t *frame = voice_speex_get_frame_buffer();
  uint8_t encoded[200];
  for (int i = 0; i < 50; ++i) {
    prv_fill_frame(frame, frame_size);
    pbl_test_assert(voice_speex_encode_frame(frame, encoded, sizeof(encoded)) > 0);
  }

  int used = SCRATCH_STACK_BYTES;
  while (used > 0 && s_scratch_stack[used - 1] == 0xa5) {
    used--;
  }
  pbl_test_assert(used > 0);
  pbl_test_assert(used <= SCRATCH_STACK_BYTES - 256);

  voice_speex_deinit();
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
static void prv_tone(int16_t *frame, int n, int start, int period) {
  for (int i = 0; i < n; ++i) {
    frame[i] = ((start + i) % period < period / 2) ? 1500 : -1500;
  }
}

PBL_TEST(voice_speex, second_encoder_leaves_the_first_as_it_was) {
  enum { kFrames = 40, kBytes = VOICE_SPEEX_BIT_RATE / 50 / 8 };
  static uint8_t s_alone[kFrames][kBytes];
  static uint8_t s_beside[kFrames][kBytes];
  static uint8_t s_second[kFrames][kBytes];
  static uint8_t s_second_as_first[kFrames][kBytes];
  int16_t second[320];

  for (int pass = 0; pass < 3; ++pass) {
    pbl_test_assert(voice_speex_init());
    if (pass == 1) {
      pbl_test_assert(voice_speex_second_init());
      pbl_test_assert(voice_speex_second_init()); // already there
    }
    int16_t *const frame = voice_speex_get_frame_buffer();
    for (int i = 0; i < kFrames; ++i) {
      prv_tone(frame, 320, i * 320, pass == 2 ? 90 : 128);
      uint8_t *const out =
          pass == 0 ? s_alone[i] : pass == 1 ? s_beside[i] : s_second_as_first[i];
      pbl_test_assert_eq(voice_speex_encode_frame(frame, out, kBytes), kBytes);
      if (pass == 1) {
        prv_tone(second, 320, i * 320, 90);
        pbl_test_assert_eq(voice_speex_second_encode_frame(second, s_second[i], kBytes), kBytes);
      }
    }
    voice_speex_second_deinit(); // nothing to do when there is none
    voice_speex_deinit();
  }
  // Each microphone's audio is what it would be if it recorded alone
  pbl_test_assert_mem_eq(s_beside, s_alone, sizeof(s_alone));
  pbl_test_assert_mem_eq(s_second, s_second_as_first, sizeof(s_second));
}

PBL_TEST(voice_speex, second_encoder_leaves_memory_for_the_watch) {
  pbl_test_assert(voice_speex_init());
  const int allocations = s_kernel_allocations;
  s_heap_free = 16000;
  pbl_test_assert(!voice_speex_second_init());
  pbl_test_assert_eq(s_kernel_allocations, allocations);
  s_heap_free = 60000;
  pbl_test_assert(voice_speex_second_init());
  voice_speex_second_deinit();
  pbl_test_assert_eq(s_kernel_allocations, allocations);
  voice_speex_deinit();
}
#endif
