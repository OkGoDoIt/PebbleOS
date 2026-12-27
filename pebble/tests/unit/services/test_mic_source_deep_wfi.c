/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <pbl/drivers/audio/driver.h>
#include <pbl/kernel/scratch.h>
#include <pbl/kernel/work.h>
#include <pbl/task_wdt/task_wdt.h>

#include <fake_mutex.h>
#include <pbl_test.h>
#include <services/mic_manager/mic_source.h>
#include <stubs_logging.h>

static const struct pbl_audio s_device;
const struct pbl_audio *const MIC = &s_device;
static struct pbl_audio_stream s_stream;
static pbl_work_call_fn_t s_callbacks[16];
static size_t s_queued;
static size_t s_allocations;
static size_t s_delivered;
static size_t s_released;
static unsigned s_max_free;
static int s_start_result;
static bool s_running;
static int16_t s_frame[320];
static int16_t s_first_samples[32];

void *pbl_malloc(size_t size) {
  void *ptr = malloc(size);
  if (ptr) {
    s_allocations++;
  }
  return ptr;
}

void pbl_free(void *ptr) {
  if (ptr) {
    pbl_test_assert(s_allocations > 0);
    s_allocations--;
  }
  free(ptr);
}

void *pbl_scratch_malloc(size_t size) {
  return pbl_malloc(size);
}

void pbl_scratch_free(void *ptr) {
  pbl_free(ptr);
}

void pbl_scratch_get_stats(struct pbl_scratch_stats *stats) {
  *stats = (struct pbl_scratch_stats){.max_free = s_max_free};
}

size_t pbl_audio_ring_bytes(const struct pbl_audio_stream *stream) {
  return stream->period_frames * stream->periods * stream->channels * sizeof(int16_t);
}

void *pbl_audio_buf_alloc(size_t size) {
  return pbl_malloc(size);
}

void pbl_audio_buf_free(void *ptr) {
  pbl_free(ptr);
}

int pbl_audio_start(const struct pbl_audio *audio, enum pbl_audio_dir dir,
                    const struct pbl_audio_stream *stream) {
  s_stream = *stream;
  s_running = s_start_result == 0;
  return s_start_result;
}

int pbl_audio_stop(const struct pbl_audio *audio, enum pbl_audio_dir dir) {
  s_running = false;
  return 0;
}

int pbl_audio_period_ready(const struct pbl_audio *audio, enum pbl_audio_dir dir, void *period) {
  pbl_test_assert(s_running);
  s_released++;
  return 0;
}

bool pbl_sys_work_try_call(pbl_work_call_fn_t cb, void *data) {
  pbl_test_assert(s_queued < 16);
  s_callbacks[s_queued++] = cb;
  return true;
}

void pbl_task_wdt_feed_self(void) {
}

struct pbl_workq pbl_sys_workq;
static struct pbl_work *s_boosted;

bool pbl_work_submit_boosted(struct pbl_workq *q, struct pbl_work *work) {
  pbl_test_assert_ptr_eq(q, &pbl_sys_workq);
  const bool queued = s_boosted == nullptr;
  s_boosted = work;
  return queued;
}

static void prv_run_boosted(void) {
  struct pbl_work *const work = s_boosted;
  pbl_test_assert(work);
  s_boosted = nullptr;
  work->fn(work);
}

static void prv_dispatch_one(void) {
  pbl_test_assert(s_queued > 0);
  pbl_work_call_fn_t cb = s_callbacks[0];
  memmove(s_callbacks, s_callbacks + 1, (--s_queued) * sizeof(*s_callbacks));
  cb(nullptr);
}

static void prv_frame(int16_t *samples, size_t count, void *context) {
  pbl_test_assert_eq(count, 320);
  pbl_test_assert_ptr_eq(samples, s_frame);
  pbl_test_assert(s_delivered < 32);
  s_first_samples[s_delivered++] = samples[0];
}

static void prv_period(int16_t value) {
  pbl_test_assert(s_running);
  int16_t *period = s_stream.buf;
  for (size_t i = 0; i < s_stream.period_frames; i++) {
    period[i] = value;
  }
  const struct pbl_audio_pos pos = {};
  s_stream.period_done(MIC, PBL_AUDIO_CAPTURE, period, &pos, s_stream.arg);
}

PBL_TEST_SETUP(mic_source_deep_wfi) {
  s_queued = s_delivered = s_released = 0;
  s_max_free = 16384;
  s_start_result = 0;
  s_boosted = nullptr;
  memset(s_first_samples, 0, sizeof(s_first_samples));
}

