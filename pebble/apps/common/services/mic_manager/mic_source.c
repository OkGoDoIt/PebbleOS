/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "mic_source.h"

#include <inttypes.h>

#include <pbl/drivers/audio.h>
#include <pbl/kernel/irq.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/scratch.h>
#include <pbl/kernel/time.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/task_wdt/task_wdt.h>
#include <pbl/util/circular_buffer.h>
#include <pbl/util/math.h>
#include <pbl/util/units.h>

PBL_LOG_MODULE_DECLARE(service_mic_manager, CONFIG_SERVICE_MIC_MANAGER_LOG_LEVEL);

#define SAMPLES_PER_MS (MIC_MANAGER_SAMPLE_RATE / PBL_MSEC_PER_SEC)

#ifdef CONFIG_MIC_SF32LB_CAPTURE_DEEP_WFI
// Two Speex frames per DMA period preserve the background recorder's wake-up budget.
#define PERIOD_MS 40U
#else
#define PERIOD_MS 20U
#endif
#define PERIOD_FRAMES (MIC_MANAGER_SAMPLE_RATE * PERIOD_MS / PBL_MSEC_PER_SEC)
#define PERIODS       2U

// Queue between the device interrupt and the clients. The heap fragments, so a smaller one is
// taken when needed, down to the minimum; transcription degrades as it shrinks.
#define FIFO_MS        CONFIG_SERVICE_MIC_MANAGER_QUEUE_MAX_MS
#define FIFO_MIN_MS    PBL_MAX(CONFIG_SERVICE_MIC_MANAGER_QUEUE_MIN_MS, PERIOD_MS)
#define FIFO_STEP_MS   32U
#define FIFO_BYTES(ms) ((ms) * SAMPLES_PER_MS * sizeof(int16_t))
// The second microphone's own queue
#define SECOND_FIFO_MS 160U

static_assert(FIFO_MIN_MS <= FIFO_MS, "mic queue minimum exceeds its maximum");

#ifdef CONFIG_SCRATCH_HEAP_SHARED
// Heap left for the Bluetooth packets that carry the audio
#define FIFO_HEAP_RESERVE_BYTES 2048U
#else
// The queue does not come from the kernel heap the Bluetooth packets use
#define FIFO_HEAP_RESERVE_BYTES 0U
#endif

// Frames per SysWorkq callback, leaving time for Bluetooth to drain between batches
#define MAX_FRAMES_PER_CALLBACK 8U

// Samples of each microphone moved at a time between a stereo buffer and the two queues
#define SPLIT_SAMPLES 32U
static_assert(PERIOD_FRAMES % SPLIT_SAMPLES == 0U, "a period is split in whole steps");

static struct {
  struct pbl_mutex lock;
  bool initialized;
  bool running;
  volatile bool dispatch_pending;
  uint8_t channels;
  int16_t *ring;
  uint8_t *fifo_storage;
  CircularBuffer fifo;
  //! The place in the recording of the oldest sample in the queue
  uint32_t first_at;
  //! Samples dropped since the last frame was taken, and before the frame the client has now
  uint32_t lost;
  uint32_t lost_before_frame;
  MicDataHandlerCB handler;
  void *context;
  int16_t *buffer;
  size_t buffer_len;
} s_src;

//! The second microphone waits in a queue of its own, so the first has the queue it has alone and
//! can lose nothing to it. It holds one unbroken stretch: a period with no room is left out, and so
//! are those after it until the stretch has been taken.
static struct {
  uint8_t *storage;
  CircularBuffer fifo;
  uint32_t at; //!< the place in the recording of its oldest sample
  bool missing;
} s_second;

// Samples the queue had no room for, and periods the device says it lost, since boot. Nothing
// else shows either: the audio is spliced and the stream carries on.
static volatile uint32_t s_dropped_frames;
static volatile uint32_t s_second_dropped_frames;
static volatile uint32_t s_xruns;

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
// Only the DMA handler and the dispatcher's IRQ-locked copy touch these counters.
static struct mic_source_work s_work;

void mic_source_take_work(struct mic_source_work *work) {
  pbl_irq_lock();
  *work = s_work;
  s_work = (struct mic_source_work){0};
  pbl_irq_unlock();
}
#endif

static void prv_dispatch(void *data);

static uint32_t prv_waiting(const CircularBuffer *fifo) {
  return circular_buffer_get_read_space_remaining(fifo) / sizeof(int16_t);
}

//! Takes a stereo period apart into the two queues. The first has room for it.
static void prv_queue_both(const int16_t *period) {
  const uint32_t at = s_src.first_at + prv_waiting(&s_src.fifo);
  const uint32_t held = prv_waiting(&s_second.fifo);
  int16_t first[SPLIT_SAMPLES];
  int16_t second[SPLIT_SAMPLES];

  const bool fits =
      (held == 0U || s_second.at + held == at) &&
      circular_buffer_get_write_space_remaining(&s_second.fifo) >= PERIOD_FRAMES * sizeof(int16_t);
  if (!fits) {
    s_second_dropped_frames += PERIOD_FRAMES;
  } else if (held == 0U) {
    s_second.at = at;
  }

  for (uint32_t done = 0; done < PERIOD_FRAMES; done += SPLIT_SAMPLES) {
    for (uint32_t i = 0; i < SPLIT_SAMPLES; i++) {
      first[i] = *period++;
      second[i] = *period++;
    }
    (void)circular_buffer_write(&s_src.fifo, first, sizeof(first));
    if (fits) {
      (void)circular_buffer_write(&s_second.fifo, second, sizeof(second));
    }
  }
}

static void prv_take(CircularBuffer *fifo, void *out, uint16_t bytes) {
  (void)circular_buffer_copy(fifo, out, bytes);
  circular_buffer_consume(fifo, bytes);
}

//! Puts the next frame of both together again, with silence where the second is missing.
static void prv_take_both(int16_t *out, uint32_t samples) {
  uint32_t held = prv_waiting(&s_second.fifo);
  const int32_t behind = (int32_t)(s_src.first_at - s_second.at);
  int16_t first[SPLIT_SAMPLES];
  int16_t second[SPLIT_SAMPLES] = {};

  if (held > 0U && behind > 0) {
    // The first dropped these, or went on without them
    const uint32_t stale = PBL_MIN((uint32_t)behind, held);
    circular_buffer_consume(&s_second.fifo, stale * sizeof(int16_t));
    s_second.at += stale;
    held -= stale;
  }
  s_second.missing = held < samples || s_second.at != s_src.first_at;
  if (!s_second.missing) {
    s_second.at += samples;
  }

  for (uint32_t done = 0; done < samples; done += SPLIT_SAMPLES) {
    const uint32_t count = PBL_MIN(samples - done, SPLIT_SAMPLES);
    prv_take(&s_src.fifo, first, count * sizeof(int16_t));
    if (!s_second.missing) {
      prv_take(&s_second.fifo, second, count * sizeof(int16_t));
    }
    for (uint32_t i = 0; i < count; i++) {
      *out++ = first[i];
      *out++ = second[i];
    }
  }
}

static void prv_schedule_from_isr(void) {
  // A drop is retried on the next period; losing samples beats a full queue
  s_src.dispatch_pending = true;
  if (!pbl_sys_work_try_call(prv_dispatch, nullptr)) {
    s_src.dispatch_pending = false;
  }
}

//! Runs from the device interrupt: queue the period, dropping the oldest samples when full.
static void prv_period_done(const struct pbl_audio *audio, enum pbl_audio_dir dir, void *period,
                            const struct pbl_audio_pos *pos, void *arg) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  const uint32_t start = pbl_cycle_get_32();