PBL_TEST_TEARDOWN(mic_source_deep_wfi) {
  mic_source_stop();
  while (s_queued) {
    prv_dispatch_one();
  }
  pbl_test_assert_eq(s_allocations, 0);
  fake_mutex_reset(true);
}

PBL_TEST(mic_source_deep_wfi, batches_dma_without_changing_client_frames) {
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  pbl_test_assert_eq(s_stream.period_frames, 640);
  pbl_test_assert_eq(s_stream.periods, 2);
  prv_period(11);
  prv_period(22);
  pbl_test_assert_eq(s_queued, 1);
  pbl_test_assert_eq(s_released, 2);
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 4);
  pbl_test_assert_eq(s_first_samples[0], 11);
  pbl_test_assert_eq(s_first_samples[1], 11);
  pbl_test_assert_eq(s_first_samples[2], 22);
  pbl_test_assert_eq(s_first_samples[3], 22);
  pbl_test_assert_eq(s_queued, 0);
}

PBL_TEST(mic_source_deep_wfi, yields_between_bounded_dispatch_batches) {
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  for (int i = 0; i < 6; i++) {
    prv_period(i);
  }
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 8);
  pbl_test_assert_eq(s_queued, 1);
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 12);
  pbl_test_assert_eq(s_queued, 0);
}

PBL_TEST(mic_source_deep_wfi, a_queue_past_half_runs_above_apps_until_it_has_caught_up) {
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  // An app has the processor: the ordinary work is queued and does not run. Four periods are half.
  for (int i = 0; i < 4; i++) {
    prv_period(i);
  }
  pbl_test_assert(!s_boosted);
  pbl_test_assert(!mic_source_is_behind());
  prv_period(4);
  pbl_test_assert(s_boosted);
  for (int i = 5; i < 8; i++) {
    prv_period(i);
  }
  pbl_test_assert(mic_source_is_behind());

  prv_run_boosted();
  pbl_test_assert_eq(s_delivered, 8);
  pbl_test_assert(!mic_source_is_behind());
  prv_run_boosted(); // half was left, so it stays above the app for the rest
  pbl_test_assert_eq(s_delivered, 16);
  pbl_test_assert(!s_boosted);
  for (int i = 0; i < 16; i++) {
    pbl_test_assert_eq(s_first_samples[i], i / 2); // in order, none twice
  }

  // The ordinary work finds nothing left, and the next period is ordinary again.
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 16);
  prv_period(8);
  pbl_test_assert(!s_boosted);
  pbl_test_assert_eq(s_queued, 1);

  // Work left from a capture that stopped delivers nothing.
  for (int i = 0; i < 5; i++) {
    prv_period(i);
  }
  mic_source_stop();
  prv_run_boosted();
  pbl_test_assert_eq(s_delivered, 16);
}

PBL_TEST(mic_source_deep_wfi, queued_work_cannot_deliver_stopped_capture) {
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  prv_period(11);
  mic_source_stop();
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 0);
  pbl_test_assert_eq(s_allocations, 0);
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  prv_period(22);
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 2);
  pbl_test_assert_eq(s_first_samples[0], 22);

  // An old queued callback may outlive a stop and a new owner starting the source.
  prv_period(11);
  mic_source_stop();
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  prv_period(33);
  while (s_queued) {
    prv_dispatch_one();
  }
  pbl_test_assert_eq(s_delivered, 4);
  pbl_test_assert_eq(s_first_samples[2], 33);
  pbl_test_assert_eq(s_first_samples[3], 33);
}

PBL_TEST(mic_source_deep_wfi, failed_start_and_heap_pressure_leave_capture_retryable) {
  s_max_free = 4096 + 2047;
  pbl_test_assert(!mic_source_start(prv_frame, nullptr, s_frame, 320));
  pbl_test_assert_eq(s_allocations, 0);
  s_max_free++;
  s_start_result = -EIO;
  pbl_test_assert(!mic_source_start(prv_frame, nullptr, s_frame, 320));
  pbl_test_assert_eq(s_allocations, 0);
  s_start_result = 0;
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  prv_period(33);
  prv_dispatch_one();
  pbl_test_assert_eq(s_delivered, 2);
}