#endif
  const uint16_t bytes = PERIOD_FRAMES * sizeof(int16_t);
  const uint16_t space = circular_buffer_get_write_space_remaining(&s_src.fifo);

  if (pos != nullptr && pos->xrun) {
    s_xruns++;
  }
  if (space < bytes) {
    circular_buffer_consume(&s_src.fifo, bytes - space);
    s_dropped_frames += (bytes - space) / sizeof(int16_t);
    s_src.first_at += (bytes - space) / sizeof(int16_t);
    s_src.lost += (bytes - space) / sizeof(int16_t);
  }
  if (s_src.channels == 1U) {
    (void)circular_buffer_write(&s_src.fifo, period, bytes);
  } else {
    prv_queue_both(period);
  }
  (void)pbl_audio_period_ready(audio, dir, period);

  if (!s_src.dispatch_pending && prv_waiting(&s_src.fifo) >= s_src.buffer_len / s_src.channels) {
    prv_schedule_from_isr();
  }
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
  s_work.period_cycles += pbl_cycle_get_32() - start;
  ++s_work.periods;
#endif
}

//! Runs on SysWorkq, below apps: recording takes what time they leave. When that is too little the
//! queue fills and audio is lost, never the app's time.
static void prv_dispatch(void *data) {
  bool more = false;

  pbl_mutex_lock(&s_src.lock, PBL_FOREVER);
  // Under the lock: the last client's frames may have been longer than this one's
  const uint32_t samples = s_src.buffer_len / s_src.channels;

  for (uint32_t i = 0; i < MAX_FRAMES_PER_CALLBACK && s_src.running; i++) {
    pbl_irq_lock();
    const bool ready = prv_waiting(&s_src.fifo) >= samples;
    if (ready) {
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
      const uint32_t start = pbl_cycle_get_32();
#endif
      if (s_src.channels == 1U) {
        prv_take(&s_src.fifo, s_src.buffer, samples * sizeof(int16_t));
      } else {
        prv_take_both(s_src.buffer, samples);
      }
      s_src.first_at += samples;
      s_src.lost_before_frame = s_src.lost;
      s_src.lost = 0U;
#ifdef CONFIG_SERVICE_AUDIO_COMPANION_POWER_DIAGNOSTICS
      s_work.copy_cycles += pbl_cycle_get_32() - start;
#endif
    }
    pbl_irq_unlock();

    if (!ready) {
      break;
    }

    s_src.handler(s_src.buffer, s_src.buffer_len, s_src.context);
    pbl_task_wdt_feed_self();
  }

  pbl_irq_lock();
  more = s_src.running && prv_waiting(&s_src.fifo) >= samples;
  s_src.dispatch_pending = more;
  pbl_irq_unlock();

  if (more && !pbl_sys_work_try_call(prv_dispatch, nullptr)) {
    s_src.dispatch_pending = false;
  }

  pbl_mutex_unlock(&s_src.lock);
}

static uint8_t *prv_alloc_fifo(uint16_t *size) {
  struct pbl_scratch_stats stats;

  pbl_scratch_get_stats(&stats);
  const size_t max_free = stats.max_free;

  // Two microphones are recorded only with the whole queue for the first: one alone may make do
  const uint32_t shortest_ms = s_src.channels == 1U ? FIFO_MIN_MS : FIFO_MS;

  for (uint32_t ms = FIFO_MS; ms >= shortest_ms; ms -= FIFO_STEP_MS) {
    uint8_t *storage = nullptr;

    if (FIFO_BYTES(ms) + FIFO_HEAP_RESERVE_BYTES <= max_free) {
      storage = pbl_scratch_malloc(FIFO_BYTES(ms));
    }

    if (storage != nullptr) {
      if (ms < FIFO_MS) {
        PBL_LOG_WRN("Mic queue fell back to %" PRIu32 " ms", ms);
      }
      *size = FIFO_BYTES(ms);
      return storage;
    }
  }

  PBL_LOG_ERR("No memory for the mic queue (max_free %u B)", (unsigned int)max_free);
  return nullptr;
}

static void prv_free_locked(void) {
  pbl_audio_buf_free(s_src.ring);
  pbl_scratch_free(s_src.fifo_storage);
  pbl_scratch_free(s_second.storage);
  s_src.ring = nullptr;
  s_src.fifo_storage = nullptr;
  s_second.storage = nullptr;
}

static bool prv_start_locked(void) {
  struct pbl_audio_stream stream = {
    .rate = MIC_MANAGER_SAMPLE_RATE,
    .channels = s_src.channels,
    .period_frames = PERIOD_FRAMES,
    .periods = PERIODS,
    .period_done = prv_period_done,
  };
  uint16_t fifo_size;
  int ret;

  s_src.ring = pbl_audio_buf_alloc(pbl_audio_ring_bytes(&stream));
  s_src.fifo_storage = s_src.ring != nullptr ? prv_alloc_fifo(&fifo_size) : nullptr;
  if (s_src.fifo_storage != nullptr && s_src.channels > 1U) {
    s_second.storage = pbl_scratch_malloc(FIFO_BYTES(SECOND_FIFO_MS));
  }
  if (s_src.fifo_storage == nullptr || (s_src.channels > 1U && s_second.storage == nullptr)) {
    prv_free_locked();
    return false;
  }
  if (s_second.storage != nullptr) {
    circular_buffer_init(&s_second.fifo, s_second.storage, FIFO_BYTES(SECOND_FIFO_MS));
  }
  s_src.first_at = 0U;
  s_src.lost = 0U;

  circular_buffer_init(&s_src.fifo, s_src.fifo_storage, fifo_size);
  stream.buf = s_src.ring;
  s_src.dispatch_pending = false;
  s_src.running = true;

  ret = pbl_audio_start(MIC, PBL_AUDIO_CAPTURE, &stream);
  if (ret != 0) {
    PBL_LOG_WRN("Mic failed to start (%d)", ret);
    s_src.running = false;
    prv_free_locked();
    return false;
  }

  return true;
}

bool mic_source_start_channels(MicDataHandlerCB handler, void *context, int16_t *buffer,
                               size_t buffer_len, uint8_t channels) {
  bool started;

  if (!s_src.initialized) {
    pbl_mutex_init(&s_src.lock);
    s_src.initialized = true;
  }

  pbl_mutex_lock(&s_src.lock, PBL_FOREVER);
  if (s_src.running) {
    pbl_mutex_unlock(&s_src.lock);
    return false;
  }

  s_src.handler = handler;
  s_src.context = context;
  s_src.buffer = buffer;
  s_src.buffer_len = buffer_len;
  s_src.channels = channels;
  started = prv_start_locked();
  pbl_mutex_unlock(&s_src.lock);

  return started;
}

bool mic_source_start(MicDataHandlerCB handler, void *context, int16_t *buffer, size_t buffer_len) {
  return mic_source_start_channels(handler, context, buffer, buffer_len, MIC_MANAGER_CHANNELS);
}

void mic_source_stop(void) {
  if (!s_src.initialized) {
    return;
  }

  pbl_mutex_lock(&s_src.lock, PBL_FOREVER);
  if (s_src.running) {
    s_src.running = false;
    (void)pbl_audio_stop(MIC, PBL_AUDIO_CAPTURE);
    prv_free_locked();
  }
  pbl_mutex_unlock(&s_src.lock);
}

bool mic_source_is_behind(void) {
  pbl_irq_lock();
  const bool behind =
      s_src.running && prv_waiting(&s_src.fifo) * sizeof(int16_t) > s_src.fifo.buffer_size / 2U;
  pbl_irq_unlock();
  return behind;
}

uint32_t mic_source_lost_before_frame(void) {
  return s_src.lost_before_frame;
}

bool mic_source_second_missing(void) {
  return s_second.missing;
}

void mic_source_get_drop_stats(struct mic_source_drop_stats *stats) {
  stats->dropped_ms = s_dropped_frames / SAMPLES_PER_MS;
  stats->second_dropped_ms = s_second_dropped_frames / SAMPLES_PER_MS;
  stats->xruns = s_xruns;
}