PBL_TEST(mic_source_deep_wfi, counts_what_a_full_queue_and_the_device_lose) {
  struct mic_source_drop_stats before;
  struct mic_source_drop_stats after;
  mic_source_get_drop_stats(&before);

  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  // The queue holds 320 ms: eight periods fill it, and nothing is taking them out.
  for (int i = 0; i < 8; i++) {
    prv_period(i);
  }
  mic_source_get_drop_stats(&after);
  pbl_test_assert_eq(after.dropped_ms, before.dropped_ms);

  // The ninth has nowhere to go, so the oldest 40 ms are thrown away to make room.
  prv_period(8);
  mic_source_get_drop_stats(&after);
  pbl_test_assert_eq(after.dropped_ms - before.dropped_ms, 40);
  pbl_test_assert_eq(after.xruns, before.xruns);

  // A period the device itself missed is counted apart.
  int16_t *period = s_stream.buf;
  const struct pbl_audio_pos missed = {.xrun = true};
  s_stream.period_done(MIC, PBL_AUDIO_CAPTURE, period, &missed, s_stream.arg);
  mic_source_get_drop_stats(&after);
  pbl_test_assert_eq(after.xruns - before.xruns, 1);
  pbl_test_assert_eq(after.dropped_ms - before.dropped_ms, 80);
}

// Both microphones, interleaved, as the two-microphone test takes them.

static int16_t s_stereo_frame[640];
static size_t s_stereo_frames;
static size_t s_stereo_missing;
static int16_t s_stereo_next; //!< the sample the first microphone goes on with

static void prv_stereo_frame(int16_t *samples, size_t count, void *context) {
  pbl_test_assert_eq(count, 640);
  const bool missing = mic_source_second_missing();
  for (size_t i = 0; i < count; i += 2) {
    // The first counts up without a hole. The second is its negative, never swapped or slipped, or
    // silence that is said to be missing.
    pbl_test_assert_eq(samples[i], s_stereo_next);
    pbl_test_assert_eq(samples[i + 1], missing ? 0 : (int16_t)-samples[i]);
    s_stereo_next++;
  }
  s_stereo_frames++;
  s_stereo_missing += missing;
}

static void prv_stereo_period(int16_t first) {
  int16_t *period = s_stream.buf;
  for (size_t i = 0; i < s_stream.period_frames; i++) {
    period[2 * i] = (int16_t)(first + i);
    period[2 * i + 1] = (int16_t)-(first + i);
  }
  const struct pbl_audio_pos pos = {};
  s_stream.period_done(MIC, PBL_AUDIO_CAPTURE, period, &pos, s_stream.arg);
}

PBL_TEST(mic_source_deep_wfi, a_second_microphone_costs_the_first_nothing) {
  s_stereo_frames = s_stereo_missing = 0;
  s_stereo_next = 0;
  pbl_test_assert(mic_source_start_channels(prv_stereo_frame, nullptr, s_stereo_frame, 640, 2));
  pbl_test_assert_eq(s_stream.channels, 2);
  // Still a 40 ms period: as many wake-ups as with one microphone
  pbl_test_assert_eq(s_stream.period_frames, 640);

  struct mic_source_drop_stats before;
  struct mic_source_drop_stats after;
  mic_source_get_drop_stats(&before);
  // The watch is busy for the 320 ms the first can wait, twice what the second can
  for (int i = 0; i < 8; i++) {
    prv_stereo_period((int16_t)(i * 640));
  }
  mic_source_get_drop_stats(&after);
  pbl_test_assert_eq(after.dropped_ms, before.dropped_ms);
  pbl_test_assert_eq(after.second_dropped_ms - before.second_dropped_ms, 160);
  pbl_test_assert(s_boosted);
  prv_run_boosted();
  // The next period comes while the first's old samples still wait: the second starts again there
  prv_stereo_period(8 * 640);
  while (s_boosted) {
    prv_run_boosted();
  }
  while (s_queued) {
    prv_dispatch_one();
  }
  pbl_test_assert_eq(s_stereo_frames, 18);
  pbl_test_assert_eq(s_stereo_missing, 8);

  // Too busy even for the first: its oldest go, and the two still belong together
  for (int i = 9; i < 18; i++) {
    prv_stereo_period((int16_t)(i * 640));
  }
  s_stereo_next = 10 * 640;
  while (s_boosted) {
    prv_run_boosted();
  }
  while (s_queued) {
    prv_dispatch_one();
  }
  pbl_test_assert_eq(s_stereo_frames, 18 + 16);
  mic_source_get_drop_stats(&after);
  pbl_test_assert_eq(after.dropped_ms - before.dropped_ms, 40);

  // Without the memory for the first's whole queue, both do not start
  mic_source_stop();
  s_max_free = 8 * 1024;
  pbl_test_assert(!mic_source_start_channels(prv_stereo_frame, nullptr, s_stereo_frame, 640, 2));
  s_max_free = 16384;

  // One microphone afterwards is as it always was
  pbl_test_assert(mic_source_start(prv_frame, nullptr, s_frame, 320));
  pbl_test_assert_eq(s_stream.channels, 1);
}
